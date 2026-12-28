#include <cstdio>
#include <cstdlib>
#ifndef _WIN32
#include <thread>
#endif
#include "d3d11_context_imm.h"
#include "d3d11_device.h"
#include "d3d11_swapchain.h"
#include "d3d11_stereo_viewcb.h"

#include "../dxvk/dxvk_latency_builtin.h"
#include "../dxvk/dxvk_shader_spirv.h"

#include "../util/util_win32_compat.h"

#include <d3d11_composition_vert.h>
#include <d3d11_composition_frag.h>

namespace dxvk {

  static uint16_t MapGammaControlPoint(float x) {
    if (x < 0.0f) x = 0.0f;
    if (x > 1.0f) x = 1.0f;
    return uint16_t(65535.0f * x);
  }

  static VkColorSpaceKHR ConvertColorSpace(DXGI_COLOR_SPACE_TYPE colorspace) {
    switch (colorspace) {
      case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709:    return VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
      case DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020: return VK_COLOR_SPACE_HDR10_ST2084_EXT;
      case DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709:    return VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT;
      default:
        Logger::warn(str::format("DXGI: ConvertColorSpace: Unknown colorspace ", colorspace));
        return VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    }
  }

  static VkXYColorEXT ConvertXYColor(const UINT16 (&dxgiColor)[2]) {
    return VkXYColorEXT{ float(dxgiColor[0]) / 50000.0f, float(dxgiColor[1]) / 50000.0f };
  }

  static float ConvertMaxLuminance(UINT dxgiLuminance) {
    return float(dxgiLuminance);
  }

  static float ConvertMinLuminance(UINT dxgiLuminance) {
    return float(dxgiLuminance) * 0.0001f;
  }

  static float ConvertLevel(UINT16 dxgiLevel) {
    return float(dxgiLevel);
  }

  static VkHdrMetadataEXT ConvertHDRMetadata(const DXGI_HDR_METADATA_HDR10& dxgiMetadata) {
    VkHdrMetadataEXT vkMetadata = { VK_STRUCTURE_TYPE_HDR_METADATA_EXT };
    vkMetadata.displayPrimaryRed         = ConvertXYColor(dxgiMetadata.RedPrimary);
    vkMetadata.displayPrimaryGreen       = ConvertXYColor(dxgiMetadata.GreenPrimary);
    vkMetadata.displayPrimaryBlue        = ConvertXYColor(dxgiMetadata.BluePrimary);
    vkMetadata.whitePoint                = ConvertXYColor(dxgiMetadata.WhitePoint);
    vkMetadata.maxLuminance              = ConvertMaxLuminance(dxgiMetadata.MaxMasteringLuminance);
    vkMetadata.minLuminance              = ConvertMinLuminance(dxgiMetadata.MinMasteringLuminance);
    vkMetadata.maxContentLightLevel      = ConvertLevel(dxgiMetadata.MaxContentLightLevel);
    vkMetadata.maxFrameAverageLightLevel = ConvertLevel(dxgiMetadata.MaxFrameAverageLightLevel);
    return vkMetadata;
  }


  D3D11SwapChain::D3D11SwapChain(
          D3D11DXGIDevice*        pContainer,
          D3D11Device*            pDevice,
          IDXGIVkSurfaceFactory*  pSurfaceFactory,
    const DXGI_SWAP_CHAIN_DESC1*  pDesc)
  : m_dxgiDevice(pContainer),
    m_parent(pDevice),
    m_surfaceFactory(pSurfaceFactory),
    m_desc(*pDesc),
    m_device(pDevice->GetDXVKDevice()),
    m_frameLatencyCap(pDevice->GetOptions()->maxFrameLatency) {
    if (pDevice->GetOptions()->stereo) {
      const std::string& output = pDevice->GetOptions()->stereoOutput;

      if (output == "left")
        m_stereoMode = DxvkSwapchainStereoMode::Left;
      else if (output == "right")
        m_stereoMode = DxvkSwapchainStereoMode::Right;
      else if (output == "anaglyph")
        m_stereoMode = DxvkSwapchainStereoMode::Anaglyph;
      else if (output == "sbs")
        m_stereoMode = DxvkSwapchainStereoMode::SideBySide;
      else {
        Logger::warn(str::format("D3D11: Unknown stereo output mode '", output, "', using sbs"));
        m_stereoMode = DxvkSwapchainStereoMode::SideBySide;
      }
    }

    // Stereo fork (M2): OpenXR output lives with the swap chain because
    // the runtime swapchain mirrors this back buffer's size, format and
    // lifetime (ResizeBuffers recreates both), and Present is the hook.
    // No XR call happens here; the session is bootstrapped lazily on the
    // first Present, on the presenting thread.
    if (pDevice->GetOptions()->stereoXr) {
      if (pDevice->GetOptions()->stereo) {
        m_stereoXr = new DxvkStereoXr(static_cast<ID3D11Device*>(pDevice),
          [] (ID3D11Texture2D* pTexture) -> Rc<DxvkImage> {
            auto texture = GetCommonTexture(pTexture);
            return texture ? texture->GetImage() : Rc<DxvkImage>();
          }, pDevice->GetOptions()->stereoXrRawViews,
             pDevice->GetOptions()->stereoXrPan);

        m_stereoXr->setViewScale(pDevice->GetOptions()->stereoXrViewScale);
        m_stereoXr->setForceIpc(pDevice->GetOptions()->stereoXrForceIpc);
        m_stereoXr->setComfortZone(pDevice->GetOptions()->stereoComfortZone);

        if (pDevice->GetOptions()->stereoAuto2D)
          m_stereoMonoProbe = std::make_shared<DxvkStereoMonoProbe>(m_device);

        Logger::info(str::format("D3D11: Stereo automatic 2D ",
          m_stereoMonoProbe != nullptr ? "on" : "off", " (d3d11.stereoAuto2D, DXVK_STEREO_AUTO_2D)"));

        // Native Windows: the runtime presents into an overlay over this
        // window (XR_DXR_win32_window_binding)
        Com<IDXGIVkSurfaceFactory1> surfaceFactory;

        if (SUCCEEDED(pSurfaceFactory->QueryInterface(__uuidof(IDXGIVkSurfaceFactory1),
              reinterpret_cast<void**>(&surfaceFactory)))) {
          HWND window = surfaceFactory->GetWindow();
          bool ownWindow = window && pDevice->GetOptions()->stereoXrOwnWindow;

          m_stereoXr->setWindow(window, ownWindow);

          // Native Windows only: wineopenxr maps the D3D11 binding itself
          if (pDevice->GetOptions()->stereoXrVulkan)
            m_stereoXr->setVulkanDevice(m_device);

          // The runtime may present into the window: no Vulkan surface on
          // it unless XR fails (the presenter creates it on first use)
          m_deferSurfaceForXr = ownWindow;
        }
      } else {
        Logger::warn("D3D11: d3d11.stereoXr requires d3d11.stereo, ignoring");
      }
    }

    // Stereo fork (M3): depth-driven auto-convergence + disparity
    // ceiling. Also seeds the context with the fixed selection, since
    // the context constructor reads the raw option (0 = unset).
    InitStereoAutoConv();

    CreateFrameLatencyEvent();
    CreatePresenter();
    CreateBackBuffers();
    CreateBlitter();
  }


  D3D11SwapChain::~D3D11SwapChain() {
    // Avoids hanging when in this state, see comment
    // in DxvkDevice::~DxvkDevice.
    if (this_thread::isInModuleDetachment())
      return;

    m_presenter->destroyResources();
    
    DestroyFrameLatencyEvent();
    DestroyLatencyTracker();
  }


  HRESULT STDMETHODCALLTYPE D3D11SwapChain::QueryInterface(
          REFIID                  riid,
          void**                  ppvObject) {
    if (ppvObject == nullptr)
      return E_POINTER;

    InitReturnPtr(ppvObject);

    if (riid == __uuidof(IUnknown)
     || riid == __uuidof(IDXGIVkSwapChain)
     || riid == __uuidof(IDXGIVkSwapChain1)
     || riid == __uuidof(IDXGIVkSwapChain2)
     || riid == __uuidof(IDXGIVkSwapChain3)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(IDXGIVkSwapChain), riid)) {
      Logger::warn("D3D11SwapChain::QueryInterface: Unknown interface query");
      Logger::warn(str::format(riid));
    }

