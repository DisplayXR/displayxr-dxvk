#pragma once

#include <string>

#include "../util/config/config.h"

#include "../dxgi/dxgi_options.h"

#include "../dxvk/dxvk_device.h"

#include "d3d11_include.h"

namespace dxvk {

  /**
   * \brief Stereo per-eye replay of geometry passes
   *
   * See D3D11Options::stereoReplayGeometry.
   */
  enum class D3D11StereoReplayGeometry : uint32_t {
    None    = 0, ///< Geometry passes render through multiview
    TessGs  = 1, ///< Passes with a hull, domain or geometry shader
    All     = 2, ///< Every geometry pass, no multiview at all
  };

  struct D3D11Options {
    D3D11Options(const Config& config);

    /// Force thread-group shared memory accesses to be volatile
    ///
    /// Workaround for compute shaders that read and
    /// write from the same shared memory location
    /// without explicit synchronization.
    bool forceComputeLdsBarriers = false;

    /// Force UAV synchronization insided compute shaders
    ///
    /// Workaround for compute shaders that access overlapping
    /// memory regions within a UAV without proper workgroup
    /// synchroniation. Will have a negative performance impact.
    bool forceComputeUavBarriers = false;

    /// Use relaxed memory barriers
    ///
    /// May improve performance in some games,
    /// but might also cause rendering issues.
    bool relaxedBarriers = false;

    /// Ignore graphics barriers
    ///
    /// May improve performance in some games,
    /// but might also cause rendering issues.
    bool relaxedGraphicsBarriers = false;

    /// Maximum tessellation factor.
    ///
    /// Limits tessellation factors in tessellation
    /// control shaders. Values from 8 to 64 are
    /// supported, other values will be ignored.
    int32_t maxTessFactor = 0;

    /// Anisotropic filter override
    ///
    /// Enforces anisotropic filtering with the
    /// given anisotropy value for all samplers.
    int32_t samplerAnisotropy = -1;

    /// Mipmap LOD bias
    ///
    /// Enforces the given LOD bias for all samplers.
    float samplerLodBias = 0.0f;

    /// Clamps negative LOD bias
    bool clampNegativeLodBias = false;

    /// Override maximum frame latency if the app specifies
    /// a higher value. May help with frame timing issues.
    int32_t maxFrameLatency = 0;

    /// Defer surface creation until first present call. This
    /// fixes issues with games that create multiple swap chains
    /// for a single window that may interfere with each other.
    bool deferSurfaceCreation = false;

    /// Enables sample rate shading by interpolating fragment shader
    /// inputs at the sample location rather than pixel center,
    /// unless otherwise specified by the application.
    bool forceSampleRateShading = false;

    /// Forces the sample count of all textures to be 1, and
    /// performs the required shader and resolve fixups.
    bool disableMsaa = false;

    /// Stereo mode (fork): render geometry passes from two eye
    /// positions via multiview and compose the result at present.
    /// Env: DXVK_STEREO=1 overrides d3d11.stereo.
    bool stereo = false;

    /// Per-eye clip-space shift per unit of view depth (w).
    /// Classic automatic-stereo: x += sep * (w - convergence),
    /// with sep = -stereoSeparation for the left eye and
    /// +stereoSeparation for the right eye.
    float stereoSeparation = 0.02f;

    /// Convergence distance in view-space (w) units: geometry at
    /// this depth has zero disparity and sits on the screen plane.
    /// M3 (the stereo design notes §0): 0 = unset. A value
    /// > 0 is semantic knowledge and wins over the depth-driven
    /// estimator; unset lets the estimator run, with
    /// stereoAutoConvFallback as the last resort.
    float stereoConvergence = 0.0f;

    /// How the two eyes reach the swap chain: sbs (left|right halves),
    /// left, right (single eye, for A/B), anaglyph (debug).
    std::string stereoOutput = "sbs";

