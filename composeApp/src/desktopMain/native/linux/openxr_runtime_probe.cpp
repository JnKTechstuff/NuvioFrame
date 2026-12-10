#include <jni.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <cstring>
#include <string>
#include <vector>

namespace {

std::string runtimeStatus() {
    XrInstance instance = XR_NULL_HANDLE;
    XrInstanceCreateInfo createInfo{XR_TYPE_INSTANCE_CREATE_INFO};
    std::strncpy(createInfo.applicationInfo.applicationName, "Nuvio", XR_MAX_APPLICATION_NAME_SIZE - 1);
    createInfo.applicationInfo.applicationVersion = 1;
    std::strncpy(createInfo.applicationInfo.engineName, "Nuvio Native Linux", XR_MAX_ENGINE_NAME_SIZE - 1);
    createInfo.applicationInfo.engineVersion = 1;
    createInfo.applicationInfo.apiVersion = XR_CURRENT_API_VERSION;

    XrResult result = xrCreateInstance(&createInfo, &instance);
    if (XR_FAILED(result)) {
        return "unavailable:" + std::to_string(static_cast<int>(result));
    }

    XrInstanceProperties properties{XR_TYPE_INSTANCE_PROPERTIES};
    result = xrGetInstanceProperties(instance, &properties);
    std::string status = XR_FAILED(result)
        ? "available"
        : "available:" + std::string(properties.runtimeName);
    xrDestroyInstance(instance);
    return status;
}

} // namespace

extern "C" JNIEXPORT jstring JNICALL
Java_com_nuvio_app_features_player_desktop_OpenXrRuntimeProbe_nativeRuntimeStatus(JNIEnv *env, jclass) {
    const std::string status = runtimeStatus();
    return env->NewStringUTF(status.c_str());
}
