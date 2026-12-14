#pragma once

#include <array>
#include <functional>
#include <string>
#include <vector>

#include "dxvk_device.h"
#include "dxvk_image.h"
#include "dxvk_openxr_types.h"
#include "dxvk_stereo_xr_overlay.h"

#include "../util/util_time.h"

namespace dxvk {

  /**
   * \brief Absolute path of the active OpenXR runtime's library
   *
   * Native Windows (no wineopenxr): XR_RUNTIME_JSON, then the per-user
   * and machine ActiveRuntime value, as the OpenXR loader resolves it.
   * \returns The library path, empty if no runtime is registered
   */
  std::string stereoXrFindRuntimeLibrary();

  /**
   * \brief Negotiates the loader interface with a runtime module
   * \returns The runtime's xrGetInstanceProcAddr, or \c nullptr
   */
  PFN_xrGetInstanceProcAddr stereoXrNegotiate(HMODULE module, XrResult* result);

  /**
   * \brief Resolves a runtime swap chain image to its DXVK image
   *
   * wineopenxr hands back \c ID3D11Texture2D objects that it created
   * on our own device through IDXGIVkInteropDevice1::CreateTexture2DFromVkImage.
   * Only the D3D11 layer knows how to get the \c DxvkImage out of one
   * (GetCommonTexture), so the owner supplies the lookup.
   */
  using DxvkStereoXrImageResolver = std::function<Rc<DxvkImage> (ID3D11Texture2D*)>;

  /**
   * \brief How the eye layers get into the runtime image
   *
   * Decided once per runtime swapchain from the back buffer format and
   * the formats the runtime offers (DxvkStereoXr::createSwapchain). The
   * format declared to the runtime is the encoding it assumes for the
   * bytes, so the transfer has to agree with the declaration.
   */
  enum class DxvkStereoXrTransfer : uint32_t {
    /// Raw copyImage, layer by layer. Only between formats of the same
    /// texel layout (UNORM/SRGB siblings): the bytes pass through and
    /// the declared format alone decides how the runtime reads them.
    Copy = 0,
    /// Full-screen draw through the swap chain blitter into a per-layer
    /// render target view of the runtime image: the shader decodes the
    /// game's display-encoded source and the sRGB attachment re-encodes
    /// it on write (DxvkSwapchainBlitter::blitLayer).
    Blit = 1,
  };

  /**
   * \brief Copies the two eye layers into a runtime image
   *
   * Invoked once per frame between xrWaitSwapchainImage and
   * xrReleaseSwapchainImage. The callee records the copy or blit on
   * the immediate context and flushes it, so that the submission is
   * on its way to the Vulkan queue before the release drains it.
   * \param [in] dstImage Acquired runtime image (two layers)
   * \param [in] srcImage Back buffer (two layers, or one to broadcast)
   * \param [in] transfer Transfer the runtime swapchain was created for
   */
  using DxvkStereoXrCopyProc = std::function<void (
    const Rc<DxvkImage>&  dstImage,
    const Rc<DxvkImage>&  srcImage,
    DxvkStereoXrTransfer  transfer)>;