    /// Bisection knobs (bring-up): each disables one stereo mechanism
    /// while keeping the rest. stereoShift = the per-eye clip-space
    /// shift; stereoReplay = per-eye replay of screen-space draws and
    /// dispatches; stereoMultiview = rendering both layers of stereo
    /// targets (off = only layer 0 is ever rendered).
    bool stereoShift     = true;
    bool stereoReplay    = true;
    bool stereoMultiview = true;
    /// False = never merge consecutive draws into one multi-draw command
    bool stereoMultiDraw = true;

    /// Which dispatches run once per eye. False (d3d11.stereoReplayDispatch
    /// = all, the default): every dispatch that reads or writes a stereo-tagged
    /// texture. True (= writes): only dispatches with a stereo texture
    /// UAV bound; a dispatch that reads stereo textures but writes only mono
    /// resources runs once on the left eye, as the D3D12 fork does. Its
    /// output is mono either way: replayed, the right eye overwrote the left
    /// one, and buffer accumulators (histograms, counters) ran twice.
    bool stereoReplayDispatchWritesOnly = false;

    /// d3d11.stereoReplayDispatch = textures: like all, except that a dispatch
    /// which reads stereo textures and writes ONLY buffers runs once, on the
    /// left eye. Such a dispatch is a simulation or a list builder (GPU
    /// particles, culling): replayed, its counters and append buffers advance
    /// twice per frame. A dispatch that writes a mono texture is still replayed.
    bool stereoReplayDispatchSkipBufferOnly = false;

    /// d3d11.stereoEyeBufferDispatch = "n,n": a dispatch that reads per-eye
    /// textures and writes exactly n buffers (no texture, no counter) is a
    /// per-eye list builder. It runs once per eye, the right eye writing to
    /// a twin of each buffer, and every per-eye replay that reads one of
    /// those buffers gets the twin for the right eye. Empty = off.
    std::string stereoEyeBufferDispatch;

    /// d3d11.stereoArrayTextures: a screen-shaped Texture2D array that compute
    /// writes (per-light screen-space shadow masks) gets a second set of
    /// slices for the right eye, and small screen-shaped compute textures
    /// (per-tile data) become per-eye too.
    bool stereoArrayTextures = false;

    /// d3d11.sbsUiSplit: for a game that draws its own side-by-side eye
    /// pair into the back buffer (an engine's built-in stereo path). A draw
    /// into the back buffer whose viewport crosses the centre line is 2D
    /// content drawn once over both eyes (menus, HUD, loading screens): it
    /// is drawn once per half instead, squeezed to the half. Independent of
    /// d3d11.stereo.
    bool sbsUiSplit = false;

    /// d3d11.sbsUiSplitOffscreen: with sbsUiSplit, also split blended draws
    /// that cross the centre of a render target with the back buffer's size
    /// that is not the back buffer: for an engine that draws its 2D into a
    /// screen-sized target and composites it onto the back buffer in one
    /// full-screen pass (that pass stays one draw, as a screen copy).
    bool sbsUiSplitOffscreen = false;

    /// d3d11.sbsUiShift: horizontal offset between the two copies, in back
    /// buffer pixels. 0 = at the screen plane, positive = behind it.
    float sbsUiShift = 0.0f;

    /// d3d11.stereoSmallTargets = N: screen-shaped targets down to 1/N of the
    /// back buffer's width are per-eye (default 8), and a target whose height
    /// is the rounded one of a tile grid (60x34, 40x23) counts as screen-shaped.
    /// For engines that keep per-tile depth bounds and light lists in small
    /// render targets. Env DXVK_STEREO_SMALL_TARGETS=N wins.
    uint32_t stereoSmallTargets = 8u;

    /// Diagnostics: every N presents, log per-frame averages of draws,
    /// dispatches and per-eye replays plus the backend's render pass,
    /// barrier and submission counts (d3d11.stereoStats, 0 = off).
    /// Env DXVK_STEREO_STATS=N wins.
    uint32_t stereoStats = 0u;

    /// Layered per-eye replay (d3d11.stereoReplayLayered). A replayed draw
    /// whose bound attachments are all stereo keeps the two-layer views
    /// bound and routes each eye's draw to its layer from the last
    /// pre-rasterization stage, so consecutive replayed draws share one
    /// render pass instead of ending and beginning two passes (with their
    /// barriers) per draw. Implies a zero view mask (no multiview).
    /// Default on; d3d11.stereoReplayLayered=False restores the per-eye passes.
    bool stereoReplayLayered = true;