    return E_NOINTERFACE;
  }


  HRESULT STDMETHODCALLTYPE D3D11SwapChain::GetDesc(
          DXGI_SWAP_CHAIN_DESC1*    pDesc) {
    *pDesc = m_desc;
    return S_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D11SwapChain::GetAdapter(
          REFIID                    riid,
          void**                    ppvObject) {
    return m_dxgiDevice->GetParent(riid, ppvObject);
  }


  HRESULT STDMETHODCALLTYPE D3D11SwapChain::GetDevice(
          REFIID                    riid,
          void**                    ppDevice) {
    return m_dxgiDevice->QueryInterface(riid, ppDevice);
  }


  HRESULT STDMETHODCALLTYPE D3D11SwapChain::GetImage(
          UINT                      BufferId,
          REFIID                    riid,
          void**                    ppBuffer) {
    InitReturnPtr(ppBuffer);

    if (BufferId >= m_backBuffers.size()) {
      Logger::err("D3D11: GetImage: Invalid buffer ID");
      return DXGI_ERROR_UNSUPPORTED;
    }

    return m_backBuffers[BufferId]->QueryInterface(riid, ppBuffer);
  }


  UINT STDMETHODCALLTYPE D3D11SwapChain::GetImageIndex() {
    return 0;
  }


  UINT STDMETHODCALLTYPE D3D11SwapChain::GetFrameLatency() {
    return m_frameLatency;
  }


  HANDLE STDMETHODCALLTYPE D3D11SwapChain::GetFrameLatencyEvent() {
    HANDLE result = nullptr;
    HANDLE processHandle = GetCurrentProcess();

    if (!DuplicateHandle(processHandle, m_frameLatencyEvent,
        processHandle, &result, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
      Logger::err("DxgiSwapChain::GetFrameLatencyWaitableObject: DuplicateHandle failed");
      return nullptr;
    }

    return result;
  }


  HRESULT STDMETHODCALLTYPE D3D11SwapChain::ChangeProperties(
    const DXGI_SWAP_CHAIN_DESC1*    pDesc,
    const UINT*                     pNodeMasks,
          IUnknown* const*          ppPresentQueues) {
    if (m_desc.Format != pDesc->Format)
      m_presenter->setSurfaceFormat(GetSurfaceFormat(pDesc->Format));

    if (m_desc.Width != pDesc->Width || m_desc.Height != pDesc->Height)
      m_presenter->setSurfaceExtent({ pDesc->Width, pDesc->Height });

    m_desc = *pDesc;
    CreateBackBuffers();
    return S_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D11SwapChain::SetPresentRegion(
    const RECT*                     pRegion) {
    Logger::err("D3D11SwapChain::SetPresentRegion: Stub");
    return E_NOTIMPL;
  }


  HRESULT STDMETHODCALLTYPE D3D11SwapChain::SetGammaControl(
          UINT                      NumControlPoints,
    const DXGI_RGB*                 pControlPoints) {
    bool isIdentity = true;

    if (NumControlPoints > 1) {
      std::array<DxvkGammaCp, 1025> cp;

      if (NumControlPoints > cp.size())
        return E_INVALIDARG;
      
      for (uint32_t i = 0; i < NumControlPoints; i++) {
        uint16_t identity = MapGammaControlPoint(float(i) / float(NumControlPoints - 1));

        cp[i].r = MapGammaControlPoint(pControlPoints[i].Red);
        cp[i].g = MapGammaControlPoint(pControlPoints[i].Green);
        cp[i].b = MapGammaControlPoint(pControlPoints[i].Blue);
        cp[i].a = 0;

        isIdentity &= cp[i].r == identity
                   && cp[i].g == identity
                   && cp[i].b == identity;
      }

      if (!isIdentity)
        m_blitter->setGammaRamp(NumControlPoints, cp.data());
    }

    if (isIdentity)
      m_blitter->setGammaRamp(0, nullptr);

    return S_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D11SwapChain::SetFrameLatency(
          UINT                      MaxLatency) {
    if (MaxLatency == 0 || MaxLatency > DXGI_MAX_SWAP_CHAIN_BUFFERS)
      return DXGI_ERROR_INVALID_CALL;

    if (m_frameLatencyEvent) {
      // Windows DXGI does not seem to handle the case where the new maximum
      // latency is less than the current value, and some games relying on
      // this behaviour will hang if we attempt to decrement the semaphore.
      // Thus, only increment the semaphore as necessary.
      if (MaxLatency > m_frameLatency)
        ReleaseSemaphore(m_frameLatencyEvent, MaxLatency - m_frameLatency, nullptr);
    }

    m_frameLatency = MaxLatency;
    return S_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D11SwapChain::Present(
          UINT                      SyncInterval,
          UINT                      PresentFlags,
    const DXGI_PRESENT_PARAMETERS*  pPresentParameters) {
    HRESULT hr = S_OK;

    if (m_device->getDeviceStatus() != VK_SUCCESS)
      hr = DXGI_ERROR_DEVICE_RESET;

    if (PresentFlags & DXGI_PRESENT_TEST) {
      if (hr != S_OK)
        return hr;

      VkResult status = m_presenter->checkSwapChainStatus();
      return status == VK_SUCCESS ? S_OK : DXGI_STATUS_OCCLUDED;
    }

    if (hr != S_OK) {
      SyncFrameLatency();
      return hr;
    }

    try {
      hr = PresentImage(SyncInterval, pPresentParameters);
    } catch (const DxvkError& e) {
      Logger::err(e.message());
      hr = E_FAIL;
    }

    // Ensure to synchronize and release the frame latency semaphore
    // even if presentation failed with STATUS_OCCLUDED, or otherwise
    // applications using the semaphore may deadlock. This works because
    // we do not increment the frame ID in those situations.
    SyncFrameLatency();

    // Ignore latency stuff if presentation failed
    DxvkLatencyStats latencyStats = { };

    if (hr == S_OK && m_latency) {
      latencyStats = m_latency->getStatistics(m_frameId);
      m_latency->sleepAndBeginFrame(m_frameId + 1, std::abs(m_targetFrameRate));
    }

    if (m_latencyHud)
      m_latencyHud->accumulateStats(latencyStats);

    return hr;
  }


  UINT STDMETHODCALLTYPE D3D11SwapChain::CheckColorSpaceSupport(
          DXGI_COLOR_SPACE_TYPE     ColorSpace) {
    UINT supportFlags = 0;

    VkColorSpaceKHR vkColorSpace = ConvertColorSpace(ColorSpace);

    if (m_presenter->supportsColorSpace(vkColorSpace))
      supportFlags |= DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT;

    return supportFlags;
  }


  HRESULT STDMETHODCALLTYPE D3D11SwapChain::SetColorSpace(
          DXGI_COLOR_SPACE_TYPE     ColorSpace) {
    VkColorSpaceKHR colorSpace = ConvertColorSpace(ColorSpace);

    if (!m_presenter->supportsColorSpace(colorSpace))
      return E_INVALIDARG;

    m_colorSpace = colorSpace;

    m_presenter->setSurfaceFormat(GetSurfaceFormat(m_desc.Format));
    return S_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D11SwapChain::SetHDRMetaData(
    const DXGI_VK_HDR_METADATA*     pMetaData) {
    // For some reason this call always seems to succeed on Windows
    if (pMetaData->Type == DXGI_HDR_METADATA_TYPE_HDR10)
      m_presenter->setHdrMetadata(ConvertHDRMetadata(pMetaData->HDR10));

    return S_OK;
  }


  void STDMETHODCALLTYPE D3D11SwapChain::GetLastPresentCount(
          UINT64*                   pLastPresentCount) {
    *pLastPresentCount = UINT64(m_frameId - DXGI_MAX_SWAP_CHAIN_BUFFERS);
  }


  void STDMETHODCALLTYPE D3D11SwapChain::GetFrameStatistics(
          DXGI_VK_FRAME_STATISTICS* pFrameStatistics) {
    PresenterTimingFeedback feedback = {};

    if (m_presenter)
      feedback = m_presenter->queryPresentTiming();

    pFrameStatistics->PresentCount = std::max<uint64_t>(feedback.frameId, DXGI_MAX_SWAP_CHAIN_BUFFERS) - DXGI_MAX_SWAP_CHAIN_BUFFERS;
    pFrameStatistics->PresentQPCTime = feedback.presentTime;
  }


  void STDMETHODCALLTYPE D3D11SwapChain::SetTargetFrameRate(
          double                    FrameRate) {
    m_targetFrameRate = FrameRate;

    if (m_presenter != nullptr)
      m_presenter->setFrameRateLimit(m_targetFrameRate, GetActualFrameLatency());
  }


  HRESULT STDMETHODCALLTYPE D3D11SwapChain::SetBackgroundColor(
    const DXGI_RGBA*                pColor) {
    m_clearColor.float32[0] = pColor->r;
    m_clearColor.float32[1] = pColor->g;
    m_clearColor.float32[2] = pColor->b;
    m_clearColor.float32[3] = pColor->a;
    return S_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D11SwapChain::SetRotation(
          DXGI_MODE_ROTATION        Rotation) {
    if (Rotation != DXGI_MODE_ROTATION_IDENTITY) {
      Logger::err(str::format("D3D11SwapChain::SetRotation: Rotation ", Rotation, " not supported."));
      return E_NOTIMPL;
    }

    return S_OK;
  }


  Rc<DxvkImageView> D3D11SwapChain::GetBackBufferView(
          uint32_t                  Layer) {
    Rc<DxvkImage> image = GetCommonTexture(m_backBuffers[0].ptr())->GetImage();

    // The composition buffer is only ever used for mono presentation,
    // so a non-zero layer (the right eye) never reaches it.
    if (m_compositionBuffer)
      image = m_compositionBuffer;

    DxvkImageViewKey key;
    key.viewType = VK_IMAGE_VIEW_TYPE_2D;
    key.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    key.format = image->info().format;
    key.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
    key.mipIndex = 0u;
    key.mipCount = 1u;
    key.layerIndex = Layer;
    key.layerCount = 1u;

    return image->createView(key);
  }


  bool D3D11SwapChain::IsStereoPresent() const {
    // The back buffer may have stayed mono even in stereo mode
    // (e.g. GDI-compatible swap chains), in which case there is
    // no right eye to present.
    return m_stereoMode != DxvkSwapchainStereoMode::None
        && GetCommonTexture(m_backBuffers[0].ptr())->IsStereo();
  }


  void D3D11SwapChain::SubmitStereoXrFrame(
          D3D11ImmediateContext*    pContext) {
    if (m_stereoXr == nullptr)
      return;

    if (!m_stereoXr->isFailed()) {
      // The whole OpenXR frame loop runs here, on the presenting thread,
      // under the immediate context lock the caller holds, like hello_xr.
      // Re-entrancy: wineopenxr's xrReleaseSwapchainImage calls
      // IDXGIVkInteropDevice::FlushRenderingCommands, which takes this
      // same lock again (D3D11VkInterop::FlushRenderingCommands) and does
      // a synchronous ExecuteFlush; that is fine because the context lock
      // is a RecursiveSpinlock (d3d10_multithread.h). It then locks the
      // submission queue, which only stalls the CS thread, never us.
      Rc<DxvkImage> backBuffer = GetCommonTexture(m_backBuffers[0].ptr())->GetImage();

      // Automatic 2D: last probes' verdicts first (the views this frame
      // submits follow them), then this frame's probe.
      UpdateStereoAuto2D(pContext, backBuffer);

      m_stereoXr->submitFrame(backBuffer, m_desc.Format,
        [this, pContext] (const Rc<DxvkImage>& dstImage, const Rc<DxvkImage>& srcImage, DxvkStereoXrTransfer transfer) {
          CopyStereoXrLayers(pContext, dstImage, srcImage, transfer);
        });
    }
  }


  void D3D11SwapChain::UpdateStereoAuto2D(
          D3D11ImmediateContext*    pContext,
    const Rc<DxvkImage>&            BackBuffer) {
    if (m_stereoMonoProbe == nullptr || m_stereoXr->isFailed())
      return;

    // The session may have been recreated (back in 3D) under us
    m_stereoFlatState.display_2d = m_stereoXr->isFlat2D() ? 1 : 0;

    const dxr_flat_params& params = m_stereoMonoProbe->params();
    dxr_flat_measurement m = { };

    // DXVK_STEREO_AUTO2D_LOG=1 (diagnostic): every probe's verdict
    static const bool logProbes = env::getEnvVar("DXVK_STEREO_AUTO2D_LOG") == "1";

    // Every completed probe counts once, oldest first; never waits.
    while (m_stereoMonoProbe->poll(m)) {
      // Three verdicts: flat, depth, or too little in the picture to
      // tell, which never asks for a change (the state is held).
      bool want2D = dxr_flat_update(&m_stereoFlatState, m.verdict, &params) != 0;

      if (unlikely(logProbes)) {
        Logger::info(str::format("D3D11: Stereo automatic 2D probe: ",
          m.verdict == DXR_FLAT_VERDICT_FLAT ? "flat" : m.verdict == DXR_FLAT_VERDICT_DEPTH ? "depth" : "no verdict",
          " difference ", m.unshifted, " best ", m.best, " at ", m.best_shift,
          " normalised ", m.normalised, " texture ", m.texture,
          " blocks ", m.blocks_mismatched, "/", m.blocks_informative,
          " display_2d ", m_stereoFlatState.display_2d,
          " sep ", m_stereoParams.sepL, "/", m_stereoParams.sepR, " sepY ", m_stereoParams.sepY));
      }

      if (want2D == bool(m_stereoFlatState.display_2d))
        continue;

      // Entering 2D needs a longer run of flat probes when the display
      // left 2D only a moment ago (a sequence that cuts between flat and
      // 3D shots does not switch back and forth), or when this probe is
      // only just flat (identical eyes measure 0).
      if (want2D && m_stereoFlatState.flat_streak < StereoFlatReenterFactor * params.enter_probes) {
        bool recent = m_stereoFlatLeft
          && StereoClock::now() - m_stereoFlatLeaveTime < StereoFlatReenterTime;
        bool marginal = m.normalised >= StereoFlatClearMax;

        if (recent || marginal)
          continue;
      }

      // A failed request is retried on the next probe that still wants it
      if (!m_stereoXr->setFlat2D(want2D))
        continue;

      dxr_flat_commit(&m_stereoFlatState, want2D ? 1 : 0);

      if (!want2D) {
        m_stereoFlatLeft = true;
        m_stereoFlatLeaveTime = StereoClock::now();
      }

      // One line per switch, never per frame
      Logger::info(str::format("D3D11: Stereo automatic 2D: ",
        want2D ? "the eyes show a flat picture, display switched to 2D"
               : "the eyes show depth, display switched to 3D",
        " (difference ", m.unshifted, ", best ", m.best, " at shift ", m.best_shift, " cells, normalised ", m.normalised,
        ", ", m.blocks_mismatched, " of ", m.blocks_informative, " blocks differ)"));
    }

    // Only while the session runs: the frames between would be wasted
    if (!m_stereoXr->isRunning())
      return;

    // sample() owns the rate limit (100 ms on the CS thread's clock) and
    // the layout round trip, and returns at once when the ring is full.
    pContext->EmitCs([
      cProbe = m_stereoMonoProbe,
      cImage = BackBuffer
    ] (DxvkContext* ctx) {
      cProbe->sample(ctx, cImage);
    });
  }


  void D3D11SwapChain::InitStereoAutoConv() {
    const D3D11Options* options = m_parent->GetOptions();

    if (!options->stereo)
      return;

    if (options->stereoAutoConvergence) {
      // Task A's object. Its tunables are the vendored runtime structs
      // (u_lift_autoconv), so each option maps onto the field of the
      // same meaning; the reduction grid is fixed at GridWidth x
      // GridHeight, d3d11.stereoAutoConvGrid has no counterpart.
      m_stereoAutoConv = std::make_shared<DxvkStereoAutoConv>(m_device);
      m_stereoAutoConv->setPlaneRule(options->stereoAutoConvSubject
        ? DxvkStereoPlaneRule::Subject
        : options->stereoAutoConvThirds
          ? DxvkStereoPlaneRule::Thirds
          : DxvkStereoPlaneRule::Stereographer);

      u_lift_autoconv_params& est = m_stereoAutoConv->estimatorParams();
      est.percentile     = options->stereoAutoConvPercentile;
      est.blend          = options->stereoAutoConvBlend;
      est.far_exclude    = options->stereoAutoConvFarExclude;
      est.min_confidence = options->stereoAutoConvMinConfidence;

      u_lift_autoconv_filter_params& flt = m_stereoAutoConv->filterParams();
      flt.tau_s          = options->stereoAutoConvTau;
      flt.tau_cut_s      = options->stereoAutoConvTauCut;
      flt.deadband       = options->stereoAutoConvDeadband;
      flt.cut_jump       = options->stereoAutoConvCutJump;

      m_stereoAutoConv->setRateHz(options->stereoAutoConvRateHz);
      // §0: no scene depth for 2 s = tier 3; the same constant gates
      // the pick in SelectConvergence
      m_stereoAutoConv->setStaleTimeoutSeconds(StereoAutoLossSeconds);

      if (options->stereoAutoConvGridW != DxvkStereoAutoConv::GridWidth
       || options->stereoAutoConvGridH != DxvkStereoAutoConv::GridHeight) {
        Logger::warn(str::format("D3D11SwapChain: d3d11.stereoAutoConvGrid ",
          options->stereoAutoConvGridW, "x", options->stereoAutoConvGridH,
          " ignored: the depth reduction grid is fixed at ",
          DxvkStereoAutoConv::GridWidth, "x", DxvkStereoAutoConv::GridHeight));
      }
    }

    // §6b: a ceiling with no budget at all is off
    if (options->stereoDisparityBudget > 0.0f
     || options->stereoDisparityBudgetBehind > 0.0f
     || options->stereoDisparityBudgetFront > 0.0f) {
      DxvkStereoCeilingBudget budget;
      budget.total  = options->stereoDisparityBudget;
      budget.behind = options->stereoDisparityBudgetBehind;
      budget.front  = options->stereoDisparityBudgetFront;

      m_stereoCeiling = std::make_unique<DxvkStereoCeiling>(budget);

      // §6b: tau 1.5 s is the ceiling's own; the short constant after a
      // confirmed cut is the convergence follower's tau_cut
      m_stereoCeiling->setTimeConstants(StereoCeilingTauSeconds, options->stereoAutoConvTauCut);
    }

    // The context constructor seeded the push data with the raw
    // option values, where convergence may now be the 0 sentinel.
    // Re-seed with the fixed selection so frame 0 is sane; the first
    // Present then runs the full selection.
    auto context = m_parent->GetContext();
    auto lock = context->LockContext();

    StereoParams params;
    params.sepL = -options->stereoSeparation;
    params.sepR =  options->stereoSeparation;
    params.convergence = options->GetFixedStereoConvergence();

    context->SetStereoParams(params.sepL, params.sepR, params.convergence);
    context->SetStereoPlane(0.0f, 0u);

    m_stereoParams = params;
    m_stereoParamsFromXr = false;
    m_stereoParamsPushed = true;
    m_stereoPlane = { };
    m_stereoPlanePushed = true;

    Logger::info(str::format("D3D11SwapChain: Stereo auto-convergence ",
      m_stereoAutoConv != nullptr ? "on" : "off",
      " (fallback ", options->stereoAutoConvFallback,
      options->stereoConvergence > 0.0f
        ? str::format(", explicit convergence ", options->stereoConvergence) : std::string(),
      options->stereoUnitsPerMeter > 0.0f
        ? str::format(", ", options->stereoUnitsPerMeter, " units/m") : std::string(),
      m_stereoAutoConv != nullptr
        ? str::format(", ", options->stereoAutoConvRateHz, " Hz, ",
            options->stereoAutoConvSubject ? "subject rule"
              : options->stereoAutoConvThirds ? "thirds rule (p5..p95, 1/3 in front)" : "stereographer rule",
            ", p", options->stereoAutoConvPercentile,
            ", tau ", options->stereoAutoConvTau, " / ", options->stereoAutoConvTauCut, " s",
            options->stereoAutoConvSubject
              ? str::format(", min confidence ", options->stereoAutoConvMinConfidence) : std::string()) : std::string(),
      "), disparity ceiling ",
      m_stereoCeiling != nullptr
        ? str::format("budget ", options->stereoDisparityBudget,
            " (behind ", options->stereoDisparityBudgetBehind,
            ", front ", options->stereoDisparityBudgetFront, ")")
        : std::string("off")));
  }


  void D3D11SwapChain::UpdateStereoParams(
          D3D11ImmediateContext*    pContext) {
    // M2 step 3 + M3: feed the shift for the next frame's draws (one
    // frame of latency) into the shared push data. Separation comes
    // from the located views × gain while the XR session runs, else
    // from the option; the convergence source follows §0 of
    // the stereo design notes (SelectConvergence); the
    // disparity ceiling (§6b) scales the separation over every source.
    // Called from PresentImage under the context lock, after EndFrame
    // (which published this frame's scene depth pick) and the XR submit.
    const D3D11Options* options = m_parent->GetOptions();

    if (!options->stereo)
      return;

    // The parameters pushed so far are the ones the frame that just ended drew with
    pContext->RotateStereoPrevParams();

    auto now = StereoClock::now();

    float dt = 0.0f;

    if (m_stereoLastUpdate != StereoClock::time_point())
      dt = std::chrono::duration<float>(now - m_stereoLastUpdate).count();

    m_stereoLastUpdate = now;

    // Separation source (unchanged from M2): located views × gain
    DxvkStereoXrParams xrParams = { };

    if (m_stereoXr != nullptr)
      xrParams = m_stereoXr->getStereoParams();

    bool sepFromXr = xrParams.valid;

    float sepL = -options->stereoSeparation;
    float sepR =  options->stereoSeparation;
    float sepY = 0.0f;

    if (sepFromXr) {
      float gain = options->stereoXrSeparationGain;

      // XR_DXR_stereo_comfort: never more separation than the runtime's
      // comfort zone allows for content at infinity
      if (options->stereoComfort && xrParams.comfortValid)
        gain = ApplyStereoComfort(xrParams, gain);

      sepL = xrParams.sepL * gain;
      sepR = xrParams.sepR * gain;

      // Same gain as the horizontal pan, so the scene moves alike both ways
      if (options->stereoVertical)
        sepY = xrParams.sepY * gain;
    }

    // Scene depth pick (B) → estimator sample (A), rate limited by A
    // Debug: fixed per-eye values "sepL,sepR,sepY" to reproduce a tracked head with nobody at the panel
    {
      // "@<file>": the file is re-read twice a second and may add a fourth value, the debug flags
      static const char* dbg = std::getenv("DXVK_STEREO_DEBUG_SEP");
      static float a = 0.0f, b = 0.0f, c = 0.0f;
      static int have = -1;
      static uint32_t tick = 0u;
      if (dbg != nullptr && dbg[0] == '@') {
        if (!(tick++ % 30u)) {
          if (FILE* f = std::fopen(dbg + 1, "r")) {
            unsigned flags = 0u;
            int n = std::fscanf(f, "%f,%f,%f,%u", &a, &b, &c, &flags);
            std::fclose(f);
            have = n >= 3 ? 1 : 0;
            g_stereoDebugFlags.store(n >= 4 ? flags : 0u, std::memory_order_relaxed);
          }
        }
      } else if (have < 0) {
        have = (dbg != nullptr && std::sscanf(dbg, "%f,%f,%f", &a, &b, &c) == 3) ? 1 : 0;
      }
      if (have > 0) {
        sepL = a; sepR = b; sepY = c;
      }
    }

    SampleSceneDepth(pContext, now);

    // Estimator result (A), once per Present
    PollStereoAutoConv();

    // §0 precedence
    StereoSelection selection = SelectConvergence(xrParams, now);

    // §6b ceiling over the unscaled separation
    float scale = UpdateStereoCeiling(sepL, sepR, dt);

    StereoParams params;
    params.sepL = sepL * scale;
    params.sepR = sepR * scale;
    params.sepY = sepY * scale;
    params.convergence = selection.convergence;

    // Only changes get pushed; pushData is sticky context state
    if (!m_stereoParamsPushed || !(params == m_stereoParams)) {
      pContext->SetStereoParams(params.sepL, params.sepR, params.convergence, params.sepY);
      m_stereoParams = params;
      m_stereoParamsPushed = true;
    }

    m_stereoParamsFromXr = sepFromXr;

    // Where the scene the estimator measured ends, relative to its plane.
    // Meaningful only while that plane is the one pushed.
    float backRatio = 0.0f;

    if (selection.source == StereoConvSource::Auto
     && m_parent->GetOptions()->stereoBackgroundBehind
     && m_stereoAutoStats.planeNearness > 0.0f
     && m_stereoAutoStats.farNearness > 0.0f) {
      float target = std::min(m_stereoAutoStats.farNearness / m_stereoAutoStats.planeNearness, 1.0f);
      float tau = m_parent->GetOptions()->stereoAutoConvTau;

      m_stereoBackRatio = m_stereoBackRatio > 0.0f && tau > 0.0f
        ? target + (m_stereoBackRatio - target) * std::exp(-dt / tau)
        : target;
      backRatio = m_stereoBackRatio;
    } else {
      m_stereoBackRatio = 0.0f;
    }

    if (!m_stereoPlanePushed
     || m_stereoPlane.dc != selection.dc
     || m_stereoPlane.mode != selection.mode
     || m_stereoPlane.backRatio != backRatio) {
      pContext->SetStereoPlane(selection.dc, selection.mode, backRatio);
      m_stereoPlane.dc = selection.dc;
      m_stereoPlane.mode = selection.mode;
      m_stereoPlane.backRatio = backRatio;
      m_stereoPlanePushed = true;
    }

    LogStereoState(selection, params, sepFromXr, now);
  }


  void D3D11SwapChain::SampleSceneDepth(
          D3D11ImmediateContext*    pContext,
          StereoClock::time_point   Now) {
    // §3: EndFrame already closed the scene depth frame for this
    // Present (PresentImage: EndFrame → XR submit → here), so the pick
    // is the frame that just ended: its most depth-tested screen-sized
    // DSV with a detected Z convention (1 = reverse-Z, 2 = forward-Z).
    // It is NOT rotated again here - a second rotation closes an empty
    // frame and drops the pick.
    const D3D11SceneDepthPick& pick = pContext->GetSceneDepthPick();

    if (pick.image == nullptr || pick.mode == 0u)
      return;

    m_stereoLastPick = Now;
    m_stereoPickExtent = { pick.extent.width, pick.extent.height };
    m_stereoPickDraws = pick.depthTestedDraws;

    if (m_stereoAutoConv == nullptr)
      return;

    // §4: the reduction is recorded on the CS thread, after this
    // frame's last draw and before the next frame's first, so the
    // image holds the finished frame; the captured Rc keeps it (and
    // the estimator) alive until the lambda ran. sample() does the
    // layout round trip itself and owns the rate limit (RateHz on the
    // CS thread's clock: one gate, so two clocks never disagree) - it
    // returns at once when the period has not elapsed, the readback
    // ring is full, or the image cannot be sampled.
    pContext->EmitCs([
      cAutoConv = m_stereoAutoConv,
      cImage    = pick.image,
      cMode     = pick.mode
    ] (DxvkContext* ctx) {
      cAutoConv->sample(ctx, cImage, cMode);
    });
  }


  void D3D11SwapChain::PollStereoAutoConv() {
    if (m_stereoAutoConv == nullptr)
      return;

    float dc = 0.0f;
    uint32_t mode = 0u;
    DxvkStereoAutoConvStats stats = { };

    // Once per Present: consumes the landed samples and steps the
    // temporal filter. true = a plane to deliver (locked, convention
    // known, a sample within the stale timeout). The first lock is
    // gated by the estimator's own min_confidence; after it the
    // filter holds rather than emitting an unconfident value, so a
    // later false is the loss state of §0 tier 3, not a flicker.
    bool usable = m_stereoAutoConv->poll(dc, mode, stats);

    // Stats are meaningful before the lock too (the INFO line)
    m_stereoAutoStats = stats;

    if (usable && (mode == 0u || !(dc == dc)))
      usable = false;

    if (usable && !m_stereoAutoUsable) {
      Logger::info(str::format("D3D11SwapChain: stereo autoconv: ",
        stats.measurements <= 1u ? "first lock" : "lock",
        " mode=", GetStereoModeName(mode), " dc=", dc, " h=", stats.h,
        " conf=", stats.confidence, " range=", stats.rangeMin, "..", stats.rangeMax,
        " depth=", stats.depthWidth, "x", stats.depthHeight));
    }

    if (usable) {
      m_stereoAutoDc = dc;
      m_stereoAutoMode = mode;
    }

    m_stereoAutoUsable = usable;
  }


  D3D11SwapChain::StereoSelection D3D11SwapChain::SelectConvergence(
    const DxvkStereoXrParams&       XrParams,
          StereoClock::time_point   Now) const {
    // §0, highest first. Everything above the estimator is semantic
    // knowledge and is expressed in w units (mode 0); only the
    // estimator delivers a depth-buffer plane (modes 1/2).
    const D3D11Options* options = m_parent->GetOptions();

    StereoSelection result;

    // 1a. Explicit override on the XR path. Honoured whenever XR is
    //     configured, not only while the views are valid: it is an
    //     explicit value and should not flap with the session.
    if (m_stereoXr != nullptr && options->stereoXrConvergenceOverride > 0.0f) {
      result.convergence = options->stereoXrConvergenceOverride;
      result.source = StereoConvSource::Override;
      return result;
    }

    // 1b. Explicit config
    if (options->stereoConvergence > 0.0f) {
      result.convergence = options->stereoConvergence;
      result.source = StereoConvSource::Config;
      return result;
    }

    // 1c. Tracked viewer distance in known units
    if (XrParams.valid
     && options->stereoUnitsPerMeter > 0.0f
     && XrParams.convergenceMeters > 0.0f) {
      result.convergence = XrParams.convergenceMeters * options->stereoUnitsPerMeter;
      result.source = StereoConvSource::XrUnits;
      return result;
    }

    // 2. The estimator, while it delivers (poll: locked, convention
    //    known, not stale) and while scene depth keeps being picked.
    //    No pick for 2 s (nothing stereo-tagged with a detected Z
    //    convention) drops to the fixed tier; the estimator's own
    //    stale timeout uses the same constant.
    bool autoUsable = m_stereoAutoConv != nullptr
      && m_stereoAutoUsable
      && m_stereoAutoMode != 0u
      && m_stereoLastPick != StereoClock::time_point()
      && std::chrono::duration<float>(Now - m_stereoLastPick).count() < StereoAutoLossSeconds;

    if (autoUsable) {
      result.dc = m_stereoAutoDc;
      result.mode = m_stereoAutoMode;
      // Unused by the shader in modes 1/2; keeps the push data sane
      // if the mode is ever reset to 0 without a new convergence.
      result.convergence = options->stereoAutoConvFallback;
      result.source = StereoConvSource::Auto;
      return result;
    }

    // 3. Fixed
    result.convergence = options->stereoAutoConvFallback;
    result.source = StereoConvSource::Fixed;
    return result;
  }


  float D3D11SwapChain::ApplyStereoComfort(
    const DxvkStereoXrParams&       Params,
          float                     Gain) {
    float cap = Params.comfortGainCap;
    float applied = (cap > 0.0f && cap < Gain) ? cap : Gain;

    // The ceiling takes the zone as its budget (0 switches a term off,
    // which is what an unbounded behind side means)
    if (m_stereoCeiling != nullptr) {
      DxvkStereoCeilingBudget budget;
      bool behindFinite = std::isfinite(Params.comfortBudgetBehind);
      budget.front  = Params.comfortBudgetFront;
      budget.behind = behindFinite ? Params.comfortBudgetBehind : 0.0f;
      budget.total  = behindFinite ? budget.front + budget.behind : 0.0f;
      m_stereoCeiling->setBudget(budget);
    }

    // One line when the comfort source starts, then on a 10 % change of the
    // applied gain or a 5 cm change of the viewer distance
    bool log = !m_stereoComfortLogged
      || std::abs(applied - m_stereoComfortGain) > 0.1f * m_stereoComfortGain
      || std::abs(Params.comfortViewerMeters - m_stereoComfortViewer) > 0.05f;

    if (log) {
      Logger::info(str::format("D3D11SwapChain: stereo comfort: viewer ", Params.comfortViewerMeters,
        " m, gain ", applied, " (option ", Gain, ", zone cap ", cap, "), budget front ",
        Params.comfortBudgetFront, " behind ", Params.comfortBudgetBehind, " of the width"));
      m_stereoComfortLogged = true;
      m_stereoComfortGain = applied;
      m_stereoComfortViewer = Params.comfortViewerMeters;
    }

    return applied;
  }


  float D3D11SwapChain::UpdateStereoCeiling(
          float                     SepL,
          float                     SepR,
          float                     DeltaSeconds) {
    m_stereoSpreadValid = false;

    if (m_stereoCeiling == nullptr) {
      m_stereoCeilingScale = 1.0f;
      m_stereoCeilingEngaged = false;
      return 1.0f;
    }

    // §6b: the spread follows from the separation and the estimator's
    // last histogram - p98 (near), p2 (far) and the delivered plane,
    // all in raw nearness (the ratios are convention-free). For the
    // auto source planeNearness IS the pushed plane. For an explicit
    // source (mode 0, w units) the histogram cannot be related to the
    // pushed value without the engine's near plane, so the spread is
    // measured about the estimator's own plane instead - exact when
    // the explicit value agrees with it, an approximation otherwise,
    // flagged "(est)" in the INFO line.
    const DxvkStereoAutoConvStats& stats = m_stereoAutoStats;

    DxvkStereoSpread spread;

    if (m_stereoAutoConv != nullptr && stats.locked && stats.measurements != 0u) {
      spread = DxvkStereoCeiling::computeSpread(SepL, SepR,
        stats.nearNearness, stats.farNearness, stats.planeNearness);

      // computeSpread returns all zero for a degenerate plane
      m_stereoSpreadValid = stats.planeNearness > 0.0f;
      m_stereoSpread = spread;
    }

    // With no measurable spread the rule yields s* = 1 and the
    // follower releases on its own time constant.
    float scale = m_stereoCeiling->update(spread, stats.cuts, DeltaSeconds);

    if (!(scale > 0.0f) || scale > 1.0f)
      scale = 1.0f;

    m_stereoCeilingScale = scale;
    m_stereoCeilingEngaged = m_stereoCeiling->engaged();
    return scale;
  }


  void D3D11SwapChain::LogStereoState(
    const StereoSelection&          Selection,
    const StereoParams&             Params,
          bool                      SepFromXr,
          StereoClock::time_point   Now) {
    // §6b: engage / release edges get their own line, at once
    bool nowEngaged = false;

    if (m_stereoCeiling != nullptr && m_stereoCeiling->takeTransition(nowEngaged)) {
      const DxvkStereoCeilingBudget& budget = m_stereoCeiling->budget();

      Logger::info(str::format("D3D11SwapChain: stereo ceiling: ",
        nowEngaged ? "engaged" : "released",
        " spread=", m_stereoSpread.total,
        " (front ", m_stereoSpread.inFront, " behind ", m_stereoSpread.behind,
        Selection.mode == 0u ? ", est" : "", ")",
        " budget=", budget.total, " (behind ", budget.behind, " front ", budget.front, ")",
        " scale=", m_stereoCeilingScale, " target=", m_stereoCeiling->target(),
        " source=", SepFromXr ? "xr" : "option"));
    }

    // §6: INFO ≤ 1 Hz, and at once on a source change
    constexpr float InfoPeriodSeconds = 1.0f;

    bool changed = !m_stereoLoggedOnce
      || Selection.source != m_stereoLoggedSource;

    if (!changed
     && m_stereoLastInfo != StereoClock::time_point()
     && std::chrono::duration<float>(Now - m_stereoLastInfo).count() < InfoPeriodSeconds)
      return;

    m_stereoLastInfo = Now;
    m_stereoLoggedSource = Selection.source;
    m_stereoLoggedOnce = true;

    const DxvkStereoAutoConvStats& stats = m_stereoAutoStats;

    std::string ceiling = "off";

    if (m_stereoCeiling != nullptr) {
      ceiling = m_stereoCeilingEngaged
        ? str::format("engaged scale=", m_stereoCeilingScale)
        : std::string("idle");
    }

    std::string spread = "n/a";

    if (m_stereoSpreadValid) {
      spread = str::format(m_stereoSpread.inFront, "/", m_stereoSpread.behind, "/", m_stereoSpread.total,
        Selection.mode == 0u ? "(est)" : "");
    }

    Logger::info(str::format("D3D11SwapChain: stereo autoconv: source=", GetStereoSourceName(Selection.source),
      " mode=", GetStereoModeName(Selection.mode),
      Selection.mode != 0u
        ? str::format(" dc=", Selection.dc)
        : str::format(" conv=", Selection.convergence),
      " h=", stats.h, " conf=", stats.confidence, " cuts=", stats.cuts,
      " samples=", stats.samples, " held=", stats.held, "/", stats.measurements,
      stats.fast ? " fast" : "", stats.stale ? " stale" : "",
      " sep=", SepFromXr ? "xr" : "option", "(", Params.sepL, "/", Params.sepR, ") sepY=", Params.sepY,
      " ceiling=", ceiling,
      " spread=", spread,
      m_stereoPickExtent.width != 0u
        ? str::format(" dsv=", m_stereoPickExtent.width, "x", m_stereoPickExtent.height,
            "/", m_stereoPickDraws, "draws")
        : std::string()));
  }


  const char* D3D11SwapChain::GetStereoSourceName(StereoConvSource Source) {
    switch (Source) {
      case StereoConvSource::Override: return "override";
      case StereoConvSource::Config:   return "config";
      case StereoConvSource::XrUnits:  return "xr-units";
      case StereoConvSource::Auto:     return "auto";
      case StereoConvSource::Fixed:    return "fixed";
    }

    return "unknown";
  }


  const char* D3D11SwapChain::GetStereoModeName(uint32_t Mode) {
    switch (Mode) {
      case 1u: return "rev-z";
      case 2u: return "fwd-z";
      default: return "w";
    }
  }


  void D3D11SwapChain::CopyStereoXrLayers(
          D3D11ImmediateContext*    pContext,
    const Rc<DxvkImage>&            DstImage,
    const Rc<DxvkImage>&            SrcImage,
          DxvkStereoXrTransfer      Transfer) {
    if (Transfer == DxvkStereoXrTransfer::Blit) {
      BlitStereoXrLayers(pContext, DstImage, SrcImage);
      return;
    }

    // Layer i of the two-layer back buffer -> layer i of the runtime
    // image. The public CopySubresourceRegion cannot address layer 1
    // of a stereo-tagged texture, hence the internal copy. A mono back
    // buffer (GDI-compatible swap chains) gets broadcast to both eyes.
    // The bytes pass through unchanged; DxvkStereoXr only picks this
    // path for UNORM/SRGB siblings, where the format it declared to the
    // runtime decides how they are read.
    uint32_t dstLayers = std::min(2u, DstImage->info().numLayers);
    uint32_t srcLayers = std::min(2u, SrcImage->info().numLayers);

    VkExtent3D extent;
    extent.width  = std::min(DstImage->info().extent.width,  SrcImage->info().extent.width);
    extent.height = std::min(DstImage->info().extent.height, SrcImage->info().extent.height);
    extent.depth  = 1u;

    pContext->EmitCs([
      cDstImage  = DstImage,
      cSrcImage  = SrcImage,
      cDstLayers = dstLayers,
      cSrcLayers = srcLayers,
      cExtent    = extent
    ] (DxvkContext* ctx) {
      if (cDstLayers == 2u && cSrcLayers == 2u) {
        VkImageSubresourceLayers dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 2u };
        VkImageSubresourceLayers srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 2u };

        ctx->copyImage(
          cDstImage, dstSubresource, VkOffset3D { 0, 0, 0 },
          cSrcImage, srcSubresource, VkOffset3D { 0, 0, 0 },
          cExtent);
      } else {
        for (uint32_t i = 0; i < cDstLayers; i++) {
          VkImageSubresourceLayers dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, i, 1u };
          VkImageSubresourceLayers srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, std::min(i, cSrcLayers - 1u), 1u };

          ctx->copyImage(
            cDstImage, dstSubresource, VkOffset3D { 0, 0, 0 },
            cSrcImage, srcSubresource, VkOffset3D { 0, 0, 0 },
            cExtent);
        }
      }
    });

    // Get the copy onto the CS queue now: wineopenxr's release drains the
    // Vulkan queue with a synchronous flush, and that flush only waits for
    // what has already been emitted. Same flush PresentImage issued above.
    // A Vulkan session needs it on the queue before the release itself.
    pContext->ExecuteFlush(GpuFlushType::ExplicitFlush,
      nullptr, m_parent->Is11on12Device() || m_stereoXr->usesVulkanBinding());
  }


  void D3D11SwapChain::BlitStereoXrLayers(
          D3D11ImmediateContext*    pContext,
    const Rc<DxvkImage>&            DstImage,
    const Rc<DxvkImage>&            SrcImage) {
    // Layer i of the back buffer -> layer i of the runtime image through
    // the swap chain blitter, for back buffers the runtime image cannot
    // take by a raw copy (no sRGB sibling such as R10G10B10A2_UNORM, or
    // another channel order). The destination views carry the runtime
    // image's own format, so with an sRGB image the attachment encodes
    // on write and the shader decodes the game's display-encoded source
    // first (DxvkSwapchainBlitter::blitLayer). Same mono broadcast and
    // the same flush as the copy path.
    uint32_t dstLayers = std::min(2u, DstImage->info().numLayers);
    uint32_t srcLayers = std::min(2u, SrcImage->info().numLayers);

    std::array<Rc<DxvkImageView>, 2> dstViews = { };
    std::array<Rc<DxvkImageView>, 2> srcViews = { };

    for (uint32_t i = 0; i < dstLayers; i++) {
      DxvkImageViewKey dstKey;
      dstKey.viewType   = VK_IMAGE_VIEW_TYPE_2D;
      dstKey.usage      = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
      dstKey.format     = DstImage->info().format;
      dstKey.aspects    = VK_IMAGE_ASPECT_COLOR_BIT;
      dstKey.mipIndex   = 0u;
      dstKey.mipCount   = 1u;
      dstKey.layerIndex = i;
      dstKey.layerCount = 1u;

      // Same view the present path samples the back buffer through
      DxvkImageViewKey srcKey;
      srcKey.viewType   = VK_IMAGE_VIEW_TYPE_2D;
      srcKey.usage      = VK_IMAGE_USAGE_SAMPLED_BIT;
      srcKey.format     = SrcImage->info().format;
      srcKey.aspects    = VK_IMAGE_ASPECT_COLOR_BIT;
      srcKey.mipIndex   = 0u;
      srcKey.mipCount   = 1u;
      srcKey.layerIndex = std::min(i, srcLayers - 1u);
      srcKey.layerCount = 1u;

      dstViews[i] = DstImage->createView(dstKey);
      srcViews[i] = SrcImage->createView(srcKey);
    }

    pContext->EmitCs([
      cBlitter  = m_blitter,
      cDstViews = std::move(dstViews),
      cSrcViews = std::move(srcViews),
      cLayers   = dstLayers
    ] (DxvkContext* ctx) {
      // As the present does: hand the command list to the blitter, which
      // records its own barriers and render pass; the context re-binds
      // its state for whatever the game records next.
      auto contextObjects = ctx->beginExternalRendering();

      for (uint32_t i = 0; i < cLayers; i++)
        cBlitter->blitLayer(contextObjects, cDstViews[i], cSrcViews[i]);
    });

    // Synchronous for a Vulkan session, as in CopyStereoXrLayers
    pContext->ExecuteFlush(GpuFlushType::ExplicitFlush,
      nullptr, m_parent->Is11on12Device() || m_stereoXr->usesVulkanBinding());
  }


  HRESULT D3D11SwapChain::PresentImage(
            UINT                      SyncInterval,
      const DXGI_PRESENT_PARAMETERS*  pPresentParameters) {
    // Flush pending rendering commands before
    auto immediateContext = m_parent->GetContext();
    auto immediateContextLock = immediateContext->LockContext();

    immediateContext->EndFrame(m_latency);
    immediateContext->ExecuteFlush(GpuFlushType::ExplicitFlush,
      nullptr, m_parent->Is11on12Device());

    // Stereo fork (M2): hand both eye layers to the OpenXR runtime.
    // Placed before the WSI acquire so an occluded game window never
    // starves the XR frame loop. The game's own present below is kept
    // as-is (stereoOutput=left for XR runs).
    SubmitStereoXrFrame(immediateContext);

    // Stereo fork (M3): per-Present selection of the convergence
    // source, estimator sampling and the disparity ceiling. Runs
    // with XR off too (auto-convergence applies to the SBS path).
    UpdateStereoParams(immediateContext);

    // Native Windows, XR owns the window: the runtime presents the woven
    // image into it, the game's own present stays off. Like an occluded
    // present the frame ID is not advanced (the frame latency semaphore
    // stays consistent), but the game sees S_OK and keeps rendering.
    // xrWaitFrame paces the loop once the session runs; before that, a
    // short sleep keeps the game from spinning.
    if (m_stereoXr != nullptr && m_stereoXr->presentsToWindow()) {
      if (!m_stereoXr->isRunning()) {
#ifdef _WIN32
        ::Sleep(16);
#else
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
#endif
      }

      return S_OK;
    }

    m_presenter->setSyncInterval(SyncInterval);

    // Presentation semaphores and WSI swap chain image
    if (m_latency)
      m_latency->notifyCpuPresentBegin(m_frameId + 1u);

    PresenterSync sync;
    Rc<DxvkImage> backBuffer;

    VkResult status = m_presenter->acquireNextImage(sync, backBuffer);

    if (status != VK_SUCCESS && m_latency)
      m_latency->discardTimings();

    if (status < 0)
      return E_FAIL;

    if (status == VK_NOT_READY)
      return DXGI_STATUS_OCCLUDED;

    VkExtent2D dstSize = { backBuffer->info().extent.width, backBuffer->info().extent.height };

    VkRect2D srcRect = ComputeSrcPresentRect();
    VkRect2D dstRect = ComputeDstPresentRect(dstSize, srcRect.extent);

    // Incremental presentation is only supported with flip model presentation
    // on native, not 100% sure about the exact validation here.
    bool incrementalPresent = UseIncrementalPresent(pPresentParameters);

    bool sequential = m_desc.SwapEffect == DXGI_SWAP_EFFECT_SEQUENTIAL ||
                      m_desc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;

    if (incrementalPresent && !sequential) {
      Logger::err("D3D11: Incremental present only supported with sequential present modes.");
      return DXGI_ERROR_INVALID_CALL;
    }

    DirtyRectList dirtyRects;

    if (incrementalPresent) {
      CompositeIncrementalPresent(immediateContext, pPresentParameters);

      // Redraw everything if the HUD is active since we don't
      // keep track of the exact screen areas there. Likewise,
      // nope out if there is any scaling going on.
      if (!m_hasHud && dstRect.extent != srcRect.extent) {
        VkRect2D bounds = dstRect;
        bounds.offset.x -= srcRect.offset.x;
        bounds.offset.y -= srcRect.offset.y;

        dirtyRects = NormalizeDirtyRects(pPresentParameters, bounds);
      }
    } else {
      // Nuke incremental present image out of existence to
      // save memory, also to pick the correct source image
      m_compositionBuffer = nullptr;
      m_compositionScroll = nullptr;
    }

    m_frameId += 1;

    // Stereo mode: present both eye layers of the D3D11 back buffer.
    // Incremental present is disabled in that case, so the source is
    // always the back buffer itself and never the composition buffer.
    bool stereo = IsStereoPresent();

    // Present from CS thread so that we don't
    // have to synchronize with it first.
    DxvkImageViewKey viewInfo = { };
    viewInfo.viewType   = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.usage      = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    viewInfo.format     = backBuffer->info().format;
    viewInfo.aspects    = VK_IMAGE_ASPECT_COLOR_BIT;
    viewInfo.mipIndex   = 0u;
    viewInfo.mipCount   = 1u;
    viewInfo.layerIndex = 0u;
    viewInfo.layerCount = 1u;

    immediateContext->EmitCs([
      cDevice         = m_device,
      cBlitter        = m_blitter,
      cBackBuffer     = backBuffer->createView(viewInfo),
      cSwapImage      = GetBackBufferView(0u),
      cSwapImageR     = stereo ? GetBackBufferView(1u) : Rc<DxvkImageView>(),
      cStereoMode     = stereo ? m_stereoMode : DxvkSwapchainStereoMode::None,
      cSync           = sync,
      cPresenter      = m_presenter,
      cLatency        = m_latency,
      cColorSpace     = m_colorSpace,
      cFrameId        = m_frameId,
      cDirtyRects     = std::move(dirtyRects),
      cClearColor     = m_clearColor,
      cSrcRect        = srcRect,
      cDstRect        = dstRect
    ] (DxvkContext* ctx) {
      // Update back buffer color space as necessary
      if (cSwapImage->image()->info().colorSpace != cColorSpace) {
        DxvkImageUsageInfo usage = { };
        usage.colorSpace = cColorSpace;

        ctx->ensureImageCompatibility(cSwapImage->image(), usage);
      }

      // Blit the D3D back buffer onto the actual Vulkan
      // swap chain and render the HUD if we have one.
      auto contextObjects = ctx->beginExternalRendering();

      if (cStereoMode != DxvkSwapchainStereoMode::None) {
        cBlitter->presentStereo(contextObjects, cClearColor,
          cBackBuffer, cDstRect, cSwapImage, cSwapImageR, cSrcRect, cStereoMode);
      } else {
        cBlitter->present(contextObjects, cClearColor,
          cBackBuffer, cDstRect, cSwapImage, cSrcRect);
      }

      // Submit current command list and present
      ctx->synchronizeWsi(cSync);
      ctx->flushCommandList(nullptr, 0u);

      cDevice->presentImage(cPresenter, cLatency, cFrameId,
        cDirtyRects.size(), cDirtyRects.data(), 0u);
    });

    if (m_backBuffers.size() > 1u)
      RotateBackBuffers(immediateContext);

    immediateContext->FlushCsChunk();

    if (m_latency) {
      m_latency->notifyCpuPresentEnd(m_frameId);

      if (m_latency->needsAutoMarkers()) {
        immediateContext->EmitCs([
          cLatency = m_latency,
          cFrameId = m_frameId
        ] (DxvkContext* ctx) {
          ctx->beginLatencyTracking(cLatency, cFrameId + 1u);
        });
      }
    }

    return S_OK;
  }


  void D3D11SwapChain::RotateBackBuffers(D3D11ImmediateContext* ctx) {
    small_vector<Rc<DxvkImage>, 4> images;

    for (uint32_t i = 0; i < m_backBuffers.size(); i++)
      images.push_back(GetCommonTexture(m_backBuffers[i].ptr())->GetImage());

    ctx->EmitCs([
      cImages = std::move(images)
    ] (DxvkContext* ctx) {
      auto allocation = cImages[0]->storage();

      for (size_t i = 0u; i + 1 < cImages.size(); i++) {
        ctx->invalidateImage(cImages[i], cImages[i + 1]->storage(),
          cImages[i + 1]->info().layout);
      }

      ctx->invalidateImage(cImages[cImages.size() - 1u],
        std::move(allocation), cImages[0]->info().layout);
    });
  }


  void D3D11SwapChain::CreateFrameLatencyEvent() {
    m_frameLatencySignal = new sync::CallbackFence(m_frameId);

    if (m_desc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT)
      m_frameLatencyEvent = CreateSemaphore(nullptr, m_frameLatency, DXGI_MAX_SWAP_CHAIN_BUFFERS, nullptr);
  }


  void D3D11SwapChain::CreatePresenter() {
    PresenterDesc presenterDesc = { };
    presenterDesc.deferSurfaceCreation = m_parent->GetOptions()->deferSurfaceCreation || m_deferSurfaceForXr;

    m_presenter = new Presenter(m_device, m_frameLatencySignal, presenterDesc, [
      cAdapter  = m_device->adapter(),
      cFactory  = m_surfaceFactory
    ] (VkSurfaceKHR* surface) {
      return cFactory->CreateSurface(
        cAdapter->vki()->instance(),
        cAdapter->handle(), surface);
    });

    m_presenter->setSurfaceFormat(GetSurfaceFormat(m_desc.Format));
    m_presenter->setSurfaceExtent({ m_desc.Width, m_desc.Height });
    m_presenter->setFrameRateLimit(m_targetFrameRate, GetActualFrameLatency());

    m_latency = m_device->createLatencyTracker(m_presenter);

    Com<D3D11ReflexDevice> reflex = GetReflexDevice();
    reflex->RegisterLatencyTracker(m_latency);
  }


  void D3D11SwapChain::CreateBackBuffers() {
    // Stereo fork (M2): the runtime swapchain mirrors the back buffer,
    // drop it here and let the next Present recreate it at the new size.
    if (m_stereoXr != nullptr)
      m_stereoXr->notifyBackBufferChange();

    // Explicitly destroy current swap image before
    // creating a new one to free up resources
    m_backBuffers.clear();

    m_compositionBuffer = nullptr;
    m_compositionScroll = nullptr;

    bool sequential = m_desc.SwapEffect == DXGI_SWAP_EFFECT_SEQUENTIAL ||
                      m_desc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    uint32_t backBufferCount = sequential ? m_desc.BufferCount : 1u;

    // Create new back buffer
    D3D11_COMMON_TEXTURE_DESC desc;
    desc.Width              = std::max(m_desc.Width,  1u);
    desc.Height             = std::max(m_desc.Height, 1u);
    desc.Depth              = 1;
    desc.MipLevels          = 1;
    desc.ArraySize          = 1;
    desc.Format             = m_desc.Format;
    desc.SampleDesc         = m_desc.SampleDesc;
    desc.Usage              = D3D11_USAGE_DEFAULT;
    desc.BindFlags          = 0;
    desc.CPUAccessFlags     = 0;
    desc.MiscFlags          = 0;
    desc.TextureLayout      = D3D11_TEXTURE_LAYOUT_UNDEFINED;

    if (m_desc.BufferUsage & DXGI_USAGE_RENDER_TARGET_OUTPUT)
      desc.BindFlags |= D3D11_BIND_RENDER_TARGET;

    if (m_desc.BufferUsage & DXGI_USAGE_SHADER_INPUT)
      desc.BindFlags |= D3D11_BIND_SHADER_RESOURCE;

    if (m_desc.BufferUsage & DXGI_USAGE_UNORDERED_ACCESS)
      desc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
    
    if (m_desc.Flags & DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE)
      desc.MiscFlags |= D3D11_RESOURCE_MISC_GDI_COMPATIBLE;
    
    DXGI_USAGE dxgiUsage = DXGI_USAGE_BACK_BUFFER;

    for (uint32_t i = 0; i < backBufferCount; i++) {
      if (m_desc.SwapEffect == DXGI_SWAP_EFFECT_DISCARD
       || m_desc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD)
         dxgiUsage |= DXGI_USAGE_DISCARD_ON_PRESENT;

      m_backBuffers.push_back(new D3D11Texture2D(
        m_parent, this, &desc, dxgiUsage));

      dxgiUsage |= DXGI_USAGE_READ_ONLY;
    }

    small_vector<Rc<DxvkImage>, 4> images;

    for (uint32_t i = 0; i < backBufferCount; i++)
      images.push_back(GetCommonTexture(m_backBuffers[i].ptr())->GetImage());

    // Initialize images so that we can use them. Clearing
    // to black prevents garbled output for the first frame.
    m_parent->GetContext()->InjectCs(DxvkCsQueue::HighPriority, [
      cImages = std::move(images)
    ] (DxvkContext* ctx) {
      for (size_t i = 0; i < cImages.size(); i++) {
        ctx->setDebugName(cImages[i], str::format("Back buffer ", i).c_str());
        ctx->initImage(cImages[i], VK_IMAGE_LAYOUT_UNDEFINED);
      }
    });
  }


  void D3D11SwapChain::CreateBlitter() {
    Rc<hud::Hud> hud = hud::Hud::createHud(m_device);

    if (hud) {
      hud->addItem<hud::HudClientApiItem>("api", 1, GetApiName());

      if (m_latency)
        m_latencyHud = hud->addItem<hud::HudLatencyItem>("latency", 4);
    }

    m_hasHud = hud && !hud->empty();
    m_blitter = new DxvkSwapchainBlitter(m_device, std::move(hud));
  }


  void D3D11SwapChain::DestroyFrameLatencyEvent() {
    CloseHandle(m_frameLatencyEvent);
  }


  void D3D11SwapChain::DestroyLatencyTracker() {
    // Need to make sure the context stops using
    // the tracker for submissions
    m_parent->GetContext()->InjectCs(DxvkCsQueue::Ordered, [
      cLatency = m_latency
    ] (DxvkContext* ctx) {
      ctx->endLatencyTracking(cLatency);
    });

    Com<D3D11ReflexDevice> reflex = GetReflexDevice();
    reflex->UnregisterLatencyTracker(m_latency);
  }


  void D3D11SwapChain::SyncFrameLatency() {
    // Wait for the sync event so that we respect the maximum frame latency
    m_frameLatencySignal->wait(m_frameId - GetActualFrameLatency());

    m_frameLatencySignal->setCallback(m_frameId, [
      cFrameLatencyEvent = m_frameLatencyEvent
    ] () {
      if (cFrameLatencyEvent)
        ReleaseSemaphore(cFrameLatencyEvent, 1, nullptr);
    });
  }


  uint32_t D3D11SwapChain::GetActualFrameLatency() {
    // DXGI does not seem to implicitly synchronize waitable swap chains,
    // so in that case we should just respect the user config. For regular
    // swap chains, pick the latency from the DXGI device.
    uint32_t maxFrameLatency = DXGI_MAX_SWAP_CHAIN_BUFFERS;

    if (!(m_desc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT))
      m_dxgiDevice->GetMaximumFrameLatency(&maxFrameLatency);

    if (m_frameLatencyCap)
      maxFrameLatency = std::min(maxFrameLatency, m_frameLatencyCap);

    maxFrameLatency = std::min(maxFrameLatency, m_desc.BufferCount);
    return maxFrameLatency;
  }


  VkSurfaceFormatKHR D3D11SwapChain::GetSurfaceFormat(DXGI_FORMAT Format) {
    switch (Format) {
      default:
        Logger::warn(str::format("D3D11SwapChain: Unexpected format: ", m_desc.Format));
        [[fallthrough]];

      case DXGI_FORMAT_R8G8B8A8_UNORM:
      case DXGI_FORMAT_B8G8R8A8_UNORM:
        return { VK_FORMAT_R8G8B8A8_UNORM, m_colorSpace };

      case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
      case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return { VK_FORMAT_R8G8B8A8_SRGB, m_colorSpace };

      case DXGI_FORMAT_R10G10B10A2_UNORM:
        return { VK_FORMAT_A2B10G10R10_UNORM_PACK32, m_colorSpace };

      case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return { VK_FORMAT_R16G16B16A16_SFLOAT, m_colorSpace };
    }
  }


  Com<D3D11ReflexDevice> D3D11SwapChain::GetReflexDevice() {
    Com<ID3DLowLatencyDevice> llDevice;
    m_parent->QueryInterface(__uuidof(ID3DLowLatencyDevice), reinterpret_cast<void**>(&llDevice));

    return static_cast<D3D11ReflexDevice*>(llDevice.ptr());
  }


  VkRect2D D3D11SwapChain::ComputeSrcPresentRect() const {
    VkRect2D rect = {};
    rect.extent.width = m_desc.Width;
    rect.extent.height = m_desc.Height;
    return rect;
  }


  VkRect2D D3D11SwapChain::ComputeDstPresentRect(VkExtent2D DstSize, VkExtent2D SrcSize) const {
    VkRect2D result = {};

    switch (m_desc.Scaling) {
      default:
      case DXGI_SCALING_STRETCH: {
        result.extent = DstSize;
      } break;

      case DXGI_SCALING_NONE: {
        // TODO honour WS_EX_LAYOUTRTL
        result.extent = SrcSize;
      } break;

      case DXGI_SCALING_ASPECT_RATIO_STRETCH: {
        if (DstSize.width * SrcSize.height > SrcSize.width * DstSize.height) {
          // Destination is wider than source, offset horizontally
          result.extent.width = (SrcSize.width * DstSize.height) / SrcSize.height;
          result.extent.height = DstSize.height;
          result.offset.x = int32_t(DstSize.width - result.extent.width) / 2;
        } else if (DstSize.width * SrcSize.height < SrcSize.width * DstSize.height) {
          // Destination is taller than source, offset vertically
          result.extent.width = DstSize.width;
          result.extent.height = (SrcSize.height * DstSize.width) / SrcSize.width;
          result.offset.y = int32_t(DstSize.height - result.extent.height) / 2;
        } else {
          // Aspect ratio matches, simple stretch.
          result.extent = DstSize;
        }
      } break;
    }

    return result;
  }


  void D3D11SwapChain::CompositeIncrementalPresent(
          D3D11ImmediateContext*   pContext,
    const DXGI_PRESENT_PARAMETERS* pPresentParameters) {
    Rc<DxvkImage> backBuffer = GetCommonTexture(m_backBuffers.front().ptr())->GetImage();

    if (!m_compositionVs || !m_compositionFs)
      CreateCompositionShaders();

    pContext->ResetDirtyTracking();
    pContext->ResetCommandListState();

    if (!m_compositionBuffer) {
      // Create front buffer as a shader-readable render target
      DxvkImageCreateInfo imageInfo = backBuffer->info();
      imageInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT
                      | VK_IMAGE_USAGE_SAMPLED_BIT
                      | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                      | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
      imageInfo.stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
                       | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                       | VK_PIPELINE_STAGE_TRANSFER_BIT;
      imageInfo.access = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT
                       | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
                       | VK_ACCESS_SHADER_READ_BIT
                       | VK_ACCESS_TRANSFER_READ_BIT
                       | VK_ACCESS_TRANSFER_WRITE_BIT;
      imageInfo.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      imageInfo.debugName = "Composition";

      m_compositionBuffer = m_device->createImage(imageInfo, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

      // Create another image that we can render the scroll region to
      imageInfo.debugName = "Composition (Scroll)";
      m_compositionScroll = m_device->createImage(imageInfo, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

      // Create internal images for incremental presentation. If this is the
      // first frame to use incremental present, then we know for sure that
      // the last back buffer contains the full contents last presented, so
      // simply copy the last back buffer to it.
      pContext->EmitCs([
        cPrevImage    = GetCommonTexture(m_backBuffers.back().ptr())->GetImage(),
        cCurrImage    = m_compositionBuffer,
        cScrollImage  = m_compositionScroll
      ] (DxvkContext* ctx) {
        VkExtent3D extent = cCurrImage->info().extent;

        VkImageSubresourceLayers subresource = {};
        subresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        subresource.layerCount = 1u;

        ctx->initImage(cScrollImage, VK_IMAGE_LAYOUT_UNDEFINED);
        ctx->initImage(cCurrImage, VK_IMAGE_LAYOUT_UNDEFINED);
        ctx->copyImage(cCurrImage, subresource, VkOffset3D(),
          cPrevImage, subresource, VkOffset3D(), extent);
      });
    }

    DxvkImageViewKey renderViewInfo = {};
    renderViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    renderViewInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    renderViewInfo.format = backBuffer->info().format;
    renderViewInfo.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    renderViewInfo.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
    renderViewInfo.mipCount = 1u;
    renderViewInfo.layerCount = 1u;
    renderViewInfo.packedSwizzle = DxvkImageViewKey::packSwizzle({
      VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G,
      VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A });

    DxvkImageViewKey shaderViewInfo = renderViewInfo;
    shaderViewInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    shaderViewInfo.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    // Swapchain resolution
    VkExtent2D resolution = {
      backBuffer->info().extent.width,
      backBuffer->info().extent.height };

    // Set up all render state
    pContext->EmitCs([
      cVs = m_compositionVs,
      cFs = m_compositionFs
    ] (DxvkContext* ctx) mutable {
      ctx->beginDebugLabel(vk::makeLabel(0xc6c0dc, "DXGI incremental present"));

      ctx->bindShader<VK_SHADER_STAGE_VERTEX_BIT>(std::move(cVs));
      ctx->bindShader<VK_SHADER_STAGE_FRAGMENT_BIT>(std::move(cFs));

      DxvkInputAssemblyState iaState = {};
      iaState.setPrimitiveTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP);

      ctx->setInputAssemblyState(iaState);

      DxvkRasterizerState rsState = {};
      rsState.setPolygonMode(VK_POLYGON_MODE_FILL);
      rsState.setCullMode(VK_CULL_MODE_BACK_BIT);
      rsState.setFrontFace(VK_FRONT_FACE_COUNTER_CLOCKWISE);
      rsState.setSampleCount(VK_SAMPLE_COUNT_1_BIT);

      ctx->setRasterizerState(rsState);
    });

    // Check if we have a valid, non-empty scroll region and a non-zero
    // scroll offset. If so, we need to copy the scroll area first.
    bool scroll = false;

    if (pPresentParameters->pScrollRect && pPresentParameters->pScrollOffset) {
      scroll = pPresentParameters->pScrollRect->right > pPresentParameters->pScrollRect->left
            && pPresentParameters->pScrollRect->bottom > pPresentParameters->pScrollRect->top
            && (pPresentParameters->pScrollOffset->x || pPresentParameters->pScrollOffset->y);
    }

    if (scroll) {
      pContext->EmitCs([
        cSrcView      = m_compositionBuffer->createView(shaderViewInfo),
        cDstView      = m_compositionScroll->createView(renderViewInfo),
        cScrollRect   = *pPresentParameters->pScrollRect,
        cScrollOffset = *pPresentParameters->pScrollOffset
      ] (DxvkContext* ctx) mutable {
        DxvkAttachment attachment = {};
        attachment.view = cDstView;

        ctx->clearRenderTarget(attachment, 0u, VkClearValue(), VK_IMAGE_ASPECT_COLOR_BIT);

        DxvkRenderTargets rts = {};
        rts.color[0].view = std::move(cDstView);

        ctx->bindRenderTargets(std::move(rts), 0u);
        ctx->bindResourceImageView(VK_SHADER_STAGE_FRAGMENT_BIT, 0, std::move(cSrcView));

        DxvkViewport viewport = {};
        viewport.scissor.extent.width = uint32_t(cScrollRect.right - cScrollRect.left);
        viewport.scissor.extent.height = uint32_t(cScrollRect.bottom - cScrollRect.top);
        viewport.viewport.width = float(viewport.scissor.extent.width);
        viewport.viewport.height = float(viewport.scissor.extent.height);
        viewport.viewport.maxDepth = 1.0f;

        ctx->setViewports(1u, &viewport);

        CompositionArgs args = {};
        args.srcOffset.x = cScrollRect.left - cScrollOffset.x;
        args.srcOffset.y = cScrollRect.top - cScrollOffset.y;
        args.extent = viewport.scissor.extent;
        args.resolution = viewport.scissor.extent;

        ctx->pushData(VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(args), &args);

        VkDrawIndirectCommand draw = {};
        draw.vertexCount = 4u;
        draw.instanceCount = 1u;

        ctx->draw(1u, &draw);
      });
    }

    // Bind actual front buffer for rendering now
    pContext->EmitCs([
      cDstView    = m_compositionBuffer->createView(renderViewInfo),
      cResolution = resolution
    ] (DxvkContext* ctx) mutable {
      DxvkRenderTargets rts = {};
      rts.color[0].view = std::move(cDstView);

      ctx->bindRenderTargets(std::move(rts), 0u);

      DxvkViewport viewport = {};
      viewport.scissor.extent = cResolution;
      viewport.viewport.width = float(cResolution.width);
      viewport.viewport.height = float(cResolution.height);
      viewport.viewport.maxDepth = 1.0f;

      ctx->setViewports(1u, &viewport);
    });

    if (scroll) {
      pContext->EmitCs([
        cScrollView   = m_compositionScroll->createView(shaderViewInfo),
        cBufferView   = backBuffer->createView(shaderViewInfo),
        cScrollRect   = *pPresentParameters->pScrollRect,
        cScrollOffset = *pPresentParameters->pScrollOffset,
        cResolution   = resolution
      ] (DxvkContext* ctx) mutable {
        CompositionArgs args = {};
        args.srcOffset = { cScrollRect.left - cScrollOffset.x, cScrollRect.top - cScrollOffset.y };
        args.dstOffset = { cScrollRect.left, cScrollRect.top };
        args.extent.width = cScrollRect.right - cScrollRect.left;
        args.extent.height = cScrollRect.bottom - cScrollRect.top;
        args.resolution = cResolution;

        VkDrawIndirectCommand draw = {};
        draw.vertexCount = 4u;
        draw.instanceCount = 1u;

        ctx->bindResourceImageView(VK_SHADER_STAGE_FRAGMENT_BIT, 0, std::move(cBufferView));
        ctx->pushData(VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(args), &args);
        ctx->draw(1u, &draw);

        args.srcOffset = { 0, 0 };
        args.dstOffset = { cScrollRect.left, cScrollRect.top };
        args.extent.width = cScrollRect.right - cScrollRect.left - std::abs(cScrollOffset.x);
        args.extent.height = cScrollRect.bottom - cScrollRect.top - std::abs(cScrollOffset.y);
        args.resolution = cResolution;

        if (cScrollOffset.x > 0) {
          args.srcOffset.x += cScrollOffset.x;
          args.dstOffset.x += cScrollOffset.x;
        }

        if (cScrollOffset.y > 0) {
          args.srcOffset.y += cScrollOffset.y;
          args.dstOffset.y += cScrollOffset.y;
        }

        ctx->bindResourceImageView(VK_SHADER_STAGE_FRAGMENT_BIT, 0, std::move(cScrollView));
        ctx->pushData(VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(args), &args);
        ctx->draw(1u, &draw);
      });
    }

    // Apply all the actual dirty rects
    if (pPresentParameters->DirtyRectsCount) {
      pContext->EmitCs([
        cSrcView = backBuffer->createView(shaderViewInfo)
      ] (DxvkContext* ctx) mutable {
        ctx->bindResourceImageView(VK_SHADER_STAGE_FRAGMENT_BIT, 0, std::move(cSrcView));
      });

      for (uint32_t i = 0u; i < pPresentParameters->DirtyRectsCount; i++) {
        RECT rect = pPresentParameters->pDirtyRects[i];

        if (rect.right > rect.left && rect.bottom > rect.top) {
          pContext->EmitCs([
            cRect       = rect,
            cResolution = resolution
          ] (DxvkContext* ctx) mutable {
            VkDrawIndirectCommand draw = {};
            draw.vertexCount = 4u;
            draw.instanceCount = 1u;

            CompositionArgs args = {};
            args.srcOffset.x = cRect.left;
            args.srcOffset.y = cRect.top;
            args.dstOffset.x = cRect.left;
            args.dstOffset.y = cRect.top;
            args.extent.width = cRect.right - cRect.left;
            args.extent.height = cRect.bottom - cRect.top;
            args.resolution = cResolution;

            ctx->pushData(VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(args), &args);
            ctx->draw(1u, &draw);
          });
        }
      }
    }

    // Write composition image back to last back buffer, apparently
    // this is supposed to be fully preserved across frames.
    pContext->EmitCs([
      cComposition = m_compositionBuffer,
      cBackBuffer  = GetCommonTexture(m_backBuffers.back().ptr())->GetImage()
    ] (DxvkContext* ctx) {
      VkImageSubresourceLayers subresource = {};
      subresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      subresource.layerCount = 1u;

      ctx->copyImage(cBackBuffer, subresource, VkOffset3D(),
        cComposition, subresource, VkOffset3D(),
        cComposition->mipLevelExtent(0u));

      ctx->endDebugLabel();
    });

    pContext->RestoreCommandListState();
  }



  bool D3D11SwapChain::UseIncrementalPresent(
    const DXGI_PRESENT_PARAMETERS* pPresentParameters) const {
    if (!pPresentParameters)
      return false;

    // Stereo presentation always redraws both eyes in full. The
    // composition buffer is a single-layer image and the dirty
    // rect bookkeeping knows nothing about eyes.
    if (IsStereoPresent())
      return false;

    if (pPresentParameters->DirtyRectsCount) {
      bool hasFullRect = false;

      RECT fullRect = {};
      fullRect.right = m_desc.Width;
      fullRect.bottom = m_desc.Height;

      for (uint32_t i = 0u; i < pPresentParameters->DirtyRectsCount; i++) {
        const auto& rect = pPresentParameters->pDirtyRects[i];

        hasFullRect = hasFullRect || (rect.left <= fullRect.left && rect.top <= fullRect.top
          && rect.right >= fullRect.right && rect.bottom >= fullRect.bottom);
      }

      if (!hasFullRect)
        return true;
    }

    if (pPresentParameters->pScrollRect && pPresentParameters->pScrollOffset) {
      const auto& rect = *pPresentParameters->pScrollRect;
      const auto& offset = *pPresentParameters->pScrollOffset;

      if (rect.left < rect.right && rect.top < rect.bottom && (offset.x || offset.y))
        return true;
    }

    return false;
  }


  void D3D11SwapChain::CreateCompositionShaders() {
    const std::array<DxvkBindingInfo, 1> fsBindings = {{
      { 0u, 0u, 0u, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1u, VK_IMAGE_VIEW_TYPE_2D, VK_ACCESS_SHADER_READ_BIT },
    }};

    DxvkSpirvShaderCreateInfo vsInfo = { };
    vsInfo.localPushData = DxvkPushDataBlock(0, sizeof(CompositionArgs), sizeof(uint32_t), 0u);
    vsInfo.debugName = "DXGI_VS";
    m_compositionVs = new DxvkSpirvShader(vsInfo, d3d11_composition_vert);

    DxvkSpirvShaderCreateInfo fsInfo = { };
    fsInfo.bindingCount = fsBindings.size();
    fsInfo.bindings = fsBindings.data();
    fsInfo.debugName = "DXGI_FS";
    m_compositionFs = new DxvkSpirvShader(fsInfo, d3d11_composition_frag);
  }


  D3D11SwapChain::DirtyRectList D3D11SwapChain::NormalizeDirtyRects(const DXGI_PRESENT_PARAMETERS* pPresentParameters, VkRect2D Bounds) const {
    DirtyRectList result;

    if (pPresentParameters->pScrollRect && pPresentParameters->pScrollOffset
     && (pPresentParameters->pScrollOffset->x || pPresentParameters->pScrollOffset->y))
      AddDirtyRect(result, *pPresentParameters->pScrollRect, Bounds);

    for (uint32_t i = 0u; i < pPresentParameters->DirtyRectsCount; i++)
      AddDirtyRect(result, pPresentParameters->pDirtyRects[i], Bounds);

    return result;
  }


  void D3D11SwapChain::AddDirtyRect(DirtyRectList& List, RECT Rect, VkRect2D Bounds) const {
    // Clamp rect to screen area, and ignore if the result is empty
    Rect.left = std::max<int32_t>(Rect.left + Bounds.offset.x, 0);
    Rect.top = std::max<int32_t>(Rect.top + Bounds.offset.y, 0);
    Rect.right = std::min<int32_t>(Rect.right + Bounds.offset.x, Bounds.extent.width);
    Rect.bottom = std::min<int32_t>(Rect.bottom + Bounds.offset.y, Bounds.extent.height);

    if (Rect.left >= Rect.right || Rect.top >= Rect.bottom)
      return;

    // Scan existing list and remove any rects that overlap,
    // merging the overlapping rectangles into the new rect.
    auto iter = List.begin();

    while (iter != List.end()) {
      RECT next = {};
      next.left = iter->offset.x;
      next.right = iter->offset.x + iter->extent.width;
      next.top = iter->offset.y;
      next.bottom = iter->offset.y + iter->extent.height;

      bool overlap = next.left < Rect.right && Rect.left < next.right
                  && next.top < Rect.bottom && Rect.top < next.bottom;

      if (overlap) {
        iter = List.erase(iter);

        Rect.left = std::min(Rect.left, next.left);
        Rect.top = std::min(Rect.top, next.top);
        Rect.right = std::max(Rect.right, next.right);
        Rect.bottom = std::max(Rect.bottom, next.bottom);
      } else {
        iter++;
      }
    }

    // No more overlapping rectangles in list, add new one.
    auto& vkRect = List.emplace_back();
    vkRect.offset.x = Rect.left;
    vkRect.offset.y = Rect.top;
    vkRect.extent.width = Rect.right - Rect.left;
    vkRect.extent.height = Rect.bottom - Rect.top;
  }


  std::string D3D11SwapChain::GetApiName() const {
    Com<IDXGIDXVKDevice> device;
    m_parent->QueryInterface(__uuidof(IDXGIDXVKDevice), reinterpret_cast<void**>(&device));

    uint32_t apiVersion = device->GetAPIVersion();
    uint32_t featureLevel = m_parent->GetFeatureLevel();

    uint32_t flHi = (featureLevel >> 12);
    uint32_t flLo = (featureLevel >> 8) & 0x7;

    bool is11On12 = m_parent->Is11on12Device();

    return str::format("D3D", apiVersion, (is11On12 ? "On12" : ""), " FL", flHi, "_", flLo);
  }

}
