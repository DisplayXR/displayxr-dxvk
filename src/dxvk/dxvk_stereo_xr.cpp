#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>

#include "dxvk_stereo_xr.h"

#include "../util/thread.h"
#include "../util/util_win32_compat.h"

namespace dxvk {

  // Native Windows has no wineopenxr: find the active OpenXR runtime the
  // way the loader does (XR_RUNTIME_JSON, then the per-user and machine
  // ActiveRuntime value) and return the absolute library_path of its
  // manifest. Relative paths are relative to the manifest.
  std::string stereoXrFindRuntimeLibrary() {
#ifndef _WIN32
    // Native (non-Windows) builds: no registry, no Win32 runtime library
    return std::string();
#else
    char buffer[MAX_PATH * 2];
    std::string manifest;

    DWORD length = ::GetEnvironmentVariableA("XR_RUNTIME_JSON", buffer, sizeof(buffer));

    if (length > 0 && length < sizeof(buffer))
      manifest = buffer;

    for (HKEY root : { HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE }) {
      if (!manifest.empty())
        break;

      DWORD size = sizeof(buffer);

      if (::RegGetValueA(root, "SOFTWARE\\Khronos\\OpenXR\\1", "ActiveRuntime",
            RRF_RT_REG_SZ, nullptr, buffer, &size) == ERROR_SUCCESS && buffer[0])
        manifest = buffer;
    }

    if (manifest.empty())
      return std::string();

    std::ifstream file(manifest);
    std::stringstream contents;
    contents << file.rdbuf();
    const std::string json = contents.str();

    size_t pos = json.find("\"library_path\"");

    if (pos == std::string::npos
     || (pos = json.find(':', pos)) == std::string::npos
     || (pos = json.find('"', pos)) == std::string::npos)
      return std::string();

    std::string library;

    for (++pos; pos < json.size() && json[pos] != '"'; ++pos) {
      if (json[pos] == '\\' && pos + 1 < json.size())
        ++pos;
      library += json[pos];
    }

    bool absolute = library.size() > 1
      && (library[1] == ':' || (library[0] == '\\' && library[1] == '\\'));

    if (!absolute) {
      size_t separator = manifest.find_last_of("\\/");
      library = (separator == std::string::npos ? std::string() : manifest.substr(0, separator + 1)) + library;
    }

    // LoadLibraryEx only takes backslashes with LOAD_WITH_ALTERED_SEARCH_PATH
    std::replace(library.begin(), library.end(), '/', '\\');
    return library;
#endif
  }


  PFN_xrGetInstanceProcAddr stereoXrNegotiate(HMODULE module, XrResult* result) {
    auto negotiate = reinterpret_cast<PFN_xrNegotiateLoaderRuntimeInterface>(
      ::GetProcAddress(module, "xrNegotiateLoaderRuntimeInterface"));

    *result = XR_ERROR_RUNTIME_FAILURE;

    if (!negotiate)
      return nullptr;

    // wineopenxr validates structType, structVersion and structSize of
    // both structs and requires the interface version range to include 1.
    XrNegotiateLoaderInfo loaderInfo = { };
    loaderInfo.structType          = XR_LOADER_INTERFACE_STRUCT_LOADER_INFO;
    loaderInfo.structVersion       = XR_LOADER_INFO_STRUCT_VERSION;
    loaderInfo.structSize          = sizeof(loaderInfo);
    loaderInfo.minInterfaceVersion = XR_CURRENT_LOADER_RUNTIME_VERSION;
    loaderInfo.maxInterfaceVersion = XR_CURRENT_LOADER_RUNTIME_VERSION;
    loaderInfo.minApiVersion       = XR_MAKE_VERSION(1, 0, 0);
    loaderInfo.maxApiVersion       = XR_MAKE_VERSION(1, 1, 0xffffffffu);

    XrNegotiateRuntimeRequest runtimeRequest = { };
    runtimeRequest.structType    = XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST;
    runtimeRequest.structVersion = XR_RUNTIME_INFO_STRUCT_VERSION;
    runtimeRequest.structSize    = sizeof(runtimeRequest);

    *result = negotiate(&loaderInfo, &runtimeRequest);
    return *result >= 0 ? runtimeRequest.getInstanceProcAddr : nullptr;
  }

  // xrWaitSwapchainImage bound. XR_INFINITE_DURATION would hang Present
  // on a wedged runtime; a timed-out image stays acquired and the wait
  // is retried on the next frame instead (see renderLayer).
  constexpr XrDuration StereoXrImageWaitTimeout = 100'000'000ll; // 100 ms

  // Minimum interval between two "derived eye parameters" log lines
  // once the first one is out, so a viewer moving back and forth
  // across the 20 % threshold cannot flood the log (updateStereoParams).
  constexpr std::chrono::seconds StereoXrParamsLogInterval = std::chrono::seconds(1);


  template<typename Fn>
  bool DxvkStereoXr::loadFunction(
    const char*                       name,
          Fn&                         fn) {
    PFN_xrVoidFunction proc = nullptr;
    XrResult xr = m_xr.xrGetInstanceProcAddr(m_instance, name, &proc);

    if (xr < 0 || !proc) {
      Logger::err(str::format("DxvkStereoXr: xrGetInstanceProcAddr(", name, ") failed: ", resultString(xr)));
      m_failed = true;
      return false;
    }

    fn = reinterpret_cast<Fn>(proc);
    return true;
  }


  DxvkStereoXr::DxvkStereoXr(
          ID3D11Device*               pD3D11Device,
          DxvkStereoXrImageResolver   resolver,
          bool                        rawViews,
          bool                        keepPan)
  : m_d3d11Device(pD3D11Device), m_resolver(std::move(resolver)),
    m_rawViewsRequested(rawViews), m_keepPan(keepPan) {

  }


  DxvkStereoXr::~DxvkStereoXr() {
    // Same rule as D3D11SwapChain: wineopenxr and its unixlib may
    // already be gone during process teardown, don't call into them.
    if (this_thread::isInModuleDetachment())
      return;

    teardown();

    if (m_module)
      ::FreeLibrary(m_module);
  }


  void DxvkStereoXr::notifyBackBufferChange() {
    if (m_swapchain)
      destroySwapchain();
  }


  void DxvkStereoXr::submitFrame(
    const Rc<DxvkImage>&              backBuffer,
          DXGI_FORMAT                 backBufferFormat,
    const DxvkStereoXrCopyProc&       copyProc) {
    if (m_failed)
      return;

    if (!m_instance && !initInstance())
      return;

    pollEvents();

    // The frame loop is only legal between xrBeginSession and
    // xrEndSession. The runtime drives us from READY into
    // SYNCHRONIZED/VISIBLE/FOCUSED through the frames we submit.
    if (m_failed || !m_sessionRunning)
      return;

    if (m_swapchain) {
      // Belt and braces next to notifyBackBufferChange: a back buffer
      // that changed shape under us, or a canvas that did (window resize,
      // the runtime's canvas arriving with the first located views), gets
      // a fresh swapchain.
      VkExtent2D target = targetSwapchainExtent(backBuffer);

      if (m_swapchainExtent.width  != target.width
       || m_swapchainExtent.height != target.height)
        destroySwapchain();
    }

    if (!m_swapchain && !createSwapchain(backBuffer, backBufferFormat))
      return;

    XrFrameWaitInfo waitInfo = { XR_TYPE_FRAME_WAIT_INFO };
    XrFrameState frameState = { XR_TYPE_FRAME_STATE };

    XrResult xr = m_xr.xrWaitFrame(m_session, &waitInfo, &frameState);

    if (xr < 0)
      return fail("xrWaitFrame", xr);

    XrFrameBeginInfo beginInfo = { XR_TYPE_FRAME_BEGIN_INFO };
    xr = m_xr.xrBeginFrame(m_session, &beginInfo);

    // XR_FRAME_DISCARDED is a success code and the frame still has to be ended
    if (xr < 0)
      return fail("xrBeginFrame", xr);

    XrCompositionLayerProjection layer = { XR_TYPE_COMPOSITION_LAYER_PROJECTION };
    std::array<XrCompositionLayerProjectionView, 2> projectionViews = { };

    uint32_t layerCount = 0u;

    if (frameState.shouldRender && renderLayer(frameState.predictedDisplayTime,
        backBuffer, copyProc, layer, projectionViews))
      layerCount = 1u;

    // renderLayer may have torn everything down
    if (m_failed)
      return;

    const XrCompositionLayerBaseHeader* layers[1] = {
      reinterpret_cast<const XrCompositionLayerBaseHeader*>(&layer) };

    XrFrameEndInfo endInfo = { XR_TYPE_FRAME_END_INFO };
    endInfo.displayTime = frameState.predictedDisplayTime;
    endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    endInfo.layerCount = layerCount;
    endInfo.layers = layerCount ? layers : nullptr;

    { VulkanQueueLock queueLock(this);
      xr = m_xr.xrEndFrame(m_session, &endInfo); }

    // XR frame rate: frames ended, and how many carried a layer
    auto now = high_resolution_clock::now();

    if (m_rateWindowStart == high_resolution_clock::time_point())
      m_rateWindowStart = now;

    m_rateFrames += 1u;
    m_rateSubmitted += layerCount;

    if (now - m_rateWindowStart >= std::chrono::seconds(5)) {
      double seconds = std::chrono::duration<double>(now - m_rateWindowStart).count();
      Logger::info(str::format("DxvkStereoXr: XR rate ", m_rateFrames / seconds, " frames/s, ",
        m_rateSubmitted / seconds, " with a layer/s (", m_vulkanBinding ? "Vulkan" : "D3D11", " binding)"));
      m_rateWindowStart = now;
      m_rateFrames = 0u;
      m_rateSubmitted = 0u;
    }

    if (xr < 0)
      return fail("xrEndFrame", xr);
  }


  void DxvkStereoXr::setComfortZone(const std::string& zone) {
    m_comfortRequest = XrStereoComfortRequestDXR { };
    m_comfortRequest.type = XR_TYPE_STEREO_COMFORT_REQUEST_DXR;

    std::string z = str::tolower(zone);

    if (z == "percival") {
      m_comfortRequest.zone = 2;
    } else if (z == "shibata") {
      m_comfortRequest.zone = 1;
    } else if (!z.empty() && z != "runtime") {
      try {
        float d = std::stof(z);
        if (d > 0.0f && std::isfinite(d)) {
          m_comfortRequest.zone = 3;
          m_comfortRequest.customDiopters = d;
        }
      } catch (...) { }

      if (m_comfortRequest.zone == 0)
        Logger::warn(str::format("DxvkStereoXr: Unknown comfort zone '", zone, "', using the runtime's"));
    }
  }