    /// Stereo mode (fork, M2): additionally hand both eye layers to
    /// the OpenXR runtime through wineopenxr every frame. Requires
    /// d3d11.stereo; the swap chain's own present is unchanged (pick
    /// stereoOutput=left for XR runs).
    /// Env: DXVK_STEREO_XR=1 overrides d3d11.stereoXr.
    bool stereoXr = false;

    /// Stereo mode (fork, M2 step 3): while the OpenXR session runs,
    /// sep and convergence come from the located views instead of
    /// stereoSeparation / stereoConvergence. The runtime locates the
    /// viewer in metres; stereoUnitsPerMeter converts the convergence
    /// distance into the game's view-space (w) units (1 for a metric
    /// engine, 100 for centimetres, 39.37 for inches).
    /// M3 §0: 0 = unset. Knowing the unit scale IS knowing the camera,
    /// so a value > 0 makes the tracked distance a semantic source that
    /// wins over the estimator; unset means the located views only
    /// drive the separation.
    float stereoUnitsPerMeter = 0.0f;

    /// Extra gain on the derived per-eye separation (1 = as located).
    /// stereoSeparation itself stays the non-XR knob.
    /// 1.0 = the viewer's physical eye offset (window into the world).
    /// Default 0.3: on the title tested, gain 1 makes the engine's temporal
    /// AA and motion blur ghost (they reproject with the unshifted camera);
    /// <= 0.3 is clean. See the stereo design notes.
    float stereoXrSeparationGain = 0.3f;

    /// > 0: use this convergence (game units) instead of the derived
    /// one while XR is active; 0 derives it from the located views.
    float stereoXrConvergenceOverride = 0.0f;

    /// Stereo mode (fork, M2 step 3b): enable XR_DXR_display_info when
    /// the runtime offers it, which makes the session an extension app
    /// whose located views are the RAW tracked eyes relative to the
    /// display plane (metres); sep = eye x / (display width / 2) and
    /// convergence = eye distance are then read off the poses directly.
    /// False keeps the legacy render-ready rig and derives both from the
    /// fov asymmetry instead (A/B).
    /// Env: DXVK_STEREO_XR_RAW_VIEWS=0 overrides d3d11.stereoXrRawViews.
    bool stereoXrRawViews = true;

    /// Keep the common pan of the two eye shifts under XR (a point at
    /// infinity straight in front of each eye: physically right for a
    /// window into the world). False keeps only the inter-eye difference
    /// so the scene stays centred in the game's window.
    bool stereoXrPan = true;

    /// Native Windows: the OpenXR runtime presents straight into the game
    /// window and DXVK creates no Vulkan surface on it (Present only hands
    /// the frame to XR). False: the runtime presents into a click-through
    /// overlay over the game window, and the game keeps its own present.
    /// Env: DXVK_STEREO_XR_OWN_WINDOW=0/1 overrides d3d11.stereoXrOwnWindow.
    bool stereoXrOwnWindow = true;

    /// Option A: patch the view matrices in mapped constant buffers per eye.
    /// Env: DXVK_STEREO_VIEWCB=1/0 overrides d3d11.stereoViewCb.
    bool stereoViewCb = false;

    /// Option A: the eye offset of a draw that reads a patched view buffer
    /// follows the depth value its vertices submit, like every other draw,
    /// instead of their w alone. Matters for a sky or backdrop drawn as a
    /// small shell around the camera with its depth pinned to the far
    /// plane: by w it comes out in front of the scene, by depth at infinity.
    bool stereoViewCbFollowDepth = true;

    /// Background draws stay behind the scene. A draw that tests depth
    /// without writing it, issued while the scene depth is still as its
    /// clear left it, is covered by everything drawn afterwards, whatever
    /// distance its own geometry has (a star field or sky drawn first as
    /// a small shell around the camera). Stereo keeps that order: such a
    /// draw comes out no nearer than the far end of the measured scene
    /// (the 2nd percentile of nearness, the far figure the ceiling uses).
    bool stereoBackgroundBehind = true;

