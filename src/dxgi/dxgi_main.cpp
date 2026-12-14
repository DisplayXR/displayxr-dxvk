#include "dxgi_factory.h"
#include "dxgi_include.h"

#ifdef _WIN32
#include <cwctype>
#include <mutex>
#include <string>
#include <unordered_set>
#ifdef _MSC_VER
#include <intrin.h>
#pragma intrinsic(_ReturnAddress)
#define DXGI_CALLER_ADDRESS() _ReturnAddress()
#else
#define DXGI_CALLER_ADDRESS() __builtin_return_address(0)
#endif
#endif

namespace dxvk {

  Logger Logger::s_instance("dxgi.log");

  HRESULT createDxgiFactory(UINT Flags, REFIID riid, void **ppFactory) {
    try {
      Com<DxgiFactory> factory = new DxgiFactory(Flags);
      HRESULT hr = factory->QueryInterface(riid, ppFactory);

      if (FAILED(hr))
        return hr;

      return S_OK;
    } catch (const DxvkError& e) {
      Logger::err(e.message());
      return E_FAIL;
    }
  }

#ifdef _WIN32
  /* System components (e.g. a native System32 d3d11.dll that a driver's
   * Vulkan ICD creates internally to present "layered on DXGI") resolve
   * their dxgi imports by base name and therefore land in this DLL when it
   * sits next to the game. A native D3D11 device built on a DXVK factory
   * crashes on teardown, so such callers are forwarded to the real system
   * dxgi.dll, loaded as a separate module. dxgi.forwardSystemCallers. */
  static bool isForwardingEnabled() {
    static const bool s_enabled = [] {
      Config config = Config::getUserConfig();
      config.merge(Config::getAppConfig(env::getExePath()));
      return config.getOption<bool>("dxgi.forwardSystemCallers", true);
    }();
    return s_enabled;
  }

  static std::wstring toLower(std::wstring s) {
    for (auto& c : s)
      c = wchar_t(std::towlower(c));
    return s;
  }

  static std::wstring getModulePath(HMODULE module) {
    std::wstring path(MAX_PATH, L'\0');

    for (;;) {
      DWORD len = GetModuleFileNameW(module, path.data(), DWORD(path.size()));

      if (!len)
        return std::wstring();

      if (len < path.size()) {
        path.resize(len);
        return path;
      }

      path.resize(path.size() * 2);
    }
  }

  static HMODULE getOwnModule() {
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
      | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
      reinterpret_cast<LPCWSTR>(&getOwnModule), &module);
    return module;
  }

  static HMODULE getSystemDxgi() {
    static const HMODULE s_module = [] () -> HMODULE {
      std::wstring path(MAX_PATH, L'\0');
      UINT len = GetSystemDirectoryW(path.data(), UINT(path.size()));

      if (!len || len >= path.size())
        return nullptr;

      path.resize(len);
      path += L"\\dxgi.dll";

      HMODULE module = LoadLibraryExW(path.c_str(), nullptr, 0);

      if (!module) {
        Logger::err(str::format("DXGI: Failed to load system dxgi: ", str::fromws(path.c_str())));
        return nullptr;
      }

      if (module == getOwnModule()) {
        Logger::err("DXGI: System dxgi resolved to this module, not forwarding");
        return nullptr;
      }

      Logger::info(str::format("DXGI: Loaded system dxgi for system callers: ", str::fromws(path.c_str())));
      return module;
    }();

    return s_module;
  }

  static bool isSystemPath(const std::wstring& lowerPath) {
    static const std::vector<std::wstring> s_prefixes = [] {
      std::vector<std::wstring> result;
      std::wstring dir(MAX_PATH, L'\0');

      UINT len = GetSystemDirectoryW(dir.data(), UINT(dir.size()));

      if (len && len < dir.size())
        result.push_back(toLower(dir.substr(0, len)) + L"\\");

      len = GetSystemWow64DirectoryW(dir.data(), UINT(dir.size()));

      if (len && len < dir.size())
        result.push_back(toLower(dir.substr(0, len)) + L"\\");

      return result;
    }();

    for (const auto& prefix : s_prefixes) {
      if (lowerPath.compare(0, prefix.size(), prefix) == 0)
        return true;
    }

    return lowerPath.find(L"\\driverstore\\") != std::wstring::npos;
  }

  /* Returns the system dxgi module if the caller at the given return
   * address must be forwarded to it, null otherwise. */
  static HMODULE getForwardTarget(void* returnAddress) {
    if (!isForwardingEnabled())
      return nullptr;

    HMODULE caller = nullptr;

    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
          | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
          reinterpret_cast<LPCWSTR>(returnAddress), &caller) || !caller)
      return nullptr;

    if (caller == getOwnModule())
      return nullptr;

    static std::mutex s_mutex;
    static std::unordered_set<HMODULE> s_forwarded;
    static std::unordered_set<HMODULE> s_kept;

    std::lock_guard lock(s_mutex);

    if (s_kept.count(caller))
      return nullptr;

    if (!s_forwarded.count(caller)) {
      std::wstring path = getModulePath(caller);

      if (path.empty() || !isSystemPath(toLower(path))) {
        s_kept.insert(caller);
        return nullptr;
      }

      HMODULE system = getSystemDxgi();

      if (!system || caller == system) {
        s_kept.insert(caller);
        return nullptr;
      }

      s_forwarded.insert(caller);
      Logger::info(str::format("DXGI: Forwarding system caller to system dxgi: ", str::fromws(path.c_str())));
    }

    return getSystemDxgi();
  }

  template<typename Fn>
  static Fn getForwardProc(void* returnAddress, const char* name) {
    HMODULE module = getForwardTarget(returnAddress);

    if (!module)
      return nullptr;

    auto proc = reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(module, name)));

    if (!proc)
      Logger::err(str::format("DXGI: System dxgi lacks ", name, ", not forwarding"));

    return proc;
  }
