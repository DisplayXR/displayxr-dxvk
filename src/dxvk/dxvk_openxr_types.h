#pragma once

/*
 * Minimal private OpenXR 1.0 ABI subset for the stereo fork (M2).
 *
 * The Khronos headers are deliberately NOT vendored here; this file
 * declares only what dxvk_stereo_xr.cpp needs to talk to wineopenxr
 * through xrNegotiateLoaderRuntimeInterface + xrGetInstanceProcAddr.
 *
 * Every value and layout below was transcribed from the OpenXR 1.0
 * registry (openxr.h / openxr_platform.h / openxr_loader_negotiation.h,
 * "Copyright 2017-2026 The Khronos Group", generated from xr.xml) and
 * is cited per item. Rules that keep the ABI intact:
 *   - XrVersion / XrFlags64 / atoms / XrTime / XrDuration are 64-bit;
 *   - handles are 64-bit on 64-bit targets (XR_DEFINE_HANDLE = struct
 *     pointer), uint64_t on 32-bit targets;
 *   - every struct starts with { XrStructureType type; void* next; },
 *     fields are in registry order, no packing pragmas (natural
 *     alignment, the C ABI the runtime was built with);
 *   - enum values are the registry constants, extension types use
 *     1000000000 + (extNumber - 1) * 1000 + offset.
 * Size checks at the bottom pin the layouts on 64-bit builds.
 *
 * Do not include this together with the real <openxr/openxr.h>.
 */

#include <stddef.h>
#include <stdint.h>

#include <d3d11.h>
#include <vulkan/vulkan_core.h>

#if !defined(XRAPI_PTR)
  #if defined(_WIN32)
    /* openxr_platform_defines.h: Win32 uses __stdcall (ignored on x64) */
    #define XRAPI_PTR __stdcall
  #else
    #define XRAPI_PTR
  #endif
#endif

#if !defined(XR_MAY_ALIAS)
  #if defined(__clang__) || (defined(__GNUC__) && (__GNUC__ > 4))
    #define XR_MAY_ALIAS __attribute__((__may_alias__))
  #else
    #define XR_MAY_ALIAS
  #endif
#endif

/* openxr.h §2.2 Handles: pointer-to-opaque-struct on 64-bit, uint64 on 32-bit */
#if !defined(XR_DEFINE_HANDLE)
  #if (defined(__LP64__) || defined(_WIN64) || (defined(__x86_64__) && !defined(__ILP32__)) || defined(_M_X64) || defined(__ia64) || defined(_M_IA64) || defined(__aarch64__) || defined(__powerpc64__))
    #define XR_DEFINE_HANDLE(object) typedef struct object##_T* object;
  #else
    #define XR_DEFINE_HANDLE(object) typedef uint64_t object;
  #endif
#endif

#if !defined(XR_DEFINE_ATOM)
  #define XR_DEFINE_ATOM(object) typedef uint64_t object;
#endif

#if !defined(XR_NULL_HANDLE)
  #define XR_NULL_HANDLE 0
#endif

/* openxr.h: version packing = major:16 | minor:16 | patch:32 */
#define XR_MAKE_VERSION(major, minor, patch) \
  ((((major) & 0xffffULL) << 48) | (((minor) & 0xffffULL) << 32) | ((patch) & 0xffffffffULL))
#define XR_VERSION_MAJOR(version) (uint16_t)(((uint64_t)(version) >> 48) & 0xffffULL)
#define XR_VERSION_MINOR(version) (uint16_t)(((uint64_t)(version) >> 32) & 0xffffULL)
#define XR_VERSION_PATCH(version) (uint32_t)((uint64_t)(version) & 0xffffffffULL)

/* openxr.h constants */
#define XR_NULL_SYSTEM_ID                 0
#define XR_INFINITE_DURATION              0x7fffffffffffffffLL
#define XR_TRUE                           1
#define XR_FALSE                          0
#define XR_MAX_APPLICATION_NAME_SIZE      128
#define XR_MAX_ENGINE_NAME_SIZE           128
#define XR_MAX_RUNTIME_NAME_SIZE          128
#define XR_MAX_RESULT_STRING_SIZE         64
#define XR_MAX_EXTENSION_NAME_SIZE        128  /* openxr.h:132 */
#define XR_MAX_SYSTEM_NAME_SIZE           256  /* openxr.h:135 */

/* XR_KHR_D3D11_enable (extension number 28) */
#define XR_KHR_D3D11_ENABLE_EXTENSION_NAME "XR_KHR_D3D11_enable"
/* Native Windows, d3d11.stereoXrVulkan: the session binds DXVK's own
 * VkInstance/VkDevice/VkQueue (XR_KHR_vulkan_enable, openxr_platform.h). */
#define XR_KHR_VULKAN_ENABLE_EXTENSION_NAME "XR_KHR_vulkan_enable"

/* XR_DXR_display_info — DisplayXR's tracked-3D-display extension. Values
 * transcribed from displayxr-runtime
 * src/external/openxr_includes/openxr/XR_DXR_display_info.h (spec v23);
 * the XrStructureType values are PROVISIONAL (1004999xxx block, header
 * lines 4-10) and may move at Khronos registration — the name string is
 * expected to be stable. Enabling it makes the session an EXTENSION app:
 * xrLocateViews then returns RAW views (display-plane-relative eyes,
 * identity orientation, advisory fov) instead of the legacy render-ready
 * rig — docs/specs/extensions/XR_DXR_display_info.md § "RAW Mode". */
