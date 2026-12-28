/*
* AMD FSR (FSR SDK 2.4+, FSR 4.1.2 / 3.1) upscaler backend for RTX Remix Plus.
* Licensed under the same zlib-style terms as dxvk-remix.
*/
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <limits>
#include <windows.h>

#include "rtx.h"
#include "rtx_context.h"
#include "rtx_options.h"
#include "dxvk_device.h"
#include "rtx_fork_fsr.h"
#include "rtx_fork_rcas.h"
#include "rtx_fork_hooks.h"
#include "rtx_scene_manager.h"
#include "../util/util_global_time.h"
#include "rtx_camera.h"
#include "dxvk_scoped_annotation.h"
#include "rtx_auto_exposure.h"
#include "../../util/util_math.h"
#include "../util/util_string.h"
#include "../util/log/log.h"

// Prevent FFX_API_ENTRY from defaulting to __declspec(dllexport) and colliding
// with rtx_fork_fsr_framegen.cpp's dllimport declarations at link time.
#undef FFX_API_ENTRY
#define FFX_API_ENTRY

#include "../../../include/fsr-sdk/Kits/FidelityFX/api/include/ffx_api.h"
#include "../../../include/fsr-sdk/Kits/FidelityFX/api/include/ffx_api_types.h"
#include "../../../include/fsr-sdk/Kits/FidelityFX/upscalers/include/ffx_upscale.h"
#include "../../../include/fsr-sdk/Kits/FidelityFX/api/include/vk/ffx_api_vk.h"

namespace dxvk {

  namespace {
    constexpr const wchar_t* kLoaderDllW = L"amd_fidelityfx_loader_vk.dll";
    constexpr const char* kLoaderDllA = "amd_fidelityfx_loader_vk.dll";

    // Resolve a companion DLL next to d3d9.dll first (essential for 64-bit games
    // where the host executable sits in a parent folder and loads .trex*/d3d9.dll),
    // then fall back to standard Windows search order.
    HMODULE loadDllNearRemixModule(const wchar_t* dllName) {
      HMODULE selfModule = nullptr;
      if (::GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&loadDllNearRemixModule),
            &selfModule) && selfModule != nullptr) {
        wchar_t modulePath[MAX_PATH] = {};
        const DWORD len = ::GetModuleFileNameW(selfModule, modulePath, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
          const std::filesystem::path fullPath = std::filesystem::path(modulePath).parent_path() / dllName;
          HMODULE loaded = ::LoadLibraryExW(
            fullPath.c_str(),
            nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
          if (loaded != nullptr) {
            return loaded;
          }
        }
      }
      return ::LoadLibraryW(dllName);
    }

#ifndef _M_ARM64
    void ffxMessageCallback(uint32_t type, const wchar_t* message) {
      if (message == nullptr) {
        return;
      }
      std::string msg = str::fromws(message);
      if (type == FFX_API_MESSAGE_TYPE_ERROR) {
        Logger::err(str::format("FSR: ", msg));
      } else {
        Logger::warn(str::format("FSR: ", msg));
      }
    }
#endif
  }

  const char* fsrPresetToString(FSRPreset preset) {
    switch (preset) {
    case FSRPreset::UltraPerformance: return "Ultra Performance";
    case FSRPreset::Performance:      return "Performance";
    case FSRPreset::Balanced:         return "Balanced";
    case FSRPreset::Quality:          return "Quality";
    case FSRPreset::NativeAA:         return "Native Anti-Aliasing";
    case FSRPreset::Custom:           return "Custom";
    case FSRPreset::Invalid:
    default:                          return "Invalid";
    }
  }

