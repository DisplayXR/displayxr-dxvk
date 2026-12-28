#pragma once

#include <memory>

#include "d3d11_texture.h"

#include "../dxvk/hud/dxvk_hud.h"

#include "../dxvk/dxvk_latency.h"
#include "../dxvk/dxvk_stereo_autoconv.h"
#include "../dxvk/dxvk_stereo_ceiling.h"
#include "../dxvk/dxvk_stereo_monoprobe.h"
#include "../dxvk/dxvk_stereo_xr.h"
#include "../dxvk/dxvk_swapchain_blitter.h"

#include "../util/sync/sync_signal.h"
#include "../util/util_time.h"

namespace dxvk {
  
  class D3D11Device;
  class D3D11DXGIDevice;

  class D3D11SwapChain : public ComObject<IDXGIVkSwapChain3> {
    constexpr static uint32_t DefaultFrameLatency = 1;
  public:

    D3D11SwapChain(
            D3D11DXGIDevice*          pContainer,
            D3D11Device*              pDevice,
            IDXGIVkSurfaceFactory*    pSurfaceFactory,
      const DXGI_SWAP_CHAIN_DESC1*    pDesc);
    
    ~D3D11SwapChain();

    HRESULT STDMETHODCALLTYPE QueryInterface(
            REFIID                    riid,
            void**                    ppvObject);

    HRESULT STDMETHODCALLTYPE GetDesc(
            DXGI_SWAP_CHAIN_DESC1*    pDesc);

    HRESULT STDMETHODCALLTYPE GetAdapter(
            REFIID                    riid,
            void**                    ppvObject);
    
    HRESULT STDMETHODCALLTYPE GetDevice(
            REFIID                    riid,
            void**                    ppDevice);
    
    HRESULT STDMETHODCALLTYPE GetImage(
            UINT                      BufferId,
            REFIID                    riid,
            void**                    ppBuffer);

    UINT STDMETHODCALLTYPE GetImageIndex();

    UINT STDMETHODCALLTYPE GetFrameLatency();

    HANDLE STDMETHODCALLTYPE GetFrameLatencyEvent();

    HRESULT STDMETHODCALLTYPE ChangeProperties(
      const DXGI_SWAP_CHAIN_DESC1*    pDesc,
      const UINT*                     pNodeMasks,
            IUnknown* const*          ppPresentQueues);

    HRESULT STDMETHODCALLTYPE SetPresentRegion(
      const RECT*                     pRegion);

    HRESULT STDMETHODCALLTYPE SetGammaControl(
            UINT                      NumControlPoints,
      const DXGI_RGB*                 pControlPoints);

    HRESULT STDMETHODCALLTYPE SetFrameLatency(
            UINT                      MaxLatency);

    HRESULT STDMETHODCALLTYPE Present(
            UINT                      SyncInterval,
            UINT                      PresentFlags,
      const DXGI_PRESENT_PARAMETERS*  pPresentParameters);

    UINT STDMETHODCALLTYPE CheckColorSpaceSupport(
            DXGI_COLOR_SPACE_TYPE     ColorSpace);

    HRESULT STDMETHODCALLTYPE SetColorSpace(
            DXGI_COLOR_SPACE_TYPE     ColorSpace);

    HRESULT STDMETHODCALLTYPE SetHDRMetaData(
      const DXGI_VK_HDR_METADATA*     pMetaData);

    void STDMETHODCALLTYPE GetLastPresentCount(
            UINT64*                   pLastPresentCount);

    void STDMETHODCALLTYPE GetFrameStatistics(
            DXGI_VK_FRAME_STATISTICS* pFrameStatistics);

    void STDMETHODCALLTYPE SetTargetFrameRate(
            double                    FrameRate);

    HRESULT STDMETHODCALLTYPE SetBackgroundColor(
      const DXGI_RGBA*                pColor);

    HRESULT STDMETHODCALLTYPE SetRotation(
            DXGI_MODE_ROTATION        Rotation);

  private:

    using DirtyRectList = small_vector<VkRectLayerKHR, 4>;

    enum BindingIds : uint32_t {
      Image = 0,
      Gamma = 1,
    };

    struct CompositionArgs {
      VkOffset2D srcOffset;
      VkOffset2D dstOffset;
      VkExtent2D extent;
      VkExtent2D resolution;
    };

    Com<D3D11DXGIDevice, false> m_dxgiDevice;
    
    D3D11Device*              m_parent;
    Com<IDXGIVkSurfaceFactory> m_surfaceFactory;

    DXGI_SWAP_CHAIN_DESC1     m_desc;

    Rc<DxvkDevice>            m_device;
    Rc<Presenter>             m_presenter;

    Rc<DxvkSwapchainBlitter>  m_blitter;
    Rc<DxvkLatencyTracker>    m_latency;

