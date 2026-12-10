#include <jni.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {

void appendDiagnostic(const std::string &message) {
    try {
        const char *xdgDataHome = std::getenv("XDG_DATA_HOME");
        const char *home = std::getenv("HOME");
        const std::filesystem::path dataRoot =
            (xdgDataHome && *xdgDataHome) ? std::filesystem::path(xdgDataHome) :
            ((home && *home) ? std::filesystem::path(home) / ".local/share" : std::filesystem::path("."));
        const std::filesystem::path directory = dataRoot / "nuvio";
        std::error_code ec;
        std::filesystem::create_directories(directory, ec);
        if (ec) return;

        const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        std::ofstream out(directory / "steamframe-hwdec.log", std::ios::app);
        if (out) out << "[" << milliseconds << "ms] [info] [nuvio-openxr] " << message << '\n';
    } catch (...) {
    }
}

std::string resultName(XrInstance instance, XrResult result) {
    char buffer[XR_MAX_RESULT_STRING_SIZE]{};
    if (instance != XR_NULL_HANDLE && XR_SUCCEEDED(xrResultToString(instance, result, buffer))) {
        return buffer;
    }
    return std::to_string(static_cast<int>(result));
}

std::string failure(XrInstance instance, const char *operation, XrResult result) {
    const std::string description = std::string(operation) + "=" + resultName(instance, result);
    appendDiagnostic("status=unavailable scope=runtime-system reason=" + description);
    if (instance != XR_NULL_HANDLE) xrDestroyInstance(instance);
    return "unavailable:" + description;
}

const char *blendModeName(XrEnvironmentBlendMode mode) {
    switch (mode) {
        case XR_ENVIRONMENT_BLEND_MODE_OPAQUE: return "opaque";
        case XR_ENVIRONMENT_BLEND_MODE_ADDITIVE: return "additive";
        case XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND: return "alpha-blend";
        default: return "unknown";
    }
}