    /// Overlay passes sit at the screen plane. A pass drawn after the
    /// scene over a depth buffer that nothing writes to tests depth
    /// against the clear value only, which is the same as not testing:
    /// its draws are treated like draws with the depth test off (a title
    /// logo or a 3D menu on a camera of its own).
    bool stereoOverlayPasses = true;

    /// A draw whose submitted depth is pinned to the far value is at
    /// infinity. Detected: a viewport depth range of one value equal to
    /// the scene depth's clear value. (Clip z at the far plane needs no
    /// option: the offset follows the depth value.) Such a draw gets the
    /// eye offset of geometry at infinite distance under the current
    /// plane and strength, whatever w its vertices carry.
    bool stereoFarPinnedAtInfinity = true;

    /// Draws inside the scene pass whose depth test passes always and
    /// that write no depth: the depth buffer does not place them. One
    /// whose colour the scene masks (a blend factor of destination alpha,
    /// or a depth texture bound to its pixel shader) is behind everything
    /// in the scene and gets the eye offset of infinity; one that nothing
    /// masks is drawn over the scene and stays at the screen plane.
    /// Off by default: on the one title it was run on, the draws it
    /// catches are passes of a deferred renderer, and it changed nothing
    /// that could be measured.
    bool stereoUntestedSceneDraws = false;

    /// A mesh whose origin is at the camera position while its
    /// orientation stays fixed in the world (a sky dome that travels with
    /// the camera) shows no parallax when the camera moves, which is what
    /// infinitely far means: it gets the eye offset of infinity, and its
    /// radius is not taken as a distance. A mesh at the camera that is
    /// fixed in the view (arms, a cockpit) keeps its own offsets, and so
    /// does one for which the two cannot be told apart yet (the camera has
    /// not turned). Read from the engine's per-object buffer, so it works
    /// where the view buffer profile gives the camera's view matrix (the
    /// Unity built-in per-frame buffer); elsewhere nothing changes.
    bool stereoCameraCentred = true;

    /// Option A, screen-space matrices: also patch, in any constant buffer,
    /// matrices that take this view's screen position (x*w, y*w, w, 1) to an
    /// orthogonally-scaled affine space, i.e. ScreenToTranslatedWorld times a
    /// rotation/scale/translation. Unreal's deferred shadow projection reads
    /// its ScreenToShadowMatrix this way: left mono, every eye reconstructs the
    /// world position of the centre camera and the sun shadows slide with the
    /// viewer. Only active once an Unreal view buffer has been matched.
    /// Env: DXVK_STEREO_VIEWCB_SCREEN=1/0 overrides d3d11.stereoViewCbScreen.
    bool stereoViewCbScreen = true;

    /// Option A, screen-space matrices, spot lights: also patch perspective
    /// ScreenToShadowMatrix values (Unreal spot and per-object shadows), whose
    /// w column is the light's forward axis. Looked for only at offsets where
    /// a directional (sun) matrix passed the full test, since Unreal's shadow
    /// projection shaders share one parameter layout. Off, spot shadows stay
    /// mono and slide on the floor with the viewer. Needs stereoViewCbScreen.
    /// Env: DXVK_STEREO_VIEWCB_SCREEN_SPOT=1/0 overrides
    /// d3d11.stereoViewCbScreenSpot.
    bool stereoViewCbScreenSpot = true;

    /// Option A for engines without a fixed-layout profile: recognise the
    /// camera's to-clip and from-clip matrices in any constant buffer by
    /// their structure, in either storage order, and shear them per eye.
    /// Env: DXVK_STEREO_VIEWCB_STRUCTURE=1/0 overrides
    /// d3d11.stereoViewCbStructure.
    bool stereoViewCbStructure = false;