    small_vector<Com<D3D11Texture2D, false>, 4> m_backBuffers;

    Rc<DxvkImage>             m_compositionBuffer;
    Rc<DxvkImage>             m_compositionScroll;

    Rc<DxvkShader>            m_compositionVs;
    Rc<DxvkShader>            m_compositionFs;

    uint64_t                  m_frameId      = DXGI_MAX_SWAP_CHAIN_BUFFERS;
    uint32_t                  m_frameLatency = DefaultFrameLatency;
    uint32_t                  m_frameLatencyCap = 0;
    HANDLE                    m_frameLatencyEvent = nullptr;
    Rc<sync::CallbackFence>   m_frameLatencySignal;

    VkColorSpaceKHR           m_colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    VkClearColorValue         m_clearColor = {};

    double                    m_targetFrameRate = 0.0;

    bool                      m_hasHud = false;
    Rc<hud::HudLatencyItem>   m_latencyHud;

    DxvkSwapchainStereoMode   m_stereoMode = DxvkSwapchainStereoMode::None;

    // Stereo fork (M2): OpenXR client for this swap chain's two-layer
    // back buffer. Null unless d3d11.stereo + d3d11.stereoXr are set.
    Rc<DxvkStereoXr>          m_stereoXr;
    bool                      m_deferSurfaceForXr = false;

    // Automatic 2D (d3d11.stereoAuto2D): flat-picture probe of the two
    // eye layers and the detector's hysteresis. Null without XR output.
    std::shared_ptr<DxvkStereoMonoProbe> m_stereoMonoProbe;
    dxr_flat_state            m_stereoFlatState = { };

    // Entering 2D takes StereoFlatReenterFactor times the detector's run
    // of flat probes within StereoFlatReenterTime of leaving it, and for
    // a flat verdict at or above StereoFlatClearMax (normalised residual).
    constexpr static uint32_t StereoFlatReenterFactor = 3u;
    constexpr static double   StereoFlatClearMax      = 0.25;
    constexpr static std::chrono::seconds StereoFlatReenterTime = std::chrono::seconds(5);

    bool                      m_stereoFlatLeft = false;
    dxvk::high_resolution_clock::time_point m_stereoFlatLeaveTime = { };

    // Stereo fork (M2 step 3): shift parameters last pushed to the
    // immediate context, and whether they came from the located
    // views (true) or are the option values the context constructor
    // seeded (false). Only changes get pushed.
    struct StereoParams {
      float sepL = 0.0f;
      float sepR = 0.0f;
      float sepY = 0.0f;
      float convergence = 0.0f;

      bool operator == (const StereoParams& other) const {
        return sepL == other.sepL
            && sepR == other.sepR
            && sepY == other.sepY
            && convergence == other.convergence;
      }
    };

    StereoParams              m_stereoParams = { };
    bool                      m_stereoParamsFromXr = false;
    bool                      m_stereoParamsPushed = false;

    // Stereo fork (M3, the stereo design notes): where the
    // convergence came from, in precedence order (§0). The INFO line
    // names it.
    enum class StereoConvSource : uint32_t {
      Override = 0, ///< d3d11.stereoXrConvergenceOverride under XR
      Config   = 1, ///< d3d11.stereoConvergence
      XrUnits  = 2, ///< located views' metres × d3d11.stereoUnitsPerMeter
      Auto     = 3, ///< the depth-driven estimator
      Fixed    = 4, ///< d3d11.stereoAutoConvFallback
    };

    /// Result of SelectConvergence: a w-space convergence for mode 0,
    /// or a depth-buffer plane dc for modes 1 (reverse-Z) / 2 (forward-Z).
    struct StereoSelection {
      float             convergence = 0.0f;
      float             dc          = 0.0f;
      uint32_t          mode        = 0u;
      StereoConvSource  source      = StereoConvSource::Fixed;
    };

    /// Plane last pushed through SetStereoPlane
    struct StereoPlane {
      float    dc   = 0.0f;
      uint32_t mode = 0u;
      float    backRatio = 0.0f;
    };

    using StereoClock = dxvk::high_resolution_clock;

    // Task A's estimator is not an RcObject; the shared_ptr is what
    // the CS-thread sample lambda captures to keep it alive
    std::shared_ptr<DxvkStereoAutoConv> m_stereoAutoConv;
    std::unique_ptr<DxvkStereoCeiling> m_stereoCeiling;

    StereoPlane               m_stereoPlane = { };
    bool                      m_stereoPlanePushed = false;

    // Estimator state as of the last poll: whether it delivered a
    // plane (locked, convention known, not stale), the plane, its
    // convention, and the stats behind it (meaningful before the lock
    // too, for the INFO line)
    float                     m_stereoAutoDc     = 0.0f;
    uint32_t                  m_stereoAutoMode   = 0u;
    bool                      m_stereoAutoUsable = false;
    DxvkStereoAutoConvStats   m_stereoAutoStats  = { };