  /**
   * \brief Per-eye shift parameters derived from the located views
   *
   * M2-DESIGN §3: the asymmetric frustum the runtime reports per eye
   * is exactly the clip-space shift \c x += sep * (w - conv) the fork
   * applies, so both numbers can be read off \c xrLocateViews. The
   * separation is unit-free; the convergence is the viewer's distance
   * from the display plane in metres and still has to be scaled to the
   * game's units by the owner.
   */
  struct DxvkStereoXrParams {
    /// False until the first successful derivation, and again
    /// once the session stopped or the object failed.
    bool  valid = false;
    /// Clip-space shift per unit of w for the left eye (view 0).
    /// Negative: the display centre lies to the right of this eye.
    float sepL = 0.0f;
    /// Clip-space shift per unit of w for the right eye (view 1)
    float sepR = 0.0f;
    /// Vertical clip-space shift per unit of w, the same for both eyes:
    /// the viewer's height over the display (or window) centre in
    /// half-heights. Positive: the viewer is above the centre. Zero
    /// when the pan is removed.
    float sepY = 0.0f;
    /// Distance from the eye centroid to the display plane, in metres
    float convergenceMeters = 0.0f;
    /// XR_DXR_stereo_comfort: the runtime reported a comfort zone this
    /// frame and the half-width the shift was derived over is known
    bool  comfortValid = false;
    /// Largest separation gain that keeps content at infinity inside the
    /// zone's behind bound (inf when the bound is unbounded)
    float comfortGainCap = 0.0f;
    /// The zone as fractions of the image width (the ceiling's units);
    /// behind may be inf
    float comfortBudgetFront  = 0.0f;
    float comfortBudgetBehind = 0.0f;
    float comfortViewerMeters = 0.0f;
  };

  /**
   * \brief Stereo fork: OpenXR client for the two-layer back buffer
   *
   * Milestone M2a (the stereo design notes §2, §4 steps 1+2). Turns the
   * D3D11 swap chain into an OpenXR application: it bootstraps a session
   * on wineopenxr via the loader negotiation entry point, creates one
   * \c arraySize=2 swapchain the size of the back buffer, and submits both
   * back buffer layers as a stereo projection layer every frame.
   *
   * One instance per D3D11 swap chain. Everything runs on the thread that
   * calls Present, under the immediate context lock, like hello_xr's
   * frame loop; see D3D11SwapChain::SubmitStereoXrFrame for the
   * re-entrancy notes. Any failure disables the object permanently
   * (\ref isFailed) and the swap chain keeps its normal stereo present.
   */
  class DxvkStereoXr : public RcObject {

  public:

    /**
     * \param [in] pD3D11Device Device the session binds to
     * \param [in] resolver Runtime image -> DxvkImage lookup
     * \param [in] rawViews Enable XR_DXR_view_rig (its raw result
     *    channel: the display processor's tracked eyes in display space
     *    plus the window's canvas) and XR_DXR_display_info when the
     *    runtime offers them, so the shift is derived from tracked eyes
     *    (d3d11.stereoXrRawViews). False enables neither: legacy
     *    render-ready rig and the fov derivation.
     */
    DxvkStereoXr(
            ID3D11Device*               pD3D11Device,
            DxvkStereoXrImageResolver   resolver,
            bool                        rawViews = true,
            bool                        keepPan  = true);

    ~DxvkStereoXr();

    /**
     * \brief Sets the application window
     *
     * When the runtime offers XR_DXR_win32_window_binding, the session
     * binds to this window, so the woven image lands on the game window
     * instead of a runtime-owned one. Call before the first submitFrame.
     * \param [in] window The game window
     * \param [in] ownWindow Bind the game window itself; the caller then
     *    creates no swap chain on it while \ref presentsToWindow holds.
     *    False binds a click-through overlay over it instead.
     */
    void setWindow(HWND window, bool ownWindow) {
      m_window    = window;
      m_ownWindow = ownWindow;

      // Started now, collected at session creation (DxvkStereoXrOverlay::start)
      if (window && !ownWindow)
        m_overlay.start(window);
    }

    /**
     * \brief Checks whether the runtime presents into the game window
     *
     * True from instance creation on while the session is bound to the
     * game window itself and XR has not failed. The game's own present
     * must then stay off the window.
     */
    /**
     * \brief Requests a Vulkan session on DXVK's own device
     *
     * Native Windows only (no wineopenxr): the session binds the device's
     * VkInstance/VkDevice/graphics queue through XR_KHR_vulkan_enable, if
     * the runtime offers it. Call before the first submitFrame.
     */
    void setVulkanDevice(const Rc<DxvkDevice>& device) {
      m_vkDevice = device;
    }