    /// XR output: follow the viewer's height too (vertical look-around), a
    /// clip-space shift y += sepY * (w - w_c) the same for both eyes, from
    /// the runtime's per-eye views and scaled like the horizontal one. Off,
    /// only the horizontal shift follows the viewer.
    /// Env: DXVK_STEREO_VERTICAL=1/0 overrides d3d11.stereoVertical.
    bool stereoVertical = true;

    /// XR output: size the separation from the runtime's comfort zone
    /// (XR_DXR_stereo_comfort) when the runtime offers it. The applied gain
    /// is min(stereoXrSeparationGain, the gain that keeps content at
    /// infinity inside the zone), and the disparity ceiling's budgets
    /// become the zone's, as fractions of the image width. False: the
    /// fixed stereoXrSeparationGain and stereoDisparityBudget* values, for a
    /// profile that sets its own depth.
    /// Env: DXVK_STEREO_COMFORT=0/1 overrides d3d11.stereoComfort.
    bool stereoComfort = true;

    /// The comfort zone asked of the runtime: "percival" (1/3 D each side,
    /// the default), "shibata", "runtime" (the runtime's configured zone)
    /// or a number of diopters. The zone caps the gain and gives the
    /// disparity ceiling its budgets; it never moves the screen plane.
    /// Env: DXVK_STEREO_COMFORT_ZONE overrides it.
    std::string stereoComfortZone = "percival";

    /// Native Windows: put the OpenXR runtime in IPC mode (XRT_FORCE_MODE=ipc in this
    /// process before the runtime loads). The runtime's in-process compositor cannot
    /// present from a DXVK device, so a game started by its store, with no launch
    /// script to set the variable, would otherwise fail. An XRT_FORCE_MODE already in
    /// the environment is left alone; ignored under Wine.
    bool stereoXrForceIpc = true;

    /// Native Windows: bind the OpenXR session to DXVK's own Vulkan
    /// instance/device/queue (XR_KHR_vulkan_enable) instead of the D3D11
    /// device. An in-process runtime then composes on its Vulkan path.
    /// Env: DXVK_STEREO_XR_VULKAN=0/1 overrides d3d11.stereoXrVulkan.
    bool stereoXrVulkan = false;

    /// Size the OpenXR swapchain like any DisplayXR app: canvas x the
    /// display's recommendedViewScale (capped at the back buffer), the
    /// eye layers blitted down into it. False: back-buffer size.
    /// Env: DXVK_STEREO_XR_VIEW_SCALE=0/1 overrides d3d11.stereoXrViewScale.
    bool stereoXrViewScale = true;

    /// Automatic 2D: about ten times a second both eye layers are reduced
    /// to a small grid on the GPU and compared on the CPU; while they show
    /// one flat picture (identical, or identical up to a single horizontal
    /// shift) for about half a second, the display is switched to 2D
    /// (XR_DXR_display_info) and both views show the left eye. Back to 3D
    /// on the second probe that sees depth. A picture with too little in
    /// it to tell (black, uniform) and a measure close to a limit decide
    /// nothing: the display stays as it is. XR output only.
    /// Env: DXVK_STEREO_AUTO_2D=0/1 overrides d3d11.stereoAuto2D.
    bool stereoAuto2D = true;

    /// Bring-up knob: which geometry passes (depth test on, stereo
    /// target bound) are taken out of multiview and drawn once per
    /// eye as two mono passes with that eye's shift instead. Parsed
    /// from d3d11.stereoReplayGeometry = none | tessgs | all; rides
    /// on stereoReplay. tessgs isolates drivers that implement
    /// multiview by instancing for pipelines with a hull, domain or
    /// geometry shader (Intel ANV); all leaves no multiview draw.
    D3D11StereoReplayGeometry stereoReplayGeometry = D3D11StereoReplayGeometry::All;

    /// Stereo fork (M3, the stereo design notes): depth-driven
    /// auto-convergence. The fallback for when nothing knows the scene
    /// (§0): it never overrides stereoXrConvergenceOverride,
    /// stereoConvergence or the tracked distance × stereoUnitsPerMeter.
    bool stereoAutoConvergence = true;