#endif
}

extern "C" {
  DLLEXPORT HRESULT __stdcall CreateDXGIFactory2(UINT Flags, REFIID riid, void **ppFactory) {
#ifdef _WIN32
    using PFN = HRESULT (__stdcall *)(UINT, REFIID, void**);
    if (auto fn = dxvk::getForwardProc<PFN>(DXGI_CALLER_ADDRESS(), "CreateDXGIFactory2"))
      return fn(Flags, riid, ppFactory);
#endif
    dxvk::Logger::warn("CreateDXGIFactory2: Ignoring flags");
    return dxvk::createDxgiFactory(Flags, riid, ppFactory);
  }

  DLLEXPORT HRESULT __stdcall CreateDXGIFactory1(REFIID riid, void **ppFactory) {
#ifdef _WIN32
    using PFN = HRESULT (__stdcall *)(REFIID, void**);
    if (auto fn = dxvk::getForwardProc<PFN>(DXGI_CALLER_ADDRESS(), "CreateDXGIFactory1"))
      return fn(riid, ppFactory);
#endif
    return dxvk::createDxgiFactory(0, riid, ppFactory);
  }

  DLLEXPORT HRESULT __stdcall CreateDXGIFactory(REFIID riid, void **ppFactory) {
#ifdef _WIN32
    using PFN = HRESULT (__stdcall *)(REFIID, void**);
    if (auto fn = dxvk::getForwardProc<PFN>(DXGI_CALLER_ADDRESS(), "CreateDXGIFactory"))
      return fn(riid, ppFactory);
#endif
    return dxvk::createDxgiFactory(0, riid, ppFactory);
  }

  DLLEXPORT HRESULT __stdcall DXGIDeclareAdapterRemovalSupport() {
#ifdef _WIN32
    using PFN = HRESULT (__stdcall *)();
    if (auto fn = dxvk::getForwardProc<PFN>(DXGI_CALLER_ADDRESS(), "DXGIDeclareAdapterRemovalSupport"))
      return fn();
#endif
    static bool enabled = false;

    if (std::exchange(enabled, true))
      return DXGI_ERROR_ALREADY_EXISTS;

    dxvk::Logger::warn("DXGIDeclareAdapterRemovalSupport: Stub");
    return S_OK;
  }

  DLLEXPORT HRESULT __stdcall DXGIGetDebugInterface1(UINT Flags, REFIID riid, void **ppDebug) {
#ifdef _WIN32
    using PFN = HRESULT (__stdcall *)(UINT, REFIID, void**);
    if (auto fn = dxvk::getForwardProc<PFN>(DXGI_CALLER_ADDRESS(), "DXGIGetDebugInterface1"))
      return fn(Flags, riid, ppDebug);
#endif
    static bool errorShown = false;

    if (!std::exchange(errorShown, true))
      dxvk::Logger::warn("DXGIGetDebugInterface1: Stub");

    return E_NOINTERFACE;
  }

}
