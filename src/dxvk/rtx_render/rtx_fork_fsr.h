/*
* AMD FSR (FidelityFX Super Resolution) upscaler backend for RTX Remix Plus.
*
* Uses the AMD FSR SDK 2.4+ Vulkan API (ffx_api). The SDK DLLs are loaded at
* runtime from alongside d3d9.dll, so Remix still builds and runs without them:
*   amd_fidelityfx_loader_vk.dll + amd_fidelityfx_upscaler_vk.dll
*
* The SDK automatically selects the newest upscaler the GPU supports:
* FSR 4.1.2 (ML) on RDNA 4 (such as Radeon RX 9070 XT), otherwise FSR 3.1.
*
* Licensed under the same zlib-style terms as dxvk-remix.
*/
#pragma once

#include "rtx_resources.h"
#include "rtx_options.h"
#include "rtx_common_object.h"

#include "../dxvk_format.h"
#include "../dxvk_include.h"
#include "../util/rc/util_rc.h"
#include "../util/rc/util_rc_ptr.h"

#include <string>

namespace dxvk {

  class DxvkDevice;
  class RtCamera;

  enum class FSRPreset : uint32_t {
    UltraPerformance = 0,  // 3.0x upscale
    Performance,           // 2.0x upscale
    Balanced,              // 1.7x upscale
    Quality,               // 1.5x upscale
    NativeAA,              // 1.0x upscale
    Custom,                // Uses rtx.resolutionScale
    Invalid
  };

  const char* fsrPresetToString(FSRPreset preset);

  class DxvkFSR : public RtxPass, public CommonDeviceObject {
  public:
    struct FSROptions {
      friend class DxvkFSR;
      friend class ImGUI;

      RTX_OPTION_ARGS("rtx.fsr", FSRPreset, preset, FSRPreset::Quality,
                      "FSR quality mode. Native AA renders at full resolution; Custom uses rtx.resolutionScale.",
                      args.flags = RtxOptionFlags::UserSetting);
      RTX_OPTION("rtx.fsr", bool, useFsrJitterSequence, true, "Use the jitter phase count FSR recommends for the current scale ratio.");
      RTX_OPTION("rtx.fsr", bool, invertJitterX, false, "Flip the sign of horizontal jitter passed to FSR. Toggle if the image shimmers or looks blurry.");
      RTX_OPTION("rtx.fsr", bool, invertJitterY, false, "Flip the sign of vertical jitter passed to FSR. Toggle if the image shimmers or looks blurry.");
      RTX_OPTION("rtx.fsr", float, motionVectorScaleX, 1.0f, "Scale applied to Remix's pixel-space motion vectors (X). Set to -1 if moving objects smear.");
      RTX_OPTION("rtx.fsr", float, motionVectorScaleY, 1.0f, "Scale applied to Remix's pixel-space motion vectors (Y). Set to -1 if moving objects smear.");
      RTX_OPTION("rtx.fsr", bool, useAutoExposure, false, "Pass Remix's auto-exposure texture to FSR when it is a 2D SAMPLED image. When disabled (recommended), FSR computes its own internal auto-exposure via FFX_UPSCALE_ENABLE_AUTO_EXPOSURE.");
      RTX_OPTION("rtx.fsr", bool, useReactiveMask, true, "Pass Remix's anti-ghosting bias mask (m_sharedBiasCurrentColorMask) as FSR's reactive mask to reduce ghosting on particles, fire, and transparencies.");
      RTX_OPTION("rtx.fsr", bool, enableHDR, true, "Enable HDR linear radiance mode for FSR input/output.");
      RTX_OPTION("rtx.fsr", bool, debugChecking, false, "Enable FSR runtime API validation messages in the Remix log.");
    };

#ifndef _M_ARM64
    explicit DxvkFSR(DxvkDevice* device);
    ~DxvkFSR();

    void setSetting(const uint32_t displaySize[2], const FSRPreset preset, uint32_t outRenderSize[2]);
    void getInputSize(uint32_t& width, uint32_t& height) const;
    void getOutputSize(uint32_t& width, uint32_t& height) const;

    void dispatch(
      Rc<DxvkContext> renderContext,
      DxvkBarrierSet& barriers,
      const Resources::RaytracingOutput& rtOutput,
      bool resetHistory,
      float frameTimeDeltaMs);

    uint32_t getJitterPhaseCount() const;
    float calcRecommendedMipBias() const;

    const std::string& getProviderName() const { return m_providerName; }

  protected:
    virtual bool isEnabled() const override;
    virtual bool onActivation(Rc<DxvkContext>& ctx) override;
    virtual void onDeactivation() override;

  private:
    bool loadLibrary();
    void createContext();
    void destroyContext();
    void copyPassthrough(Rc<DxvkContext> ctx, const Resources::RaytracingOutput& rtOutput);
    float upscaleRatioForPreset(FSRPreset preset) const;
    static uint32_t presetToQualityMode(FSRPreset preset);

    void* m_module = nullptr;
    void* m_pfnCreateContext = nullptr;
    void* m_pfnDestroyContext = nullptr;
    void* m_pfnDispatch = nullptr;
    void* m_pfnQuery = nullptr;

    void* m_context = nullptr;
    bool m_recreate = true;

    FSRPreset m_preset = FSRPreset::Invalid;
    VkExtent2D m_inputSize = { 0, 0 };
    VkExtent2D m_outputSize = { 0, 0 };
    VkExtent2D m_contextMaxRenderSize = { 0, 0 };
    VkExtent2D m_contextOutputSize = { 0, 0 };
    bool m_contextInfiniteDepth = false;
    bool m_contextAutoExposure = true;
    float m_lastResolutionScale = -1.0f;
    std::string m_providerName = "FSR (not loaded)";
#else
    explicit DxvkFSR(DxvkDevice* device) : RtxPass(device), CommonDeviceObject(device) { }
    void setSetting(const uint32_t displaySize[2], const FSRPreset, uint32_t outRenderSize[2]) {
      outRenderSize[0] = displaySize[0]; outRenderSize[1] = displaySize[1];
    }
    void getInputSize(uint32_t& w, uint32_t& h) const { w = h = 0; }
    void getOutputSize(uint32_t& w, uint32_t& h) const { w = h = 0; }
    void dispatch(Rc<DxvkContext>, DxvkBarrierSet&, const Resources::RaytracingOutput&, bool, float) { }
    uint32_t getJitterPhaseCount() const { return 8; }
    float calcRecommendedMipBias() const { return 0.0f; }
    const std::string& getProviderName() const { static std::string s = "FSR (unsupported on ARM64)"; return s; }
  protected:
    virtual bool isEnabled() const override { return false; }
    virtual bool onActivation(Rc<DxvkContext>&) override { return false; }
    virtual void onDeactivation() override { }
#endif
  };

}
