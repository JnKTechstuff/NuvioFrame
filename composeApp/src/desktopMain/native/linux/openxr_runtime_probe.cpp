#define XR_USE_GRAPHICS_API_OPENGL
#define XR_USE_GRAPHICS_API_VULKAN
#define XR_USE_PLATFORM_XLIB
#include <X11/Xlib.h>
#include <dlfcn.h>
#include <GL/gl.h>
#include <GL/glx.h>
#include <jni.h>
#include <vulkan/vulkan.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#ifndef XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME
#define XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME "XR_KHR_vulkan_enable2"
#endif

#include <chrono>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include <unistd.h>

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

void diagnoseRuntimeDiscovery();

std::string failure(XrInstance instance, const char *operation, XrResult result) {
    const std::string description = std::string(operation) + "=" + resultName(instance, result);
    appendDiagnostic("status=unavailable scope=runtime-system reason=" + description);
    diagnoseRuntimeDiscovery();
    if (instance != XR_NULL_HANDLE) xrDestroyInstance(instance);
    return "unavailable:" + description;
}

void diagnoseRuntimeDiscovery() {
    const char *configuredManifest = std::getenv("XR_RUNTIME_JSON");
    const bool manifestConfigured = configuredManifest && *configuredManifest;
    const bool manifestReadable = manifestConfigured && access(configuredManifest, R_OK) == 0;
    const char *steamVrClient = "/opt/steamvr/bin/linuxarm64/vrclient.so";
    const bool clientReadable = access(steamVrClient, R_OK) == 0;
    appendDiagnostic("event=RUNTIME_DISCOVERY manifest-configured=" +
        std::string(manifestConfigured ? "yes" : "no") +
        " manifest-readable=" + (manifestReadable ? "yes" : "no") +
        " steamvr-client-readable=" + (clientReadable ? "yes" : "no"));
    if (manifestReadable && clientReadable) {
        void *client = dlopen(steamVrClient, RTLD_LAZY | RTLD_LOCAL);
        if (client) {
            dlclose(client);
            appendDiagnostic("event=RUNTIME_LIBRARY_LOAD result=success");
        } else {
            const char *reason = dlerror();
            appendDiagnostic("event=RUNTIME_LIBRARY_LOAD result=failed reason=" +
                std::string(reason ? reason : "unknown"));
        }
    }
}

const char *blendModeName(XrEnvironmentBlendMode mode) {
    switch (mode) {
        case XR_ENVIRONMENT_BLEND_MODE_OPAQUE: return "opaque";
        case XR_ENVIRONMENT_BLEND_MODE_ADDITIVE: return "additive";
        case XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND: return "alpha-blend";
        default: return "unknown";
    }
}