#define XR_DXR_DISPLAY_INFO_EXTENSION_NAME "XR_DXR_display_info"   /* XR_DXR_display_info.h:36 */
#define XR_DXR_display_info_SPEC_VERSION   23                      /* XR_DXR_display_info.h:35 */

/* XR_DXR_view_rig — only its RESULT channel is used: XrViewDisplayRawDXR
 * chained on XrViewState::next (the fork declares no rig descriptor, so
 * the located XrView stays the runtime's default). Values transcribed from
 * displayxr-runtime src/external/openxr_includes/openxr/XR_DXR_view_rig.h
 * (spec v4), same provisional 1004999xxx block as display_info. */
#define XR_DXR_VIEW_RIG_EXTENSION_NAME     "XR_DXR_view_rig"       /* XR_DXR_view_rig.h:79 */
#define XR_DXR_STEREO_COMFORT_EXTENSION_NAME "XR_DXR_stereo_comfort" /* XR_DXR_stereo_comfort.h */
/* XR_DXR_win32_window_binding — native Windows only: the session presents
 * into a window the app owns (here an overlay over the game window).
 * displayxr-runtime src/external/openxr_includes/openxr/XR_DXR_win32_window_binding.h */
#define XR_DXR_WIN32_WINDOW_BINDING_EXTENSION_NAME "XR_DXR_win32_window_binding" /* :44 */
#define XR_DXR_view_rig_SPEC_VERSION       4                       /* XR_DXR_view_rig.h:78 */
#define XR_VIEW_RIG_MAX_RAW_EYES_DXR       8                       /* XR_DXR_view_rig.h:88 */

/* openxr_loader_negotiation.h */
#define XR_CURRENT_LOADER_RUNTIME_VERSION 1
#define XR_LOADER_INFO_STRUCT_VERSION     1
#define XR_RUNTIME_INFO_STRUCT_VERSION    1

typedef uint64_t XrVersion;
typedef uint64_t XrFlags64;
typedef uint32_t XrBool32;
typedef int64_t  XrTime;
typedef int64_t  XrDuration;

XR_DEFINE_ATOM(XrSystemId)

XR_DEFINE_HANDLE(XrInstance)
XR_DEFINE_HANDLE(XrSession)
XR_DEFINE_HANDLE(XrSpace)
XR_DEFINE_HANDLE(XrSwapchain)

/* openxr.h XrResult — only the values this module tests or reports by name */
typedef enum XrResult {
  XR_SUCCESS = 0,
  XR_TIMEOUT_EXPIRED = 1,
  XR_SESSION_LOSS_PENDING = 3,
  XR_EVENT_UNAVAILABLE = 4,
  XR_SESSION_NOT_FOCUSED = 8,
  XR_FRAME_DISCARDED = 9,
  XR_ERROR_VALIDATION_FAILURE = -1,
  XR_ERROR_RUNTIME_FAILURE = -2,
  XR_ERROR_OUT_OF_MEMORY = -3,
  XR_ERROR_API_VERSION_UNSUPPORTED = -4,
  XR_ERROR_INITIALIZATION_FAILED = -6,
  XR_ERROR_FUNCTION_UNSUPPORTED = -7,
  XR_ERROR_EXTENSION_NOT_PRESENT = -9,
  XR_ERROR_SIZE_INSUFFICIENT = -11,
  XR_ERROR_HANDLE_INVALID = -12,
  XR_ERROR_INSTANCE_LOST = -13,
  XR_ERROR_SESSION_RUNNING = -14,
  XR_ERROR_SESSION_NOT_RUNNING = -16,
  XR_ERROR_SESSION_LOST = -17,
  XR_ERROR_SYSTEM_INVALID = -18,
  XR_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED = -26,
  XR_ERROR_SESSION_NOT_READY = -28,
  XR_ERROR_SESSION_NOT_STOPPING = -29,
  XR_ERROR_FORM_FACTOR_UNSUPPORTED = -34,
  XR_ERROR_FORM_FACTOR_UNAVAILABLE = -35,
  XR_ERROR_CALL_ORDER_INVALID = -37,
  XR_ERROR_GRAPHICS_DEVICE_INVALID = -38,
  XR_ERROR_GRAPHICS_REQUIREMENTS_CALL_MISSING = -50,
  XR_ERROR_RUNTIME_UNAVAILABLE = -51,
  XR_RESULT_MAX_ENUM = 0x7FFFFFFF
} XrResult;