  bool DxvkStereoXr::initInstance() {
    // Same module DxvkXrProvider loads for the extension queries. wineopenxr
    // only exports the negotiation entry point (wineopenxr.spec), so we act
    // as the loader ourselves: negotiate, then resolve every xr* function
    // through the returned getInstanceProcAddr. No openxr_loader.dll, no
    // registry lookup.
    //
    // Native Windows has no wineopenxr; there the active OpenXR runtime is
    // loaded directly, by the same negotiation.
    m_module = ::LoadLibraryA("wineopenxr.dll");
    m_viaWineOpenXr = m_module != nullptr;

    if (!m_module) {
#ifndef _WIN32
      // Native (non-Windows) builds have no wineopenxr and no way to load
      // a Win32 OpenXR runtime: stereo XR is unavailable, the swap chain
      // keeps its normal stereo present.
      Logger::err("DxvkStereoXr: Stereo XR is unavailable in native builds, XR output disabled");
      m_failed = true;
      return false;
#else
      std::string library = stereoXrFindRuntimeLibrary();

      // The runtime's in-process compositor cannot present from a DXVK
      // device; IPC to the service can. A game started by its store has no
      // launch script to set this, so set it here, before the DLL loads.
      if (m_forceIpc && !library.empty()) {
        char mode[16] = { };

        if (!::GetEnvironmentVariableA("XRT_FORCE_MODE", mode, sizeof(mode))) {
          ::SetEnvironmentVariableA("XRT_FORCE_MODE", "ipc");
          Logger::info("DxvkStereoXr: XRT_FORCE_MODE=ipc set for the runtime (d3d11.stereoXrForceIpc)");
        } else {
          Logger::info(str::format("DxvkStereoXr: XRT_FORCE_MODE=", mode, " from the environment kept"));
        }
      }

      if (!library.empty())
        m_module = ::LoadLibraryExA(library.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);

      if (!m_module) {
        Logger::err(str::format("DxvkStereoXr: Failed to load wineopenxr.dll or the active OpenXR runtime (",
          library.empty() ? "none registered" : library, "), XR output disabled"));
        m_failed = true;
        return false;
      }

      Logger::info(str::format("DxvkStereoXr: No wineopenxr, loaded the active OpenXR runtime ", library));
#endif
    }

    auto negotiate = reinterpret_cast<PFN_xrNegotiateLoaderRuntimeInterface>(
      ::GetProcAddress(m_module, "xrNegotiateLoaderRuntimeInterface"));

    if (!negotiate) {
      Logger::err("DxvkStereoXr: OpenXR runtime has no xrNegotiateLoaderRuntimeInterface");
      m_failed = true;
      return false;
    }

    // wineopenxr validates structType, structVersion and structSize of
    // both structs and requires the interface version range to include 1.
    XrNegotiateLoaderInfo loaderInfo = { };
    loaderInfo.structType          = XR_LOADER_INTERFACE_STRUCT_LOADER_INFO;
    loaderInfo.structVersion       = XR_LOADER_INFO_STRUCT_VERSION;
    loaderInfo.structSize          = sizeof(loaderInfo);
    loaderInfo.minInterfaceVersion = XR_CURRENT_LOADER_RUNTIME_VERSION;
    loaderInfo.maxInterfaceVersion = XR_CURRENT_LOADER_RUNTIME_VERSION;
    loaderInfo.minApiVersion       = XR_MAKE_VERSION(1, 0, 0);
    loaderInfo.maxApiVersion       = XR_MAKE_VERSION(1, 1, 0xffffffffu);

    XrNegotiateRuntimeRequest runtimeRequest = { };
    runtimeRequest.structType    = XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST;
    runtimeRequest.structVersion = XR_RUNTIME_INFO_STRUCT_VERSION;
    runtimeRequest.structSize    = sizeof(runtimeRequest);

    XrResult xr = negotiate(&loaderInfo, &runtimeRequest);

    if (xr < 0 || !runtimeRequest.getInstanceProcAddr) {
      Logger::err(str::format("DxvkStereoXr: xrNegotiateLoaderRuntimeInterface failed: ", resultString(xr)));
      m_failed = true;
      return false;
    }

    Logger::info(str::format("DxvkStereoXr: Negotiated runtime interface v", runtimeRequest.runtimeInterfaceVersion,
      ", runtime API ", XR_VERSION_MAJOR(runtimeRequest.runtimeApiVersion), ".",
      XR_VERSION_MINOR(runtimeRequest.runtimeApiVersion), ".", XR_VERSION_PATCH(runtimeRequest.runtimeApiVersion)));

    m_xr.xrGetInstanceProcAddr = runtimeRequest.getInstanceProcAddr;

    // Pre-instance function: looked up with a null instance
    if (!loadFunction("xrCreateInstance", m_xr.xrCreateInstance))
      return false;

    // XR_DXR_display_info (M2 step 3b). Enabling it makes this an
    // EXTENSION app in DisplayXR's terms: xrLocateViews then returns the
    // display processor's tracked eyes relative to the display plane
    // (RAW views, identity orientation) instead of the synthetic
    // converged rig a legacy app gets, and xrGetSystemProperties reports
    // the panel's physical size - together the shift parameters, read
    // off directly (updateStereoParams). Only enabled when the runtime
    // lists it, so any other runtime stays on the plain legacy path.
    m_displayInfoEnabled = false;
    m_viewRigEnabled = false;
    m_comfortEnabled = false;

    if (!m_rawViewsRequested) {
      Logger::info("DxvkStereoXr: d3d11.stereoXrRawViews = False, legacy app (render-ready views, fov-derived shift)");
    } else {
      if (runtimeOffersExtension(XR_DXR_DISPLAY_INFO_EXTENSION_NAME)) {
        m_displayInfoEnabled = true;
        Logger::info("DxvkStereoXr: DisplayXR display_info enabled: extension app");
      } else {
        Logger::info(str::format("DxvkStereoXr: Runtime does not offer ", XR_DXR_DISPLAY_INFO_EXTENSION_NAME,
          ", legacy app (render-ready views, fov-derived shift)"));
      }

      // XR_DXR_view_rig, result channel only. XrViewDisplayRawDXR chained
      // on XrViewState returns the display processor's tracked eyes in
      // display space plus the canvas the runtime resolved for this
      // session (the game's window on the panel), whatever kind of views
      // xrLocateViews returns and whether or not the session has an
      // external window (oxr_session.c:3842) - the tracked-eye source
      // the fov/RAW derivations only approximate. No rig descriptor is
      // chained: the located XrView stays the runtime's default and goes
      // to xrEndFrame as is. Enabling it does not change the app class
      // (only display_info does, oxr_system.c:359).
      if (runtimeOffersExtension(XR_DXR_VIEW_RIG_EXTENSION_NAME)) {
        m_viewRigEnabled = true;
        Logger::info("DxvkStereoXr: view_rig raw channel enabled");
      } else {
        Logger::info(str::format("DxvkStereoXr: Runtime does not offer ", XR_DXR_VIEW_RIG_EXTENSION_NAME,
          ", tracked eyes come from the located views"));
      }

      // XR_DXR_stereo_comfort: the runtime's comfort zone for the current
      // viewer sizes the separation gain cap and the disparity ceiling
      // (swap chain, d3d11.stereoComfort). Older runtimes: fixed values.
      if (runtimeOffersExtension(XR_DXR_STEREO_COMFORT_EXTENSION_NAME)) {
        m_comfortEnabled = true;
        Logger::info(str::format("DxvkStereoXr: stereo_comfort enabled: comfort zone from the runtime, requested zone ", m_comfortRequest.zone, " (0 runtime, 1 shibata, 2 percival, 3 custom)"));
      }
    }

    // Instance. wineopenxr rewrites XR_KHR_D3D11_enable into
    // XR_KHR_vulkan_enable on the unix side; the D3D11 binding we pass
    // at session creation is what makes it use our device.
    // Native Windows, d3d11.stereoXrVulkan: a Vulkan session on DXVK's own
    // device. wineopenxr only takes the D3D11 binding (it maps it to
    // Vulkan itself), so this is never tried through it.
    m_vulkanBinding = m_vkDevice != nullptr && !m_viaWineOpenXr
      && runtimeOffersExtension(XR_KHR_VULKAN_ENABLE_EXTENSION_NAME);

    if (m_vkDevice != nullptr && !m_vulkanBinding)
      Logger::warn("DxvkStereoXr: Vulkan binding requested but unavailable, using the D3D11 binding");

    std::array<const char*, 5> extensions = { m_vulkanBinding
      ? XR_KHR_VULKAN_ENABLE_EXTENSION_NAME : XR_KHR_D3D11_ENABLE_EXTENSION_NAME };

    // Native Windows: bind the session to an overlay over the game window
    m_windowBindingEnabled = m_window && runtimeOffersExtension(XR_DXR_WIN32_WINDOW_BINDING_EXTENSION_NAME);

    XrInstanceCreateInfo instanceInfo = { XR_TYPE_INSTANCE_CREATE_INFO };
    std::strncpy(instanceInfo.applicationInfo.applicationName, "dxvk-stereo", XR_MAX_APPLICATION_NAME_SIZE - 1);
    std::strncpy(instanceInfo.applicationInfo.engineName, "dxvk", XR_MAX_ENGINE_NAME_SIZE - 1);
    instanceInfo.applicationInfo.applicationVersion = 1u;
    instanceInfo.applicationInfo.engineVersion = 1u;
    instanceInfo.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    instanceInfo.enabledExtensionNames = extensions.data();

    // The DXR extensions are optional: a runtime that lists one but
    // refuses it - or a wineopenxr that drops an unknown name on the way
    // through - still gets its session. view_rig is dropped first (the
    // located views still carry eyes), then display_info (legacy app).
    while (true) {
      uint32_t count = 1u;

      if (m_displayInfoEnabled)
        extensions[count++] = XR_DXR_DISPLAY_INFO_EXTENSION_NAME;

      if (m_viewRigEnabled)
        extensions[count++] = XR_DXR_VIEW_RIG_EXTENSION_NAME;

      if (m_windowBindingEnabled)
        extensions[count++] = XR_DXR_WIN32_WINDOW_BINDING_EXTENSION_NAME;

      if (m_comfortEnabled)
        extensions[count++] = XR_DXR_STEREO_COMFORT_EXTENSION_NAME;

      instanceInfo.enabledExtensionCount = count;

      m_instance = XR_NULL_HANDLE;
      xr = m_xr.xrCreateInstance(&instanceInfo, &m_instance);

      if (xr != XR_ERROR_EXTENSION_NOT_PRESENT || count == 1u)
        break;

      const char* dropped = m_comfortEnabled
        ? XR_DXR_STEREO_COMFORT_EXTENSION_NAME
        : m_viewRigEnabled
        ? XR_DXR_VIEW_RIG_EXTENSION_NAME
        : XR_DXR_DISPLAY_INFO_EXTENSION_NAME;

      Logger::warn(str::format("DxvkStereoXr: xrCreateInstance refused ", dropped,
        " although it was enumerated, retrying without it"));

      if (m_comfortEnabled)
        m_comfortEnabled = false;
      else if (m_viewRigEnabled)
        m_viewRigEnabled = false;
      else
        m_displayInfoEnabled = false;
    }

    if (xr < 0 || !m_instance) {
      m_instance = XR_NULL_HANDLE;
      Logger::err(str::format("DxvkStereoXr: xrCreateInstance failed: ", resultString(xr)));
      m_failed = true;
      return false;
    }

    bool ok = loadFunction("xrDestroyInstance",                  m_xr.xrDestroyInstance)
           && loadFunction("xrGetInstanceProperties",            m_xr.xrGetInstanceProperties)
           && loadFunction("xrPollEvent",                        m_xr.xrPollEvent)
           && loadFunction("xrResultToString",                   m_xr.xrResultToString)
           && loadFunction("xrGetSystem",                        m_xr.xrGetSystem)
           && loadFunction("xrGetSystemProperties",              m_xr.xrGetSystemProperties)
           && (m_vulkanBinding
             ? loadFunction("xrGetVulkanGraphicsRequirementsKHR", m_xr.xrGetVulkanGraphicsRequirementsKHR)
            && loadFunction("xrGetVulkanGraphicsDeviceKHR",       m_xr.xrGetVulkanGraphicsDeviceKHR)
             : loadFunction("xrGetD3D11GraphicsRequirementsKHR",  m_xr.xrGetD3D11GraphicsRequirementsKHR))
           && loadFunction("xrCreateSession",                    m_xr.xrCreateSession)
           && loadFunction("xrDestroySession",                   m_xr.xrDestroySession)
           && loadFunction("xrBeginSession",                     m_xr.xrBeginSession)
           && loadFunction("xrEndSession",                       m_xr.xrEndSession)
           && loadFunction("xrCreateReferenceSpace",             m_xr.xrCreateReferenceSpace)
           && loadFunction("xrDestroySpace",                     m_xr.xrDestroySpace)
           && loadFunction("xrEnumerateSwapchainFormats",        m_xr.xrEnumerateSwapchainFormats)
           && loadFunction("xrCreateSwapchain",                  m_xr.xrCreateSwapchain)
           && loadFunction("xrDestroySwapchain",                 m_xr.xrDestroySwapchain)
           && loadFunction("xrEnumerateSwapchainImages",         m_xr.xrEnumerateSwapchainImages)
           && loadFunction("xrAcquireSwapchainImage",            m_xr.xrAcquireSwapchainImage)
           && loadFunction("xrWaitSwapchainImage",               m_xr.xrWaitSwapchainImage)
           && loadFunction("xrReleaseSwapchainImage",            m_xr.xrReleaseSwapchainImage)
           && loadFunction("xrWaitFrame",                        m_xr.xrWaitFrame)
           && loadFunction("xrBeginFrame",                       m_xr.xrBeginFrame)
           && loadFunction("xrEndFrame",                         m_xr.xrEndFrame)
           && loadFunction("xrLocateViews",                      m_xr.xrLocateViews);

    if (!ok) {
      teardown();
      return false;
    }

    // Automatic 2D: the hardware mode request, optional (a thunk layer
    // may not forward it; setFlat2D then only switches the views).
    m_xrRequestDisplayMode = nullptr;

    if (m_displayInfoEnabled) {
      PFN_xrVoidFunction proc = nullptr;
      XrResult pr = m_xr.xrGetInstanceProcAddr(m_instance, "xrRequestDisplayModeDXR", &proc);

      if (pr >= 0 && proc)
        m_xrRequestDisplayMode = reinterpret_cast<PFN_xrRequestDisplayModeDXR>(proc);
      else
        Logger::info(str::format("DxvkStereoXr: xrRequestDisplayModeDXR unavailable (", resultString(pr),
          "): automatic 2D will only show the left eye in both views"));
    }

    XrInstanceProperties instanceProps = { XR_TYPE_INSTANCE_PROPERTIES };
    xr = m_xr.xrGetInstanceProperties(m_instance, &instanceProps);

    if (xr >= 0) {
      Logger::info(str::format("DxvkStereoXr: Runtime: ", instanceProps.runtimeName, " ",
        XR_VERSION_MAJOR(instanceProps.runtimeVersion), ".",
        XR_VERSION_MINOR(instanceProps.runtimeVersion), ".",
        XR_VERSION_PATCH(instanceProps.runtimeVersion)));
    } else {
      Logger::warn(str::format("DxvkStereoXr: xrGetInstanceProperties failed: ", resultString(xr)));
    }

    // System
    XrSystemGetInfo systemInfo = { XR_TYPE_SYSTEM_GET_INFO };
    systemInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;

    xr = m_xr.xrGetSystem(m_instance, &systemInfo, &m_systemId);

    if (xr < 0) {
      fail("xrGetSystem", xr);
      return false;
    }

    // Needs only instance + system id, so it slots in here; never fatal
    queryDisplayInfo();

    // Spec-mandated before xrCreateSession (XR_ERROR_GRAPHICS_REQUIREMENTS_CALL_MISSING
    // otherwise). wineopenxr resolves the adapter LUID itself via DXGI.
    XrGraphicsBindingVulkanKHR vkBinding = { XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR };

    if (m_vulkanBinding) {
      XrGraphicsRequirementsVulkanKHR vkRequirements = { XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN_KHR };
      Logger::info("DxvkStereoXr: [vk] xrGetVulkanGraphicsRequirementsKHR");
      xr = m_xr.xrGetVulkanGraphicsRequirementsKHR(m_instance, m_systemId, &vkRequirements);

      if (xr < 0) {
        fail("xrGetVulkanGraphicsRequirementsKHR", xr);
        return false;
      }

      // DxvkXrProvider enabled the extensions DisplayXR is known to need
      // before this runtime was loaded; check them against its answer.
      PFN_xrGetVulkanInstanceExtensionsKHR getInstanceExts = nullptr;
      PFN_xrGetVulkanDeviceExtensionsKHR getDeviceExts = nullptr;

      if (loadFunction("xrGetVulkanInstanceExtensionsKHR", getInstanceExts)
       && loadFunction("xrGetVulkanDeviceExtensionsKHR", getDeviceExts)) {
        for (auto fn : { getInstanceExts, getDeviceExts }) {
          uint32_t length = 0u;

          if (fn(m_instance, m_systemId, 0u, &length, nullptr) < 0 || !length)
            continue;

          std::vector<char> names(length);

          if (fn(m_instance, m_systemId, length, &length, names.data()) >= 0) {
            Logger::info(str::format("DxvkStereoXr: Runtime asks for Vulkan ",
              fn == getInstanceExts ? "instance" : "device", " extensions: ", names.data()));
          }
        }
      }

      // The runtime must want the physical device the back buffer lives on
      VkInstance vkInstance = m_vkDevice->instance()->handle();
      VkPhysicalDevice wanted = VK_NULL_HANDLE;
      Logger::info("DxvkStereoXr: [vk] xrGetVulkanGraphicsDeviceKHR");
      xr = m_xr.xrGetVulkanGraphicsDeviceKHR(m_instance, m_systemId, vkInstance, &wanted);
      Logger::info(str::format("DxvkStereoXr: [vk] device query returned ", resultString(xr)));

      if (xr < 0) {
        fail("xrGetVulkanGraphicsDeviceKHR", xr);
        return false;
      }

      if (wanted != m_vkDevice->adapter()->handle()) {
        Logger::err(str::format("DxvkStereoXr: The runtime wants a different Vulkan physical device than DXVK's (",
          m_vkDevice->adapter()->info().deviceName, "), XR output disabled"));
        m_failed = true;
        return false;
      }

      const auto& queue = m_vkDevice->queues().graphics;
      vkBinding.instance         = vkInstance;
      vkBinding.physicalDevice   = m_vkDevice->adapter()->handle();
      vkBinding.device           = m_vkDevice->handle();
      vkBinding.queueFamilyIndex = queue.queueFamily;
      vkBinding.queueIndex       = queue.queueIndex;

      Logger::info(str::format("DxvkStereoXr: System ", m_systemId, ", Vulkan session on DXVK's device (",
        m_vkDevice->adapter()->info().deviceName, ", queue family ", queue.queueFamily,
        " index ", queue.queueIndex, ")"));
    } else {
      XrGraphicsRequirementsD3D11KHR requirements = { XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR };
      xr = m_xr.xrGetD3D11GraphicsRequirementsKHR(m_instance, m_systemId, &requirements);

      if (xr < 0) {
        fail("xrGetD3D11GraphicsRequirementsKHR", xr);
        return false;
      }

      Logger::info(str::format("DxvkStereoXr: System ", m_systemId, ", adapter LUID ",
        std::hex, requirements.adapterLuid.HighPart, ":", requirements.adapterLuid.LowPart, std::dec,
        ", min feature level ", std::hex, uint32_t(requirements.minFeatureLevel), std::dec));
    }

    // Session on our own D3D11 device. wineopenxr QIs IDXGIVkInteropDevice2
    // (= DXVK's IDXGIVkInteropDevice1, same GUID) from it and takes the
    // Vulkan instance/device/queue from there, so the runtime ends up on
    // exactly the VkDevice and VkQueue the back buffer lives on.
    XrGraphicsBindingD3D11KHR binding = { XR_TYPE_GRAPHICS_BINDING_D3D11_KHR };
    binding.device = m_d3d11Device;

    XrSessionCreateInfo sessionInfo = { XR_TYPE_SESSION_CREATE_INFO };
    sessionInfo.next = m_vulkanBinding
      ? static_cast<const void*>(&vkBinding)
      : static_cast<const void*>(&binding);
    sessionInfo.systemId = m_systemId;

    XrWin32WindowBindingCreateInfoDXR windowBinding = { XR_TYPE_WIN32_WINDOW_BINDING_CREATE_INFO_DXR };

    if (m_windowBindingEnabled && m_ownWindow) {
      windowBinding.windowHandle = m_window;
      binding.next = &windowBinding;
      vkBinding.next = &windowBinding;
      Logger::info(str::format("DxvkStereoXr: Session bound to the game window (",
        reinterpret_cast<uintptr_t>(m_window), "), the runtime presents into it"));
    } else if (m_windowBindingEnabled) {
      HWND overlay = m_overlay.wait();

      if (overlay) {
        windowBinding.windowHandle = overlay;
        binding.next = &windowBinding;
        vkBinding.next = &windowBinding;
        Logger::info(str::format("DxvkStereoXr: Session bound to an overlay over the game window (",
          reinterpret_cast<uintptr_t>(m_window), " -> ", reinterpret_cast<uintptr_t>(overlay), ")"));
      } else {
        Logger::warn("DxvkStereoXr: Could not create the overlay window, the runtime presents into its own window");
      }
    }

    Logger::info("DxvkStereoXr: [vk] xrCreateSession");
    xr = m_xr.xrCreateSession(m_instance, &sessionInfo, &m_session);
    Logger::info(str::format("DxvkStereoXr: [vk] xrCreateSession returned ", resultString(xr)));

    if (xr < 0 || !m_session) {
      m_session = XR_NULL_HANDLE;
      fail("xrCreateSession", xr);
      return false;
    }

    // LOCAL space: for a flat-display runtime its origin is the display
    // centre, so the located view poses are each eye's position relative
    // to the display in metres (z = viewer distance), which is what the
    // parameter derivation needs (M2-DESIGN §3). VIEW space would only
    // give head-relative eyes. Identity pose.
    XrReferenceSpaceCreateInfo spaceInfo = { XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
    spaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    spaceInfo.poseInReferenceSpace.orientation = { 0.0f, 0.0f, 0.0f, 1.0f };
    spaceInfo.poseInReferenceSpace.position    = { 0.0f, 0.0f, 0.0f };

    xr = m_xr.xrCreateReferenceSpace(m_session, &spaceInfo, &m_space);

    if (xr < 0 || !m_space) {
      m_space = XR_NULL_HANDLE;
      fail("xrCreateReferenceSpace", xr);
      return false;
    }

    Logger::info("DxvkStereoXr: Session created, waiting for READY");
    return true;
  }


  bool DxvkStereoXr::runtimeOffersExtension(
    const char*                       name) {
    // xrEnumerateInstanceExtensionProperties is a pre-instance function,
    // resolved with a null instance like xrCreateInstance. Nothing in
    // here is fatal: a runtime that cannot answer is treated as not
    // offering the extension and the legacy path is kept.
    PFN_xrVoidFunction proc = nullptr;
    XrResult xr = m_xr.xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties", &proc);

    if (xr < 0 || !proc) {
      Logger::warn(str::format("DxvkStereoXr: xrGetInstanceProcAddr(xrEnumerateInstanceExtensionProperties) failed: ",
        resultString(xr), ", assuming ", name, " is not offered"));
      return false;
    }

    m_xr.xrEnumerateInstanceExtensionProperties = reinterpret_cast<PFN_xrEnumerateInstanceExtensionProperties>(proc);

    uint32_t count = 0u;
    xr = m_xr.xrEnumerateInstanceExtensionProperties(nullptr, 0u, &count, nullptr);

    if (xr < 0) {
      Logger::warn(str::format("DxvkStereoXr: xrEnumerateInstanceExtensionProperties failed: ",
        resultString(xr), ", assuming ", name, " is not offered"));
      return false;
    }

    XrExtensionProperties init = { };
    init.type = XR_TYPE_EXTENSION_PROPERTIES;

    std::vector<XrExtensionProperties> properties(count, init);

    if (count) {
      xr = m_xr.xrEnumerateInstanceExtensionProperties(nullptr, count, &count, properties.data());

      if (xr < 0) {
        Logger::warn(str::format("DxvkStereoXr: xrEnumerateInstanceExtensionProperties failed: ",
          resultString(xr), ", assuming ", name, " is not offered"));
        return false;
      }

      properties.resize(count);
    }

    for (const auto& ext : properties) {
      // Bounded compare: the name is a fixed-size buffer
      if (std::strncmp(ext.extensionName, name, XR_MAX_EXTENSION_NAME_SIZE) == 0) {
        Logger::info(str::format("DxvkStereoXr: Runtime offers ", name, " v", ext.extensionVersion,
          " (", properties.size(), " instance extensions)"));
        return true;
      }
    }

    Logger::info(str::format("DxvkStereoXr: Runtime lists ", properties.size(),
      " instance extensions, ", name, " not among them"));
    return false;
  }


  void DxvkStereoXr::queryDisplayInfo() {
    // xrGetSystemProperties needs only instance + system id. The system
    // name is worth a log line on any runtime; XrDisplayInfoDXR is
    // chained only while the extension is enabled (a runtime must not
    // write a struct of an extension the instance did not enable, and a
    // non-DisplayXR runtime would not know it). Nothing here is fatal:
    // without a usable physical width updateStereoParams keeps the
    // fov-derived shift - with a WARN, since RAW views make that fov
    // advisory.
    m_displayInfoValid = false;
    m_displayInfo = XrDisplayInfoDXR { };
    m_displayInfo.type = XR_TYPE_DISPLAY_INFO_DXR;

    XrSystemProperties systemProps = { XR_TYPE_SYSTEM_PROPERTIES };

    if (m_displayInfoEnabled)
      systemProps.next = &m_displayInfo;

    XrResult xr = m_xr.xrGetSystemProperties(m_instance, m_systemId, &systemProps);

    if (xr < 0) {
      Logger::warn(str::format("DxvkStereoXr: xrGetSystemProperties failed: ", resultString(xr)));
    } else {
      Logger::info(str::format("DxvkStereoXr: System '", systemProps.systemName, "', vendor ", systemProps.vendorId,
        ", max swapchain ", systemProps.graphicsProperties.maxSwapchainImageWidth, "x",
        systemProps.graphicsProperties.maxSwapchainImageHeight,
        ", position tracking ", systemProps.trackingProperties.positionTracking ? "yes" : "no"));
    }

    if (!m_displayInfoEnabled)
      return;

    const XrExtent2Df& size    = m_displayInfo.displaySizeMeters;
    const XrVector3f&  nominal = m_displayInfo.nominalViewerPositionInDisplaySpace;

    m_displayInfoValid = xr >= 0
      && std::isfinite(size.width)  && size.width  > 0.0f
      && std::isfinite(size.height) && size.height >= 0.0f;

    if (m_displayInfoValid) {
      Logger::info(str::format("DxvkStereoXr: Display info: ", size.width, " x ", size.height, " m (",
        m_displayInfo.displayPixelWidth, "x", m_displayInfo.displayPixelHeight, " px), nominal viewer (",
        nominal.x, ", ", nominal.y, ", ", nominal.z, ") m, recommended view scale ",
        m_displayInfo.recommendedViewScaleX, " x ", m_displayInfo.recommendedViewScaleY));
    } else {
      Logger::warn(str::format("DxvkStereoXr: ", XR_DXR_DISPLAY_INFO_EXTENSION_NAME,
        " is enabled but no physical display width came back (", size.width, " x ", size.height,
        " m): the located views are RAW and their fov advisory, so the fov-derived fallback may be"
        " meaningless - set d3d11.stereoXrRawViews = False to go back to the legacy rig"));
    }
  }


  bool DxvkStereoXr::createSwapchain(
    const Rc<DxvkImage>&              backBuffer,
          DXGI_FORMAT                 backBufferFormat) {
    // wineopenxr maps the runtime's Vulkan formats to DXGI formats for a
    // D3D11 session, so we see and pass DXGI_FORMAT values here.
    uint32_t formatCount = 0u;
    XrResult xr = m_xr.xrEnumerateSwapchainFormats(m_session, 0u, &formatCount, nullptr);

    if (xr < 0) {
      fail("xrEnumerateSwapchainFormats", xr);
      return false;
    }

    std::vector<int64_t> formats(formatCount);

    if (formatCount) {
      xr = m_xr.xrEnumerateSwapchainFormats(m_session, formatCount, &formatCount, formats.data());

      if (xr < 0) {
        fail("xrEnumerateSwapchainFormats", xr);
        return false;
      }

      formats.resize(formatCount);
    }

    // The declared format is the encoding the runtime assumes for the
    // bytes we hand it (OpenXR semantics: a UNORM swapchain holds linear
    // data that the runtime encodes for the display, an _SRGB one holds
    // display-encoded data that passes through). A game's back buffer
    // holds display-encoded values whatever its format says, so the
    // colour-correct declaration is an sRGB format. M2a declared the back
    // buffer's own format: fine for the runtime's in-process present
    // (non-decoding view, M2-DESIGN §2), but its atlas/compose path took
    // a 10-bit deferred renderer's output for linear data and encoded it
    // a second time (mean luminance 87 vs 25 for the game's own frame).
    // A Vulkan session offers VkFormat values: plan in DXGI terms (the
    // formats this hand-off can use), createRuntimeSwapchain maps back.
    if (m_vulkanBinding) {
      std::vector<int64_t> dxgiFormats;

      for (int64_t format : formats) {
        DXGI_FORMAT dxgi = dxgiFromVkFormat(VkFormat(format));

        if (dxgi != DXGI_FORMAT_UNKNOWN)
          dxgiFormats.push_back(int64_t(dxgi));
      }

      formats = std::move(dxgiFormats);
    }

    std::vector<SwapchainPlan> plans = planSwapchainFormats(backBufferFormat, formats);

    if (plans.empty()) {
      std::string list;

      for (int64_t format : formats)
        list += str::format(" ", format);

      Logger::err(str::format("DxvkStereoXr: No usable swapchain format for back buffer format ",
        uint32_t(backBufferFormat), ", runtime offers:", list));
      fail("xrEnumerateSwapchainFormats", XR_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED);
      return false;
    }

    // Whether a plan works is only known once the runtime images are
    // wrapped: a blit needs COLOR_ATTACHMENT usage on the imported image
    // (wineopenxr's bind flags), a copy needs matching texel layouts.
    std::string rejected;

    for (const auto& plan : plans) {
      if (!createRuntimeSwapchain(backBuffer, plan))
        return false;

      std::string why;

      if (validateTransfer(backBuffer, plan, why)) {
        m_swapchainTransfer     = plan.transfer;
        m_swapchainDeclaredSrgb = plan.declaredSrgb;

        Rc<DxvkImage> first;

        for (const auto& image : m_images) {
          if (image != nullptr) {
            first = image;
            break;
          }
        }

        Logger::info(str::format("DxvkStereoXr: Swapchain ", m_swapchainExtent.width, "x", m_swapchainExtent.height,
          " format ", plan.format, plan.declaredSrgb ? " (declared sRGB)" : " (declared non-sRGB)",
          " for back buffer format ", uint32_t(backBufferFormat), " via ", transferName(plan.transfer),
          ", arraySize 2, ", m_images.size(), " images",
          first != nullptr ? str::format(" (VkFormat ", first->info().format, ", layers ", first->info().numLayers,
            ", usage 0x", std::hex, first->info().usage, std::dec, ")") : std::string()));

        if (plan.fallbackReason && !std::exchange(m_warnedFormatFallback, true)) {
          Logger::warn(str::format("DxvkStereoXr: Fallback for back buffer format ", uint32_t(backBufferFormat),
            ": ", plan.fallbackReason, rejected.empty() ? std::string() : str::format("; rejected:", rejected)));
        }

        return true;
      }

      rejected += str::format(" [", plan.format, " via ", transferName(plan.transfer), ": ", why, "]");
      destroySwapchain();
    }

    Logger::err(str::format("DxvkStereoXr: No runtime swapchain format works for back buffer format ",
      uint32_t(backBufferFormat), ":", rejected));
    fail("xrCreateSwapchain", XR_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED);
    return false;
  }


  std::vector<DxvkStereoXr::SwapchainPlan> DxvkStereoXr::planSwapchainFormats(
          DXGI_FORMAT                 backBufferFormat,
    const std::vector<int64_t>&       offeredFormats) const {
    auto offered = [&offeredFormats] (DXGI_FORMAT format) {
      return std::find(offeredFormats.begin(), offeredFormats.end(), int64_t(format)) != offeredFormats.end();
    };

    std::vector<SwapchainPlan> plans;

    // First mention of a format wins, so the order below is the preference
    auto add = [&plans] (DXGI_FORMAT format, DxvkStereoXrTransfer transfer, bool declaredSrgb, const char* fallbackReason) {
      for (const auto& plan : plans) {
        if (plan.format == int64_t(format) && plan.transfer == transfer)
          return;
      }

      SwapchainPlan plan;
      plan.format         = int64_t(format);
      plan.transfer       = transfer;
      plan.declaredSrgb   = declaredSrgb;
      plan.fallbackReason = fallbackReason;
      plans.push_back(plan);
    };

    static const DXGI_FORMAT srgbFormats[] = {
      DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
      DXGI_FORMAT_B8G8R8A8_UNORM_SRGB,
    };

    static const DXGI_FORMAT unormFormats[] = {
      DXGI_FORMAT_R8G8B8A8_UNORM,
      DXGI_FORMAT_B8G8R8A8_UNORM,
    };

    const DXGI_FORMAT family  = formatFamily(backBufferFormat);
    const DXGI_FORMAT sibling = srgbSibling(backBufferFormat);

    // FLOAT back buffers (scRGB / HDR) are out of scope. Their own format
    // is kept when the runtime lists it (M2a behaviour, the runtime reads
    // linear scRGB, right or wrong); otherwise the values are handed on
    // as SDR display-encoded through the blit, which is also what the
    // swap chain's present does for them under SRGB_NONLINEAR but is
    // wrong for real HDR content.
    const char* floatReason = isFloatFormat(backBufferFormat)
      ? "FLOAT (scRGB/HDR) back buffers are not supported by the OpenXR hand-off, "
        "keeping the raw format if the runtime lists it, else treating the content as SDR display-encoded"
      : nullptr;

    if (floatReason && offered(backBufferFormat))
      add(backBufferFormat, DxvkStereoXrTransfer::Copy, false, floatReason);

    // 1. The sRGB sibling of the back buffer format (itself, for an sRGB
    //    back buffer): same bytes, correct declaration, plain copy.
    if (sibling != DXGI_FORMAT_UNKNOWN && offered(sibling))
      add(sibling, DxvkStereoXrTransfer::Copy, true, nullptr);

    // 2. Any 8-bit sRGB format via the blitter: the intended path for
    //    back buffers without a sibling (R10G10B10A2_UNORM), and the only
    //    colour-correct one when the runtime lists the other channel
    //    order. The shader decodes, the sRGB attachment re-encodes.
    for (DXGI_FORMAT format : srgbFormats) {
      if (offered(format))
        add(format, DxvkStereoXrTransfer::Blit, true, floatReason);
    }

    // 3. Nothing below is declared sRGB: the runtime takes the
    //    display-encoded bytes for linear data and encodes them again.
    const char* unormReason = "the runtime lists no 8-bit sRGB swapchain format, declaring a non-sRGB one; "
      "the runtime will treat the display-encoded bytes as linear and the output comes out washed out";

    // 3a. The back buffer's own format: M2a behaviour, full precision.
    if (offered(backBufferFormat))
      add(backBufferFormat, DxvkStereoXrTransfer::Copy, false, unormReason);

    // 3b. 8-bit UNORM, copied within the family, blitted across.
    for (DXGI_FORMAT format : unormFormats) {
      if (offered(format)) {
        bool sameFamily = family != DXGI_FORMAT_UNKNOWN && formatFamily(format) == family;
        add(format, sameFamily ? DxvkStereoXrTransfer::Copy : DxvkStereoXrTransfer::Blit, false, unormReason);
      }
    }

    return plans;
  }


  bool DxvkStereoXr::createRuntimeSwapchain(
    const Rc<DxvkImage>&              backBuffer,
    const SwapchainPlan&              plan) {
    VkExtent2D target = targetSwapchainExtent(backBuffer);
    VkExtent3D extent = { target.width, target.height, 1u };

    if (target.width != backBuffer->info().extent.width || target.height != backBuffer->info().extent.height) {
      Logger::info(str::format("DxvkStereoXr: Swapchain at the recommended view size ", target.width, "x", target.height,
        " (back buffer ", backBuffer->info().extent.width, "x", backBuffer->info().extent.height, ")"));
    }

    // COLOR_ATTACHMENT is what the blit path renders through (wineopenxr
    // turns it into D3D11_BIND_RENDER_TARGET on the wrapped texture),
    // TRANSFER_DST what the copy path needs.
    XrSwapchainCreateInfo swapchainInfo = { XR_TYPE_SWAPCHAIN_CREATE_INFO };
    swapchainInfo.usageFlags  = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT
                              | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    swapchainInfo.format      = m_vulkanBinding
      ? int64_t(vkFromDxgiFormat(DXGI_FORMAT(plan.format)))
      : plan.format;
    swapchainInfo.sampleCount = 1u;
    swapchainInfo.width       = extent.width;
    swapchainInfo.height      = extent.height;
    swapchainInfo.faceCount   = 1u;
    swapchainInfo.arraySize   = 2u;
    swapchainInfo.mipCount    = 1u;

    XrResult xr = m_xr.xrCreateSwapchain(m_session, &swapchainInfo, &m_swapchain);

    if (xr < 0 || !m_swapchain) {
      m_swapchain = XR_NULL_HANDLE;
      fail("xrCreateSwapchain", xr);
      return false;
    }

    m_swapchainExtent = { extent.width, extent.height };
    m_swapchainFormat = plan.format;

    // Images. For a D3D11 session wineopenxr wraps each runtime VkImage
    // in a D3D11Texture2D on our device (CreateTexture2DFromVkImage) with
    // ArraySize = 2; an imported image is never stereo-tagged, so this is
    // a plain two-layer image we can address layer by layer.
    uint32_t imageCount = 0u;
    xr = m_xr.xrEnumerateSwapchainImages(m_swapchain, 0u, &imageCount, nullptr);

    if (xr < 0 || !imageCount) {
      fail("xrEnumerateSwapchainImages", xr < 0 ? xr : XR_ERROR_RUNTIME_FAILURE);
      return false;
    }

    if (m_vulkanBinding)
      return importVulkanSwapchainImages(imageCount, VkFormat(swapchainInfo.format), extent);

    std::vector<XrSwapchainImageD3D11KHR> images(imageCount,
      XrSwapchainImageD3D11KHR { XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR, nullptr, nullptr });

    xr = m_xr.xrEnumerateSwapchainImages(m_swapchain, imageCount, &imageCount,
      reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data()));

    if (xr < 0) {
      fail("xrEnumerateSwapchainImages", xr);
      return false;
    }

    images.resize(imageCount);

    for (const auto& image : images) {
      Rc<DxvkImage> dxvkImage;

      if (image.texture) {
        image.texture->AddRef();
        dxvkImage = m_resolver(image.texture);
      }

      if (dxvkImage == nullptr)
        Logger::warn("DxvkStereoXr: Runtime swapchain image is not a DXVK texture, layer will stay unwritten");

      m_textures.push_back(image.texture);
      m_images.push_back(std::move(dxvkImage));
    }

    return true;
  }


