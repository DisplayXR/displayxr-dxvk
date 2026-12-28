#pragma once

#include "../util/config/config.h"

#include "../dxvk/dxvk_include.h"

#include "dxgi_include.h"

namespace dxvk {

  /**
   * \brief DXGI options
   * 
   * Per-app options that control the
   * behaviour of some DXGI classes.
   */
  struct DxgiOptions {
    DxgiOptions(const Config& config);

    void incRef() {
      m_useCount.fetch_add(1u);
    }

    void decRef() {
      if (m_useCount.fetch_sub(1u) == 1u)
        delete this;
    }

    /// Override PCI vendor and device IDs reported to the
    /// application. This may make apps think they are running
    /// on a different GPU than they do and behave differently.
    int32_t customVendorId;
    int32_t customDeviceId;
    std::string customDeviceDesc;
    
    /// Override maximum reported VRAM size. This may be
    /// useful for some 64-bit games which do not support
    /// more than 4 GiB of VRAM.
    VkDeviceSize maxDeviceMemory;
    VkDeviceSize maxSharedMemory;

    /// Reports Nvidia GPUs running on the proprietary driver as a different
    /// vendor (usually AMD). Proton will generally disable this option.
    bool hideNvidiaGpu;

    /// Reports Nvidia GPUs running on NVK as a different vendor (usually AMD)
    bool hideNvkGpu;

    /// Reports AMD GPUs as a different vendor (usually Nvidia)
    bool hideAmdGpu;

    /// Reports Intel GPUs as a different vendor (usually AMD)
    bool hideIntelGpu;

    /// Enable HDR
    bool enableHDR;

    /// Enable support for dummy composition swapchains
    bool enableDummyCompositionSwapchain;

    /// Limit frame rate
    int32_t maxFrameRate;

    /// Sync interval. Overrides the value
    /// passed to IDXGISwapChain::Present.
    int32_t syncInterval;

    /// Forced refresh rate, disable other modes
    uint32_t forceRefreshRate;

    /// Stereo fork, XR output (d3d11.stereoXrDisplayModeScale; read here
    /// because the mode list lives in DXGI): 0 = off. A value s in (0, 1),
    /// the display's recommended view scale, hides display modes above
    /// desktop size x s and keeps the display in its desktop mode. The eye
    /// layers have the size of the game's own render targets, so a game
    /// that offers or picks its resolution from the mode list then renders
    /// each eye at the per-view size from the start of the frame instead
    /// of at the full display size, scaled down in the hand-off.
    float stereoXrDisplayModeScale;

    /**
     * \brief Largest display mode size listed
     *
     * \param [in] DesktopWidth Desktop mode width
     * \param [in] DesktopHeight Desktop mode height
     * \param [out] pMaxWidth Largest mode width, 0 = no limit
     * \param [out] pMaxHeight Largest mode height, 0 = no limit
     * \returns \c true if d3d11.stereoXrDisplayModeScale limits the list
     */
    bool GetDisplayModeLimit(
            UINT                  DesktopWidth,
            UINT                  DesktopHeight,
            UINT*                 pMaxWidth,
            UINT*                 pMaxHeight) const;

  private:

    std::atomic<uint32_t> m_useCount = { 0u };

  };
  
}