    /**
     * \brief Checks whether the session uses the Vulkan binding
     *
     * The runtime then submits on DXVK's graphics queue: the layer copy
     * must be on the queue (synchronous flush) before the image is
     * released.
     */
    /**
     * \brief Sizes the runtime swapchain from the display's view scale
     *
     * True: canvas x recommendedViewScale (the runtime's canvas once views
     * are located, the display's pixel size before), capped at the back
     * buffer; the layers are blitted down into it. False: back-buffer size.
     */
    /**
     * rief Put a native Windows runtime in IPC mode
     *
     * Sets XRT_FORCE_MODE=ipc in the process environment just before the
     * runtime DLL loads (its static CRT copies the environment then),
     * unless the variable is already set. Ignored under wineopenxr.
     */
    void setForceIpc(bool enabled) {
      m_forceIpc = enabled;
    }

    /**
     * \brief Comfort zone to request (XR_DXR_stereo_comfort)
     *
     * "percival", "shibata", "runtime" or a number of diopters. Anything
     * else asks for the runtime's configured zone.
     */
    void setComfortZone(const std::string& zone);

    void setViewScale(bool enabled) {
      m_viewScaleEnabled = enabled;
    }

    bool usesVulkanBinding() const {
      return m_vulkanBinding;
    }

    bool presentsToWindow() const {
      return m_ownWindow && m_windowBindingEnabled && !m_failed;
    }

    /**
     * \brief Checks whether the session runs (xrWaitFrame paces Present)
     */
    bool isRunning() const {
      return m_sessionRunning;
    }

    /**
     * \brief Checks whether XR submission is permanently disabled
     * \returns \c true after any error or session loss
     */
    bool isFailed() const {
      return m_failed;
    }

    /**
     * \brief Notifies about back buffer recreation
     *
     * Destroys the runtime swapchain. It is recreated with the
     * new size and format on the next \ref submitFrame.
     */
    void notifyBackBufferChange();

    /**
     * \brief Runs one iteration of the OpenXR frame loop
     *
     * Lazily initializes instance, session and swapchain, pumps the
     * event queue, and when the session is running waits for the
     * frame, locates the views, copies or blits the back buffer
     * layers into the acquired runtime image and ends the frame with one
     * projection layer (or none if the runtime does not want a frame).
     * \param [in] backBuffer The current D3D11 back buffer image
     * \param [in] backBufferFormat DXGI format of the back buffer
     * \param [in] copyProc Callback performing the layer copy
     */
    void submitFrame(
      const Rc<DxvkImage>&              backBuffer,
            DXGI_FORMAT                 backBufferFormat,
      const DxvkStereoXrCopyProc&       copyProc);

    /**
     * \brief Retrieves the shift parameters of the last located views
     *
     * Updated by \ref submitFrame after each successful
     * \c xrLocateViews (M2 step 3), unsmoothed. The owner is expected
     * to apply them to the draws of the following frame.
     * \returns Current parameters, \c valid false if there are none
     */
    DxvkStereoXrParams getStereoParams() const {
      return m_params;
    }

    /**
     * \brief Shows a flat picture in 2D, or goes back to 3D
     *
     * Automatic 2D (d3d11.stereoAuto2D): while the eyes show one flat
     * picture the owner asks for 2D. With XR_DXR_display_info enabled
     * the display is switched through xrRequestDisplayModeDXR; either
     * way both views then submit the left eye (array layer 0), so a
     * flat picture placed at a depth stays sharp. Without the request
     * entry point (the extension is off, or a thunk does not forward
     * it) only the views change.
     * \param [in] flat \c true for 2D, \c false for 3D
     * \returns \c true when the session is in that state now; \c false
     *    when the request failed (retry on a later probe) or there is no
     *    running session
     */
    bool setFlat2D(bool flat);

    /**
     * \brief Whether the flat (2D) state is in effect
     *
     * Back to \c false whenever the session is recreated.
     */
    bool isFlat2D() const {
      return m_flat2D;
    }

  private:

