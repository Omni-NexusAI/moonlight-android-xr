#pragma once
// Host-testable OpenXR instance and HMD system bootstrap for RayNeo X3 Pro runtime 1.1.7.9.
//
// Device invariants enforced:
//  1. Uses loader symbols from RayNeo's libopenxr_loader.so (resolved by caller via dlopen/dlsym).
//  2. Calls xrInitializeLoaderKHR(vm, applicationContext).
//  3. ALWAYS chains XrInstanceCreateInfoAndroidKHR in xrCreateInstance.next (omitting it crashes
//     runtime 1.1.7.9), while enabling XR_KHR_android_create_instance ONLY if advertised.
//  4. NEVER requests or enables XR_EXT_hand_tracking (runtime 1.1.7.9 crashes on first
//     xrLocateHandJointsEXT; hands are explicitly deferred to a later optional phase).
//  5. Queries HMD PRIMARY_STEREO recommended view dimensions (fallback 640x480) and blend mode
//     (fallback XR_ENVIRONMENT_BLEND_MODE_ADDITIVE).

#include <jni.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace rayneoxr {

struct LoaderFunctions {
    PFN_xrGetInstanceProcAddr getInstanceProcAddr = nullptr;
    PFN_xrEnumerateInstanceExtensionProperties enumerateExtensions = nullptr;
    PFN_xrCreateInstance createInstance = nullptr;
    PFN_xrDestroyInstance destroyInstance = nullptr;
    PFN_xrGetInstanceProperties getInstanceProperties = nullptr;
    PFN_xrGetSystem getSystem = nullptr;
    PFN_xrGetSystemProperties getSystemProperties = nullptr;
    PFN_xrEnumerateViewConfigurationViews enumerateViewConfigurationViews = nullptr;
    PFN_xrEnumerateEnvironmentBlendModes enumerateEnvironmentBlendModes = nullptr;

    bool complete() const {
        return getInstanceProcAddr && enumerateExtensions && createInstance && destroyInstance &&
               getInstanceProperties && getSystem && getSystemProperties &&
               enumerateViewConfigurationViews && enumerateEnvironmentBlendModes;
    }
};

struct AndroidHandles {
    void* vm = nullptr;
    void* applicationContext = nullptr;
    void* activity = nullptr;
};

struct InstanceBootstrapInfo {
    std::string failure;
    XrResult lastError = XR_SUCCESS;
    std::string runtimeName;
    std::string runtimeVersion;
    std::string systemName;
    std::vector<std::string> advertisedExtensions;
    std::vector<std::string> enabledExtensions;
    bool positionTrackingAdvertised = false;
    bool orientationTrackingAdvertised = false;
    uint32_t viewWidth = 640;
    uint32_t viewHeight = 480;
    XrEnvironmentBlendMode blendMode = XR_ENVIRONMENT_BLEND_MODE_ADDITIVE;
};

class RayNeoInstanceBootstrap {
public:
    RayNeoInstanceBootstrap(const LoaderFunctions& fns, AndroidHandles handles, std::string appName)
        : xr_(fns), handles_(handles), appName_(std::move(appName)) {}

    ~RayNeoInstanceBootstrap() { destroy(); }

    RayNeoInstanceBootstrap(const RayNeoInstanceBootstrap&) = delete;
    RayNeoInstanceBootstrap& operator=(const RayNeoInstanceBootstrap&) = delete;