#ifndef _M_ARM64

  DxvkFSR::DxvkFSR(DxvkDevice* device)
    : RtxPass(device), CommonDeviceObject(device) {
  }

  DxvkFSR::~DxvkFSR() {
    destroyContext();
    if (m_module) {
      ::FreeLibrary(static_cast<HMODULE>(m_module));
      m_module = nullptr;
    }
  }

  bool DxvkFSR::isEnabled() const {
    return RtxOptions::isFSREnabled();
  }

  bool DxvkFSR::loadLibrary() {
    if (m_module) {
      return true;
    }

    HMODULE module = loadDllNearRemixModule(kLoaderDllW);
    if (!module) {
      Logger::err(str::format("FSR: could not load ", kLoaderDllA,
        ". Copy amd_fidelityfx_loader_vk.dll and amd_fidelityfx_upscaler_vk.dll from the AMD FSR SDK 2.4+ next to d3d9.dll."));
      return false;
    }

    m_pfnCreateContext  = reinterpret_cast<void*>(::GetProcAddress(module, "ffxCreateContext"));
    m_pfnDestroyContext = reinterpret_cast<void*>(::GetProcAddress(module, "ffxDestroyContext"));
    m_pfnDispatch       = reinterpret_cast<void*>(::GetProcAddress(module, "ffxDispatch"));
    m_pfnQuery          = reinterpret_cast<void*>(::GetProcAddress(module, "ffxQuery"));

    if (!m_pfnCreateContext || !m_pfnDestroyContext || !m_pfnDispatch || !m_pfnQuery) {
      Logger::err("FSR: loader DLL is missing ffx_api entry points (wrong or too old SDK version?)");
      ::FreeLibrary(module);
      m_pfnCreateContext = m_pfnDestroyContext = m_pfnDispatch = m_pfnQuery = nullptr;
      return false;
    }

    m_module = module;
    Logger::info(str::format("FSR: loaded ", kLoaderDllA));
    return true;
  }

  bool DxvkFSR::onActivation(Rc<DxvkContext>& ctx) {
    if (!loadLibrary()) {
      return false;
    }
    m_recreate = true;
    return true;
  }

  void DxvkFSR::onDeactivation() {
    if (m_context) {
      device()->waitForIdle();
      destroyContext();
    }
  }

  uint32_t DxvkFSR::presetToQualityMode(FSRPreset preset) {
    switch (preset) {
    case FSRPreset::UltraPerformance: return FFX_UPSCALE_QUALITY_MODE_ULTRA_PERFORMANCE;
    case FSRPreset::Performance:      return FFX_UPSCALE_QUALITY_MODE_PERFORMANCE;
    case FSRPreset::Balanced:         return FFX_UPSCALE_QUALITY_MODE_BALANCED;
    case FSRPreset::Quality:          return FFX_UPSCALE_QUALITY_MODE_QUALITY;
    case FSRPreset::NativeAA:         return FFX_UPSCALE_QUALITY_MODE_NATIVEAA;
    case FSRPreset::Custom:
    case FSRPreset::Invalid:
    default:                          return FFX_UPSCALE_QUALITY_MODE_QUALITY;
    }
  }

  float DxvkFSR::upscaleRatioForPreset(FSRPreset preset) const {
    switch (preset) {
    case FSRPreset::UltraPerformance: return 3.0f;
    case FSRPreset::Performance:      return 2.0f;
    case FSRPreset::Balanced:         return 1.7f;
    case FSRPreset::Quality:          return 1.5f;
    case FSRPreset::NativeAA:         return 1.0f;
    case FSRPreset::Custom:           return 1.0f / std::max(RtxOptions::resolutionScale(), 0.01f);
    case FSRPreset::Invalid:
    default:                          return 1.5f;
    }
  }

  void DxvkFSR::setSetting(const uint32_t displaySize[2], const FSRPreset preset, uint32_t outRenderSize[2]) {
    ScopedCpuProfileZone();

    FSRPreset actualPreset = (preset == FSRPreset::Invalid) ? FSRPreset::Quality : preset;

    bool scaleChanged = false;
    if (actualPreset == FSRPreset::Custom) {
      const float scale = RtxOptions::resolutionScale();
      scaleChanged = scale != m_lastResolutionScale;
      m_lastResolutionScale = scale;
    }

    if (actualPreset == m_preset && !scaleChanged &&
        displaySize[0] == m_outputSize.width && displaySize[1] == m_outputSize.height) {
      outRenderSize[0] = m_inputSize.width;
      outRenderSize[1] = m_inputSize.height;
      return;
    }

    m_preset = actualPreset;
    const float ratio = upscaleRatioForPreset(actualPreset);
    // Match FSR GetRenderResolutionFromQualityMode (truncate)
    m_inputSize.width  = std::max(1u, static_cast<uint32_t>(float(displaySize[0]) / ratio));
    m_inputSize.height = std::max(1u, static_cast<uint32_t>(float(displaySize[1]) / ratio));
    m_inputSize.width  = std::min(m_inputSize.width, displaySize[0]);
    m_inputSize.height = std::min(m_inputSize.height, displaySize[1]);
    m_outputSize = { displaySize[0], displaySize[1] };

    outRenderSize[0] = m_inputSize.width;
    outRenderSize[1] = m_inputSize.height;

    if (m_inputSize.width > m_contextMaxRenderSize.width ||
        m_inputSize.height > m_contextMaxRenderSize.height ||
        m_outputSize.width != m_contextOutputSize.width ||
        m_outputSize.height != m_contextOutputSize.height) {
      m_recreate = true;
    }
  }

  void DxvkFSR::getInputSize(uint32_t& width, uint32_t& height) const {
    width = m_inputSize.width;
    height = m_inputSize.height;
  }

  void DxvkFSR::getOutputSize(uint32_t& width, uint32_t& height) const {
    width = m_outputSize.width;
    height = m_outputSize.height;
  }

  uint32_t DxvkFSR::getJitterPhaseCount() const {
    if (m_context && m_pfnQuery && m_inputSize.width > 0) {
      int32_t phaseCount = 0;
      ffxQueryDescUpscaleGetJitterPhaseCount query = {};
      query.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT;
      query.renderWidth = m_inputSize.width;
      query.displayWidth = m_outputSize.width;
      query.pOutPhaseCount = &phaseCount;
      ffxContext ctx = m_context;
      if (reinterpret_cast<PfnFfxQuery>(m_pfnQuery)(&ctx, &query.header) == FFX_API_RETURN_OK && phaseCount > 0) {
        return static_cast<uint32_t>(phaseCount);
      }
    }
    const float ratio = m_inputSize.width > 0 ? float(m_outputSize.width) / float(m_inputSize.width) : 1.0f;
    return std::max(8u, static_cast<uint32_t>(std::ceil(8.0f * ratio * ratio)));
  }

  float DxvkFSR::calcRecommendedMipBias() const {
    // AMD guidance: log2(renderWidth / displayWidth) - 1.0
    if (m_inputSize.width == 0 || m_outputSize.width == 0) {
      return 0.0f;
    }
    return std::log2(float(m_inputSize.width) / float(m_outputSize.width)) - 1.0f;
  }

  void DxvkFSR::createContext() {
    destroyContext();
    if (!m_module || m_outputSize.width == 0 || m_inputSize.width == 0) {
      return;
    }

    ffxCreateBackendVKDesc backendDesc = {};
    backendDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
    backendDesc.deviceContext.vkDevice = device()->handle();
    backendDesc.deviceContext.vkPhysicalDevice = device()->adapter()->handle();
    backendDesc.deviceContext.vkDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
      vkGetInstanceProcAddr(device()->instance()->handle(), "vkGetDeviceProcAddr"));

    ffxCreateContextDescUpscaleVersion versionDesc = {};
    versionDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
    versionDesc.header.pNext = &backendDesc.header;
    versionDesc.version = FFX_UPSCALER_VERSION;

    ffxCreateContextDescUpscale desc = {};
    desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    desc.header.pNext = &versionDesc.header;
    // Remix's composite output is linear HDR radiance; primary depth is standard (non-inverted).
    desc.flags = 0;
    if (FSROptions::enableHDR()) {
      desc.flags |= FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE;
    }
    if (m_contextAutoExposure) {
      desc.flags |= FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
    }
    if (m_contextInfiniteDepth) {
      desc.flags |= FFX_UPSCALE_ENABLE_DEPTH_INFINITE;
    }
    if (FSROptions::debugChecking()) {
      desc.flags |= FFX_UPSCALE_ENABLE_DEBUG_CHECKING;
    }
    desc.maxRenderSize = { m_outputSize.width, m_outputSize.height };
    desc.maxUpscaleSize = { m_outputSize.width, m_outputSize.height };
    desc.fpMessage = &ffxMessageCallback;

    ffxContext ctx = nullptr;
    const ffxReturnCode_t rc = reinterpret_cast<PfnFfxCreateContext>(m_pfnCreateContext)(&ctx, &desc.header, nullptr);
    if (rc != FFX_API_RETURN_OK) {
      Logger::err(str::format("FSR: ffxCreateContext failed (code ", rc, ")"));
      return;
    }
    m_context = ctx;
    m_contextMaxRenderSize = { m_outputSize.width, m_outputSize.height };
    m_contextOutputSize = m_outputSize;

    ffxQueryGetProviderVersion versionQuery = {};
    versionQuery.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    if (reinterpret_cast<PfnFfxQuery>(m_pfnQuery)(&ctx, &versionQuery.header) == FFX_API_RETURN_OK &&
        versionQuery.versionName != nullptr) {
      m_providerName = str::format("FSR ", versionQuery.versionName);
    } else {
      m_providerName = "FSR (unknown version)";
    }
    Logger::info(str::format("FSR: context created, ", m_inputSize.width, "x", m_inputSize.height,
                             " -> ", m_outputSize.width, "x", m_outputSize.height, ", provider: ", m_providerName));
  }

  void DxvkFSR::destroyContext() {
    if (m_context && m_pfnDestroyContext) {
      ffxContext ctx = m_context;
      reinterpret_cast<PfnFfxDestroyContext>(m_pfnDestroyContext)(&ctx, nullptr);
    }
    m_context = nullptr;
    m_contextMaxRenderSize = { 0, 0 };
    m_contextOutputSize = { 0, 0 };
  }

  void DxvkFSR::copyPassthrough(Rc<DxvkContext> ctx, const Resources::RaytracingOutput& rtOutput) {
    const Rc<DxvkImage> dstImage = rtOutput.m_finalOutput.resource(Resources::AccessType::Write).image;
    const Rc<DxvkImage> srcImage = rtOutput.m_compositeOutput.image(Resources::AccessType::Read);
    const VkExtent3D srcExtent = rtOutput.m_compositeOutputExtent;
    const VkExtent3D dstExtent = dstImage->info().extent;

    if (srcExtent.width == dstExtent.width && srcExtent.height == dstExtent.height) {
      ctx->copyImage(
        dstImage,
        { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { 0, 0, 0 },
        srcImage,
        { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { 0, 0, 0 },
        srcExtent);
    } else {
      VkImageBlit region = {};
      region.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
      region.srcOffsets[0] = { 0, 0, 0 };
      region.srcOffsets[1] = { static_cast<int32_t>(srcExtent.width), static_cast<int32_t>(srcExtent.height), 1 };
      region.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
      region.dstOffsets[0] = { 0, 0, 0 };
      region.dstOffsets[1] = { static_cast<int32_t>(dstExtent.width), static_cast<int32_t>(dstExtent.height), 1 };

      const VkComponentMapping identity = {
        VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
        VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY
      };
      ctx->blitImage(dstImage, identity, srcImage, identity, region, VK_FILTER_LINEAR);
    }
  }

  static FfxApiResource toFfxResource(const Rc<DxvkImageView>& view, uint32_t state) {
    if (view == nullptr) {
      return FfxApiResource {};
    }
    const Rc<DxvkImage>& image = view->image();
    const DxvkImageCreateInfo& info = image->info();

    VkImageCreateInfo vkInfo = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    vkInfo.flags = info.flags;
    vkInfo.imageType = info.type;
    vkInfo.format = view->info().format;
    vkInfo.extent = info.extent;
    vkInfo.mipLevels = info.mipLevels;
    vkInfo.arrayLayers = info.numLayers;
    vkInfo.samples = info.sampleCount;
    vkInfo.tiling = info.tiling;
    vkInfo.usage = info.usage;

    FfxApiResourceDescription desc = ffxApiGetImageResourceDescriptionVK(image->handle(), vkInfo, 0);
    desc.format = ffxApiGetSurfaceFormatVK(view->info().format);
    return ffxApiGetResourceVK(reinterpret_cast<void*>(image->handle()), desc, state);
  }

  void DxvkFSR::dispatch(
    Rc<DxvkContext> renderContext,
    DxvkBarrierSet& barriers,
    const Resources::RaytracingOutput& rtOutput,
    bool resetHistory,
    float frameTimeDeltaMs) {
    if (!isActive()) {
      copyPassthrough(renderContext, rtOutput);
      return;
    }

    if (m_outputSize.width == 0 || m_outputSize.height == 0) {
      const auto& outExtent = rtOutput.m_finalOutput.resource(Resources::AccessType::Write).image->info().extent;
      const uint32_t displaySize[2] = { outExtent.width, outExtent.height };
      uint32_t renderSize[2] = {};
      setSetting(displaySize, FSROptions::preset(), renderSize);
    }

    RtCamera& camera = device()->getCommon()->getSceneManager().getCamera();
    const float camNear = camera.getNearPlane();
    const float camFar = camera.getFarPlane();
    const bool infiniteDepth = !std::isfinite(camFar) || camFar <= camNear || camFar >= 10000.0f ||
                               std::abs(camera.getViewToProjection()[2][2]) >= 0.9995;

    auto& autoExposure = device()->getCommon()->metaAutoExposure();
    const Resources::Resource& exposureTex = autoExposure.getExposureTexture();
    // FFX SDK 2.4 requires a 2D SAMPLED texture for desc.exposure. Remix's m_exposure is a
    // VK_IMAGE_TYPE_1D STORAGE-only image, so fall back to FSR's internal auto-exposure.
    const bool exposureCompatible = exposureTex.image != nullptr &&
                                    exposureTex.image->info().type == VK_IMAGE_TYPE_2D &&
                                    (exposureTex.image->info().usage & VK_IMAGE_USAGE_SAMPLED_BIT) != 0;
    const bool useExternalExposure = FSROptions::useAutoExposure() &&
                                     autoExposure.enabled() &&
                                     exposureCompatible;
    const bool wantInternalAutoExposure = !useExternalExposure;

    if (m_context && (infiniteDepth != m_contextInfiniteDepth || wantInternalAutoExposure != m_contextAutoExposure)) {
      m_recreate = true;
    }

    if (m_recreate || !m_context) {
      m_contextInfiniteDepth = infiniteDepth;
      m_contextAutoExposure = wantInternalAutoExposure;
      renderContext->getDevice()->waitForIdle();
      createContext();
      m_recreate = false;
      resetHistory = true;
    }

    if (!m_context) {
      copyPassthrough(renderContext, rtOutput);
      return;
    }

    const Rc<DxvkImageView> colorView    = rtOutput.m_compositeOutput.view(Resources::AccessType::Read);
    const Rc<DxvkImageView> motionView   = rtOutput.m_primaryScreenSpaceMotionVector.view;
    const Rc<DxvkImageView> depthView    = rtOutput.m_primaryDepth.view;
    const Rc<DxvkImageView> exposureView = useExternalExposure ? exposureTex.view : nullptr;
    const Rc<DxvkImageView> reactiveView = FSROptions::useReactiveMask()
      ? rtOutput.m_sharedBiasCurrentColorMask.view(Resources::AccessType::Read)
      : nullptr;
    const Rc<DxvkImageView> outputView   = rtOutput.m_finalOutput.view(Resources::AccessType::Write);

    const std::array<Rc<DxvkImageView>, 5> inputs = { colorView, motionView, depthView, exposureView, reactiveView };
    for (const auto& input : inputs) {
      if (input == nullptr) {
        continue;
      }
      barriers.accessImage(
        input->image(), input->imageSubresources(),
        input->imageInfo().layout, input->imageInfo().stages, input->imageInfo().access,
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
    barriers.accessImage(
      outputView->image(), outputView->imageSubresources(),
      outputView->imageInfo().layout, outputView->imageInfo().stages, outputView->imageInfo().access,
      VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    barriers.recordCommands(renderContext->getCommandList());

    float jitter[2];
    camera.getJittering(jitter);
    if (FSROptions::invertJitterX()) jitter[0] = -jitter[0];
    if (FSROptions::invertJitterY()) jitter[1] = -jitter[1];

    const uint32_t renderWidth  = m_inputSize.width  > 0 ? m_inputSize.width  : rtOutput.m_compositeOutputExtent.width;
    const uint32_t renderHeight = m_inputSize.height > 0 ? m_inputSize.height : rtOutput.m_compositeOutputExtent.height;
    const uint32_t displayWidth  = m_outputSize.width  > 0 ? m_outputSize.width  : outputView->imageInfo().extent.width;
    const uint32_t displayHeight = m_outputSize.height > 0 ? m_outputSize.height : outputView->imageInfo().extent.height;

    const float sharpness = std::clamp(DxvkRCAS::Options::sharpness(), 0.0f, 1.0f);

    ffxDispatchDescUpscale desc = {};
    desc.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    desc.commandList = reinterpret_cast<void*>(renderContext->getCommandList()->getCmdBuffer(DxvkCmdBuffer::ExecBuffer));
    desc.color = toFfxResource(colorView, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    desc.depth = toFfxResource(depthView, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    desc.motionVectors = toFfxResource(motionView, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    desc.exposure = toFfxResource(exposureView, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    desc.reactive = toFfxResource(reactiveView, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    desc.transparencyAndComposition = FfxApiResource {};
    desc.output = toFfxResource(outputView, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    desc.jitterOffset = { jitter[0], jitter[1] };
    desc.motionVectorScale = { FSROptions::motionVectorScaleX(), FSROptions::motionVectorScaleY() };
    desc.renderSize = { renderWidth, renderHeight };
    desc.upscaleSize = { displayWidth, displayHeight };
    desc.enableSharpening = sharpness > 0.0f;
    desc.sharpness = sharpness;
    desc.frameTimeDelta = frameTimeDeltaMs;
    desc.preExposure = 1.0f;
    desc.reset = resetHistory;
    desc.cameraNear = std::max(camNear, 1e-4f);
    desc.cameraFar = m_contextInfiniteDepth
      ? std::numeric_limits<float>::max()
      : std::max(camFar, desc.cameraNear + 0.01f);
    desc.cameraFovAngleVertical = camera.getFov();
    desc.viewSpaceToMetersFactor = 1.0f;
    desc.flags = 0;

    ffxContext ctx = m_context;
    const ffxReturnCode_t rc = reinterpret_cast<PfnFfxDispatch>(m_pfnDispatch)(&ctx, &desc.header);
    if (rc != FFX_API_RETURN_OK) {
      Logger::warn(str::format("FSR: ffxDispatch failed (code ", rc, "), falling back to unscaled copy"));
      copyPassthrough(renderContext, rtOutput);
    }

    // Return output and input images to the layouts expected by downstream Remix passes
    barriers.accessImage(
      outputView->image(), outputView->imageSubresources(),
      VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
      outputView->imageInfo().layout, outputView->imageInfo().stages, outputView->imageInfo().access);
    renderContext->getCommandList()->trackResource<DxvkAccess::None>(outputView);
    renderContext->getCommandList()->trackResource<DxvkAccess::Write>(outputView->image());
    for (const auto& input : inputs) {
      if (input != nullptr) {
        barriers.accessImage(
          input->image(), input->imageSubresources(),
          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
          input->imageInfo().layout, input->imageInfo().stages, input->imageInfo().access);
        renderContext->getCommandList()->trackResource<DxvkAccess::Read>(input->image());
      }
    }
    barriers.recordCommands(renderContext->getCommandList());
  }

#endif

  namespace fork_hooks {

    bool fsrRuntimeAvailable() {
      // Probes amd_fidelityfx_vk.dll for the legacy FSR 3.1 Frame Generation path.
      // Upscaling (DxvkFSR) independently loads amd_fidelityfx_loader_vk.dll (FSR SDK 2.4+).
      static const bool available = [] {
        if (loadDllNearRemixModule(L"amd_fidelityfx_vk.dll") == nullptr) {
          Logger::warn("FSR FG: amd_fidelityfx_vk.dll not loaded; FSR Frame Generation is unavailable.");
          return false;
        }
        Logger::info("FSR FG: amd_fidelityfx_vk.dll loaded.");
        return true;
      }();
      return available;
    }

    bool fsrUpscalerAvailable() {
      static const bool available = [] {
        HMODULE mod = loadDllNearRemixModule(kLoaderDllW);
        if (mod == nullptr) {
          return false;
        }
        const bool ok = ::GetProcAddress(mod, "ffxCreateContext") != nullptr;
        ::FreeLibrary(mod);
        return ok;
      }();
      return available;
    }

    bool isFsrUpscalerActive(RtxContext& ctx) {
      return RtxOptions::isFSREnabled() && ctx.m_common->metaFSR().isActive();
    }

    void setFsrDownscaleExtent(RtxContext& ctx, const VkExtent3D& upscaleExtent, VkExtent3D& downscaleExtent) {
      DxvkFSR& fsr = ctx.m_common->metaFSR();

      const uint32_t displaySize[2] = { upscaleExtent.width, upscaleExtent.height };
      uint32_t renderSize[2] = { upscaleExtent.width, upscaleExtent.height };
      fsr.setSetting(displaySize, DxvkFSR::FSROptions::preset(), renderSize);

      downscaleExtent.width = renderSize[0];
      downscaleExtent.height = renderSize[1];
      downscaleExtent.depth = 1;
    }

    void dispatchFsrUpscale(RtxContext& ctx, const Resources::RaytracingOutput& rtOutput) {
      ScopedGpuProfileZone(&ctx, "FSR");
      ctx.setFramePassStage(RtxFramePassStage::FSR);

      DxvkFSR& fsr = ctx.m_common->metaFSR();
      fsr.dispatch(&ctx, ctx.m_execBarriers, rtOutput, ctx.m_resetHistory,
                   GlobalTime::get().deltaTimeMs());
    }

    float fsrUpscalingMipBias(DxvkDevice* device) {
      if (!RtxOptions::isFSREnabled() || device == nullptr) {
        return 0.0f;
      }

      DxvkFSR& fsr = device->getCommon()->metaFSR();
      if (fsr.isActive()) {
        const float recommended = fsr.calcRecommendedMipBias();
        if (recommended != 0.0f) {
          return recommended;
        }
      }

      // AMD guidance: log2(renderWidth / displayWidth) - 1.0
      Resources& resourceManager = device->getCommon()->getResources();
      return std::log2(std::max(resourceManager.getUpscaleRatio(), 0.01f)) - 1.0f;
    }

    uint32_t fsrJitterSequenceLength(uint32_t finalWidth, uint32_t renderWidth) {
      if (!RtxOptions::isFSREnabled() || !DxvkFSR::FSROptions::useFsrJitterSequence() || renderWidth == 0) {
        return 0;
      }

      const float ratio = static_cast<float>(finalWidth) / static_cast<float>(renderWidth);
      return std::max(8u, static_cast<uint32_t>(std::ceil(8.0f * ratio * ratio)));
    }

  } // namespace fork_hooks

}