/* openxr.h XrStructureType (core values), openxr_platform.h (KHR_D3D11 = ext 28 -> 1000027xxx) */
typedef enum XrStructureType {
  XR_TYPE_UNKNOWN = 0,
  XR_TYPE_EXTENSION_PROPERTIES = 2,          /* openxr.h:353 */
  XR_TYPE_INSTANCE_CREATE_INFO = 3,
  XR_TYPE_SYSTEM_GET_INFO = 4,
  XR_TYPE_SYSTEM_PROPERTIES = 5,             /* openxr.h:356 */
  XR_TYPE_VIEW_LOCATE_INFO = 6,
  XR_TYPE_VIEW = 7,
  XR_TYPE_SESSION_CREATE_INFO = 8,
  XR_TYPE_SWAPCHAIN_CREATE_INFO = 9,
  XR_TYPE_SESSION_BEGIN_INFO = 10,
  XR_TYPE_VIEW_STATE = 11,
  XR_TYPE_FRAME_END_INFO = 12,
  XR_TYPE_EVENT_DATA_BUFFER = 16,
  XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING = 17,
  XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED = 18,
  XR_TYPE_INSTANCE_PROPERTIES = 32,
  XR_TYPE_FRAME_WAIT_INFO = 33,
  XR_TYPE_COMPOSITION_LAYER_PROJECTION = 35,
  XR_TYPE_REFERENCE_SPACE_CREATE_INFO = 37,
  XR_TYPE_FRAME_STATE = 44,
  XR_TYPE_FRAME_BEGIN_INFO = 46,
  XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW = 48,
  XR_TYPE_EVENT_DATA_EVENTS_LOST = 49,
  XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO = 55,
  XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO = 56,
  XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO = 57,
  XR_TYPE_GRAPHICS_BINDING_D3D11_KHR = 1000027000,
  XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR = 1000027001,
  XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR = 1000027002,
  XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR = 1000025000,
  XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR = 1000025001,
  XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN_KHR = 1000025002,
  /* XR_DXR_display_info (provisional block; the runtime header cast-defines
   * these, they are enum members here so brace-init needs no cast) */
  XR_TYPE_DISPLAY_INFO_DXR = 1004999003,             /* XR_DXR_display_info.h:39 */
  XR_TYPE_VIEW_EYE_TRACKING_STATE_DXR = 1004999007,  /* XR_DXR_display_info.h:267 */
  /* XR_DXR_view_rig (same provisional block) */
  XR_TYPE_VIEW_DISPLAY_RAW_DXR = 1004999142,         /* XR_DXR_view_rig.h:85 */
  XR_TYPE_STEREO_COMFORT_DXR = 1004999440,           /* XR_DXR_stereo_comfort.h */
  XR_TYPE_STEREO_COMFORT_REQUEST_DXR = 1004999441,   /* XR_DXR_stereo_comfort.h */
  /* XR_DXR_win32_window_binding (same provisional block) */
  XR_TYPE_WIN32_WINDOW_BINDING_CREATE_INFO_DXR = 1004999001, /* XR_DXR_win32_window_binding.h:48 */
  XR_STRUCTURE_TYPE_MAX_ENUM = 0x7FFFFFFF
} XrStructureType;

/* openxr.h §5 System */
typedef enum XrFormFactor {
  XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY = 1,
  XR_FORM_FACTOR_HANDHELD_DISPLAY = 2,
  XR_FORM_FACTOR_MAX_ENUM = 0x7FFFFFFF
} XrFormFactor;

/* openxr.h §8 View configurations */
typedef enum XrViewConfigurationType {
  XR_VIEW_CONFIGURATION_TYPE_PRIMARY_MONO = 1,
  XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO = 2,
  XR_VIEW_CONFIGURATION_TYPE_MAX_ENUM = 0x7FFFFFFF
} XrViewConfigurationType;

/* openxr.h §10.5 Environment blend modes */
typedef enum XrEnvironmentBlendMode {
  XR_ENVIRONMENT_BLEND_MODE_OPAQUE = 1,
  XR_ENVIRONMENT_BLEND_MODE_ADDITIVE = 2,
  XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND = 3,
  XR_ENVIRONMENT_BLEND_MODE_MAX_ENUM = 0x7FFFFFFF
} XrEnvironmentBlendMode;

/* openxr.h §7.1 Reference spaces */
typedef enum XrReferenceSpaceType {
  XR_REFERENCE_SPACE_TYPE_VIEW = 1,
  XR_REFERENCE_SPACE_TYPE_LOCAL = 2,
  XR_REFERENCE_SPACE_TYPE_STAGE = 3,
  XR_REFERENCE_SPACE_TYPE_MAX_ENUM = 0x7FFFFFFF
} XrReferenceSpaceType;

/* openxr.h §9.3 Session lifecycle */
typedef enum XrSessionState {
  XR_SESSION_STATE_UNKNOWN = 0,
  XR_SESSION_STATE_IDLE = 1,
  XR_SESSION_STATE_READY = 2,
  XR_SESSION_STATE_SYNCHRONIZED = 3,
  XR_SESSION_STATE_VISIBLE = 4,
  XR_SESSION_STATE_FOCUSED = 5,
  XR_SESSION_STATE_STOPPING = 6,
  XR_SESSION_STATE_LOSS_PENDING = 7,
  XR_SESSION_STATE_EXITING = 8,
  XR_SESSION_STATE_MAX_ENUM = 0x7FFFFFFF
} XrSessionState;

/* openxr.h flag types (all XrFlags64) */
typedef XrFlags64 XrInstanceCreateFlags;
typedef XrFlags64 XrSessionCreateFlags;
typedef XrFlags64 XrSwapchainCreateFlags;
typedef XrFlags64 XrSwapchainUsageFlags;
typedef XrFlags64 XrCompositionLayerFlags;
typedef XrFlags64 XrViewStateFlags;

/* openxr.h XrSwapchainUsageFlagBits */
static const XrSwapchainUsageFlags XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT = 0x00000001;
static const XrSwapchainUsageFlags XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT     = 0x00000010;
static const XrSwapchainUsageFlags XR_SWAPCHAIN_USAGE_SAMPLED_BIT          = 0x00000020;

/* openxr.h XrViewStateFlagBits */
static const XrViewStateFlags XR_VIEW_STATE_ORIENTATION_VALID_BIT   = 0x00000001;
static const XrViewStateFlags XR_VIEW_STATE_POSITION_VALID_BIT      = 0x00000002;
static const XrViewStateFlags XR_VIEW_STATE_ORIENTATION_TRACKED_BIT = 0x00000004;
static const XrViewStateFlags XR_VIEW_STATE_POSITION_TRACKED_BIT    = 0x00000008;