std::string runtimeStatus() {
    uint32_t extensionCount = 0;
    XrResult result = xrEnumerateInstanceExtensionProperties(nullptr, 0, &extensionCount, nullptr);
    if (XR_FAILED(result)) return failure(XR_NULL_HANDLE, "enumerate-extensions", result);

    std::vector<XrExtensionProperties> extensions(extensionCount);
    for (auto &extension : extensions) extension.type = XR_TYPE_EXTENSION_PROPERTIES;
    result = xrEnumerateInstanceExtensionProperties(nullptr, extensionCount, &extensionCount, extensions.data());
    if (XR_FAILED(result)) return failure(XR_NULL_HANDLE, "read-extensions", result);

    std::ostringstream extensionList;
    bool firstExtension = true;
    bool hasVulkanEnable2 = false;
    for (const auto &extension : extensions) {
        if (!firstExtension) extensionList << ',';
        firstExtension = false;
        extensionList << extension.extensionName << ':' << extension.extensionVersion;
        hasVulkanEnable2 |= std::strcmp(extension.extensionName, XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME) == 0;
    }

    XrInstance instance = XR_NULL_HANDLE;
    XrInstanceCreateInfo createInfo{XR_TYPE_INSTANCE_CREATE_INFO};
    std::strncpy(createInfo.applicationInfo.applicationName, "Nuvio", XR_MAX_APPLICATION_NAME_SIZE - 1);
    createInfo.applicationInfo.applicationVersion = 1;
    std::strncpy(createInfo.applicationInfo.engineName, "Nuvio Native Linux", XR_MAX_ENGINE_NAME_SIZE - 1);
    createInfo.applicationInfo.engineVersion = 1;
    createInfo.applicationInfo.apiVersion = XR_CURRENT_API_VERSION;

    result = xrCreateInstance(&createInfo, &instance);
    if (XR_FAILED(result)) return failure(XR_NULL_HANDLE, "create-instance", result);

    XrInstanceProperties instanceProperties{XR_TYPE_INSTANCE_PROPERTIES};
    result = xrGetInstanceProperties(instance, &instanceProperties);
    if (XR_FAILED(result)) return failure(instance, "get-instance-properties", result);

    std::ostringstream details;
    details << "available:" << instanceProperties.runtimeName
            << ";runtime-version=" << XR_VERSION_MAJOR(instanceProperties.runtimeVersion)
            << '.' << XR_VERSION_MINOR(instanceProperties.runtimeVersion)
            << '.' << XR_VERSION_PATCH(instanceProperties.runtimeVersion)
            << ";extensions=" << (extensionList.str().empty() ? "none" : extensionList.str())
            << ";vulkan-enable2=" << (hasVulkanEnable2 ? "supported" : "unavailable");

    XrSystemGetInfo systemInfo{XR_TYPE_SYSTEM_GET_INFO};
    systemInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XrSystemId systemId = XR_NULL_SYSTEM_ID;
    result = xrGetSystem(instance, &systemInfo, &systemId);
    if (XR_FAILED(result)) {
        details << ";system-result=" << resultName(instance, result);
        appendDiagnostic(details.str());
        xrDestroyInstance(instance);
        return details.str();
    }

    XrSystemProperties systemProperties{XR_TYPE_SYSTEM_PROPERTIES};
    result = xrGetSystemProperties(instance, systemId, &systemProperties);
    if (XR_SUCCEEDED(result)) {
        details << ";system=" << systemProperties.systemName
                << ";vendor-id=" << systemProperties.vendorId
                << ";max-swapchain=" << systemProperties.graphicsProperties.maxSwapchainImageWidth
                << 'x' << systemProperties.graphicsProperties.maxSwapchainImageHeight
                << ";max-layers=" << systemProperties.graphicsProperties.maxLayerCount;
    } else {
        details << ";system-properties-result=" << resultName(instance, result);
    }

    uint32_t viewCount = 0;
    result = xrEnumerateViewConfigurationViews(
        instance, systemId, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &viewCount, nullptr);
    if (XR_SUCCEEDED(result) && viewCount > 0) {
        std::vector<XrViewConfigurationView> views(viewCount);
        for (auto &view : views) view.type = XR_TYPE_VIEW_CONFIGURATION_VIEW;
        result = xrEnumerateViewConfigurationViews(
            instance, systemId, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
            viewCount, &viewCount, views.data());
        if (XR_SUCCEEDED(result)) {
            details << ";stereo-views=" << viewCount;
            for (uint32_t i = 0; i < viewCount; ++i) {
                details << ";view" << i << '='
                        << views[i].recommendedImageRectWidth << 'x'
                        << views[i].recommendedImageRectHeight
                        << "@samples:" << views[i].recommendedSwapchainSampleCount;
            }
        } else {
            details << ";stereo-view-query-result=" << resultName(instance, result);
        }
    } else {
        details << ";stereo-view-enumeration-result=" << resultName(instance, result);
    }

    uint32_t blendCount = 0;
    result = xrEnumerateEnvironmentBlendModes(
        instance, systemId, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &blendCount, nullptr);
    if (XR_SUCCEEDED(result) && blendCount > 0) {
        std::vector<XrEnvironmentBlendMode> modes(blendCount);
        result = xrEnumerateEnvironmentBlendModes(
            instance, systemId, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
            blendCount, &blendCount, modes.data());
        if (XR_SUCCEEDED(result)) {
            details << ";blend-modes=";
            for (uint32_t i = 0; i < blendCount; ++i) {
                if (i) details << ',';
                details << blendModeName(modes[i]);
            }
        } else {
            details << ";blend-mode-query-result=" << resultName(instance, result);
        }
    } else {
        details << ";blend-mode-enumeration-result=" << resultName(instance, result);
    }

    appendDiagnostic("status=available scope=runtime-system;" + details.str().substr(std::string("available:").size()));
    xrDestroyInstance(instance);
    return details.str();
}

} // namespace

extern "C" JNIEXPORT jstring JNICALL
Java_com_nuvio_app_features_player_desktop_OpenXrRuntimeProbe_nativeRuntimeStatus(JNIEnv *env, jclass) {
    const std::string status = runtimeStatus();
    return env->NewStringUTF(status.c_str());
}
