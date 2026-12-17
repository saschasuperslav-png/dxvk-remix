/*
* AMD FSR upscaler backend for RTX Remix. See rtx_fsr.h.
* Licensed under the same zlib-style terms as dxvk-remix.
*/
#ifndef _M_ARM64

#include "rtx_fsr.h"
#include "rtx_options.h"
#include "rtx_camera.h"
#include "rtx_auto_exposure.h"
#include "dxvk_device.h"
#include "dxvk_scoped_annotation.h"
#include "../util/util_string.h"
#include "../util/log/log.h"

#include <windows.h>
#include <cmath>
#include <algorithm>

// FSR SDK 2.4 headers (submodules/fsr-sdk/Kits/FidelityFX/...)
#include "ffx_api.h"
#include "ffx_api_types.h"
#include "ffx_upscale.h"
#include "vk/ffx_api_vk.h"

namespace dxvk {

  namespace {
    constexpr const char* kLoaderDll = "amd_fidelityfx_loader_vk.dll";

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
  }

  DxvkFSR::DxvkFSR(DxvkDevice* device)
    : RtxPass(device), CommonDeviceObject(device) {
  }

  DxvkFSR::~DxvkFSR() {
    destroyContext();
    if (m_module) {
      FreeLibrary(static_cast<HMODULE>(m_module));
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

    HMODULE module = LoadLibraryA(kLoaderDll);
    if (!module) {
      Logger::err(str::format("FSR: could not load ", kLoaderDll,
        ". Copy amd_fidelityfx_loader_vk.dll and amd_fidelityfx_upscaler_vk.dll from the AMD FSR SDK 2.4+ into the .trex folder."));
      return false;
    }

    m_pfnCreateContext  = reinterpret_cast<void*>(GetProcAddress(module, "ffxCreateContext"));
    m_pfnDestroyContext = reinterpret_cast<void*>(GetProcAddress(module, "ffxDestroyContext"));
    m_pfnDispatch       = reinterpret_cast<void*>(GetProcAddress(module, "ffxDispatch"));
    m_pfnQuery          = reinterpret_cast<void*>(GetProcAddress(module, "ffxQuery"));

    if (!m_pfnCreateContext || !m_pfnDestroyContext || !m_pfnDispatch || !m_pfnQuery) {
      Logger::err("FSR: loader DLL is missing ffx_api entry points (wrong or too old SDK version?)");
      FreeLibrary(module);
      m_pfnCreateContext = m_pfnDestroyContext = m_pfnDispatch = m_pfnQuery = nullptr;
      return false;
    }

    m_module = module;
    Logger::info(str::format("FSR: loaded ", kLoaderDll));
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
    case FSRPreset::UltraPerf:   return FFX_UPSCALE_QUALITY_MODE_ULTRA_PERFORMANCE;
    case FSRPreset::Performance: return FFX_UPSCALE_QUALITY_MODE_PERFORMANCE;
    case FSRPreset::Balanced:    return FFX_UPSCALE_QUALITY_MODE_BALANCED;
    case FSRPreset::Quality:     return FFX_UPSCALE_QUALITY_MODE_QUALITY;
    case FSRPreset::NativeAA:    return FFX_UPSCALE_QUALITY_MODE_NATIVEAA;
    default:                     return FFX_UPSCALE_QUALITY_MODE_QUALITY;
    }
  }

  // Per-dimension ratios documented in ffx_upscale.h
  float DxvkFSR::upscaleRatioForPreset(FSRPreset preset) const {
    switch (preset) {
    case FSRPreset::UltraPerf:   return 3.0f;
    case FSRPreset::Performance: return 2.0f;
    case FSRPreset::Balanced:    return 1.7f;
    case FSRPreset::Quality:     return 1.5f;
    case FSRPreset::NativeAA:    return 1.0f;
    case FSRPreset::Custom:      return 1.0f / std::max(RtxOptions::resolutionScale(), 0.01f);
    default:                     return 1.5f;
    }
  }