    // Far end of the measured scene over its plane, in nearness (the
    // 2nd percentile over the plane), followed with the plane's own
    // time constant; 0 = unknown. Background draws stay behind it.
    float                     m_stereoBackRatio  = 0.0f;

    // §0: no scene depth picked for this long = the fixed tier; also
    // the estimator's stale timeout
    constexpr static float    StereoAutoLossSeconds   = 2.0f;
    // §6b: the ceiling follower's own time constant
    constexpr static float    StereoCeilingTauSeconds = 1.5f;

    // Last picked scene depth (for the loss rule and the INFO line)
    VkExtent2D                m_stereoPickExtent = { 0u, 0u };
    uint32_t                  m_stereoPickDraws  = 0u;
    StereoClock::time_point   m_stereoLastPick   = { };
    StereoClock::time_point   m_stereoLastUpdate = { };

    // Ceiling and log state
    float                     m_stereoCeilingScale   = 1.0f;
    bool                      m_stereoCeilingEngaged = false;
    DxvkStereoSpread          m_stereoSpread         = { };
    bool                      m_stereoSpreadValid    = false;
    StereoConvSource          m_stereoLoggedSource   = StereoConvSource::Fixed;
    bool                      m_stereoLoggedOnce     = false;
    StereoClock::time_point   m_stereoLastInfo       = { };

    Rc<DxvkImageView> GetBackBufferView(
            uint32_t                  Layer);

    bool IsStereoPresent() const;

    void SubmitStereoXrFrame(
            D3D11ImmediateContext*    pContext);

    void UpdateStereoAuto2D(
            D3D11ImmediateContext*    pContext,
      const Rc<DxvkImage>&            BackBuffer);

    void UpdateStereoParams(
            D3D11ImmediateContext*    pContext);

    void InitStereoAutoConv();

    void SampleSceneDepth(
            D3D11ImmediateContext*    pContext,
            StereoClock::time_point   Now);

    void PollStereoAutoConv();

    StereoSelection SelectConvergence(
      const DxvkStereoXrParams&       XrParams,
            StereoClock::time_point   Now) const;

    float ApplyStereoComfort(
      const DxvkStereoXrParams&       Params,
            float                     Gain);

    bool  m_stereoComfortLogged = false;
    float m_stereoComfortGain   = 0.0f;
    float m_stereoComfortViewer = 0.0f;

    float UpdateStereoCeiling(
            float                     SepL,
            float                     SepR,
            float                     DeltaSeconds);

    void LogStereoState(
      const StereoSelection&          Selection,
      const StereoParams&             Params,
            bool                      SepFromXr,
            StereoClock::time_point   Now);

    static const char* GetStereoSourceName(StereoConvSource Source);

    static const char* GetStereoModeName(uint32_t Mode);

    void CopyStereoXrLayers(
            D3D11ImmediateContext*    pContext,
      const Rc<DxvkImage>&            DstImage,
      const Rc<DxvkImage>&            SrcImage,
            DxvkStereoXrTransfer      Transfer);

    void BlitStereoXrLayers(
            D3D11ImmediateContext*    pContext,
      const Rc<DxvkImage>&            DstImage,
      const Rc<DxvkImage>&            SrcImage);

    HRESULT PresentImage(
            UINT                      SyncInterval,
      const DXGI_PRESENT_PARAMETERS*  pPresentParameters);

    void RotateBackBuffers(D3D11ImmediateContext* ctx);

    void CreateFrameLatencyEvent();

    void CreatePresenter();

    void CreateBackBuffers();

    void CreateBlitter();

    void DestroyFrameLatencyEvent();

    void DestroyLatencyTracker();

    void SyncFrameLatency();

    uint32_t GetActualFrameLatency();

    VkSurfaceFormatKHR GetSurfaceFormat(DXGI_FORMAT Format);

    Com<D3D11ReflexDevice> GetReflexDevice();

    VkRect2D ComputeSrcPresentRect() const;

    VkRect2D ComputeDstPresentRect(VkExtent2D DstSize, VkExtent2D SrcSize) const;

    void CompositeIncrementalPresent(
            D3D11ImmediateContext*   pContext,
      const DXGI_PRESENT_PARAMETERS* pPresentParameters);

    bool UseIncrementalPresent(
      const DXGI_PRESENT_PARAMETERS* pPresentParameters) const;

    void CreateCompositionShaders();

    DirtyRectList NormalizeDirtyRects(const DXGI_PRESENT_PARAMETERS* pPresentParameters, VkRect2D Bounds) const;

    void AddDirtyRect(DirtyRectList& List, RECT Rect, VkRect2D Bounds) const;

    std::string GetApiName() const;

  };

}
