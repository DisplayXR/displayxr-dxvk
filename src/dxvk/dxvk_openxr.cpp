#include "dxvk_instance.h"
#include "dxvk_openxr.h"
#include "dxvk_stereo_xr.h"

#include "../util/util_env.h"

#ifdef __GNUC__
#pragma GCC diagnostic ignored "-Wnon-virtual-dtor"
#endif

using PFN___wineopenxr_GetVulkanInstanceExtensions = int (WINAPI *)(uint32_t, uint32_t *, char *);
using PFN___wineopenxr_GetVulkanDeviceExtensions = int (WINAPI *)(uint32_t, uint32_t *, char *);

namespace dxvk {
  
  struct WineXrFunctions {
    PFN___wineopenxr_GetVulkanInstanceExtensions __wineopenxr_GetVulkanInstanceExtensions = nullptr;
    PFN___wineopenxr_GetVulkanDeviceExtensions __wineopenxr_GetVulkanDeviceExtensions = nullptr;
  };
  
  WineXrFunctions g_winexrFunctions;
  DxvkXrProvider DxvkXrProvider::s_instance;

  DxvkXrProvider:: DxvkXrProvider() { }

  DxvkXrProvider::~DxvkXrProvider() { }


  std::string_view DxvkXrProvider::getName() {
    return "OpenXR";
  }
  
  
  DxvkExtensionList DxvkXrProvider::getInstanceExtensions() {
    std::lock_guard<dxvk::mutex> lock(m_mutex);
    return m_insExtensions;
  }


  DxvkExtensionList DxvkXrProvider::getDeviceExtensions(uint32_t adapterId) {
    std::lock_guard<dxvk::mutex> lock(m_mutex);
    return m_devExtensions;
  }


  void DxvkXrProvider::initInstanceExtensions() {
    std::unique_lock<dxvk::mutex> lock(m_mutex);

    if (!m_wineOxr)
      m_wineOxr = this->loadLibrary();

    // Native Windows, stereo fork with a Vulkan session: ask the active
    // runtime directly which extensions XR_KHR_vulkan_enable needs on the
    // instance and device we are about to create. The runtime may create
    // a DXGI factory through this very dxgi.dll while it starts, which
    // re-enters here: the query runs unlocked, and a nested instance gets
    // no XR extensions instead of waiting on itself.
    if (!m_wineOxr && !m_initializedInsExt) {
      if (m_queryingNative) {
        Logger::info("OpenXR: Nested DXVK instance while querying the runtime, no XR extensions for it");
        return;
      }

      m_queryingNative = true;
      lock.unlock();

      DxvkExtensionList insExtensions;
      DxvkExtensionList devExtensions;
      bool ok = queryNativeRuntime(insExtensions, devExtensions);

      lock.lock();
      m_queryingNative = false;

      if (ok) {
        m_insExtensions = std::move(insExtensions);
        m_devExtensions = std::move(devExtensions);
        m_initializedInsExt = true;
        m_initializedDevExt = true;
      }
      return;
    }

    if (!m_wineOxr || m_initializedInsExt)
      return;

    if (!this->loadFunctions()) {
      this->shutdown();
      return;
    }

    m_insExtensions = this->queryInstanceExtensions();
    m_initializedInsExt = true;
  }


  bool DxvkXrProvider::loadFunctions() {
    g_winexrFunctions.__wineopenxr_GetVulkanInstanceExtensions =
        reinterpret_cast<PFN___wineopenxr_GetVulkanInstanceExtensions>(this->getSym("__wineopenxr_GetVulkanInstanceExtensions"));
    g_winexrFunctions.__wineopenxr_GetVulkanDeviceExtensions =
        reinterpret_cast<PFN___wineopenxr_GetVulkanDeviceExtensions>(this->getSym("__wineopenxr_GetVulkanDeviceExtensions"));
    return g_winexrFunctions.__wineopenxr_GetVulkanInstanceExtensions != nullptr
      && g_winexrFunctions.__wineopenxr_GetVulkanDeviceExtensions != nullptr;
  }


  void DxvkXrProvider::initDeviceExtensions(const DxvkInstance* instance) {
    std::lock_guard<dxvk::mutex> lock(m_mutex);

    if (!m_wineOxr || m_initializedDevExt)
      return;
    
    m_devExtensions = this->queryDeviceExtensions();
    m_initializedDevExt = true;

    this->shutdown();
  }