std::string sessionProbe(XrInstance instance, XrSystemId systemId) {
    PFN_xrGetVulkanGraphicsRequirements2KHR getRequirements = nullptr;
    PFN_xrCreateVulkanInstanceKHR createVulkanInstance = nullptr;
    PFN_xrGetVulkanGraphicsDevice2KHR getVulkanGraphicsDevice = nullptr;
    PFN_xrCreateVulkanDeviceKHR createVulkanDevice = nullptr;

    auto getFunction = [&](const char *name, PFN_xrVoidFunction *target) {
        return xrGetInstanceProcAddr(instance, name, target);
    };
    XrResult result = getFunction(
        "xrGetVulkanGraphicsRequirements2KHR",
        reinterpret_cast<PFN_xrVoidFunction *>(&getRequirements));
    if (XR_FAILED(result) || getRequirements == nullptr) {
        return "unavailable:get-vulkan-requirements-function";
    }
    result = getFunction(
        "xrCreateVulkanInstanceKHR",
        reinterpret_cast<PFN_xrVoidFunction *>(&createVulkanInstance));
    if (XR_FAILED(result) || createVulkanInstance == nullptr) {
        return "unavailable:create-vulkan-instance-function";
    }
    result = getFunction(
        "xrGetVulkanGraphicsDevice2KHR",
        reinterpret_cast<PFN_xrVoidFunction *>(&getVulkanGraphicsDevice));
    if (XR_FAILED(result) || getVulkanGraphicsDevice == nullptr) {
        return "unavailable:get-vulkan-device-function";
    }
    result = getFunction(
        "xrCreateVulkanDeviceKHR",
        reinterpret_cast<PFN_xrVoidFunction *>(&createVulkanDevice));
    if (XR_FAILED(result) || createVulkanDevice == nullptr) {
        return "unavailable:create-vulkan-device-function";
    }

    XrGraphicsRequirementsVulkan2KHR requirements{
        XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN2_KHR};
    result = getRequirements(instance, systemId, &requirements);
    if (XR_FAILED(result)) {
        return "unavailable:vulkan-requirements=" + resultName(instance, result);
    }

    VkApplicationInfo applicationInfo{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    applicationInfo.pApplicationName = "NuvioFrame OpenXR Session Probe";
    applicationInfo.applicationVersion = 1;
    applicationInfo.pEngineName = "NuvioFrame";
    applicationInfo.engineVersion = 1;
    // DRM modifier image import requires Vulkan 1.2 or explicit dependency
    // extensions. Ask the runtime for 1.2 when its supported range permits it.
    const XrVersion chosenXrVersion = std::clamp<XrVersion>(
        XR_MAKE_VERSION(1, 2, 0), requirements.minApiVersionSupported,
        requirements.maxApiVersionSupported);
    applicationInfo.apiVersion = VK_MAKE_API_VERSION(
        0, XR_VERSION_MAJOR(chosenXrVersion), XR_VERSION_MINOR(chosenXrVersion), 0);

    VkInstanceCreateInfo vulkanInstanceInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    vulkanInstanceInfo.pApplicationInfo = &applicationInfo;
    vulkanInstanceInfo.enabledExtensionCount = 0;
    vulkanInstanceInfo.ppEnabledExtensionNames = nullptr;

    XrVulkanInstanceCreateInfoKHR xrVulkanInstanceInfo{
        XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR};
    xrVulkanInstanceInfo.systemId = systemId;
    xrVulkanInstanceInfo.pfnGetInstanceProcAddr = vkGetInstanceProcAddr;
    xrVulkanInstanceInfo.vulkanCreateInfo = &vulkanInstanceInfo;
    xrVulkanInstanceInfo.vulkanAllocator = nullptr;

    VkInstance vulkanInstance = VK_NULL_HANDLE;
    VkResult vulkanResult = VK_SUCCESS;
    result = createVulkanInstance(
        instance, &xrVulkanInstanceInfo, &vulkanInstance, &vulkanResult);
    if (XR_FAILED(result) || vulkanResult != VK_SUCCESS || vulkanInstance == VK_NULL_HANDLE) {
        return "unavailable:create-vulkan-instance=" + resultName(instance, result) +
               ";vk-result=" + std::to_string(static_cast<int>(vulkanResult));
    }

    XrVulkanGraphicsDeviceGetInfoKHR deviceInfo{
        XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR};
    deviceInfo.systemId = systemId;
    deviceInfo.vulkanInstance = vulkanInstance;
    VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
    result = getVulkanGraphicsDevice(instance, &deviceInfo, &physicalDevice);
    if (XR_FAILED(result) || physicalDevice == VK_NULL_HANDLE) {
        vkDestroyInstance(vulkanInstance, nullptr);
        return "unavailable:get-vulkan-graphics-device=" + resultName(instance, result);
    }

    uint32_t deviceExtensionCount = 0;
    VkResult vkResult = vkEnumerateDeviceExtensionProperties(
        physicalDevice, nullptr, &deviceExtensionCount, nullptr);
    if (vkResult != VK_SUCCESS) {
        vkDestroyInstance(vulkanInstance, nullptr);
        return "unavailable:device-extension-count=" + std::to_string(static_cast<int>(vkResult));
    }
    std::vector<VkExtensionProperties> deviceExtensions(deviceExtensionCount);
    vkResult = vkEnumerateDeviceExtensionProperties(
        physicalDevice, nullptr, &deviceExtensionCount, deviceExtensions.data());
    if (vkResult != VK_SUCCESS) {
        vkDestroyInstance(vulkanInstance, nullptr);
        return "unavailable:device-extension-list=" + std::to_string(static_cast<int>(vkResult));
    }
    const auto hasDeviceExtension = [&deviceExtensions](const char *name) {
        return std::any_of(deviceExtensions.begin(), deviceExtensions.end(), [name](const auto &item) {
            return std::strcmp(item.extensionName, name) == 0;
        });
    };
    VkPhysicalDeviceProperties deviceProperties{};
    vkGetPhysicalDeviceProperties(physicalDevice, &deviceProperties);
    const std::string dmaBufCapabilities =
        ";gpu=" + std::string(deviceProperties.deviceName) +
        ";requested-vulkan-api=" + std::to_string(VK_VERSION_MAJOR(applicationInfo.apiVersion)) + "." +
            std::to_string(VK_VERSION_MINOR(applicationInfo.apiVersion)) +
        ";vulkan-api=" + std::to_string(VK_VERSION_MAJOR(deviceProperties.apiVersion)) + "." +
            std::to_string(VK_VERSION_MINOR(deviceProperties.apiVersion)) +
        ";dma-buf=" + (hasDeviceExtension(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME) ? "yes" : "no") +
        ";external-memory-fd=" + (hasDeviceExtension(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) ? "yes" : "no") +
        ";drm-format-modifier=" + (hasDeviceExtension(VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME) ? "yes" : "no") +
        ";image-format-list=" + (hasDeviceExtension(VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME) ? "yes" : "no") +
        ";queue-family-foreign=" + (hasDeviceExtension(VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME) ? "yes" : "no") +
        ";sampler-ycbcr=" + (hasDeviceExtension(VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME) ? "yes" : "no") +
        ";timeline-semaphore=" + (hasDeviceExtension(VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME) ? "yes" : "no");

    uint32_t queueFamilyCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &queueFamilyCount, nullptr);
    std::vector<VkQueueFamilyProperties> queueFamilies(queueFamilyCount);
    vkGetPhysicalDeviceQueueFamilyProperties(
        physicalDevice, &queueFamilyCount, queueFamilies.data());
    uint32_t queueFamilyIndex = UINT32_MAX;
    for (uint32_t i = 0; i < queueFamilyCount; ++i) {
        if ((queueFamilies[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0 &&
            queueFamilies[i].queueCount > 0) {
            queueFamilyIndex = i;
            break;
        }
    }
    if (queueFamilyIndex == UINT32_MAX) {
        vkDestroyInstance(vulkanInstance, nullptr);
        return "unavailable:no-vulkan-graphics-queue";
    }

    const float queuePriority = 1.0f;
    VkDeviceQueueCreateInfo queueInfo{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    queueInfo.queueFamilyIndex = queueFamilyIndex;
    queueInfo.queueCount = 1;
    queueInfo.pQueuePriorities = &queuePriority;
    VkPhysicalDeviceFeatures features{};
    VkDeviceCreateInfo deviceCreateInfo{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    deviceCreateInfo.queueCreateInfoCount = 1;
    deviceCreateInfo.pQueueCreateInfos = &queueInfo;
    deviceCreateInfo.pEnabledFeatures = &features;
    const uint32_t usableApiVersion = std::min(applicationInfo.apiVersion,
                                               deviceProperties.apiVersion);
    const bool supportsCore11 = usableApiVersion >= VK_API_VERSION_1_1;
    const bool needsImageFormatList = usableApiVersion < VK_API_VERSION_1_2;
    const bool canImportDmaBuf =
        supportsCore11 &&
        hasDeviceExtension(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME) &&
        hasDeviceExtension(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) &&
        hasDeviceExtension(VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME) &&
        (!needsImageFormatList || hasDeviceExtension(VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME));
    std::string nv12PlaneSupport = ";linear-nv12-planes=unavailable";
    if (canImportDmaBuf) {
        bool supportsBoth = true;
        for (VkFormat format : {VK_FORMAT_R8_UNORM, VK_FORMAT_R8G8_UNORM}) {
            VkPhysicalDeviceImageDrmFormatModifierInfoEXT modifier{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT};
            modifier.drmFormatModifier = 0; // DRM_FORMAT_MOD_LINEAR
            modifier.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            VkPhysicalDeviceExternalImageFormatInfo external{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO};
            external.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
            modifier.pNext = &external;
            VkPhysicalDeviceImageFormatInfo2 query{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2};
            query.pNext = &modifier;
            query.format = format;
            query.type = VK_IMAGE_TYPE_2D;
            query.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
            query.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
            VkExternalImageFormatProperties externalProperties{
                VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
            VkImageFormatProperties2 properties{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
            properties.pNext = &externalProperties;
            supportsBoth &= vkGetPhysicalDeviceImageFormatProperties2(
                physicalDevice, &query, &properties) == VK_SUCCESS &&
                (externalProperties.externalMemoryProperties.externalMemoryFeatures &
                 VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) != 0;
        }
        nv12PlaneSupport = std::string(";linear-nv12-planes=") +
            (supportsBoth ? "importable" : "unsupported");
    }
    std::vector<const char *> enabledDeviceExtensions;
    if (canImportDmaBuf) {
        enabledDeviceExtensions.push_back(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
        enabledDeviceExtensions.push_back(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
        enabledDeviceExtensions.push_back(VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
        if (needsImageFormatList) {
            enabledDeviceExtensions.push_back(VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME);
        }
    }
    if (hasDeviceExtension(VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME)) {
        enabledDeviceExtensions.push_back(VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME);
    }
    if (hasDeviceExtension(VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME)) {
        enabledDeviceExtensions.push_back(VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME);
    }
    deviceCreateInfo.enabledExtensionCount = static_cast<uint32_t>(enabledDeviceExtensions.size());
    deviceCreateInfo.ppEnabledExtensionNames = enabledDeviceExtensions.data();

    XrVulkanDeviceCreateInfoKHR xrVulkanDeviceInfo{
        XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR};
    xrVulkanDeviceInfo.systemId = systemId;
    xrVulkanDeviceInfo.pfnGetInstanceProcAddr = vkGetInstanceProcAddr;
    xrVulkanDeviceInfo.vulkanPhysicalDevice = physicalDevice;
    xrVulkanDeviceInfo.vulkanCreateInfo = &deviceCreateInfo;
    xrVulkanDeviceInfo.vulkanAllocator = nullptr;

    VkDevice vulkanDevice = VK_NULL_HANDLE;
    vulkanResult = VK_SUCCESS;
    result = createVulkanDevice(
        instance, &xrVulkanDeviceInfo, &vulkanDevice, &vulkanResult);
    if (XR_FAILED(result) || vulkanResult != VK_SUCCESS || vulkanDevice == VK_NULL_HANDLE) {
        vkDestroyInstance(vulkanInstance, nullptr);
        return "unavailable:create-vulkan-device=" + resultName(instance, result) +
               ";vk-result=" + std::to_string(static_cast<int>(vulkanResult));
    }

    XrGraphicsBindingVulkan2KHR binding{XR_TYPE_GRAPHICS_BINDING_VULKAN2_KHR};
    binding.instance = vulkanInstance;
    binding.physicalDevice = physicalDevice;
    binding.device = vulkanDevice;
    binding.queueFamilyIndex = queueFamilyIndex;
    binding.queueIndex = 0;

    XrSessionCreateInfo sessionInfo{XR_TYPE_SESSION_CREATE_INFO};
    sessionInfo.next = &binding;
    sessionInfo.systemId = systemId;
    XrSession session = XR_NULL_HANDLE;
    result = xrCreateSession(instance, &sessionInfo, &session);
    if (XR_FAILED(result)) {
        vkDestroyDevice(vulkanDevice, nullptr);
        vkDestroyInstance(vulkanInstance, nullptr);
        return "unavailable:create-session=" + resultName(instance, result);
    }

    xrDestroySession(session);
    vkDestroyDevice(vulkanDevice, nullptr);
    vkDestroyInstance(vulkanInstance, nullptr);
    return "available" + dmaBufCapabilities + nv12PlaneSupport +
        ";dma-buf-extensions-enabled=" + (canImportDmaBuf ? "yes" : "no");
}

std::string openGlRequirements(XrInstance instance, XrSystemId systemId) {
    PFN_xrGetOpenGLGraphicsRequirementsKHR getRequirements = nullptr;
    XrResult result = xrGetInstanceProcAddr(
        instance,
        "xrGetOpenGLGraphicsRequirementsKHR",
        reinterpret_cast<PFN_xrVoidFunction *>(&getRequirements));
    if (XR_FAILED(result) || getRequirements == nullptr) {
        return "unavailable:requirements-function=" + resultName(instance, result);
    }

    XrGraphicsRequirementsOpenGLKHR requirements{
        XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_KHR};
    result = getRequirements(instance, systemId, &requirements);
    if (XR_FAILED(result)) {
        return "unavailable:requirements=" + resultName(instance, result);
    }

    return "available:min=" +
        std::to_string(XR_VERSION_MAJOR(requirements.minApiVersionSupported)) + "." +
        std::to_string(XR_VERSION_MINOR(requirements.minApiVersionSupported)) +
        ";max=" +
        std::to_string(XR_VERSION_MAJOR(requirements.maxApiVersionSupported)) + "." +
        std::to_string(XR_VERSION_MINOR(requirements.maxApiVersionSupported));
}

std::string openGlSessionProbe(XrInstance instance, XrSystemId systemId) {
    Display *display = XOpenDisplay(nullptr);
    if (display == nullptr) return "unavailable:xopen-display";

    int framebufferAttributes[] = {
        GLX_X_RENDERABLE, True,
        GLX_DRAWABLE_TYPE, GLX_PBUFFER_BIT | GLX_WINDOW_BIT,
        GLX_RENDER_TYPE, GLX_RGBA_BIT,
        GLX_RED_SIZE, 8,
        GLX_GREEN_SIZE, 8,
        GLX_BLUE_SIZE, 8,
        GLX_ALPHA_SIZE, 8,
        None,
    };
    int configCount = 0;
    GLXFBConfig *configs = glXChooseFBConfig(
        display, DefaultScreen(display), framebufferAttributes, &configCount);
    if (configs == nullptr || configCount == 0) {
        if (configs != nullptr) XFree(configs);
        XCloseDisplay(display);
        return "unavailable:glx-framebuffer-config";
    }

    const GLXFBConfig config = configs[0];
    int drawableAttributes[] = {GLX_PBUFFER_WIDTH, 16, GLX_PBUFFER_HEIGHT, 16, None};
    const GLXPbuffer drawable = glXCreatePbuffer(display, config, drawableAttributes);
    if (drawable == 0) {
        XFree(configs);
        XCloseDisplay(display);
        return "unavailable:glx-pbuffer";
    }

    GLXContext context = glXCreateNewContext(display, config, GLX_RGBA_TYPE, nullptr, True);
    if (context == nullptr) {
        glXDestroyPbuffer(display, drawable);
        XFree(configs);
        XCloseDisplay(display);
        return "unavailable:glx-context";
    }
    if (!glXMakeContextCurrent(display, drawable, drawable, context)) {
        glXDestroyContext(display, context);
        glXDestroyPbuffer(display, drawable);
        XFree(configs);
        XCloseDisplay(display);
        return "unavailable:glx-make-current";
    }

    XrGraphicsBindingOpenGLXlibKHR binding{
        XR_TYPE_GRAPHICS_BINDING_OPENGL_XLIB_KHR};
    int visualId = 0;
    glXGetFBConfigAttrib(display, config, GLX_VISUAL_ID, &visualId);
    binding.xDisplay = display;
    binding.visualid = static_cast<uint32_t>(visualId);
    binding.glxFBConfig = config;
    binding.glxDrawable = drawable;
    binding.glxContext = context;

    XrSessionCreateInfo sessionInfo{XR_TYPE_SESSION_CREATE_INFO};
    sessionInfo.next = &binding;
    sessionInfo.systemId = systemId;
    XrSession session = XR_NULL_HANDLE;
    const XrResult result = xrCreateSession(instance, &sessionInfo, &session);
    const std::string status = XR_SUCCEEDED(result)
        ? "available"
        : "unavailable:create-session=" + resultName(instance, result);
    if (session != XR_NULL_HANDLE) xrDestroySession(session);
    glXMakeContextCurrent(display, None, None, nullptr);
    glXDestroyContext(display, context);
    glXDestroyPbuffer(display, drawable);
    XFree(configs);
    XCloseDisplay(display);
    return status;
}

std::string runtimeStatus() {
    uint32_t extensionCount = 0;
    XrResult result = xrEnumerateInstanceExtensionProperties(nullptr, 0, &extensionCount, nullptr);
    if (XR_FAILED(result)) {
        return failure(XR_NULL_HANDLE, "enumerate-extensions", result);
    }

    std::vector<XrExtensionProperties> extensions(extensionCount);
    for (auto &extension : extensions) extension.type = XR_TYPE_EXTENSION_PROPERTIES;
    result = xrEnumerateInstanceExtensionProperties(nullptr, extensionCount, &extensionCount, extensions.data());
    if (XR_FAILED(result)) return failure(XR_NULL_HANDLE, "read-extensions", result);

    std::ostringstream extensionList;
    bool firstExtension = true;
    bool hasVulkanEnable2 = false;
    bool hasOpenGlEnable = false;
    for (const auto &extension : extensions) {
        if (!firstExtension) extensionList << ',';
        firstExtension = false;
        extensionList << extension.extensionName << ':' << extension.extensionVersion;
        hasVulkanEnable2 |= std::strcmp(extension.extensionName, XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME) == 0;
        hasOpenGlEnable |= std::strcmp(extension.extensionName, XR_KHR_OPENGL_ENABLE_EXTENSION_NAME) == 0;
    }

    XrInstance instance = XR_NULL_HANDLE;
    XrInstanceCreateInfo createInfo{XR_TYPE_INSTANCE_CREATE_INFO};
    std::strncpy(createInfo.applicationInfo.applicationName, "Nuvio", XR_MAX_APPLICATION_NAME_SIZE - 1);
    createInfo.applicationInfo.applicationVersion = 1;
    std::strncpy(createInfo.applicationInfo.engineName, "Nuvio Native Linux", XR_MAX_ENGINE_NAME_SIZE - 1);
    createInfo.applicationInfo.engineVersion = 1;
    // Steam Frame's SteamVR runtime currently negotiates OpenXR 1.0.
    createInfo.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);

    std::vector<const char *> enabledExtensions;
    if (hasVulkanEnable2) enabledExtensions.push_back(XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME);
    if (hasOpenGlEnable) enabledExtensions.push_back(XR_KHR_OPENGL_ENABLE_EXTENSION_NAME);
    createInfo.enabledExtensionCount = static_cast<uint32_t>(enabledExtensions.size());
    createInfo.enabledExtensionNames = enabledExtensions.data();

    result = xrCreateInstance(&createInfo, &instance);
    if (XR_FAILED(result)) {
        return failure(XR_NULL_HANDLE, "create-instance", result);
    }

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
    details << ";opengl-enable=" << (hasOpenGlEnable ? "supported" : "unavailable");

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
    if (hasOpenGlEnable) {
        details << ";opengl-requirements=" << openGlRequirements(instance, systemId);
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

    if (std::getenv("NUVIO_OPENXR_SESSION_PROBE") != nullptr && hasVulkanEnable2) {
        details << ";session-probe=" << sessionProbe(instance, systemId);
    } else {
        details << ";session-probe=disabled";
    }
    if (std::getenv("NUVIO_OPENXR_SESSION_PROBE") != nullptr && hasOpenGlEnable) {
        details << ";opengl-session-probe=" << openGlSessionProbe(instance, systemId);
    } else {
        details << ";opengl-session-probe=disabled";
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