/* openxr.h math types (§2.17) */
typedef struct XrVector3f {
  float x;
  float y;
  float z;
} XrVector3f;

typedef struct XrQuaternionf {
  float x;
  float y;
  float z;
  float w;
} XrQuaternionf;

typedef struct XrPosef {
  XrQuaternionf orientation;
  XrVector3f    position;
} XrPosef;

typedef struct XrFovf {
  float angleLeft;
  float angleRight;
  float angleUp;
  float angleDown;
} XrFovf;

/* openxr.h:1447-1450 */
typedef struct XrExtent2Df {
  float width;
  float height;
} XrExtent2Df;

typedef struct XrOffset2Di {
  int32_t x;
  int32_t y;
} XrOffset2Di;

typedef struct XrExtent2Di {
  int32_t width;
  int32_t height;
} XrExtent2Di;

typedef struct XrRect2Di {
  XrOffset2Di offset;
  XrExtent2Di extent;
} XrRect2Di;

/* openxr.h §2.7 base structures */
typedef struct XR_MAY_ALIAS XrBaseInStructure {
  XrStructureType                 type;
  const struct XrBaseInStructure* next;
} XrBaseInStructure;

/* openxr.h §4.1 XrApplicationInfo / XrInstanceCreateInfo */
typedef struct XrApplicationInfo {
  char      applicationName[XR_MAX_APPLICATION_NAME_SIZE];
  uint32_t  applicationVersion;
  char      engineName[XR_MAX_ENGINE_NAME_SIZE];
  uint32_t  engineVersion;
  XrVersion apiVersion;
} XrApplicationInfo;

typedef struct XrInstanceCreateInfo {
  XrStructureType          type;
  const void* XR_MAY_ALIAS next;
  XrInstanceCreateFlags    createFlags;
  XrApplicationInfo        applicationInfo;
  uint32_t                 enabledApiLayerCount;
  const char* const*       enabledApiLayerNames;
  uint32_t                 enabledExtensionCount;
  const char* const*       enabledExtensionNames;
} XrInstanceCreateInfo;

/* openxr.h §4.2 XrInstanceProperties */
typedef struct XrInstanceProperties {
  XrStructureType    type;
  void* XR_MAY_ALIAS next;
  XrVersion          runtimeVersion;
  char               runtimeName[XR_MAX_RUNTIME_NAME_SIZE];
} XrInstanceProperties;

/* openxr.h:1325-1330 XrExtensionProperties (xrEnumerateInstanceExtensionProperties) */
typedef struct XrExtensionProperties {
  XrStructureType    type;
  void* XR_MAY_ALIAS next;
  char               extensionName[XR_MAX_EXTENSION_NAME_SIZE];
  uint32_t           extensionVersion;
} XrExtensionProperties;

/* openxr.h §5.1 XrSystemGetInfo */
typedef struct XrSystemGetInfo {
  XrStructureType          type;
  const void* XR_MAY_ALIAS next;
  XrFormFactor             formFactor;
} XrSystemGetInfo;

/* openxr.h:1370-1389 XrSystemProperties and its two embedded structs
 * (xrGetSystemProperties; XR_DXR_display_info chains XrDisplayInfoDXR on next) */
typedef struct XrSystemGraphicsProperties {
  uint32_t maxSwapchainImageHeight;
  uint32_t maxSwapchainImageWidth;
  uint32_t maxLayerCount;
} XrSystemGraphicsProperties;

typedef struct XrSystemTrackingProperties {
  XrBool32 orientationTracking;
  XrBool32 positionTracking;
} XrSystemTrackingProperties;

typedef struct XrSystemProperties {
  XrStructureType            type;
  void* XR_MAY_ALIAS         next;
  XrSystemId                 systemId;
  uint32_t                   vendorId;
  char                       systemName[XR_MAX_SYSTEM_NAME_SIZE];
  XrSystemGraphicsProperties graphicsProperties;
  XrSystemTrackingProperties trackingProperties;
} XrSystemProperties;

/* openxr.h §9.1 XrSessionCreateInfo, §9.3 XrSessionBeginInfo */
typedef struct XrSessionCreateInfo {
  XrStructureType          type;
  const void* XR_MAY_ALIAS next;
  XrSessionCreateFlags     createFlags;
  XrSystemId               systemId;
} XrSessionCreateInfo;

typedef struct XrSessionBeginInfo {
  XrStructureType          type;
  const void* XR_MAY_ALIAS next;
  XrViewConfigurationType  primaryViewConfigurationType;
} XrSessionBeginInfo;

/* openxr.h §7.1 XrReferenceSpaceCreateInfo */
typedef struct XrReferenceSpaceCreateInfo {
  XrStructureType          type;
  const void* XR_MAY_ALIAS next;
  XrReferenceSpaceType     referenceSpaceType;
  XrPosef                  poseInReferenceSpace;
} XrReferenceSpaceCreateInfo;

/* openxr.h §10.1 swapchains */
typedef struct XrSwapchainCreateInfo {
  XrStructureType          type;
  const void* XR_MAY_ALIAS next;
  XrSwapchainCreateFlags   createFlags;
  XrSwapchainUsageFlags    usageFlags;
  int64_t                  format;
  uint32_t                 sampleCount;
  uint32_t                 width;
  uint32_t                 height;
  uint32_t                 faceCount;
  uint32_t                 arraySize;
  uint32_t                 mipCount;
} XrSwapchainCreateInfo;