  bool DxvkXrProvider::queryNativeRuntime(
          DxvkExtensionList&    insExtensions,
          DxvkExtensionList&    devExtensions) {
    // Same switch rule as D3D11Options (env::getEnvSwitch): the env var
    // alone decides here, since this runs before the D3D11 options exist.
    if (!env::getEnvSwitch("DXVK_STEREO_XR_VULKAN", false)
     || !env::getEnvSwitch("DXVK_STEREO_XR", true))
      return false;

    // The extensions XR_KHR_vulkan_enable asks for (DisplayXR:
    // oxr_vulkan.c, Windows). Asking the runtime itself is not possible
    // here: its xrCreateInstance creates a Vulkan device, and the NVIDIA
    // driver then creates a DXGI factory through this dxgi.dll, which
    // waits on the DXVK instance under construction. All of them are
    // core in Vulkan 1.1+/promoted, so enabling them on our device is
    // harmless; DxvkStereoXr checks the runtime's own answer at session
    // creation and warns about anything missing.
    static const char* instanceNames[] = {
      VK_KHR_EXTERNAL_FENCE_CAPABILITIES_EXTENSION_NAME,
      VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME,
      VK_KHR_EXTERNAL_SEMAPHORE_CAPABILITIES_EXTENSION_NAME,
      VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME,
      VK_KHR_SURFACE_EXTENSION_NAME,
      VK_KHR_WIN32_SURFACE_EXTENSION_NAME,
    };

    static const char* deviceNames[] = {
      VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME,
      VK_KHR_EXTERNAL_FENCE_EXTENSION_NAME,
      VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME,
      VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME,
      VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME,
      VK_KHR_SWAPCHAIN_EXTENSION_NAME,
      VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
      VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME,
      VK_KHR_EXTERNAL_FENCE_WIN32_EXTENSION_NAME,
      VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME,
      VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME,
    };

    for (const char* name : instanceNames)
      insExtensions.push_back(vk::makeExtension(name));

    for (const char* name : deviceNames)
      devExtensions.push_back(vk::makeExtension(name));

    Logger::info(str::format("OpenXR: Native Windows Vulkan session, enabling ", insExtensions.size(),
      " instance and ", devExtensions.size(), " device extensions for XR_KHR_vulkan_enable"));
    return true;
  }


  DxvkExtensionList DxvkXrProvider::queryInstanceExtensions() const {
    int res;
    uint32_t len;

    res = g_winexrFunctions.__wineopenxr_GetVulkanInstanceExtensions(0, &len, nullptr);
    if (res != 0) {
      Logger::warn("OpenXR: Unable to get required Vulkan instance extensions size");
      return DxvkExtensionList();
    }

    std::vector<char> extensionList(len);
    res = g_winexrFunctions.__wineopenxr_GetVulkanInstanceExtensions(len, &len, &extensionList[0]);
    if (res != 0) {
      Logger::warn("OpenXR: Unable to get required Vulkan instance extensions");
      return DxvkExtensionList();
    }

    return parseExtensionList(std::string(extensionList.data()));
  }
  
  
  DxvkExtensionList DxvkXrProvider::queryDeviceExtensions() const {
    int res;

    uint32_t len;
    res = g_winexrFunctions.__wineopenxr_GetVulkanDeviceExtensions(0, &len, nullptr);
    if (res != 0) {
      Logger::warn("OpenXR: Unable to get required Vulkan Device extensions size");
      return DxvkExtensionList();
    }

    std::vector<char> extensionList(len);
    res = g_winexrFunctions.__wineopenxr_GetVulkanDeviceExtensions(len, &len, &extensionList[0]);
    if (res != 0) {
      Logger::warn("OpenXR: Unable to get required Vulkan Device extensions");
      return DxvkExtensionList();
    }

    return parseExtensionList(std::string(extensionList.data()));
  }
  
  
  DxvkExtensionList DxvkXrProvider::parseExtensionList(const std::string& str) const {
    DxvkExtensionList result;
    
    std::stringstream strstream(str);
    std::string       section;
    
    while (std::getline(strstream, section, ' '))
      result.push_back(vk::makeExtension(section.c_str()));
    
    return result;
  }
  
  
  void DxvkXrProvider::shutdown() {
    if (m_loadedOxrApi)
      this->freeLibrary();
    
    m_loadedOxrApi      = false;
    m_wineOxr = nullptr;
  }


  HMODULE DxvkXrProvider::loadLibrary() {
    HMODULE handle = ::LoadLibrary("wineopenxr.dll");

    m_loadedOxrApi = handle != nullptr;
    return handle;
  }


  void DxvkXrProvider::freeLibrary() {
    ::FreeLibrary(m_wineOxr);
  }

  
  void* DxvkXrProvider::getSym(const char* sym) {
    return reinterpret_cast<void*>(
      ::GetProcAddress(m_wineOxr, sym));
  }
}