  void DxvkFSR::setSetting(const uint32_t displaySize[2], const FSRPreset preset, uint32_t outRenderSize[2]) {
    ScopedCpuProfileZone();

    bool scaleChanged = false;
    if (preset == FSRPreset::Custom) {
      const float scale = RtxOptions::resolutionScale();
      scaleChanged = scale != m_lastResolutionScale;
      m_lastResolutionScale = scale;
    }

    if (preset == m_preset && !scaleChanged &&
        displaySize[0] == m_outputSize.width && displaySize[1] == m_outputSize.height) {
      outRenderSize[0] = m_inputSize.width;
      outRenderSize[1] = m_inputSize.height;
      return;
    }

    m_preset = preset;
    const float ratio = upscaleRatioForPreset(preset);
    // Same rounding FSR's own GetRenderResolutionFromQualityMode uses (truncate)
    m_inputSize.width  = std::max(1u, static_cast<uint32_t>(float(displaySize[0]) / ratio));
    m_inputSize.height = std::max(1u, static_cast<uint32_t>(float(displaySize[1]) / ratio));
    m_inputSize.width  = std::min(m_inputSize.width, displaySize[0]);
    m_inputSize.height = std::min(m_inputSize.height, displaySize[1]);
    m_outputSize = { displaySize[0], displaySize[1] };

    outRenderSize[0] = m_inputSize.width;
    outRenderSize[1] = m_inputSize.height;

    // Only rebuild the FSR context if the new sizes no longer fit it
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
    // FSR's documented formula: 8 * ratio^2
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

    ffxCreateContextDescUpscale desc = {};
    desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    desc.header.pNext = &backendDesc.header;
    // Remix's composite output is linear HDR radiance, depth is standard (not inverted)
    desc.flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE;
    if (!FsrOptions::useAutoExposure()) {
      desc.flags |= FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
    }
    if (FsrOptions::debugChecking()) {
      desc.flags |= FFX_UPSCALE_ENABLE_DEBUG_CHECKING;
    }
    // Leave headroom for Custom scale changes without context rebuilds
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

    // Report which upscaler the SDK selected (FSR 4.x ML vs FSR 3.1 fallback)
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
    ctx->copyImage(
      rtOutput.m_finalOutput.resource(Resources::AccessType::Write).image,
      { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { 0, 0, 0 },
      rtOutput.m_compositeOutput.image(Resources::AccessType::Read),
      { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { 0, 0, 0 },
      rtOutput.m_compositeOutputExtent);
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
    // Pass the view's format, never the sRGB-guess the helper makes for mutable images
    desc.format = ffxApiGetSurfaceFormatVK(view->info().format);
    return ffxApiGetResourceVK(reinterpret_cast<void*>(image->handle()), desc, state);
  }

  void DxvkFSR::dispatch(Rc<DxvkContext> renderContext,
                         DxvkBarrierSet& barriers,
                         const Resources::RaytracingOutput& rtOutput,
                         bool resetHistory,
                         float frameTimeDeltaMs) {
    if (!isActive()) {
      copyPassthrough(renderContext, rtOutput);
      return;
    }

    if (m_recreate || !m_context) {
      renderContext->getDevice()->waitForIdle();
      createContext();
      m_recreate = false;
      resetHistory = true;
    }

    if (!m_context) {
      copyPassthrough(renderContext, rtOutput);
      return;
    }

    auto& autoExposure = device()->getCommon()->metaAutoExposure();
    const bool haveExposure = FsrOptions::useAutoExposure() &&
                              autoExposure.enabled() &&
                              autoExposure.getExposureTexture().image != nullptr;

    const Rc<DxvkImageView> colorView  = rtOutput.m_compositeOutput.view(Resources::AccessType::Read);
    const Rc<DxvkImageView> motionView = rtOutput.m_primaryScreenSpaceMotionVector.view;
    const Rc<DxvkImageView> depthView  = rtOutput.m_primaryDepth.view;
    const Rc<DxvkImageView> exposureView = haveExposure ? autoExposure.getExposureTexture().view : nullptr;
    const Rc<DxvkImageView> outputView = rtOutput.m_finalOutput.view(Resources::AccessType::Write);

    // Transition inputs for compute reads and the output for storage writes.
    const std::array<Rc<DxvkImageView>, 4> inputs = { colorView, motionView, depthView, exposureView };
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

    // Camera data
    RtCamera& camera = device()->getCommon()->getSceneManager().getCamera();
    float jitter[2];
    camera.getJittering(jitter);
    if (FsrOptions::invertJitterX()) jitter[0] = -jitter[0];
    if (FsrOptions::invertJitterY()) jitter[1] = -jitter[1];

    ffxDispatchDescUpscale desc = {};
    desc.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    desc.commandList = reinterpret_cast<void*>(renderContext->getCommandList()->getCmdBuffer(DxvkCmdBuffer::ExecBuffer));
    desc.color = toFfxResource(colorView, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    desc.depth = toFfxResource(depthView, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    desc.motionVectors = toFfxResource(motionView, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    desc.exposure = toFfxResource(exposureView, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    desc.reactive = FfxApiResource {};
    desc.transparencyAndComposition = FfxApiResource {};
    desc.output = toFfxResource(outputView, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    desc.jitterOffset = { jitter[0], jitter[1] };
    // Remix motion vectors are already pixel offsets at render resolution (same convention DLSS gets with scale 1)
    desc.motionVectorScale = { FsrOptions::motionVectorScaleX(), FsrOptions::motionVectorScaleY() };
    desc.renderSize = { m_inputSize.width, m_inputSize.height };
    desc.upscaleSize = { m_outputSize.width, m_outputSize.height };
    desc.enableSharpening = FsrOptions::enableSharpening();
    desc.sharpness = std::clamp(FsrOptions::sharpness(), 0.0f, 1.0f);
    desc.frameTimeDelta = frameTimeDeltaMs;
    desc.preExposure = 1.0f;
    desc.reset = resetHistory;
    desc.cameraNear = camera.getNearPlane();
    desc.cameraFar = camera.getFarPlane();
    desc.cameraFovAngleVertical = camera.getFov();
    desc.viewSpaceToMetersFactor = 1.0f;
    desc.flags = 0;

    ffxContext ctx = m_context;
    const ffxReturnCode_t rc = reinterpret_cast<PfnFfxDispatch>(m_pfnDispatch)(&ctx, &desc.header);
    if (rc != FFX_API_RETURN_OK) {
      Logger::warn(str::format("FSR: ffxDispatch failed (code ", rc, "), falling back to unscaled copy"));
      copyPassthrough(renderContext, rtOutput);
    }

    // Return the output to the layout the rest of Remix expects
    barriers.accessImage(
      outputView->image(), outputView->imageSubresources(),
      VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
      outputView->imageInfo().layout, outputView->imageInfo().stages, outputView->imageInfo().access);
    renderContext->getCommandList()->trackResource<DxvkAccess::None>(outputView);
    renderContext->getCommandList()->trackResource<DxvkAccess::Write>(outputView->image());
    for (const auto& input : inputs) {
      if (input != nullptr) {
        renderContext->getCommandList()->trackResource<DxvkAccess::Read>(input->image());
      }
    }
    barriers.recordCommands(renderContext->getCommandList());
  }
}

#endif