typedef struct XR_MAY_ALIAS XrSwapchainImageBaseHeader {
  XrStructureType    type;
  void* XR_MAY_ALIAS next;
} XrSwapchainImageBaseHeader;

typedef struct XrSwapchainImageAcquireInfo {
  XrStructureType          type;
  const void* XR_MAY_ALIAS next;
} XrSwapchainImageAcquireInfo;

typedef struct XrSwapchainImageWaitInfo {
  XrStructureType          type;
  const void* XR_MAY_ALIAS next;
  XrDuration               timeout;
} XrSwapchainImageWaitInfo;

typedef struct XrSwapchainImageReleaseInfo {
  XrStructureType          type;
  const void* XR_MAY_ALIAS next;
} XrSwapchainImageReleaseInfo;

typedef struct XrSwapchainSubImage {
  XrSwapchain swapchain;
  XrRect2Di   imageRect;
  uint32_t    imageArrayIndex;
} XrSwapchainSubImage;

/* openxr.h §10.4 frame loop */
typedef struct XrFrameWaitInfo {
  XrStructureType          type;
  const void* XR_MAY_ALIAS next;
} XrFrameWaitInfo;

typedef struct XrFrameState {
  XrStructureType    type;
  void* XR_MAY_ALIAS next;
  XrTime             predictedDisplayTime;
  XrDuration         predictedDisplayPeriod;
  XrBool32           shouldRender;
} XrFrameState;

typedef struct XrFrameBeginInfo {
  XrStructureType          type;
  const void* XR_MAY_ALIAS next;
} XrFrameBeginInfo;

/* openxr.h §8.3 xrLocateViews */
typedef struct XrViewLocateInfo {
  XrStructureType          type;
  const void* XR_MAY_ALIAS next;
  XrViewConfigurationType  viewConfigurationType;
  XrTime                   displayTime;
  XrSpace                  space;
} XrViewLocateInfo;

typedef struct XrViewState {
  XrStructureType    type;
  void* XR_MAY_ALIAS next;
  XrViewStateFlags   viewStateFlags;
} XrViewState;

typedef struct XrView {
  XrStructureType    type;
  void* XR_MAY_ALIAS next;
  XrPosef            pose;
  XrFovf             fov;
} XrView;

/* openxr.h §10.6 composition layers */
typedef struct XR_MAY_ALIAS XrCompositionLayerBaseHeader {
  XrStructureType          type;
  const void* XR_MAY_ALIAS next;
  XrCompositionLayerFlags  layerFlags;
  XrSpace                  space;
} XrCompositionLayerBaseHeader;

typedef struct XrCompositionLayerProjectionView {
  XrStructureType          type;
  const void* XR_MAY_ALIAS next;
  XrPosef                  pose;
  XrFovf                   fov;
  XrSwapchainSubImage      subImage;
} XrCompositionLayerProjectionView;

typedef struct XrCompositionLayerProjection {
  XrStructureType                         type;
  const void* XR_MAY_ALIAS                next;
  XrCompositionLayerFlags                 layerFlags;
  XrSpace                                 space;
  uint32_t                                viewCount;
  const XrCompositionLayerProjectionView* views;
} XrCompositionLayerProjection;

typedef struct XrFrameEndInfo {
  XrStructureType                            type;
  const void* XR_MAY_ALIAS                   next;
  XrTime                                     displayTime;
  XrEnvironmentBlendMode                     environmentBlendMode;
  uint32_t                                   layerCount;
  const XrCompositionLayerBaseHeader* const* layers;
} XrFrameEndInfo;

/* openxr.h §4.4 events (varying[4000] is the registry size) */
typedef struct XrEventDataBuffer {
  XrStructureType          type;
  const void* XR_MAY_ALIAS next;
  uint8_t                  varying[4000];
} XrEventDataBuffer;

typedef struct XrEventDataSessionStateChanged {
  XrStructureType          type;
  const void* XR_MAY_ALIAS next;
  XrSession                session;
  XrSessionState           state;
  XrTime                   time;
} XrEventDataSessionStateChanged;

typedef struct XrEventDataInstanceLossPending {
  XrStructureType          type;
  const void* XR_MAY_ALIAS next;
  XrTime                   lossTime;
} XrEventDataInstanceLossPending;

/* openxr_platform.h, XR_KHR_D3D11_enable */
typedef struct XrGraphicsBindingD3D11KHR {
  XrStructureType          type;
  const void* XR_MAY_ALIAS next;
  ID3D11Device*            device;
} XrGraphicsBindingD3D11KHR;

typedef struct XrSwapchainImageD3D11KHR {
  XrStructureType    type;
  void* XR_MAY_ALIAS next;
  ID3D11Texture2D*   texture;
} XrSwapchainImageD3D11KHR;

typedef struct XrGraphicsRequirementsD3D11KHR {
  XrStructureType    type;
  void* XR_MAY_ALIAS next;
  LUID               adapterLuid;
  D3D_FEATURE_LEVEL  minFeatureLevel;
} XrGraphicsRequirementsD3D11KHR;

/* openxr_platform.h, XR_KHR_vulkan_enable */
typedef struct XrGraphicsBindingVulkanKHR {
  XrStructureType          type;
  const void* XR_MAY_ALIAS next;
  VkInstance               instance;
  VkPhysicalDevice         physicalDevice;
  VkDevice                 device;
  uint32_t                 queueFamilyIndex;
  uint32_t                 queueIndex;
} XrGraphicsBindingVulkanKHR;

typedef struct XrSwapchainImageVulkanKHR {
  XrStructureType    type;
  void* XR_MAY_ALIAS next;
  VkImage            image;
} XrSwapchainImageVulkanKHR;