    /// Holds DXVK's submission queue while an XR call may submit on it
    /// (Vulkan binding only; a no-op otherwise)
    class VulkanQueueLock {
    public:
      explicit VulkanQueueLock(DxvkStereoXr* xr);
      ~VulkanQueueLock();
    private:
      DxvkDevice* m_device;
    };

    bool importVulkanSwapchainImages(
            uint32_t                    imageCount,
            VkFormat                    format,
            VkExtent3D                  extent);

    static DXGI_FORMAT dxgiFromVkFormat(VkFormat format);

    static VkFormat vkFromDxgiFormat(DXGI_FORMAT format);

    struct Functions {
      PFN_xrGetInstanceProcAddr             xrGetInstanceProcAddr             = nullptr;
      PFN_xrCreateInstance                  xrCreateInstance                  = nullptr;
      PFN_xrDestroyInstance                 xrDestroyInstance                 = nullptr;
      PFN_xrGetInstanceProperties           xrGetInstanceProperties           = nullptr;
      PFN_xrPollEvent                       xrPollEvent                       = nullptr;
      PFN_xrResultToString                  xrResultToString                  = nullptr;
      PFN_xrGetSystem                       xrGetSystem                       = nullptr;
      PFN_xrEnumerateInstanceExtensionProperties xrEnumerateInstanceExtensionProperties = nullptr;
      PFN_xrGetSystemProperties             xrGetSystemProperties             = nullptr;
      PFN_xrGetD3D11GraphicsRequirementsKHR xrGetD3D11GraphicsRequirementsKHR = nullptr;
      PFN_xrGetVulkanGraphicsRequirementsKHR xrGetVulkanGraphicsRequirementsKHR = nullptr;
      PFN_xrGetVulkanGraphicsDeviceKHR      xrGetVulkanGraphicsDeviceKHR      = nullptr;
      PFN_xrCreateSession                   xrCreateSession                   = nullptr;
      PFN_xrDestroySession                  xrDestroySession                  = nullptr;
      PFN_xrBeginSession                    xrBeginSession                    = nullptr;
      PFN_xrEndSession                      xrEndSession                      = nullptr;
      PFN_xrCreateReferenceSpace            xrCreateReferenceSpace            = nullptr;
      PFN_xrDestroySpace                    xrDestroySpace                    = nullptr;
      PFN_xrEnumerateSwapchainFormats       xrEnumerateSwapchainFormats       = nullptr;
      PFN_xrCreateSwapchain                 xrCreateSwapchain                 = nullptr;
      PFN_xrDestroySwapchain                xrDestroySwapchain                = nullptr;
      PFN_xrEnumerateSwapchainImages        xrEnumerateSwapchainImages        = nullptr;
      PFN_xrAcquireSwapchainImage           xrAcquireSwapchainImage           = nullptr;
      PFN_xrWaitSwapchainImage              xrWaitSwapchainImage              = nullptr;
      PFN_xrReleaseSwapchainImage           xrReleaseSwapchainImage           = nullptr;
      PFN_xrWaitFrame                       xrWaitFrame                       = nullptr;
      PFN_xrBeginFrame                      xrBeginFrame                      = nullptr;
      PFN_xrEndFrame                        xrEndFrame                        = nullptr;
      PFN_xrLocateViews                     xrLocateViews                     = nullptr;
    };

    ID3D11Device*                 m_d3d11Device = nullptr;
    DxvkStereoXrImageResolver     m_resolver;

    HMODULE                       m_module      = nullptr;
    HWND                          m_window      = nullptr;
    Rc<DxvkDevice>                m_vkDevice;
    bool                          m_vulkanBinding = false;
    bool                          m_viaWineOpenXr = false;
    bool                          m_ownWindow   = false;
    DxvkStereoXrOverlay           m_overlay;
    bool                          m_windowBindingEnabled = false;
    Functions                     m_xr;