    bool create() {
        if (!xr_.complete()) return fail("LoaderFunctionsMissing", XR_ERROR_INITIALIZATION_FAILED);
        if (!handles_.vm || !handles_.applicationContext || !handles_.activity) {
            return fail("MissingAndroidHandles", XR_ERROR_HANDLE_INVALID);
        }

        PFN_xrVoidFunction rawInit = nullptr;
        XrResult r = xr_.getInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR", &rawInit);
        if (r != XR_SUCCESS || !rawInit) {
            return fail("xrGetInstanceProcAddr(xrInitializeLoaderKHR)", r);
        }
        XrLoaderInitInfoAndroidKHR loaderInfo{XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR};
        loaderInfo.applicationVM = handles_.vm;
        loaderInfo.applicationContext = handles_.applicationContext;
        r = reinterpret_cast<PFN_xrInitializeLoaderKHR>(rawInit)(
            reinterpret_cast<const XrLoaderInitInfoBaseHeaderKHR*>(&loaderInfo));
        if (r != XR_SUCCESS) {
            return fail("xrInitializeLoaderKHR", r);
        }

        uint32_t extCount = 0;
        r = xr_.enumerateExtensions(nullptr, 0, &extCount, nullptr);
        if (r != XR_SUCCESS) {
            return fail("xrEnumerateInstanceExtensionProperties(count)", r);
        }
        std::vector<XrExtensionProperties> exts(extCount, XrExtensionProperties{XR_TYPE_EXTENSION_PROPERTIES});
        if (extCount > 0) {
            r = xr_.enumerateExtensions(nullptr, extCount, &extCount, exts.data());
            if (r != XR_SUCCESS) {
                return fail("xrEnumerateInstanceExtensionProperties(data)", r);
            }
            exts.resize(std::min<size_t>(extCount, exts.size()));
        }
        info_.advertisedExtensions.clear();
        for (const auto& e : exts) {
            info_.advertisedExtensions.emplace_back(e.extensionName);
        }

        auto isAdvertised = [&](const char* name) {
            return std::any_of(exts.begin(), exts.end(), [&](const XrExtensionProperties& e) {
                return std::strcmp(e.extensionName, name) == 0;
            });
        };

        std::vector<const char*> enabled;
        if (isAdvertised(XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME)) {
            enabled.push_back(XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME);
        }
        static constexpr const char* kOpenGlEsEnableExt = "XR_KHR_opengl_es_enable";
        if (isAdvertised(kOpenGlEsEnableExt)) {
            enabled.push_back(kOpenGlEsEnableExt);
        }
        // Native hand tracking is deliberately kept OFF for X3 Pro runtime 1.1.7.9.

        info_.enabledExtensions.clear();
        for (const char* name : enabled) {
            info_.enabledExtensions.emplace_back(name);
        }

        XrInstanceCreateInfoAndroidKHR androidInfo{XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
        androidInfo.applicationVM = handles_.vm;
        androidInfo.applicationActivity = handles_.activity;

        XrInstanceCreateInfo createInfo{XR_TYPE_INSTANCE_CREATE_INFO};
        createInfo.next = &androidInfo;  // Required unconditionally on runtime 1.1.7.9
        std::strncpy(createInfo.applicationInfo.applicationName, appName_.c_str(), XR_MAX_APPLICATION_NAME_SIZE - 1);
        std::strncpy(createInfo.applicationInfo.engineName, "moonlight-rayneo", XR_MAX_ENGINE_NAME_SIZE - 1);
        createInfo.applicationInfo.applicationVersion = 1;
        createInfo.applicationInfo.engineVersion = 1;
        createInfo.applicationInfo.apiVersion = XR_API_VERSION_1_0;
        createInfo.enabledExtensionCount = static_cast<uint32_t>(enabled.size());
        createInfo.enabledExtensionNames = enabled.empty() ? nullptr : enabled.data();

        r = xr_.createInstance(&createInfo, &instance_);
        if (r != XR_SUCCESS || instance_ == XR_NULL_HANDLE) {
            instance_ = XR_NULL_HANDLE;
            return fail("xrCreateInstance", r);
        }

        XrInstanceProperties instProps{XR_TYPE_INSTANCE_PROPERTIES};
        r = xr_.getInstanceProperties(instance_, &instProps);
        if (r != XR_SUCCESS) {
            return fail("xrGetInstanceProperties", r);
        }
        info_.runtimeName = instProps.runtimeName;
        info_.runtimeVersion = std::to_string(XR_VERSION_MAJOR(instProps.runtimeVersion)) + "." +
                               std::to_string(XR_VERSION_MINOR(instProps.runtimeVersion)) + "." +
                               std::to_string(XR_VERSION_PATCH(instProps.runtimeVersion));

        XrSystemGetInfo sysInfo{XR_TYPE_SYSTEM_GET_INFO};
        sysInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
        r = xr_.getSystem(instance_, &sysInfo, &system_);
        if (r != XR_SUCCESS || system_ == XR_NULL_SYSTEM_ID) {
            system_ = XR_NULL_SYSTEM_ID;
            return fail("xrGetSystem", r);
        }

        XrSystemProperties sysProps{XR_TYPE_SYSTEM_PROPERTIES};
        r = xr_.getSystemProperties(instance_, system_, &sysProps);
        if (r != XR_SUCCESS) {
            return fail("xrGetSystemProperties", r);
        }
        info_.systemName = sysProps.systemName;
        info_.positionTrackingAdvertised = sysProps.trackingProperties.positionTracking == XR_TRUE;
        info_.orientationTrackingAdvertised = sysProps.trackingProperties.orientationTracking == XR_TRUE;

        const XrViewConfigurationType stereo = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        uint32_t viewCount = 0;
        r = xr_.enumerateViewConfigurationViews(instance_, system_, stereo, 0, &viewCount, nullptr);
        if (r != XR_SUCCESS || viewCount < 2 || viewCount > 16) {
            return fail("xrEnumerateViewConfigurationViews(count)", r);
        }
        std::vector<XrViewConfigurationView> views(viewCount, XrViewConfigurationView{XR_TYPE_VIEW_CONFIGURATION_VIEW});
        r = xr_.enumerateViewConfigurationViews(instance_, system_, stereo, viewCount, &viewCount, views.data());
        if (r != XR_SUCCESS) {
            return fail("xrEnumerateViewConfigurationViews(data)", r);
        }
        info_.viewWidth = views[0].recommendedImageRectWidth ? views[0].recommendedImageRectWidth : 640;
        info_.viewHeight = views[0].recommendedImageRectHeight ? views[0].recommendedImageRectHeight : 480;

        uint32_t blendCount = 0;
        r = xr_.enumerateEnvironmentBlendModes(instance_, system_, stereo, 0, &blendCount, nullptr);
        if (r == XR_SUCCESS && blendCount > 0 && blendCount <= 8) {
            std::vector<XrEnvironmentBlendMode> modes(blendCount);
            if (xr_.enumerateEnvironmentBlendModes(instance_, system_, stereo, blendCount, &blendCount, modes.data()) == XR_SUCCESS &&
                blendCount > 0) {
                info_.blendMode = modes[0];
            }
        }
        return true;
    }

    void destroy() {
        if (instance_ == XR_NULL_HANDLE) return;
        const XrInstance owned = instance_;
        instance_ = XR_NULL_HANDLE;
        xr_.destroyInstance(owned);
    }

    XrInstance instance() const { return instance_; }
    XrSystemId system() const { return system_; }
    PFN_xrGetInstanceProcAddr getInstanceProcAddr() const { return xr_.getInstanceProcAddr; }
    const InstanceBootstrapInfo& info() const { return info_; }

private:
    bool fail(const char* op, XrResult r) {
        info_.failure = op;
        info_.lastError = r;
        return false;
    }

    LoaderFunctions xr_;
    AndroidHandles handles_;
    std::string appName_;
    XrInstance instance_ = XR_NULL_HANDLE;
    XrSystemId system_ = XR_NULL_SYSTEM_ID;
    InstanceBootstrapInfo info_;
};

}  // namespace rayneoxr