typedef struct XrGraphicsRequirementsVulkanKHR {
  XrStructureType    type;
  void* XR_MAY_ALIAS next;
  XrVersion          minApiVersionSupported;
  XrVersion          maxApiVersionSupported;
} XrGraphicsRequirementsVulkanKHR;

/* XR_DXR_display_info.h:75-84 — chained on XrSystemProperties::next; the
 * runtime fills it when the extension is enabled. displaySizeMeters is the
 * physical panel size, nominalViewerPositionInDisplaySpace the design-time
 * viewer (display-centre origin, +X right, +Y up, +Z toward the viewer,
 * metres — typically {0, 0, 0.65}); the scales are the ACTIVE rendering
 * mode's per-view render scale (window size x scale = per-eye render size). */
typedef struct XrDisplayInfoDXR {
  XrStructureType    type;
  void* XR_MAY_ALIAS next;
  XrExtent2Df        displaySizeMeters;
  XrVector3f         nominalViewerPositionInDisplaySpace;
  float              recommendedViewScaleX;
  float              recommendedViewScaleY;
  uint32_t           displayPixelWidth;
  uint32_t           displayPixelHeight;
} XrDisplayInfoDXR;

/* XR_DXR_win32_window_binding.h:89-106 — chained on XrSessionCreateInfo */
typedef struct XrWin32WindowBindingCreateInfoDXR {
  XrStructureType type;
  const void*     next;
  void*           windowHandle;
  void*           readbackCallback;     /* deprecated, NULL */
  void*           readbackUserdata;
  void*           sharedTextureHandle;
  XrBool32        transparentBackgroundEnabled;
} XrWin32WindowBindingCreateInfoDXR;

/* XR_DXR_display_info.h:276-280 */
typedef enum XrEyeTrackingModeDXR {
  XR_EYE_TRACKING_MODE_MANAGED_DXR  = 0,
  XR_EYE_TRACKING_MODE_MANUAL_DXR   = 1,
  XR_EYE_TRACKING_MODE_MAX_ENUM_DXR = 0x7FFFFFFF
} XrEyeTrackingModeDXR;

/* XR_DXR_display_info.h:329-334 — chained on XrViewState::next in
 * xrLocateViews (extension enabled only: the runtime must not write a
 * struct of an extension the instance did not enable). isTracking says
 * whether the located eyes are live tracker output or the display
 * processor's nominal-viewer fallback; the views are populated either way. */
typedef struct XrViewEyeTrackingStateDXR {
  XrStructureType      type;
  void* XR_MAY_ALIAS   next;
  XrBool32             isTracking;
  XrEyeTrackingModeDXR activeMode;
} XrViewEyeTrackingStateDXR;

/* XR_DXR_view_rig.h:152-165 — chained on XrViewState::next in xrLocateViews
 * (extension enabled only). The runtime zero-fills it at the top of every
 * locate (oxr_session.c:3464-3475) and writes it whenever eye positions
 * exist, external window or not (:3842-3853 eyes/time/lock, :3921-3941
 * canvas/plane): rawEyes are the display processor's per-view eyes verbatim
 * in physical display space — metres, display-centre origin, +X right,
 * +Y up, +Z toward the viewer, NOT rebased to the canvas; canvasRectPx the
 * effective canvas on the panel (pixel offset from the display's top-left,
 * size), canvasSizeMeters its physical size; isTracking the tracker lock
 * (nominal-viewer eyes come back with XR_FALSE). eyeCountOutput == 0 means
 * nothing was written, which is also what a wineopenxr that drops the
 * unknown struct looks like. Field order and types copied verbatim;
 * sampleTimeNs is int64_t, 8-aligned at offset 168 right after the
 * XrExtent2Df at 160 (no padding), isTracking at 176, 184 bytes in all. */
typedef struct XrViewDisplayRawDXR {
  XrStructureType    type;
  void* XR_MAY_ALIAS next;
  XrVector3f         rawEyes[XR_VIEW_RIG_MAX_RAW_EYES_DXR];
  uint32_t           eyeCountOutput;
  XrPosef            displayPlanePose;
  XrRect2Di          canvasRectPx;
  XrExtent2Df        canvasSizeMeters;
  int64_t            sampleTimeNs;
  XrBool32           isTracking;
} XrViewDisplayRawDXR;

/* XR_DXR_stereo_comfort.h - chained on XrViewState::next; the runtime fills
 * the comfort zone for the current viewer: diopter bounds in front of and
 * behind the glass and the matching on-glass disparity in metres (behind may
 * be +inf), with the user's depth preference applied. */
typedef struct XrStereoComfortDXR {
  XrStructureType    type;
  void* XR_MAY_ALIAS next;
  int32_t            zone;
  float              viewerDistanceMeters;
  XrBool32           viewerTracked;
  float              frontDiopters;
  float              behindDiopters;
  float              frontDisparityMeters;
  float              behindDisparityMeters;
  float              userDepthScale;
} XrStereoComfortDXR;

/* XR_DXR_stereo_comfort.h - optional, chained on XrViewLocateInfo::next:
 * the zone the app asks for (0 default, 1 Shibata, 2 Percival, 3 custom). */
typedef struct XrStereoComfortRequestDXR {
  XrStructureType          type;
  const void* XR_MAY_ALIAS next;
  int32_t                  zone;
  float                    customDiopters;
} XrStereoComfortRequestDXR;