    /// Fixed convergence (w units) used when nothing is explicit and the
    /// estimator is off or unusable (no scene depth picked for 2 s, Z
    /// convention undetected, no confident estimate yet). This is the
    /// pre-M3 stereoConvergence default.
    float stereoAutoConvFallback = 2.0f;

    /// Which statistic of the scene depth the plane follows, from
    /// d3d11.stereoAutoConvRule = stereographer | subject.
    /// stereographer (default): the plane at the centre-weighted
    /// stereoAutoConvPercentile of nearness, followed as a distance with
    /// stereoAutoConvTau / stereoAutoConvTauCut; the rule the DXR Play
    /// presenter applies to an engine's own eye pair (78th percentile,
    /// 1.5 s, 0.3 s after a cut). The Blend, FarExclude, Deadband,
    /// CutJump and MinConfidence options do not apply to it.
    /// subject: the runtime's u_lift_autoconv rule with all its options
    /// (defaults then: percentile 80, tau 1.0, tau after a cut 0.05).
    bool     stereoAutoConvSubject       = false;
    bool     stereoAutoConvThirds        = true;

    /// Estimator tunables (§1, §6); see D3D11Options::stereoAutoConvGridW.
    float    stereoAutoConvPercentile    = 78.0f;  ///< nearness percentile the plane sits at
    float    stereoAutoConvBlend         = 0.5f;   ///< mode_h = blend·pct_h + (1−blend)·peak_h
    float    stereoAutoConvFarExclude    = 0.15f;  ///< far fraction of the range ignored
    float    stereoAutoConvTau           = 1.5f;   ///< follower time constant (s)
    float    stereoAutoConvTauCut        = 0.3f;   ///< time constant after a confirmed cut (s)
    float    stereoAutoConvDeadband      = 0.04f;  ///< ignored change in h
    float    stereoAutoConvCutJump       = 0.25f;  ///< jump in h that counts as a cut
    float    stereoAutoConvMinConfidence = 0.06f;  ///< estimates below this never lock
    float    stereoAutoConvRateHz        = 8.0f;   ///< depth sample cadence (≤ 8)
    uint32_t stereoAutoConvGridW         = 64;     ///< reduction grid, parsed from "64x36"
    uint32_t stereoAutoConvGridH         = 36;

    /// Disparity ceiling (§6b): a safety limit over every convergence
    /// source, explicit separation included. Fractions of the image
    /// width between the two eyes; 0 = off. The applied separation is
    /// source × gain × scale with scale in (0, 1].
    float stereoDisparityBudget       = 0.12f;  ///< total (front + behind)
    float stereoDisparityBudgetBehind = 0.06f;  ///< content behind the plane
    float stereoDisparityBudgetFront  = 0.06f;  ///< content in front of the plane

    /// The fixed convergence selected when no scene knowledge is
    /// available: the explicit option if set, else the auto fallback.
    /// This is what every non-estimator consumer should seed with.
    float GetFixedStereoConvergence() const {
      return stereoConvergence > 0.0f
        ? stereoConvergence
        : stereoAutoConvFallback;
    }

    /// Dynamic resources with the given bind flags will be allocated
    /// in cached system memory. Enabled automatically when recording
    /// an api trace.
    uint32_t cachedDynamicResources = 0;

    /// Always lock immediate context on every API call. May be
    /// useful for debugging purposes or when applications have
    /// race conditions.
    bool enableContextLock = false;

    /// Whether to expose the driver command list feature. Enabled by
    /// default and generally beneficial, but some games may assume that
    /// this is not supported when running on an AMD GPU.
    bool exposeDriverCommandLists = true;

    /// Ensure that for the same D3D commands the output VK commands
    /// don't change between runs. Useful for comparative benchmarking,
    /// can negatively affect performance.
    bool reproducibleCommandStream = false;

    /// Whether to force a staging buffer for mapped images.
    /// Some games are broken and ignore row pitch.
    bool disableDirectImageMapping = false;

    /// Whether to ignore all calls to Flush() without signal
    bool ignoreExplicitFlush = false;

    /// Shader dump path
    std::string shaderDumpPath;
  };
  
}