    XrInstance                    m_instance    = XR_NULL_HANDLE;
    XrSystemId                    m_systemId    = XR_NULL_SYSTEM_ID;
    XrSession                     m_session     = XR_NULL_HANDLE;
    XrSpace                       m_space       = XR_NULL_HANDLE;
    XrSwapchain                   m_swapchain   = XR_NULL_HANDLE;

    XrSessionState                m_sessionState    = XR_SESSION_STATE_UNKNOWN;
    bool                          m_sessionRunning  = false;
    bool                          m_failed          = false;

    // XR_DXR_display_info (M2 step 3b). m_rawViewsRequested is the
    // option; m_displayInfoEnabled whether the extension actually got
    // enabled on the instance (runtime offers it + option on), which is
    // what decides RAW vs render-ready views; m_displayInfoValid whether
    // xrGetSystemProperties delivered a usable physical width. The raw
    // derivation needs all three (updateStereoParams).
    bool                          m_rawViewsRequested  = true;
    bool                          m_keepPan            = true;
    bool                          m_displayInfoEnabled = false;
    bool                          m_displayInfoValid   = false;
    XrDisplayInfoDXR              m_displayInfo        = { };

    // Per-locate tracking state, chained on XrViewState while the
    // extension is enabled (log only; the eyes are valid either way).
    XrViewEyeTrackingStateDXR     m_eyeTrackingState   = { };

    // XR_DXR_view_rig: whether the extension got enabled on the instance
    // (runtime offers it + raw views requested), and its raw RESULT
    // struct, chained behind the tracking state on every locate. Only
    // the result channel is used - the fork declares no rig - and it is
    // the primary source of the shift parameters (updateStereoParams).
    bool                          m_viewRigEnabled     = false;
    XrViewDisplayRawDXR           m_viewRaw            = { };
    bool                          m_comfortEnabled     = false;
    XrStereoComfortDXR            m_comfort            = { };

    // Automatic 2D (setFlat2D). The request entry point is optional: it
    // is only looked up with display_info enabled, and a missing one
    // leaves the view switch alone.
    PFN_xrRequestDisplayModeDXR   m_xrRequestDisplayMode = nullptr;
    bool                          m_flat2D             = false;
    bool                          m_warnedNoModeRequest = false;
    bool                          m_warnedModeRequest  = false;

    VkExtent2D                    m_swapchainExtent = { 0u, 0u };
    bool                          m_viewScaleEnabled = true;
    bool                          m_forceIpc = true;
    XrStereoComfortRequestDXR     m_comfortRequest = { };

    /// Size the runtime swapchain should have for this back buffer
    VkExtent2D targetSwapchainExtent(const Rc<DxvkImage>& backBuffer) const;
    int64_t                       m_swapchainFormat = 0;

    // How the layers reach the current runtime swapchain and whether
    // the format declared for it is an sRGB one (createSwapchain).
    DxvkStereoXrTransfer          m_swapchainTransfer     = DxvkStereoXrTransfer::Copy;
    bool                          m_swapchainDeclaredSrgb = false;

    std::vector<ID3D11Texture2D*> m_textures;
    std::vector<Rc<DxvkImage>>    m_images;

    // Index of the acquired runtime image whose wait has
    // not completed yet, or ~0u if nothing is acquired.
    uint32_t                      m_acquiredIndex   = ~0u;

    // Views located for the current frame: echoed back in the
    // projection layer and the source of m_params (M2 step 3).
    std::array<XrView, 2>         m_views = { };

    DxvkStereoXrParams            m_params = { };

    // Where the shift parameters came from, in order of preference;
    // see updateStereoParams.
    enum class ParamSource : uint32_t {
      Fov    = 0,   ///< legacy render-ready rig, read off the fov
      RawX   = 1,   ///< RAW located eyes over the display half-width
      RawFov = 2,   ///< RAW located eyes, read off the window's own fov
      RawRig = 3,   ///< view_rig raw channel: DP eyes over the canvas
    };