/* openxr.h function pointer types */
typedef void (XRAPI_PTR *PFN_xrVoidFunction)(void);
typedef XrResult (XRAPI_PTR *PFN_xrGetInstanceProcAddr)(XrInstance instance, const char* name, PFN_xrVoidFunction* function);
typedef XrResult (XRAPI_PTR *PFN_xrCreateInstance)(const XrInstanceCreateInfo* createInfo, XrInstance* instance);
typedef XrResult (XRAPI_PTR *PFN_xrDestroyInstance)(XrInstance instance);
typedef XrResult (XRAPI_PTR *PFN_xrGetInstanceProperties)(XrInstance instance, XrInstanceProperties* instanceProperties);
typedef XrResult (XRAPI_PTR *PFN_xrPollEvent)(XrInstance instance, XrEventDataBuffer* eventData);
typedef XrResult (XRAPI_PTR *PFN_xrResultToString)(XrInstance instance, XrResult value, char buffer[XR_MAX_RESULT_STRING_SIZE]);
typedef XrResult (XRAPI_PTR *PFN_xrGetSystem)(XrInstance instance, const XrSystemGetInfo* getInfo, XrSystemId* systemId);
/* openxr.h:1833 — a pre-instance function: looked up with a null instance */
typedef XrResult (XRAPI_PTR *PFN_xrEnumerateInstanceExtensionProperties)(const char* layerName, uint32_t propertyCapacityInput, uint32_t* propertyCountOutput, XrExtensionProperties* properties);
/* openxr.h:1841 */
typedef XrResult (XRAPI_PTR *PFN_xrGetSystemProperties)(XrInstance instance, XrSystemId systemId, XrSystemProperties* properties);
typedef XrResult (XRAPI_PTR *PFN_xrCreateSession)(XrInstance instance, const XrSessionCreateInfo* createInfo, XrSession* session);
typedef XrResult (XRAPI_PTR *PFN_xrDestroySession)(XrSession session);
typedef XrResult (XRAPI_PTR *PFN_xrCreateReferenceSpace)(XrSession session, const XrReferenceSpaceCreateInfo* createInfo, XrSpace* space);
typedef XrResult (XRAPI_PTR *PFN_xrDestroySpace)(XrSpace space);
typedef XrResult (XRAPI_PTR *PFN_xrEnumerateSwapchainFormats)(XrSession session, uint32_t formatCapacityInput, uint32_t* formatCountOutput, int64_t* formats);
typedef XrResult (XRAPI_PTR *PFN_xrCreateSwapchain)(XrSession session, const XrSwapchainCreateInfo* createInfo, XrSwapchain* swapchain);
typedef XrResult (XRAPI_PTR *PFN_xrDestroySwapchain)(XrSwapchain swapchain);
typedef XrResult (XRAPI_PTR *PFN_xrEnumerateSwapchainImages)(XrSwapchain swapchain, uint32_t imageCapacityInput, uint32_t* imageCountOutput, XrSwapchainImageBaseHeader* images);
typedef XrResult (XRAPI_PTR *PFN_xrAcquireSwapchainImage)(XrSwapchain swapchain, const XrSwapchainImageAcquireInfo* acquireInfo, uint32_t* index);
typedef XrResult (XRAPI_PTR *PFN_xrWaitSwapchainImage)(XrSwapchain swapchain, const XrSwapchainImageWaitInfo* waitInfo);
typedef XrResult (XRAPI_PTR *PFN_xrReleaseSwapchainImage)(XrSwapchain swapchain, const XrSwapchainImageReleaseInfo* releaseInfo);
typedef XrResult (XRAPI_PTR *PFN_xrBeginSession)(XrSession session, const XrSessionBeginInfo* beginInfo);
typedef XrResult (XRAPI_PTR *PFN_xrEndSession)(XrSession session);
typedef XrResult (XRAPI_PTR *PFN_xrWaitFrame)(XrSession session, const XrFrameWaitInfo* frameWaitInfo, XrFrameState* frameState);
typedef XrResult (XRAPI_PTR *PFN_xrBeginFrame)(XrSession session, const XrFrameBeginInfo* frameBeginInfo);
typedef XrResult (XRAPI_PTR *PFN_xrEndFrame)(XrSession session, const XrFrameEndInfo* frameEndInfo);
typedef XrResult (XRAPI_PTR *PFN_xrLocateViews)(XrSession session, const XrViewLocateInfo* viewLocateInfo, XrViewState* viewState, uint32_t viewCapacityInput, uint32_t* viewCountOutput, XrView* views);
/* openxr_platform.h */
typedef XrResult (XRAPI_PTR *PFN_xrGetD3D11GraphicsRequirementsKHR)(XrInstance instance, XrSystemId systemId, XrGraphicsRequirementsD3D11KHR* graphicsRequirements);
typedef XrResult (XRAPI_PTR *PFN_xrGetVulkanGraphicsRequirementsKHR)(XrInstance instance, XrSystemId systemId, XrGraphicsRequirementsVulkanKHR* graphicsRequirements);
typedef XrResult (XRAPI_PTR *PFN_xrGetVulkanGraphicsDeviceKHR)(XrInstance instance, XrSystemId systemId, VkInstance vkInstance, VkPhysicalDevice* vkPhysicalDevice);
typedef XrResult (XRAPI_PTR *PFN_xrGetVulkanInstanceExtensionsKHR)(XrInstance instance, XrSystemId systemId, uint32_t bufferCapacityInput, uint32_t* bufferCountOutput, char* buffer);
typedef XrResult (XRAPI_PTR *PFN_xrGetVulkanDeviceExtensionsKHR)(XrInstance instance, XrSystemId systemId, uint32_t bufferCapacityInput, uint32_t* bufferCountOutput, char* buffer);