  bool DxvkStereoXr::validateTransfer(
    const Rc<DxvkImage>&              backBuffer,
    const SwapchainPlan&              plan,
          std::string&                why) const {
    Rc<DxvkImage> image;

    for (const auto& i : m_images) {
      if (i != nullptr) {
        image = i;
        break;
      }
    }

    // Nothing we could write either way; createRuntimeSwapchain warned
    if (image == nullptr)
      return true;

    switch (plan.transfer) {
      case DxvkStereoXrTransfer::Copy: {
        if (backBuffer->info().sampleCount != VK_SAMPLE_COUNT_1_BIT) {
          why = "a multisampled back buffer cannot be copied";
          return false;
        }

        if (image->info().extent.width != backBuffer->info().extent.width
         || image->info().extent.height != backBuffer->info().extent.height) {
          why = "the runtime image is smaller than the back buffer (view scale), a copy cannot resize";
          return false;
        }

        if (!formatsCopyCompatible(image->info().format, backBuffer->info().format)) {
          why = str::format("runtime VkFormat ", image->info().format,
            " is not copy-compatible with back buffer VkFormat ", backBuffer->info().format);
          return false;
        }

        return true;
      }

      case DxvkStereoXrTransfer::Blit: {
        // The runtime created the VkImage; DXVK's imported image reports
        // the usage wineopenxr derived from the bind flags it passed.
        if (!(image->info().usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) {
          why = "runtime image was imported without COLOR_ATTACHMENT usage (no D3D11_BIND_RENDER_TARGET on the wrapped texture)";
          return false;
        }

        if (!(backBuffer->info().usage & VK_IMAGE_USAGE_SAMPLED_BIT)) {
          why = "back buffer has no SAMPLED usage";
          return false;
        }

        if (image->info().sampleCount != VK_SAMPLE_COUNT_1_BIT) {
          why = "runtime image is multisampled";
          return false;
        }

        return true;
      }
    }

    why = "unknown transfer";
    return false;
  }


  void DxvkStereoXr::destroySwapchain() {
    m_images.clear();

    if (m_swapchain) {
      XrResult xr = m_xr.xrDestroySwapchain(m_swapchain);

      if (xr < 0)
        Logger::warn(str::format("DxvkStereoXr: xrDestroySwapchain failed: ", resultString(xr)));

      m_swapchain = XR_NULL_HANDLE;
    }

    // Release after the runtime dropped its own references
    for (ID3D11Texture2D* texture : m_textures) {
      if (texture)
        texture->Release();
    }

    m_textures.clear();

    m_swapchainExtent = { 0u, 0u };
    m_swapchainFormat = 0;
    m_acquiredIndex = ~0u;
    m_warnedFormatMismatch = false;
  }


  void DxvkStereoXr::pollEvents() {
    while (!m_failed) {
      m_eventBuffer.type = XR_TYPE_EVENT_DATA_BUFFER;
      m_eventBuffer.next = nullptr;

      XrResult xr = m_xr.xrPollEvent(m_instance, &m_eventBuffer);

      if (xr == XR_EVENT_UNAVAILABLE)
        break;

      if (xr < 0) {
        fail("xrPollEvent", xr);
        break;
      }

      switch (m_eventBuffer.type) {
        case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED:
          handleSessionStateChanged(*reinterpret_cast<const XrEventDataSessionStateChanged*>(&m_eventBuffer));
          break;

        case XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING:
          Logger::err("DxvkStereoXr: Instance loss pending, XR output disabled");
          teardown();
          m_failed = true;
          break;

        default:
          break;
      }
    }
  }


  void DxvkStereoXr::handleSessionStateChanged(
    const XrEventDataSessionStateChanged& event) {
    if (event.session != m_session)
      return;

    Logger::info(str::format("DxvkStereoXr: Session state ", sessionStateName(m_sessionState),
      " -> ", sessionStateName(event.state)));

    m_sessionState = event.state;

    switch (event.state) {
      case XR_SESSION_STATE_READY: {
        XrSessionBeginInfo beginInfo = { XR_TYPE_SESSION_BEGIN_INFO };
        beginInfo.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;

        XrResult xr = m_xr.xrBeginSession(m_session, &beginInfo);

        if (xr < 0) {
          fail("xrBeginSession", xr);
          return;
        }

        m_sessionRunning = true;
      } break;

      case XR_SESSION_STATE_STOPPING: {
        XrResult xr = m_xr.xrEndSession(m_session);

        if (xr < 0)
          Logger::warn(str::format("DxvkStereoXr: xrEndSession failed: ", resultString(xr)));

        m_sessionRunning = false;
        m_acquiredIndex = ~0u;

        // No views get located until the session runs again; the
        // owner falls back to its configured shift in the meantime.
        invalidateStereoParams();
      } break;

      case XR_SESSION_STATE_LOSS_PENDING:
      case XR_SESSION_STATE_EXITING:
        // M2a: no recovery, fall back to the plain stereo present for good
        Logger::warn("DxvkStereoXr: Session ending, falling back to the swap chain's stereo present");
        teardown();
        m_failed = true;
        break;

      default:
        break;
    }
  }


  void DxvkStereoXr::updateStereoParams() {
    // M2-DESIGN §3. The fork applies x_clip += sep * (w - conv) per eye,
    // and three things can feed it, in order of preference:
    //
    // RAW-RIG path (XR_DXR_view_rig result channel, tracked viewer). The
    // runtime reports the display processor's eyes verbatim in display
    // space - metres, origin at the display centre, +X right, +Y up, +Z
    // toward the viewer (XR_DXR_view_rig.h:155) - together with the
    // canvas it resolved for this session, i.e. the game's window on the
    // panel: a pixel rect from the display's top-left corner and its
    // physical size (XR_DXR_view_rig.h:160-162). It is filled whenever
    // eye positions exist, hosted session or not (oxr_session.c:3842),
    // so no runtime knob is needed. With
    //
    //   Wc = canvasSizeMeters.width / 2
    //   cx = ((rect.x + rect.width / 2) - displayPixelWidth / 2) * metresPerPixel
    //
    // (the canvas centre's x offset from the display centre, in metres;
    // displayPixelWidth and metresPerPixel come from the display_info
    // query, the latter falling back to canvasSizeMeters / canvasRectPx,
    // which is the same panel), the shift and convergence are
    //
    //   sep_i = (x_i - cx) / Wc
    //   conv  = mean |z_i|
    //
    // the eye's offset over the WINDOW's half-width in clip units per w,
    // pan for an off-centre window included (the same quantity the two
    // paths below approximate). Without a rect, or with a zero one, cx = 0
    // and Wc falls back to the display half-width. y is ignored: the
    // shift is horizontal only. The located XrView is not consulted here
    // and goes to xrEndFrame untouched.
    //
    // RAW path (XR_DXR_display_info enabled and the physical width
    // known). The located pose is the display processor's eye relative
    // to the display plane, in metres: origin at the display centre,
    // +X right, +Y up, +Z toward the viewer, identity orientation
    // (XR_DXR_display_info.md § "RAW Mode", ADR-024 Amendment 1). With
    // W = half the physical display width,
    //
    //   sep  = x_eye / W
    //   conv = mean |z_eye|
    //
    // The display is the convergence plane and W the half-width of the
    // view plane at that distance; an eye left of the display centre
    // (x < 0) gets sep < 0 = the left eye, matching the sepL = -separation
    // convention of the push data. (Strictly W should be the half-width
    // of the game's WINDOW on the panel, which is what the raw-rig path
    // has; the display width is the full-screen case.)
    //
    // FOV path (legacy render-ready rig; also RAW with no width). Per
    // eye, with tanL = -tan(angleLeft) and tanR = tan(angleRight), both
    // positive for a frustum that contains its own axis (OpenXR angles
    // are signed, left < 0):
    //
    //   sep = (tanL - tanR) / (tanL + tanR)
    //
    // is the same clip-space shift read off the asymmetric frustum, sign
    // included (for a Kooima frustum tanL = (W + x) / z and
    // tanR = (W - x) / z, so this IS x / W). The distance again comes
    // from the located z: the LOCAL origin is the display centre for a
    // flat-display runtime (m_space, see initInstance), so |z| is the
    // viewer distance. (VIEW space would only give head-relative eyes,
    // x = +-IPD/2, which says nothing about where the viewer is.)
    //
    // All paths log the fov-only distance 2 x / (tanL - tanR) as a
    // cross-check, and the raw paths log the fov-derived sep next to
    // their own. In RAW mode the fov is advisory, so a degenerate one
    // never blocks a raw derivation. The two eyes' distances are
    // averaged. Nothing is smoothed; the owner pushes the values as they
    // come, and applies its separation gain after.
    constexpr float MinTangentSum     = 1e-4f;
    constexpr float MinTangentDiff    = 1e-6f;
    constexpr float MinDistance       = 1e-3f;
    constexpr float MinEyeSpacing = 0.01f;
    constexpr float MinViewerDistance = 0.1f;

    float displayHalfWidth = m_displayInfoEnabled && m_displayInfoValid
      ? 0.5f * m_displayInfo.displaySizeMeters.width
      : 0.0f;
    float displayHalfHeight = m_displayInfoEnabled && m_displayInfoValid
      ? 0.5f * m_displayInfo.displaySizeMeters.height
      : 0.0f;

    // --- raw-rig: the view_rig result channel ---
    //
    // The struct is re-zeroed before every locate (renderLayer), so one
    // the runtime did not write - or wineopenxr did not forward - reads
    // as eyeCountOutput 0 and falls through. isTracking is the DP's
    // tracker lock; the nominal-viewer eyes it reports without one are
    // no better than the fov rig. A tracked eye still has to be finite
    // and in front of the display, as on the RAW path below.
    std::array<float, 2> sepRig = { };
    float rigConvergence = 0.0f;
    float rigHalfWidth   = 0.0f;
    float rigCenterX     = 0.0f;
    float rigHalfHeight  = 0.0f;
    float rigCenterY     = 0.0f;
    float sepYRig        = 0.0f;
    bool  rawRig         = false;
    bool  rigDropped     = false;
    const char* rigReason = nullptr;

    if (m_viewRigEnabled) {
      const XrViewDisplayRawDXR& r = m_viewRaw;

      if (r.eyeCountOutput < 2u) {
        rigReason = r.eyeCountOutput
          ? "fewer than two raw eyes"
          : "raw struct not written (runtime wrote nothing, or wineopenxr did not forward it)";

        // The unmistakable thunk signature: our struct is intact (type
        // untouched, nothing written) after a successful locate while
        // the older XrViewEyeTrackingStateDXR on the same chain came back
        // saying a viewer IS tracked - the runtime had eyes to report and
        // this struct never reached it (or its copy-back was dropped).
        // One WARN per session, never per frame.
        if (r.eyeCountOutput == 0u && r.type == XR_TYPE_VIEW_DISPLAY_RAW_DXR && m_eyeTrackingState.isTracking) {
          rigDropped = true;

          if (!std::exchange(m_warnedRawRigDropped, true))
            Logger::warn("DxvkStereoXr: XrViewDisplayRawDXR not filled (dropped by the OpenXR thunk?) - falling back to the fov path");
        }
      } else if (!r.isTracking) {
        rigReason = "no tracker lock, nominal-viewer eyes";
      } else {
        for (uint32_t i = 0; i < 2u && !rigReason; i++) {
          const XrVector3f& eye = r.rawEyes[i];

          if (!std::isfinite(eye.x) || !std::isfinite(eye.z) || std::abs(eye.z) <= MinViewerDistance)
            rigReason = "raw eye not finite or not at a plausible distance";
        }

        // A tracked pair at one point (seen from a display plug-in as the
        // tracker loses the face: both eyes at the nominal centre, still
        // "tracking") would render identical eyes, which automatic 2D then
        // takes for a flat picture
        if (!rigReason) {
          float dx = r.rawEyes[1].x - r.rawEyes[0].x;
          float dy = r.rawEyes[1].y - r.rawEyes[0].y;
          float dz = r.rawEyes[1].z - r.rawEyes[0].z;

          // The located views carry the same pair, so no fallback either:
          // keep the last parameters until the tracker has two eyes again
          if (!(dx * dx + dy * dy + dz * dz >= MinEyeSpacing * MinEyeSpacing)) {
            if (!std::exchange(m_warnedCoincidentEyes, true))
              Logger::info("DxvkStereoXr: tracked eyes at one point (tracker losing the face?), keeping the last eye parameters");
            return;
          }
        }
      }

      if (!rigReason) {
        float canvasWidth = std::isfinite(r.canvasSizeMeters.width) && r.canvasSizeMeters.width > 0.0f
          ? r.canvasSizeMeters.width : 0.0f;

        float canvasHeight = std::isfinite(r.canvasSizeMeters.height) && r.canvasSizeMeters.height > 0.0f
          ? r.canvasSizeMeters.height : 0.0f;

        int32_t rectW = r.canvasRectPx.extent.width;
        int32_t rectH = r.canvasRectPx.extent.height;
        bool haveRect = rectW > 0 && rectH > 0;

        if (haveRect && canvasWidth > 0.0f) {
          rigHalfWidth = 0.5f * canvasWidth;
          rigHalfHeight = canvasHeight > 0.0f ? 0.5f * canvasHeight : displayHalfHeight;

          // Display centre in the rect's pixel frame. Metres per pixel
          // from display_info when it is there, else from the canvas's
          // own rect/size pair (same panel, same value).
          uint32_t displayPx = m_displayInfoEnabled && m_displayInfoValid
            ? m_displayInfo.displayPixelWidth : 0u;

          if (displayPx) {
            float metresPerPixel = displayHalfWidth > 0.0f
              ? 2.0f * displayHalfWidth / float(displayPx)
              : canvasWidth / float(rectW);

            rigCenterX = (float(r.canvasRectPx.offset.x) + 0.5f * float(rectW) - 0.5f * float(displayPx)) * metresPerPixel;

            // Pixel rows run down, display-space y up
            uint32_t displayPy = m_displayInfo.displayPixelHeight;

            if (displayPy)
              rigCenterY = -(float(r.canvasRectPx.offset.y) + 0.5f * float(rectH) - 0.5f * float(displayPy)) * metresPerPixel;
          }
          // else: the display's pixel width is unknown, so the canvas is
          // taken as centred (cx = 0) - right for full-screen, a pan
          // error for an off-centre window.
        } else {
          // No rect: the canvas metres still describe the session's
          // canvas (the full display for a hosted session), else the
          // display half-width from display_info.
          rigHalfWidth = canvasWidth > 0.0f ? 0.5f * canvasWidth : displayHalfWidth;
          rigHalfHeight = canvasHeight > 0.0f ? 0.5f * canvasHeight : displayHalfHeight;
        }

        if (rigHalfWidth > 0.0f && std::isfinite(rigCenterX)) {
          for (uint32_t i = 0; i < 2u; i++) {
            sepRig[i] = (r.rawEyes[i].x - rigCenterX) / rigHalfWidth;
            rigConvergence += std::abs(r.rawEyes[i].z);
          }

          rigConvergence *= 0.5f;
          rawRig = std::isfinite(sepRig[0]) && std::isfinite(sepRig[1]) && std::isfinite(rigConvergence);

          // Vertical: the eyes' mean height over the canvas centre
          if (rigHalfHeight > 0.0f && std::isfinite(rigCenterY)) {
            sepYRig = (0.5f * (r.rawEyes[0].y + r.rawEyes[1].y) - rigCenterY) / rigHalfHeight;

            if (!std::isfinite(sepYRig))
              sepYRig = 0.0f;
          }

          if (!rawRig)
            rigReason = "raw shift not finite";
        } else {
          rigReason = "no canvas or display width";
        }
      }

      if (rawRig) {
        m_warnedRawRigFallback = false;
      } else if (!rigDropped && !std::exchange(m_warnedRawRigFallback, true)) {
        Logger::info(str::format("DxvkStereoXr: view_rig raw channel not usable (", rigReason,
          "), falling back to the located views"));
      }
    }

    // --- RAW from the located views (display_info) ---
    float halfWidth = displayHalfWidth;
    bool raw = !rawRig && halfWidth > 0.0f;

    // Sanity gate: the runtime only hands a hosted session display-relative
    // eyes when it actually tracks a viewer; otherwise the located poses
    // are a rig head's small offsets about the LOCAL origin (z = 0), and
    // x / W would be nonsense. Require tracking and a plausible viewer
    // distance on both eyes, else stay on the fov path.
    if (raw) {
      bool plausible = m_eyeTrackingState.isTracking;

      for (uint32_t i = 0; i < m_views.size() && plausible; i++)
        plausible = std::abs(m_views[i].pose.position.z) > MinViewerDistance;

      if (!plausible) {
        raw = false;

        if (!std::exchange(m_warnedRawUntracked, true))
          Logger::info("DxvkStereoXr: RAW views without a tracked viewer at a plausible distance, using the fov path");
      }
    }

    if (m_displayInfoEnabled && !rawRig && !raw && halfWidth <= 0.0f && !std::exchange(m_warnedRawFallback, true))
      Logger::warn("DxvkStereoXr: RAW views but no physical display width, deriving the shift from the advisory fov");

    std::array<float, 2> sepFov  = { };
    std::array<float, 2> sepRaw  = { };
    std::array<float, 2> fovDist = { };
    std::array<bool,  2> fovUsable = { };
    std::array<float, 2> sepYFov = { };
    std::array<float, 2> sepYRaw = { };

    float convergenceSum = 0.0f;
    uint32_t convergenceCount = 0u;

    for (uint32_t i = 0; i < m_views.size(); i++) {
      const XrFovf&     fov = m_views[i].fov;
      const XrVector3f& eye = m_views[i].pose.position;

      float tanL = -std::tan(fov.angleLeft);
      float tanR =  std::tan(fov.angleRight);
      float sum  = tanL + tanR;
      float diff = tanL - tanR;

      bool fovOk = sum > MinTangentSum && std::isfinite(diff);

      // Degenerate or non-finite frustum on the fov path: keep the last parameters
      if (!fovOk && !raw && !rawRig) {
        if (!std::exchange(m_warnedDegenerateFov, true)) {
          Logger::warn(str::format("DxvkStereoXr: View ", i, " has a degenerate fov (",
            fov.angleLeft, ", ", fov.angleRight, "), keeping the last eye parameters"));
        }

        return;
      }

      // Vertical, same construction: (tanD - tanU) / (tanD + tanU) = y / H
      float tanD = -std::tan(fov.angleDown);
      float tanU =  std::tan(fov.angleUp);
      float sumY = tanD + tanU;

      if (sumY > MinTangentSum && std::isfinite(tanD - tanU))
        sepYFov[i] = (tanD - tanU) / sumY;

      if (raw && displayHalfHeight > 0.0f && std::isfinite(eye.y))
        sepYRaw[i] = eye.y / displayHalfHeight;

      if (fovOk) {
        sepFov[i] = diff / sum;
        fovUsable[i] = true;

        // Cross-check from the frustum alone: tanL - tanR = 2 x / z
        fovDist[i] = std::abs(diff) > MinTangentDiff
          ? 2.0f * eye.x / diff
          : 0.0f;
      }

      if (raw && std::isfinite(eye.x))
        sepRaw[i] = eye.x / halfWidth;

      // Viewer distance = eye z from the display plane (RAW) or in
      // LOCAL space (legacy). An eye at z ~ 0 cannot be in front of the
      // display; leave the convergence to the other eye or the previous
      // frame.
      float distance = std::abs(eye.z);

      if (std::isfinite(distance) && distance > MinDistance) {
        convergenceSum += distance;
        convergenceCount += 1u;
      }
    }

    m_warnedDegenerateFov = false;

    // Under RAW the runtime's per-eye fov is the Kooima frustum of the
    // game's own window on the panel, so (tanL - tanR) / (tanL + tanR) is
    // the eye's offset over the WINDOW's half-width, pan for an off-centre
    // window included; x / W (display half-width) is only right when the
    // window fills the display. Prefer the fov whenever it is usable.
    // A symmetric frustum (eye exactly on the window axis) is a legitimate
    // zero, so usability is the frustum's validity, not a non-zero value.
    bool rawFromFov = raw && fovUsable[0] && fovUsable[1]
      && std::isfinite(sepFov[0]) && std::isfinite(sepFov[1]);

    ParamSource source = rawRig
      ? ParamSource::RawRig
      : raw ? (rawFromFov ? ParamSource::RawFov : ParamSource::RawX)
            : ParamSource::Fov;

    std::array<float, 2> sep = rawRig
      ? sepRig
      : raw ? (rawFromFov ? sepFov : sepRaw)
            : sepFov;

    // No tracked eyes (the display is 2D so the tracker rests, or nobody is
    // in front of it): the located views sit at one point, both eyes render
    // the same picture, automatic 2D takes that for flat content and keeps
    // the display in 2D, and the tracker never starts. Such a pair becomes a
    // standing one, 63 mm apart about the reported point, so real depth
    // brings the display back to 3D and the tracked eyes take over.
    constexpr float StandingEyeSpacing = 0.063f;
    constexpr float StandingDistance   = 0.6f;

    float standingHalfWidth = m_viewRigEnabled
      && std::isfinite(m_viewRaw.canvasSizeMeters.width) && m_viewRaw.canvasSizeMeters.width > 0.0f
      ? 0.5f * m_viewRaw.canvasSizeMeters.width
      : displayHalfWidth;

    bool standing = !rawRig && standingHalfWidth > 0.0f
      && std::abs(sep[1] - sep[0]) * standingHalfWidth < MinEyeSpacing;

    if (standing) {
      float center = 0.5f * (sep[0] + sep[1]);
      float offset = 0.5f * StandingEyeSpacing / standingHalfWidth;
      sep[0] = center - offset;
      sep[1] = center + offset;
    }

    if (standing != std::exchange(m_standingEyes, standing)) {
      Logger::info(standing
        ? "DxvkStereoXr: no tracked eyes, using a standing pair 63 mm apart"
        : "DxvkStereoXr: tracked eyes, used as reported");
    }

    // The common part of the two shifts is a pan of the whole scene
    // towards the viewer's side (a point at infinity sits straight in
    // front of each eye). Physically right for a window into the world;
    // a game that should stay centred in its window keeps only the
    // inter-eye difference.
    // The vertical shift is all pan (the eyes sit level): the same for
    // both eyes, gone with the pan.
    float sepY = rawRig
      ? sepYRig
      : 0.5f * (raw && !rawFromFov ? sepYRaw[0] + sepYRaw[1] : sepYFov[0] + sepYFov[1]);

    if (!m_keepPan) {
      float pan = 0.5f * (sep[0] + sep[1]);
      sep[0] -= pan;
      sep[1] -= pan;
      sepY = 0.0f;
    }

    m_params.valid = true;
    m_params.sepL  = sep[0];
    m_params.sepR  = sep[1];
    m_params.sepY  = std::isfinite(sepY) ? sepY : 0.0f;

    // XR_DXR_stereo_comfort. The shift is x_clip += sep * (w - conv), so the
    // two eyes' images of a point at infinity differ by |sepR - sepL| in clip
    // units, i.e. |sepR - sepL| * W metres on the glass, W being the half-width
    // the shift was derived over (the window's on the raw-rig path, else the
    // display's). Gain cap: gain * that <= the zone's behind disparity.
    // Budgets: disparity / (2 W), fractions of the image width.
    {
      float W = rawRig ? rigHalfWidth : displayHalfWidth;
      float dsep = std::abs(sep[1] - sep[0]);
      bool ok = m_comfortEnabled && m_comfort.viewerDistanceMeters > 0.0f
        && std::isfinite(m_comfort.frontDisparityMeters) && m_comfort.frontDisparityMeters > 0.0f
        && W > 0.0f && std::isfinite(W);

      m_params.comfortValid = ok;

      if (ok) {
        float behind = m_comfort.behindDisparityMeters;
        bool unbounded = !std::isfinite(behind);

        m_params.comfortGainCap = unbounded || dsep * W <= 0.0f
          ? std::numeric_limits<float>::infinity()
          : behind / (dsep * W);
        m_params.comfortBudgetFront  = m_comfort.frontDisparityMeters / (2.0f * W);
        m_params.comfortBudgetBehind = unbounded
          ? std::numeric_limits<float>::infinity()
          : behind / (2.0f * W);
        m_params.comfortViewerMeters = m_comfort.viewerDistanceMeters;
      }
    }

    if (rawRig)
      m_params.convergenceMeters = rigConvergence;
    else if (convergenceCount)
      m_params.convergenceMeters = convergenceSum / float(convergenceCount);

    // A standing pair needs a viewer distance: without one every point
    // shifts alike and the picture would measure flat again
    if (standing && !(m_params.convergenceMeters > MinViewerDistance)) {
      m_params.convergenceMeters = m_comfortEnabled && m_comfort.viewerDistanceMeters > MinViewerDistance
        ? m_comfort.viewerDistanceMeters
        : StandingDistance;
    }

    // Log the first derivation of a session, every change of source, and
    // every convergence change of more than 20 %, but never more than
    // once per StereoXrParamsLogInterval.
    auto now = high_resolution_clock::now();

    bool log = !m_loggedParams || source != m_loggedSource;

    if (!log) {
      float delta = std::abs(m_params.convergenceMeters - m_loggedConvergence);
      float sepDelta = std::max(std::abs(m_params.sepL - m_loggedSepL),
                                std::abs(m_params.sepR - m_loggedSepR));

      log = (delta > 0.2f * std::abs(m_loggedConvergence) || sepDelta > 0.05f)
         && now - m_loggedConvergenceTime >= StereoXrParamsLogInterval;
    }

    if (log) {
      const XrVector3f& l = m_views[0].pose.position;
      const XrVector3f& r = m_views[1].pose.position;

      std::string rigInfo;

      if (rawRig) {
        const XrViewDisplayRawDXR& v = m_viewRaw;

        rigInfo = str::format(", eyeCount ", v.eyeCountOutput, ", isTracking ", v.isTracking ? "yes" : "no",
          ", raw eyes L ", v.rawEyes[0].x, "/", v.rawEyes[0].y, "/", v.rawEyes[0].z,
          " m, R ", v.rawEyes[1].x, "/", v.rawEyes[1].y, "/", v.rawEyes[1].z, " m (sample ",
          v.sampleTimeNs, " ns), canvas ", v.canvasRectPx.offset.x, ",", v.canvasRectPx.offset.y,
          " ", v.canvasRectPx.extent.width, "x", v.canvasRectPx.extent.height, " px / ",
          v.canvasSizeMeters.width, " x ", v.canvasSizeMeters.height, " m, cx ", rigCenterX,
          " m, Wc ", rigHalfWidth, " m");
      }

      Logger::info(str::format("DxvkStereoXr: Derived eye parameters (", paramSourceName(source), m_keepPan ? "" : ", pan removed", "): sepL ",
        m_params.sepL, ", sepR ", m_params.sepR, ", sepY ", m_params.sepY, ", convergence ", m_params.convergenceMeters,
        " m (eye L x/y/z ", l.x, "/", l.y, "/", l.z, " m, R ", r.x, "/", r.y, "/", r.z, " m",
        rigInfo,
        raw ? str::format(", W ", halfWidth, " m") : std::string(),
        raw || rawRig ? str::format(", fov-derived sep ", sepFov[0], " / ", sepFov[1]) : std::string(),
        "; fov-derived distance ", fovDist[0], " / ", fovDist[1], " m",
        m_displayInfoEnabled ? str::format(", tracking ", m_eyeTrackingState.isTracking ? "yes" : "no") : std::string(),
        m_viewRigEnabled ? str::format(", raw lock ", m_viewRaw.isTracking ? "yes" : "no") : std::string(),
        ")"));

      m_loggedParams          = true;
      m_loggedSource          = source;
      m_loggedConvergence     = m_params.convergenceMeters;
      m_loggedSepL            = m_params.sepL;
      m_loggedSepR            = m_params.sepR;
      m_loggedConvergenceTime = now;
    }
  }


  void DxvkStereoXr::invalidateStereoParams() {
    // A session that runs again logs its first values once more
    m_params = DxvkStereoXrParams();
    m_loggedParams = false;
  }


  bool DxvkStereoXr::renderLayer(
          XrTime                      displayTime,
    const Rc<DxvkImage>&              backBuffer,
    const DxvkStereoXrCopyProc&       copyProc,
          XrCompositionLayerProjection& layer,
          std::array<XrCompositionLayerProjectionView, 2>& projectionViews) {
    XrViewLocateInfo locateInfo = { XR_TYPE_VIEW_LOCATE_INFO };
    locateInfo.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    locateInfo.displayTime = displayTime;
    locateInfo.space = m_space;

    XrViewState viewState = { XR_TYPE_VIEW_STATE };

    // Tracking state (log + the RAW sanity gate) and the view_rig raw
    // result (the primary parameter source); only an extension that got
    // enabled may be chained. Both are re-zeroed per locate so a struct
    // the runtime did not write - or wineopenxr did not forward - reads
    // as "no data" (eyeCountOutput 0) in updateStereoParams. Chain order:
    // viewState -> eye tracking state -> view raw.
    m_eyeTrackingState = XrViewEyeTrackingStateDXR { };
    m_eyeTrackingState.type = XR_TYPE_VIEW_EYE_TRACKING_STATE_DXR;

    m_viewRaw = XrViewDisplayRawDXR { };
    m_viewRaw.type = XR_TYPE_VIEW_DISPLAY_RAW_DXR;

    if (m_displayInfoEnabled) {
      viewState.next = &m_eyeTrackingState;

      if (m_viewRigEnabled)
        m_eyeTrackingState.next = &m_viewRaw;
    } else if (m_viewRigEnabled) {
      viewState.next = &m_viewRaw;
    }

    // XR_DXR_stereo_comfort goes first on the chain (it is only enabled
    // together with the raw views)
    m_comfort = XrStereoComfortDXR { };
    m_comfort.type = XR_TYPE_STEREO_COMFORT_DXR;

    if (m_comfortEnabled) {
      m_comfort.next = viewState.next;
      viewState.next = &m_comfort;

      // zone 0 = the runtime's configured zone: nothing to ask for
      if (m_comfortRequest.zone != 0)
        locateInfo.next = &m_comfortRequest;
    }

    for (auto& view : m_views)
      view = XrView { XR_TYPE_VIEW };

    uint32_t viewCount = 0u;
    XrResult xr = m_xr.xrLocateViews(m_session, &locateInfo, &viewState,
      uint32_t(m_views.size()), &viewCount, m_views.data());

    if (xr < 0) {
      fail("xrLocateViews", xr);
      return false;
    }

    constexpr XrViewStateFlags validFlags = XR_VIEW_STATE_ORIENTATION_VALID_BIT
                                          | XR_VIEW_STATE_POSITION_VALID_BIT;

    if (viewCount != m_views.size() || (viewState.viewStateFlags & validFlags) != validFlags) {
      if (!std::exchange(m_warnedInvalidViews, true)) {
        Logger::warn(str::format("DxvkStereoXr: xrLocateViews returned ", viewCount,
          " views, flags ", viewState.viewStateFlags, ", submitting no layer"));
      }

      return false;
    }

    m_warnedInvalidViews = false;

    // M2 step 3: the located views (and the chained raw channel) are
    // what the next frame's shift is derived from, independently of
    // whether this frame's image copy below goes through. m_views are
    // not modified: pose and fov go to xrEndFrame exactly as located
    // (for a window-less app they are the render-ready legacy view).
    updateStereoParams();

    // Acquire, unless a previous wait timed out and the image is still ours
    if (m_acquiredIndex == ~0u) {
      XrSwapchainImageAcquireInfo acquireInfo = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
      VulkanQueueLock queueLock(this);
      xr = m_xr.xrAcquireSwapchainImage(m_swapchain, &acquireInfo, &m_acquiredIndex);

      if (xr < 0) {
        m_acquiredIndex = ~0u;
        fail("xrAcquireSwapchainImage", xr);
        return false;
      }
    }

    XrSwapchainImageWaitInfo waitInfo = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
    waitInfo.timeout = StereoXrImageWaitTimeout;

    { VulkanQueueLock queueLock(this);
      xr = m_xr.xrWaitSwapchainImage(m_swapchain, &waitInfo); }

    if (xr == XR_TIMEOUT_EXPIRED) {
      if (!std::exchange(m_warnedWaitTimeout, true))
        Logger::warn("DxvkStereoXr: xrWaitSwapchainImage timed out, retrying next frame");

      return false;
    }

    if (xr < 0) {
      fail("xrWaitSwapchainImage", xr);
      return false;
    }

    m_warnedWaitTimeout = false;

    uint32_t imageIndex = std::exchange(m_acquiredIndex, ~0u);

    // Copy both eyes. The callee emits the copy on the immediate context
    // and flushes it; wineopenxr's xrReleaseSwapchainImage then drains the
    // queue (FlushRenderingCommands, a synchronous flush) before the
    // runtime gets the image.
    const Rc<DxvkImage>& dstImage = imageIndex < m_images.size()
      ? m_images[imageIndex] : Rc<DxvkImage>();

    if (dstImage != nullptr) {
      // The transfer was validated against the first image at creation;
      // this only guards a copy against a runtime handing out images of
      // differing formats, which the spec does not allow.
      bool compatible = m_swapchainTransfer != DxvkStereoXrTransfer::Copy
        || formatsCopyCompatible(dstImage->info().format, backBuffer->info().format);

      if (compatible) {
        copyProc(dstImage, backBuffer, m_swapchainTransfer);
      } else if (!std::exchange(m_warnedFormatMismatch, true)) {
        Logger::warn(str::format("DxvkStereoXr: Runtime image format ", dstImage->info().format,
          " not copy-compatible with back buffer format ", backBuffer->info().format,
          ", skipping copy"));
      }
    }

    // Vulkan binding: the copy is on DXVK's queue (synchronous flush by
    // the caller); the lock waits for DXVK's submission thread to drain,
    // so the runtime's release submit is ordered after it.
    XrSwapchainImageReleaseInfo releaseInfo = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
    { VulkanQueueLock queueLock(this);
      xr = m_xr.xrReleaseSwapchainImage(m_swapchain, &releaseInfo); }

    if (xr < 0) {
      fail("xrReleaseSwapchainImage", xr);
      return false;
    }

    // One projection layer, eye i = array layer i, pose and fov echoed
    // from xrLocateViews.
    for (uint32_t i = 0; i < projectionViews.size(); i++) {
      auto& view = projectionViews[i];
      view = { };
      view.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
      view.pose = m_views[i].pose;
      view.fov  = m_views[i].fov;
      view.subImage.swapchain = m_swapchain;
      view.subImage.imageRect.offset = { 0, 0 };
      view.subImage.imageRect.extent = { int32_t(m_swapchainExtent.width), int32_t(m_swapchainExtent.height) };
      // Flat (setFlat2D): both views show the left eye
      view.subImage.imageArrayIndex = m_flat2D ? 0u : i;
    }

    layer.layerFlags = 0u;
    layer.space = m_space;
    layer.viewCount = uint32_t(projectionViews.size());
    layer.views = projectionViews.data();
    return true;
  }


  void DxvkStereoXr::teardown() {
    destroySwapchain();
    invalidateStereoParams();

    if (m_space) {
      m_xr.xrDestroySpace(m_space);
      m_space = XR_NULL_HANDLE;
    }

    if (m_session) {
      // Destroying a running session is legal; the runtime ends it
      m_xr.xrDestroySession(m_session);
      m_session = XR_NULL_HANDLE;
    }

    // After the session: the runtime no longer presents into it
    m_overlay.destroy(!this_thread::isInModuleDetachment());

    if (m_instance) {
      m_xr.xrDestroyInstance(m_instance);
      m_instance = XR_NULL_HANDLE;
    }

    m_systemId = XR_NULL_SYSTEM_ID;
    m_sessionState = XR_SESSION_STATE_UNKNOWN;
    m_sessionRunning = false;

    // All three are per-instance facts
    m_displayInfoEnabled = false;
    m_displayInfoValid = false;
    m_viewRigEnabled = false;

    // A new session starts in 3D
    m_xrRequestDisplayMode = nullptr;
    m_flat2D = false;
  }


  bool DxvkStereoXr::setFlat2D(bool flat) {
    if (flat == m_flat2D)
      return true;

    if (m_failed || !m_session || !m_sessionRunning)
      return false;

    if (m_xrRequestDisplayMode) {
      XrResult xr = m_xrRequestDisplayMode(m_session, flat ? XR_DISPLAY_MODE_2D_DXR : XR_DISPLAY_MODE_3D_DXR);

      if (xr < 0) {
        if (!std::exchange(m_warnedModeRequest, true)) {
          Logger::warn(str::format("DxvkStereoXr: xrRequestDisplayModeDXR(", flat ? "2D" : "3D",
            ") failed: ", resultString(xr), ", retrying on later probes"));
        }

        return false;
      }
    } else if (!std::exchange(m_warnedNoModeRequest, true)) {
      Logger::info("DxvkStereoXr: no display mode request: the panel stays 3D, both views show the left eye while the picture is flat");
    }

    m_flat2D = flat;
    return true;
  }


  void DxvkStereoXr::fail(
    const char*                       call,
          XrResult                    result) {
    Logger::err(str::format("DxvkStereoXr: ", call, " failed: ", resultString(result),
      ", XR output disabled (swap chain keeps its stereo present)"));

    teardown();
    m_failed = true;
  }


  std::string DxvkStereoXr::resultString(
          XrResult                    result) const {
    if (m_instance && m_xr.xrResultToString) {
      char buffer[XR_MAX_RESULT_STRING_SIZE] = { };

      if (m_xr.xrResultToString(m_instance, result, buffer) >= 0 && buffer[0])
        return str::format(buffer, " (", int32_t(result), ")");
    }

    return str::format(int32_t(result));
  }


  const char* DxvkStereoXr::sessionStateName(
          XrSessionState              state) {
    switch (state) {
      case XR_SESSION_STATE_UNKNOWN:      return "UNKNOWN";
      case XR_SESSION_STATE_IDLE:         return "IDLE";
      case XR_SESSION_STATE_READY:        return "READY";
      case XR_SESSION_STATE_SYNCHRONIZED: return "SYNCHRONIZED";
      case XR_SESSION_STATE_VISIBLE:      return "VISIBLE";
      case XR_SESSION_STATE_FOCUSED:      return "FOCUSED";
      case XR_SESSION_STATE_STOPPING:     return "STOPPING";
      case XR_SESSION_STATE_LOSS_PENDING: return "LOSS_PENDING";
      case XR_SESSION_STATE_EXITING:      return "EXITING";
      default:                            return "?";
    }
  }


  const char* DxvkStereoXr::paramSourceName(
          ParamSource                 source) {
    switch (source) {
      case ParamSource::Fov:    return "fov";
      case ParamSource::RawX:   return "raw/x";
      case ParamSource::RawFov: return "raw/fov";
      case ParamSource::RawRig: return "raw-rig";
      default:                  return "?";
    }
  }


  bool DxvkStereoXr::formatsCopyCompatible(
          VkFormat                    a,
          VkFormat                    b) {
    // A raw copy preserves the display-encoded bytes across the
    // UNORM/SRGB pair of the same channel order, which is what the
    // runtime's non-decoding blit path expects (M2-DESIGN §2, sRGB).
    // Anything else (channel swizzle, 10-bit, float) needs a blit.
    auto normalize = [] (VkFormat format) {
      switch (format) {
        case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
        case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
        default:                      return format;
      }
    };

    return normalize(a) == normalize(b);
  }


  DXGI_FORMAT DxvkStereoXr::formatFamily(
          DXGI_FORMAT                 format) {
    // The 8-bit RGBA families whose members share one texel layout and
    // therefore copy into each other: a declaration of either member
    // over the same bytes is legal, only the encoding differs. B8G8R8X8
    // is backed by the B8G8R8A8 Vulkan format in DXVK.
    switch (format) {
      case DXGI_FORMAT_R8G8B8A8_TYPELESS:
      case DXGI_FORMAT_R8G8B8A8_UNORM:
      case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;

      case DXGI_FORMAT_B8G8R8A8_TYPELESS:
      case DXGI_FORMAT_B8G8R8A8_UNORM:
      case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
      case DXGI_FORMAT_B8G8R8X8_TYPELESS:
      case DXGI_FORMAT_B8G8R8X8_UNORM:
      case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM;

      default:
        return DXGI_FORMAT_UNKNOWN;
    }
  }


  DXGI_FORMAT DxvkStereoXr::srgbSibling(
          DXGI_FORMAT                 format) {
    switch (formatFamily(format)) {
      case DXGI_FORMAT_R8G8B8A8_UNORM: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
      case DXGI_FORMAT_B8G8R8A8_UNORM: return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
      default:                         return DXGI_FORMAT_UNKNOWN;
    }
  }


  bool DxvkStereoXr::isFloatFormat(
          DXGI_FORMAT                 format) {
    switch (format) {
      case DXGI_FORMAT_R16G16B16A16_FLOAT:
      case DXGI_FORMAT_R32G32B32A32_FLOAT:
      case DXGI_FORMAT_R11G11B10_FLOAT:
        return true;

      default:
        return false;
    }
  }


  const char* DxvkStereoXr::transferName(
          DxvkStereoXrTransfer        transfer) {
    switch (transfer) {
      case DxvkStereoXrTransfer::Copy: return "copy";
      case DxvkStereoXrTransfer::Blit: return "blit";
      default:                         return "?";
    }
  }

  DxvkStereoXr::VulkanQueueLock::VulkanQueueLock(DxvkStereoXr* xr)
  : m_device(xr->m_vulkanBinding ? xr->m_vkDevice.ptr() : nullptr) {
    if (m_device)
      m_device->lockSubmission();
  }


  DxvkStereoXr::VulkanQueueLock::~VulkanQueueLock() {
    if (m_device)
      m_device->unlockSubmission();
  }


  bool DxvkStereoXr::importVulkanSwapchainImages(
          uint32_t                    imageCount,
          VkFormat                    format,
          VkExtent3D                  extent) {
    std::vector<XrSwapchainImageVulkanKHR> images(imageCount,
      XrSwapchainImageVulkanKHR { XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR, nullptr, VK_NULL_HANDLE });

    XrResult xr = m_xr.xrEnumerateSwapchainImages(m_swapchain, imageCount, &imageCount,
      reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data()));

    if (xr < 0) {
      fail("xrEnumerateSwapchainImages", xr);
      return false;
    }

    images.resize(imageCount);

    // The runtime owns the images. Between xrWaitSwapchainImage and
    // xrReleaseSwapchainImage they are in COLOR_ATTACHMENT_OPTIMAL, and
    // must be handed back in it: that is the image's resting layout for
    // DXVK, which transitions it for the copy/blit and back.
    DxvkImageCreateInfo info;
    info.type          = VK_IMAGE_TYPE_2D;
    info.format        = format;
    info.flags         = 0u;
    info.sampleCount   = VK_SAMPLE_COUNT_1_BIT;
    info.extent        = { extent.width, extent.height, 1u };
    info.numLayers     = 2u;
    info.mipLevels     = 1u;
    info.usage         = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT
                       | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    info.stages        = VK_PIPELINE_STAGE_TRANSFER_BIT
                       | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    info.access        = VK_ACCESS_TRANSFER_WRITE_BIT
                       | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    info.tiling        = VK_IMAGE_TILING_OPTIMAL;
    info.layout        = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    info.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    info.shared        = true;

    for (const auto& image : images) {
      Rc<DxvkImage> dxvkImage;

      if (image.image)
        dxvkImage = m_vkDevice->importImage(info, image.image, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      else
        Logger::warn("DxvkStereoXr: Runtime returned a null VkImage, layer will stay unwritten");

      m_textures.push_back(nullptr);
      m_images.push_back(std::move(dxvkImage));
    }

    return true;
  }


  DXGI_FORMAT DxvkStereoXr::dxgiFromVkFormat(VkFormat format) {
    switch (format) {
      case VK_FORMAT_R8G8B8A8_UNORM:            return DXGI_FORMAT_R8G8B8A8_UNORM;
      case VK_FORMAT_R8G8B8A8_SRGB:             return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
      case VK_FORMAT_B8G8R8A8_UNORM:            return DXGI_FORMAT_B8G8R8A8_UNORM;
      case VK_FORMAT_B8G8R8A8_SRGB:             return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
      case VK_FORMAT_A2B10G10R10_UNORM_PACK32:  return DXGI_FORMAT_R10G10B10A2_UNORM;
      case VK_FORMAT_R16G16B16A16_SFLOAT:       return DXGI_FORMAT_R16G16B16A16_FLOAT;
      default:                                  return DXGI_FORMAT_UNKNOWN;
    }
  }


  VkFormat DxvkStereoXr::vkFromDxgiFormat(DXGI_FORMAT format) {
    switch (format) {
      case DXGI_FORMAT_R8G8B8A8_UNORM:          return VK_FORMAT_R8G8B8A8_UNORM;
      case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:     return VK_FORMAT_R8G8B8A8_SRGB;
      case DXGI_FORMAT_B8G8R8A8_UNORM:          return VK_FORMAT_B8G8R8A8_UNORM;
      case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:     return VK_FORMAT_B8G8R8A8_SRGB;
      case DXGI_FORMAT_R10G10B10A2_UNORM:       return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
      case DXGI_FORMAT_R16G16B16A16_FLOAT:      return VK_FORMAT_R16G16B16A16_SFLOAT;
      default:                                  return VK_FORMAT_UNDEFINED;
    }
  }

  VkExtent2D DxvkStereoXr::targetSwapchainExtent(const Rc<DxvkImage>& backBuffer) const {
    VkExtent2D full = { backBuffer->info().extent.width, backBuffer->info().extent.height };

    if (!m_viewScaleEnabled || !m_displayInfoEnabled || !m_displayInfoValid)
      return full;

    // The canvas: the runtime's own resolved canvas once views have been
    // located (the window's client area on the panel), the display's pixel
    // size before that.
    uint32_t canvasW = m_displayInfo.displayPixelWidth;
    uint32_t canvasH = m_displayInfo.displayPixelHeight;

    if (m_viewRaw.canvasRectPx.extent.width > 0 && m_viewRaw.canvasRectPx.extent.height > 0) {
      canvasW = uint32_t(m_viewRaw.canvasRectPx.extent.width);
      canvasH = uint32_t(m_viewRaw.canvasRectPx.extent.height);
    }

    float scaleX = m_displayInfo.recommendedViewScaleX;
    float scaleY = m_displayInfo.recommendedViewScaleY;

    if (!canvasW || !canvasH || !(scaleX > 0.0f) || !(scaleY > 0.0f))
      return full;

    // Never larger than what the game renders: no upscale in the hand-off
    VkExtent2D target;
    target.width  = std::max(1u, std::min(full.width,  uint32_t(float(canvasW) * scaleX + 0.5f)));
    target.height = std::max(1u, std::min(full.height, uint32_t(float(canvasH) * scaleY + 0.5f)));
    return target;
  }

}