    // Rate limiting for the derived-parameter log line: whether
    // one was written for the current session, the convergence
    // it reported, which source produced it and when;
    // see updateStereoParams.
    bool                              m_loggedParams          = false;
    ParamSource                       m_loggedSource          = ParamSource::Fov;
    float                             m_loggedConvergence     = 0.0f;
    float                             m_loggedSepL            = 0.0f;
    float                             m_loggedSepR            = 0.0f;
    high_resolution_clock::time_point m_loggedConvergenceTime = { };

    // XR frame rate, logged every StereoXrRateLogInterval while running
    high_resolution_clock::time_point m_rateWindowStart = { };
    uint32_t                      m_rateFrames    = 0u;
    uint32_t                      m_rateSubmitted = 0u;

    XrEventDataBuffer             m_eventBuffer = { };

    bool                          m_warnedFormatMismatch = false;
    bool                          m_warnedFormatFallback = false;
    bool                          m_warnedInvalidViews   = false;
    bool                          m_warnedWaitTimeout    = false;
    bool                          m_warnedDegenerateFov  = false;
    bool                          m_warnedRawFallback    = false;
    bool                          m_warnedRawUntracked   = false;
    bool                          m_warnedRawRigFallback = false;
    bool                          m_warnedCoincidentEyes = false;
    bool                          m_standingEyes         = false;
    bool                          m_warnedRawRigDropped  = false;

    bool initInstance();

    bool runtimeOffersExtension(
      const char*                       name);

    void queryDisplayInfo();

    /**
     * \brief One candidate runtime swapchain format
     *
     * Produced by planSwapchainFormats in order of preference,
     * tried by createSwapchain until one validates.
     */
    struct SwapchainPlan {
      /// DXGI format to declare to the runtime
      int64_t               format = 0;
      /// How the layers get there
      DxvkStereoXrTransfer  transfer = DxvkStereoXrTransfer::Copy;
      /// Whether the declared format is an sRGB one, i.e. the runtime
      /// reads the display-encoded bytes as what they are
      bool                  declaredSrgb = false;
      /// Why this plan is a compromise, or null for an intended path
      const char*           fallbackReason = nullptr;
    };

    bool createSwapchain(
      const Rc<DxvkImage>&              backBuffer,
            DXGI_FORMAT                 backBufferFormat);

    std::vector<SwapchainPlan> planSwapchainFormats(
            DXGI_FORMAT                 backBufferFormat,
      const std::vector<int64_t>&       offeredFormats) const;

    bool createRuntimeSwapchain(
      const Rc<DxvkImage>&              backBuffer,
      const SwapchainPlan&              plan);

    bool validateTransfer(
      const Rc<DxvkImage>&              backBuffer,
      const SwapchainPlan&              plan,
            std::string&                why) const;

    void destroySwapchain();

    void pollEvents();

    void handleSessionStateChanged(
      const XrEventDataSessionStateChanged& event);

    void updateStereoParams();

    void invalidateStereoParams();

    bool renderLayer(
            XrTime                      displayTime,
      const Rc<DxvkImage>&              backBuffer,
      const DxvkStereoXrCopyProc&       copyProc,
            XrCompositionLayerProjection& layer,
            std::array<XrCompositionLayerProjectionView, 2>& projectionViews);

    void teardown();

    void fail(
      const char*                       call,
            XrResult                    result);

    std::string resultString(
            XrResult                    result) const;

    template<typename Fn>
    bool loadFunction(
      const char*                       name,
            Fn&                         fn);

    static const char* sessionStateName(
            XrSessionState              state);

    static const char* paramSourceName(
            ParamSource                 source);

    static bool formatsCopyCompatible(
            VkFormat                    a,
            VkFormat                    b);

    static DXGI_FORMAT formatFamily(
            DXGI_FORMAT                 format);

    static DXGI_FORMAT srgbSibling(
            DXGI_FORMAT                 format);

    static bool isFloatFormat(
            DXGI_FORMAT                 format);

    static const char* transferName(
            DxvkStereoXrTransfer        transfer);

  };

}