/* XR_DXR_display_info: hardware display state (2D = the lens off, a sharp
 * flat picture). XR_DXR_display_info.h:224-256 (spec v15 repurpose). */
typedef enum XrDisplayModeDXR {
  XR_DISPLAY_MODE_2D_DXR = 0,
  XR_DISPLAY_MODE_3D_DXR = 1,
  XR_DISPLAY_MODE_MAX_ENUM_DXR = 0x7FFFFFFF
} XrDisplayModeDXR;
typedef XrResult (XRAPI_PTR *PFN_xrRequestDisplayModeDXR)(XrSession session, XrDisplayModeDXR displayMode);

/* openxr_loader_negotiation.h — runtime side of the loader handshake.
 * wineopenxr checks structType, structVersion AND structSize of both
 * structs byte-exactly, so these two layouts are load-bearing. */
typedef enum XrLoaderInterfaceStructs {
  XR_LOADER_INTERFACE_STRUCT_UNINTIALIZED = 0,
  XR_LOADER_INTERFACE_STRUCT_LOADER_INFO = 1,
  XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST = 2,
  XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST = 3,
  XR_LOADER_INTERFACE_STRUCT_API_LAYER_CREATE_INFO = 4,
  XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO = 5,
  XR_LOADER_INTERFACE_STRUCTS_MAX_ENUM = 0x7FFFFFFF
} XrLoaderInterfaceStructs;

typedef struct XrNegotiateLoaderInfo {
  XrLoaderInterfaceStructs structType;
  uint32_t                 structVersion;
  size_t                   structSize;
  uint32_t                 minInterfaceVersion;
  uint32_t                 maxInterfaceVersion;
  XrVersion                minApiVersion;
  XrVersion                maxApiVersion;
} XrNegotiateLoaderInfo;

typedef struct XrNegotiateRuntimeRequest {
  XrLoaderInterfaceStructs  structType;
  uint32_t                  structVersion;
  size_t                    structSize;
  uint32_t                  runtimeInterfaceVersion;
  XrVersion                 runtimeApiVersion;
  PFN_xrGetInstanceProcAddr getInstanceProcAddr;
} XrNegotiateRuntimeRequest;

typedef XrResult (XRAPI_PTR *PFN_xrNegotiateLoaderRuntimeInterface)(const XrNegotiateLoaderInfo* loaderInfo, XrNegotiateRuntimeRequest* runtimeRequest);

/* Layout pins (64-bit targets). A mismatch here means a field type or
 * order above drifted from the registry; fix the struct, not the number. */
#define DXVK_XR_SIZE_CHECK(type, size64) \
  static_assert(sizeof(void*) != 8 || sizeof(type) == (size64), #type " layout drifted from the OpenXR 1.0 ABI")

DXVK_XR_SIZE_CHECK(XrNegotiateLoaderInfo,            40);
DXVK_XR_SIZE_CHECK(XrNegotiateRuntimeRequest,        40);
DXVK_XR_SIZE_CHECK(XrApplicationInfo,                272);
DXVK_XR_SIZE_CHECK(XrInstanceCreateInfo,             328);
DXVK_XR_SIZE_CHECK(XrInstanceProperties,             152);
DXVK_XR_SIZE_CHECK(XrExtensionProperties,            152);
DXVK_XR_SIZE_CHECK(XrSystemGetInfo,                  24);
DXVK_XR_SIZE_CHECK(XrSystemProperties,               304);
DXVK_XR_SIZE_CHECK(XrExtent2Df,                      8);
DXVK_XR_SIZE_CHECK(XrDisplayInfoDXR,                 56);
DXVK_XR_SIZE_CHECK(XrViewEyeTrackingStateDXR,        24);
DXVK_XR_SIZE_CHECK(XrRect2Di,                        16);
DXVK_XR_SIZE_CHECK(XrViewDisplayRawDXR,              184);
DXVK_XR_SIZE_CHECK(XrSessionCreateInfo,              32);
DXVK_XR_SIZE_CHECK(XrSessionBeginInfo,               24);
DXVK_XR_SIZE_CHECK(XrReferenceSpaceCreateInfo,       48);
DXVK_XR_SIZE_CHECK(XrSwapchainCreateInfo,            64);
DXVK_XR_SIZE_CHECK(XrSwapchainImageWaitInfo,         24);
DXVK_XR_SIZE_CHECK(XrFrameState,                     40);
DXVK_XR_SIZE_CHECK(XrViewLocateInfo,                 40);
DXVK_XR_SIZE_CHECK(XrViewState,                      24);
DXVK_XR_SIZE_CHECK(XrView,                           64);
DXVK_XR_SIZE_CHECK(XrCompositionLayerProjectionView, 96);
DXVK_XR_SIZE_CHECK(XrCompositionLayerProjection,     48);
DXVK_XR_SIZE_CHECK(XrFrameEndInfo,                   40);
DXVK_XR_SIZE_CHECK(XrEventDataBuffer,                4016);
DXVK_XR_SIZE_CHECK(XrEventDataSessionStateChanged,   40);
DXVK_XR_SIZE_CHECK(XrGraphicsBindingD3D11KHR,        24);
DXVK_XR_SIZE_CHECK(XrSwapchainImageD3D11KHR,         24);
DXVK_XR_SIZE_CHECK(XrGraphicsRequirementsD3D11KHR,   32);

#undef DXVK_XR_SIZE_CHECK
