#include <algorithm>
#include <cstdlib>

#include "../util/util_env.h"
#include "../util/util_math.h"

#include "d3d11_options.h"

namespace dxvk {
  
  static bool IsAPITracingDXGI() {
#ifdef _WIN32
    return !!::GetModuleHandle("dxgitrace.dll");
#else
    return false;
#endif
  }

  D3D11Options::D3D11Options(const Config& config) {
    this->forceComputeLdsBarriers = config.getOption<bool>("d3d11.forceComputeLdsBarriers", false);
    this->forceComputeUavBarriers = config.getOption<bool>("d3d11.forceComputeUavBarriers", false);
    this->relaxedBarriers       = config.getOption<bool>("d3d11.relaxedBarriers", false);
    this->relaxedGraphicsBarriers = config.getOption<bool>("d3d11.relaxedGraphicsBarriers", false);
    this->maxTessFactor         = config.getOption<int32_t>("d3d11.maxTessFactor", 0);
    this->samplerAnisotropy     = config.getOption<int32_t>("d3d11.samplerAnisotropy", -1);
    this->samplerLodBias        = config.getOption<float>("d3d11.samplerLodBias", 0.0f);
    this->clampNegativeLodBias  = config.getOption<bool>("d3d11.clampNegativeLodBias", false);
    this->forceSampleRateShading = config.getOption<bool>("d3d11.forceSampleRateShading", false);
    this->disableMsaa           = config.getOption<bool>("d3d11.disableMsaa", false);
    this->enableContextLock     = config.getOption<bool>("d3d11.enableContextLock", false);
    this->deferSurfaceCreation  = config.getOption<bool>("dxgi.deferSurfaceCreation", false);
    this->maxFrameLatency       = config.getOption<int32_t>("dxgi.maxFrameLatency", 0);
    this->exposeDriverCommandLists = config.getOption<bool>("d3d11.exposeDriverCommandLists", true);
    this->reproducibleCommandStream = config.getOption<bool>("d3d11.reproducibleCommandStream", false);
    this->disableDirectImageMapping = config.getOption<bool>("d3d11.disableDirectImageMapping", false);
    this->ignoreExplicitFlush   = config.getOption<bool>("d3d11.ignoreExplicitFlush", false);

    // Stereo mode (fork). DXVK_STEREO=1 in the environment wins over the config.
    this->stereo                = config.getOption<bool>("d3d11.stereo", false);
    this->stereoSeparation      = config.getOption<float>("d3d11.stereoSeparation", 0.02f);
    // M3 (the stereo design notes §0): 0 = unset; > 0 is an
    // explicit value that wins over the depth-driven estimator.
    this->stereoConvergence     = config.getOption<float>("d3d11.stereoConvergence", 0.0f);
    this->stereoOutput          = config.getOption<std::string>("d3d11.stereoOutput", "sbs");
    this->stereoXr              = config.getOption<bool>("d3d11.stereoXr", false);

    // String options come back empty when unset (the fallback is not applied)
    if (this->stereoOutput.empty())
      this->stereoOutput = "sbs";

    this->stereoShift           = config.getOption<bool>("d3d11.stereoShift", true);
    this->stereoReplay          = config.getOption<bool>("d3d11.stereoReplay", true);
    this->stereoMultiview       = config.getOption<bool>("d3d11.stereoMultiview", true);
    this->stereoMultiDraw       = config.getOption<bool>("d3d11.stereoMultiDraw", true);

    std::string stereoReplayDispatch = str::tolower(
      config.getOption<std::string>("d3d11.stereoReplayDispatch", "all"));

    if (stereoReplayDispatch.empty() || stereoReplayDispatch == "all")
      this->stereoReplayDispatchWritesOnly = false;
    else if (stereoReplayDispatch == "writes")
      this->stereoReplayDispatchWritesOnly = true;
    else if (stereoReplayDispatch == "textures")
      this->stereoReplayDispatchSkipBufferOnly = true;
    else
      Logger::warn(str::format("Unknown value for d3d11.stereoReplayDispatch option: ", stereoReplayDispatch));

    this->stereoEyeBufferDispatch = config.getOption<std::string>("d3d11.stereoEyeBufferDispatch", "");
    this->stereoArrayTextures = config.getOption<bool>("d3d11.stereoArrayTextures", false);
    this->stereoSmallTargets = uint32_t(std::max(1, config.getOption<int32_t>("d3d11.stereoSmallTargets", 8)));
    if (std::string v = env::getEnvVar("DXVK_STEREO_SMALL_TARGETS"); !v.empty())
      this->stereoSmallTargets = uint32_t(std::max(1, std::atoi(v.c_str())));

    this->stereoArrayTextures = env::getEnvSwitch("DXVK_STEREO_ARRAY_TEX", this->stereoArrayTextures);

    this->sbsUiSplit = config.getOption<bool>("d3d11.sbsUiSplit", false);
    this->sbsUiSplit = env::getEnvSwitch("DXVK_SBS_UI_SPLIT", this->sbsUiSplit);
    this->sbsUiSplitOffscreen = config.getOption<bool>("d3d11.sbsUiSplitOffscreen", false);
    this->sbsUiSplitOffscreen = env::getEnvSwitch("DXVK_SBS_UI_SPLIT_OFFSCREEN", this->sbsUiSplitOffscreen);
    this->sbsUiShift = config.getOption<float>("d3d11.sbsUiShift", 0.0f);
    if (std::string v = env::getEnvVar("DXVK_SBS_UI_SHIFT"); !v.empty())
      this->sbsUiShift = float(std::atof(v.c_str()));

    this->stereoStats = uint32_t(std::max(0, config.getOption<int32_t>("d3d11.stereoStats", 0)));
    this->stereoReplayLayered = config.getOption<bool>("d3d11.stereoReplayLayered", true);

    std::string stereoStatsEnv = env::getEnvVar("DXVK_STEREO_STATS");

    if (!stereoStatsEnv.empty())
      this->stereoStats = uint32_t(std::max(0, std::atoi(stereoStatsEnv.c_str())));

    this->stereoUnitsPerMeter         = config.getOption<float>("d3d11.stereoUnitsPerMeter", 0.0f);
    this->stereoXrSeparationGain      = config.getOption<float>("d3d11.stereoXrSeparationGain", 0.3f);
    this->stereoXrConvergenceOverride = config.getOption<float>("d3d11.stereoXrConvergenceOverride", 0.0f);
    this->stereoXrRawViews            = config.getOption<bool>("d3d11.stereoXrRawViews", true);
    this->stereoXrPan           = config.getOption<bool>("d3d11.stereoXrPan", true);
    this->stereoXrOwnWindow     = config.getOption<bool>("d3d11.stereoXrOwnWindow", true);
    this->stereoXrVulkan        = config.getOption<bool>("d3d11.stereoXrVulkan", false);
    this->stereoXrViewScale     = config.getOption<bool>("d3d11.stereoXrViewScale", true);
    this->stereoAuto2D          = config.getOption<bool>("d3d11.stereoAuto2D", true);
    this->stereoViewCb          = config.getOption<bool>("d3d11.stereoViewCb", false);
    this->stereoViewCbFollowDepth = config.getOption<bool>("d3d11.stereoViewCbFollowDepth", true);
    this->stereoBackgroundBehind  = config.getOption<bool>("d3d11.stereoBackgroundBehind", true);
    this->stereoOverlayPasses     = config.getOption<bool>("d3d11.stereoOverlayPasses", true);
    this->stereoFarPinnedAtInfinity = config.getOption<bool>("d3d11.stereoFarPinnedAtInfinity", true);
    this->stereoUntestedSceneDraws = config.getOption<bool>("d3d11.stereoUntestedSceneDraws", false);
    this->stereoCameraCentred     = config.getOption<bool>("d3d11.stereoCameraCentred", true);
    this->stereoViewCbScreen    = config.getOption<bool>("d3d11.stereoViewCbScreen", true);
    this->stereoViewCbScreenSpot = config.getOption<bool>("d3d11.stereoViewCbScreenSpot", true);
    this->stereoViewCbStructure = config.getOption<bool>("d3d11.stereoViewCbStructure", false);
    this->stereoVertical = config.getOption<bool>("d3d11.stereoVertical", true);
    this->stereoComfort         = config.getOption<bool>("d3d11.stereoComfort", true);
    this->stereoComfortZone     = config.getOption<std::string>("d3d11.stereoComfortZone", "percival");
    this->stereoXrForceIpc      = config.getOption<bool>("d3d11.stereoXrForceIpc", true);

    // Default is "all": every geometry draw is rendered as two mono per-eye
    // passes. Multiview ("none") renders a correct cube scene but paints
    // some meshes black in a shipped deferred renderer on the one GPU
    // tested so far, for reasons still under investigation (see
    // the stereo design notes); the per-eye path costs ~5 % there.
    std::string stereoReplayGeometry = str::tolower(
      config.getOption<std::string>("d3d11.stereoReplayGeometry", "all"));

    if (stereoReplayGeometry.empty() || stereoReplayGeometry == "all")
      this->stereoReplayGeometry = D3D11StereoReplayGeometry::All;
    else if (stereoReplayGeometry == "none")
      this->stereoReplayGeometry = D3D11StereoReplayGeometry::None;
    else if (stereoReplayGeometry == "tessgs")
      this->stereoReplayGeometry = D3D11StereoReplayGeometry::TessGs;
    else
      Logger::warn(str::format("Unknown value for d3d11.stereoReplayGeometry option: ", stereoReplayGeometry));

    // M3 §0 sentinels: a non-positive (or NaN) value means unset. The
    // tracked distance only becomes a convergence source when the unit
    // scale is known (> 0); an explicit convergence only when > 0.
    if (!(this->stereoUnitsPerMeter > 0.0f))
      this->stereoUnitsPerMeter = 0.0f;
    if (!(this->stereoConvergence > 0.0f))
      this->stereoConvergence = 0.0f;
    if (!(this->stereoXrConvergenceOverride > 0.0f))
      this->stereoXrConvergenceOverride = 0.0f;

    // M3: depth-driven auto-convergence + disparity ceiling (§6, §6b)
    this->stereoAutoConvergence       = config.getOption<bool>("d3d11.stereoAutoConvergence", true);
    this->stereoAutoConvFallback      = config.getOption<float>("d3d11.stereoAutoConvFallback", 2.0f);
    std::string stereoAutoConvRule = str::tolower(
      config.getOption<std::string>("d3d11.stereoAutoConvRule", "thirds"));

    // An unset string option reads as empty, whatever the fallback says
    if (stereoAutoConvRule.empty())
      stereoAutoConvRule = "thirds";

    this->stereoAutoConvSubject = stereoAutoConvRule == "subject";
    this->stereoAutoConvThirds  = stereoAutoConvRule == "thirds";

    if (!this->stereoAutoConvSubject && !this->stereoAutoConvThirds && stereoAutoConvRule != "stereographer")
      Logger::warn(str::format("Unknown value for d3d11.stereoAutoConvRule option: ", stereoAutoConvRule));

    // Each rule keeps its own defaults: the presenter's for the
    // stereographer rule, the runtime's u_lift_autoconv ones for subject.
    const float defaultPercentile = this->stereoAutoConvSubject ? 80.0f : 78.0f;
    const float defaultTau        = this->stereoAutoConvSubject ? 1.0f  : 1.5f;
    const float defaultTauCut     = this->stereoAutoConvSubject ? 0.05f : 0.3f;

    this->stereoAutoConvPercentile    = config.getOption<float>("d3d11.stereoAutoConvPercentile", defaultPercentile);
    this->stereoAutoConvBlend         = config.getOption<float>("d3d11.stereoAutoConvBlend", 0.5f);
    this->stereoAutoConvFarExclude    = config.getOption<float>("d3d11.stereoAutoConvFarExclude", 0.15f);
    this->stereoAutoConvTau           = config.getOption<float>("d3d11.stereoAutoConvTau", defaultTau);
    this->stereoAutoConvTauCut        = config.getOption<float>("d3d11.stereoAutoConvTauCut", defaultTauCut);
    this->stereoAutoConvDeadband      = config.getOption<float>("d3d11.stereoAutoConvDeadband", 0.04f);
    this->stereoAutoConvCutJump       = config.getOption<float>("d3d11.stereoAutoConvCutJump", 0.25f);
    this->stereoAutoConvMinConfidence = config.getOption<float>("d3d11.stereoAutoConvMinConfidence", 0.06f);
    this->stereoAutoConvRateHz        = config.getOption<float>("d3d11.stereoAutoConvRateHz", 8.0f);

    this->stereoDisparityBudget       = config.getOption<float>("d3d11.stereoDisparityBudget", 0.12f);
    this->stereoDisparityBudgetBehind = config.getOption<float>("d3d11.stereoDisparityBudgetBehind", 0.06f);
    this->stereoDisparityBudgetFront  = config.getOption<float>("d3d11.stereoDisparityBudgetFront", 0.06f);

    // The fallback must be a usable plane: it is the last resort
    if (!(this->stereoAutoConvFallback > 0.0f))
      this->stereoAutoConvFallback = 2.0f;

    // Tunables: keep each in the range the estimator accepts
    this->stereoAutoConvPercentile    = dxvk::fclamp(this->stereoAutoConvPercentile, 1.0f, 99.0f);
    this->stereoAutoConvBlend         = dxvk::fclamp(this->stereoAutoConvBlend, 0.0f, 1.0f);
    this->stereoAutoConvFarExclude    = dxvk::fclamp(this->stereoAutoConvFarExclude, 0.0f, 0.9f);
    this->stereoAutoConvMinConfidence = dxvk::fclamp(this->stereoAutoConvMinConfidence, 0.0f, 1.0f);
    this->stereoAutoConvRateHz        = dxvk::fclamp(this->stereoAutoConvRateHz, 0.5f, 8.0f);

    if (!(this->stereoAutoConvTau > 0.0f))
      this->stereoAutoConvTau = defaultTau;
    if (!(this->stereoAutoConvTauCut > 0.0f))
      this->stereoAutoConvTauCut = defaultTauCut;
    if (!(this->stereoAutoConvDeadband >= 0.0f))
      this->stereoAutoConvDeadband = 0.04f;
    if (!(this->stereoAutoConvCutJump > 0.0f))
      this->stereoAutoConvCutJump = 0.25f;

    // Budgets: negative or NaN = off, like 0
    if (!(this->stereoDisparityBudget > 0.0f))
      this->stereoDisparityBudget = 0.0f;
    if (!(this->stereoDisparityBudgetBehind > 0.0f))
      this->stereoDisparityBudgetBehind = 0.0f;
    if (!(this->stereoDisparityBudgetFront > 0.0f))
      this->stereoDisparityBudgetFront = 0.0f;

    // Reduction grid as "WxH" (string options come back empty when unset)
    std::string stereoAutoConvGrid = str::tolower(
      config.getOption<std::string>("d3d11.stereoAutoConvGrid", "64x36"));

    if (!stereoAutoConvGrid.empty()) {
      uint32_t gridW = 0u, gridH = 0u;
      size_t sep = stereoAutoConvGrid.find('x');

      if (sep != std::string::npos && sep > 0u && sep + 1u < stereoAutoConvGrid.size()) {
        try {
          gridW = uint32_t(std::stoul(stereoAutoConvGrid.substr(0, sep)));
          gridH = uint32_t(std::stoul(stereoAutoConvGrid.substr(sep + 1u)));
        } catch (...) {
          gridW = gridH = 0u;
        }
      }

      // The estimator's grid is at most 128x128
      if (gridW >= 8u && gridW <= 128u && gridH >= 8u && gridH <= 128u) {
        this->stereoAutoConvGridW = gridW;
        this->stereoAutoConvGridH = gridH;
      } else {
        Logger::warn(str::format("Unknown value for d3d11.stereoAutoConvGrid option: ", stereoAutoConvGrid));
      }
    }

    // Environment switches win over the config. One rule for all of them
    // (env::getEnvSwitch): unset or empty keeps the config value, "0" is
    // off, any other value is on.
    this->stereo = env::getEnvSwitch("DXVK_STEREO", this->stereo);

    // XR output rides on the two-layer back buffer, so it only takes
    // effect together with stereo; the swap chain checks and warns.
    this->stereoXr = env::getEnvSwitch("DXVK_STEREO_XR", this->stereoXr);

    // Option A (per-eye view constant buffers). The env var still wins, so existing launch
    // scripts keep working; dxvk.conf carries it for games started by their store.
    this->stereoViewCb = env::getEnvSwitch("DXVK_STEREO_VIEWCB", this->stereoViewCb);
    this->stereoViewCbScreen = env::getEnvSwitch("DXVK_STEREO_VIEWCB_SCREEN", this->stereoViewCbScreen);
    this->stereoViewCbScreenSpot = env::getEnvSwitch("DXVK_STEREO_VIEWCB_SCREEN_SPOT", this->stereoViewCbScreenSpot);

    this->stereoVertical = env::getEnvSwitch("DXVK_STEREO_VERTICAL", this->stereoVertical);
    this->stereoComfort = env::getEnvSwitch("DXVK_STEREO_COMFORT", this->stereoComfort);

    // String options come back empty when unset
    if (this->stereoComfortZone.empty())
      this->stereoComfortZone = "percival";

    std::string stereoComfortZoneEnv = env::getEnvVar("DXVK_STEREO_COMFORT_ZONE");
    if (!stereoComfortZoneEnv.empty())
      this->stereoComfortZone = stereoComfortZoneEnv;

    this->stereoXrViewScale = env::getEnvSwitch("DXVK_STEREO_XR_VIEW_SCALE", this->stereoXrViewScale);
    this->stereoAuto2D = env::getEnvSwitch("DXVK_STEREO_AUTO_2D", this->stereoAuto2D);
    this->stereoXrVulkan = env::getEnvSwitch("DXVK_STEREO_XR_VULKAN", this->stereoXrVulkan);
    this->stereoXrOwnWindow = env::getEnvSwitch("DXVK_STEREO_XR_OWN_WINDOW", this->stereoXrOwnWindow);

    // Raw (extension-app) vs render-ready (legacy) located views, for A/B runs
    this->stereoXrRawViews = env::getEnvSwitch("DXVK_STEREO_XR_RAW_VIEWS", this->stereoXrRawViews);

    // Clamp LOD bias so that people don't abuse this in unintended ways
    this->samplerLodBias = dxvk::fclamp(this->samplerLodBias, -2.0f, 1.0f);

    auto cachedDynamicResources = config.getOption<std::string>("d3d11.cachedDynamicResources", std::string());

    if (IsAPITracingDXGI()) {
      // apitrace reads back all mapped resources on the CPU, so
      // allocating everything in cached memory is necessary to
      // achieve acceptable performance
      this->cachedDynamicResources = ~0u;
    } else {
      this->cachedDynamicResources = 0u;

      for (char c : cachedDynamicResources) {
        switch (c) {
          case 'c': this->cachedDynamicResources |= D3D11_BIND_CONSTANT_BUFFER;   break;
          case 'v': this->cachedDynamicResources |= D3D11_BIND_VERTEX_BUFFER;     break;
          case 'i': this->cachedDynamicResources |= D3D11_BIND_INDEX_BUFFER;      break;
          case 'r': this->cachedDynamicResources |= D3D11_BIND_SHADER_RESOURCE;   break;
          case 'a': this->cachedDynamicResources  = ~0u;                          break;
          default:  Logger::warn(str::format("Unknown flag for d3d11.cachedDynamicResources option: ", c));
        }
      }
    }

    // Stereo option A reads every mapped constant buffer back on the CPU to find and patch the
    // view matrices. On a dGPU with ReBAR, mapped buffers live in write-combined VRAM that the
    // CPU reads very slowly (measured: 190 -> 42 fps), so keep constant buffers in cached memory.
    if (this->stereo && this->stereoViewCb) {
      this->cachedDynamicResources |= D3D11_BIND_CONSTANT_BUFFER;
      Logger::info("D3D11: stereo: option A, constant buffers use cached memory");
    }

    // Shader dump path is only available via an environment variable
    this->shaderDumpPath = env::getEnvVar("DXVK_SHADER_DUMP_PATH");
  }
  
}
