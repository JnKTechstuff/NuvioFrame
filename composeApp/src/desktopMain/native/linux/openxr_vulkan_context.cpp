#define XR_USE_GRAPHICS_API_VULKAN
#include "openxr_vulkan_context.h"

#include <algorithm>
#include <sstream>
#include <unordered_set>

namespace nuvio {
namespace {

std::string xrErrorName(XrInstance instance, XrResult result) {
    char buffer[XR_MAX_RESULT_STRING_SIZE]{};
    if (instance != XR_NULL_HANDLE && XR_SUCCEEDED(xrResultToString(instance, result, buffer))) {
        return buffer;
    }
    return std::to_string(static_cast<int>(result));
}

XrVersion fromVulkanVersion(uint32_t version) {
    return XR_MAKE_VERSION(VK_VERSION_MAJOR(version), VK_VERSION_MINOR(version), 0);
}

XrVersion majorMinorVersion(XrVersion version) {
    return XR_MAKE_VERSION(XR_VERSION_MAJOR(version), XR_VERSION_MINOR(version), 0);
}

uint32_t toVulkanVersion(XrVersion version) {
    return VK_MAKE_API_VERSION(0, XR_VERSION_MAJOR(version), XR_VERSION_MINOR(version), 0);
}

bool hasExtension(const std::unordered_set<std::string> &available, const char *name) {
    return available.find(name) != available.end();
}

} // namespace

OpenXrVulkanContext::~OpenXrVulkanContext() {
    destroy();
}

bool OpenXrVulkanContext::create(XrInstance xrInstance, XrSystemId systemId, std::string *error) {
    destroy();
    xrInstance_ = xrInstance;
    systemId_ = systemId;

    PFN_xrGetVulkanGraphicsRequirements2KHR getRequirements = nullptr;
    PFN_xrCreateVulkanInstanceKHR createVulkanInstance = nullptr;
    PFN_xrGetVulkanGraphicsDevice2KHR getGraphicsDevice = nullptr;
    PFN_xrCreateVulkanDeviceKHR createVulkanDevice = nullptr;
    auto getFunction = [xrInstance](const char *name, PFN_xrVoidFunction *function) {
        return xrGetInstanceProcAddr(xrInstance, name, function);
    };
    const struct {
        const char *name;
        PFN_xrVoidFunction *target;
    } functions[] = {
        {"xrGetVulkanGraphicsRequirements2KHR", reinterpret_cast<PFN_xrVoidFunction *>(&getRequirements)},
        {"xrCreateVulkanInstanceKHR", reinterpret_cast<PFN_xrVoidFunction *>(&createVulkanInstance)},
        {"xrGetVulkanGraphicsDevice2KHR", reinterpret_cast<PFN_xrVoidFunction *>(&getGraphicsDevice)},
        {"xrCreateVulkanDeviceKHR", reinterpret_cast<PFN_xrVoidFunction *>(&createVulkanDevice)},
    };
    for (const auto &function : functions) {
        const XrResult result = getFunction(function.name, function.target);
        if (XR_FAILED(result) || *function.target == nullptr) {
            if (error) *error = std::string("OpenXR Vulkan function unavailable: ") + function.name;
            destroy();
            return false;
        }
    }

    XrGraphicsRequirementsVulkan2KHR requirements{XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN2_KHR};
    XrResult xrResult = getRequirements(xrInstance_, systemId_, &requirements);
    if (XR_FAILED(xrResult)) {
        if (error) *error = "query OpenXR Vulkan requirements: " + xrErrorName(xrInstance_, xrResult);
        destroy();
        return false;
    }

    uint32_t loaderVersion = VK_API_VERSION_1_0;
    auto enumerateVersion = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
        vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceVersion"));
    if (enumerateVersion) enumerateVersion(&loaderVersion);
    const XrVersion loaderXrVersion = fromVulkanVersion(loaderVersion);
    const XrVersion minimumVersion = majorMinorVersion(requirements.minApiVersionSupported);
    const XrVersion maximumVersion = majorMinorVersion(requirements.maxApiVersionSupported);
    const XrVersion chosenVersion = std::min(maximumVersion, loaderXrVersion);
    if (chosenVersion < minimumVersion) {
        if (error) *error = "Vulkan loader version is below the OpenXR runtime minimum";
        destroy();
        return false;
    }

    VkApplicationInfo application{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    application.pApplicationName = "NuvioFrame";
    application.applicationVersion = 1;
    application.pEngineName = "NuvioFrame OpenXR";
    application.engineVersion = 1;
    application.apiVersion = toVulkanVersion(chosenVersion);
    apiVersion_ = application.apiVersion;
    VkInstanceCreateInfo instanceInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    instanceInfo.pApplicationInfo = &application;
    // Vulkan enable2 aggregates the runtime's requirements when it calls
    // vkCreateInstance. This application needs no additional instance ext.
    XrVulkanInstanceCreateInfoKHR xrInstanceInfo{XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR};
    xrInstanceInfo.systemId = systemId_;
    xrInstanceInfo.pfnGetInstanceProcAddr = vkGetInstanceProcAddr;
    xrInstanceInfo.vulkanCreateInfo = &instanceInfo;
    VkResult vkResult = VK_SUCCESS;
    xrResult = createVulkanInstance(xrInstance_, &xrInstanceInfo, &instance_, &vkResult);
    if (XR_FAILED(xrResult) || vkResult != VK_SUCCESS || instance_ == VK_NULL_HANDLE) {
        if (error) *error = "create OpenXR Vulkan instance: XR=" + xrErrorName(xrInstance_, xrResult) +
            " VkResult=" + std::to_string(static_cast<int>(vkResult));
        destroy();
        return false;
    }

    XrVulkanGraphicsDeviceGetInfoKHR deviceInfo{XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR};
    deviceInfo.systemId = systemId_;
    deviceInfo.vulkanInstance = instance_;
    xrResult = getGraphicsDevice(xrInstance_, &deviceInfo, &physicalDevice_);
    if (XR_FAILED(xrResult) || physicalDevice_ == VK_NULL_HANDLE) {
        if (error) *error = "select OpenXR Vulkan physical device: " + xrErrorName(xrInstance_, xrResult);
        destroy();
        return false;
    }

    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(physicalDevice_, &properties);
    if (apiVersion_ < VK_API_VERSION_1_2 || properties.apiVersion < VK_API_VERSION_1_2) {
        if (error) *error = "libplacebo requires Vulkan 1.2 for the shared device";
        destroy();
        return false;
    }
    VkPhysicalDeviceVulkan12Features supported12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceVulkan11Features supported11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    supported11.pNext = &supported12;
    VkPhysicalDeviceFeatures2 supported{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    supported.pNext = &supported11;
    vkGetPhysicalDeviceFeatures2(physicalDevice_, &supported);
    if (!supported12.hostQueryReset || !supported12.timelineSemaphore) {
        if (error) *error = std::string("libplacebo requires Vulkan features hostQueryReset=") +
            (supported12.hostQueryReset ? "yes" : "no") + " timelineSemaphore=" +
            (supported12.timelineSemaphore ? "yes" : "no");
        destroy();
        return false;
    }
    enabledFeatures_ = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    enabledFeatures11_ = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    enabledFeatures12_ = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    enabledFeatures_.pNext = &enabledFeatures11_;
    enabledFeatures11_.pNext = &enabledFeatures12_;
    // Enable the features recommended by libplacebo when the driver supports them.
    enabledFeatures_.features.shaderImageGatherExtended = supported.features.shaderImageGatherExtended;
    enabledFeatures_.features.shaderStorageImageReadWithoutFormat = supported.features.shaderStorageImageReadWithoutFormat;
    enabledFeatures_.features.shaderStorageImageWriteWithoutFormat = supported.features.shaderStorageImageWriteWithoutFormat;
    enabledFeatures_.features.fragmentStoresAndAtomics = supported.features.fragmentStoresAndAtomics;
    enabledFeatures_.features.vertexPipelineStoresAndAtomics = supported.features.vertexPipelineStoresAndAtomics;
    enabledFeatures_.features.shaderInt64 = supported.features.shaderInt64;
    enabledFeatures11_.samplerYcbcrConversion = supported11.samplerYcbcrConversion;
    enabledFeatures11_.storagePushConstant16 = supported11.storagePushConstant16;
    enabledFeatures12_.hostQueryReset = VK_TRUE;
    enabledFeatures12_.timelineSemaphore = VK_TRUE;
    enabledFeatures12_.bufferDeviceAddress = supported12.bufferDeviceAddress;
    enabledFeatures12_.storagePushConstant8 = supported12.storagePushConstant8;
    enabledFeatures12_.shaderInt8 = supported12.shaderInt8;
    enabledFeatures12_.shaderFloat16 = supported12.shaderFloat16;
    enabledFeatures12_.shaderSharedInt64Atomics = supported12.shaderSharedInt64Atomics;
    enabledFeatures12_.storageBuffer8BitAccess = supported12.storageBuffer8BitAccess;
    enabledFeatures12_.uniformAndStorageBuffer8BitAccess = supported12.uniformAndStorageBuffer8BitAccess;
    enabledFeatures12_.vulkanMemoryModel = supported12.vulkanMemoryModel;
    enabledFeatures12_.vulkanMemoryModelDeviceScope = supported12.vulkanMemoryModelDeviceScope;
    uint32_t extensionCount = 0;
    vkResult = vkEnumerateDeviceExtensionProperties(
        physicalDevice_, nullptr, &extensionCount, nullptr);
    if (vkResult != VK_SUCCESS) {
        if (error) *error = "enumerate OpenXR Vulkan device extensions VkResult=" +
            std::to_string(static_cast<int>(vkResult));
        destroy();
        return false;
    }
    std::vector<VkExtensionProperties> extensionProperties(extensionCount);
    vkResult = vkEnumerateDeviceExtensionProperties(
        physicalDevice_, nullptr, &extensionCount, extensionProperties.data());
    if (vkResult != VK_SUCCESS) {
        if (error) *error = "read OpenXR Vulkan device extensions VkResult=" +
            std::to_string(static_cast<int>(vkResult));
        destroy();
        return false;
    }
    std::unordered_set<std::string> availableExtensions;
    availableExtensions.reserve(extensionProperties.size());
    for (const auto &extension : extensionProperties) {
        availableExtensions.emplace(extension.extensionName);
    }

    // Enable optional external-memory support only as a complete dependency
    // chain. This keeps unsupported extension names out of device creation.
    // Core promotion is usable only if both the physical device and the
    // instance API version selected within OpenXR's allowed range are 1.1+.
    const bool core11 = apiVersion_ >= VK_API_VERSION_1_1 &&
        properties.apiVersion >= VK_API_VERSION_1_1;
    const bool externalMemoryFd = hasExtension(
        availableExtensions, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
    const bool dmaBuf = hasExtension(
        availableExtensions, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
    const bool drmModifier = hasExtension(
        availableExtensions, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
    const bool foreignQueue = hasExtension(
        availableExtensions, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME);
    // The importer uses core 1.1 image/memory queries. A Vulkan 1.0 fallback
    // needs additional instance-extension negotiation, so keep it disabled
    // rather than create a device whose advertised extension set is unusable.
    const bool canImportDmaBuf = core11 && externalMemoryFd && dmaBuf && drmModifier;
    if (canImportDmaBuf) {
        enabledDeviceExtensions_.emplace_back(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
        enabledDeviceExtensions_.emplace_back(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
        enabledDeviceExtensions_.emplace_back(VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
        if (foreignQueue) {
            enabledDeviceExtensions_.emplace_back(VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME);
        }
    }

    uint32_t queueFamilyCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice_, &queueFamilyCount, nullptr);
    std::vector<VkQueueFamilyProperties> queueFamilies(queueFamilyCount);
    vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice_, &queueFamilyCount, queueFamilies.data());
    uint32_t anyComputeFamily = UINT32_MAX;
    for (uint32_t index = 0; index < queueFamilyCount; ++index) {
        if (!queueFamilies[index].queueCount) continue;
        const VkQueueFlags flags = queueFamilies[index].queueFlags;
        if (queueFamilyIndex_ == UINT32_MAX && (flags & VK_QUEUE_GRAPHICS_BIT)) queueFamilyIndex_ = index;
        if (anyComputeFamily == UINT32_MAX && (flags & VK_QUEUE_COMPUTE_BIT)) anyComputeFamily = index;
    }
    if (queueFamilyIndex_ == UINT32_MAX || anyComputeFamily == UINT32_MAX) {
        if (error) *error = "OpenXR Vulkan device lacks a graphics or compute queue";
        destroy();
        return false;
    }
    computeQueueFamilyIndex_ =
        (queueFamilies[queueFamilyIndex_].queueFlags & VK_QUEUE_COMPUTE_BIT)
            ? queueFamilyIndex_ : anyComputeFamily;
    // Graphics queues support transfer operations implicitly. Reuse that queue
    // to avoid ownership transfers and synchronization between queue families.
    transferQueueFamilyIndex_ = queueFamilyIndex_;

    const float priority = 1.0f;
    std::vector<uint32_t> queueFamiliesUsed{
        queueFamilyIndex_, computeQueueFamilyIndex_, transferQueueFamilyIndex_};
    std::sort(queueFamiliesUsed.begin(), queueFamiliesUsed.end());
    queueFamiliesUsed.erase(std::unique(queueFamiliesUsed.begin(), queueFamiliesUsed.end()), queueFamiliesUsed.end());
    std::vector<VkDeviceQueueCreateInfo> queueInfos;
    queueInfos.reserve(queueFamiliesUsed.size());
    for (const uint32_t family : queueFamiliesUsed) {
        VkDeviceQueueCreateInfo queueInfo{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        queueInfo.queueFamilyIndex = family;
        queueInfo.queueCount = 1;
        queueInfo.pQueuePriorities = &priority;
        queueInfos.push_back(queueInfo);
    }
    enabledDeviceExtensionPointers_.reserve(enabledDeviceExtensions_.size());
    for (const auto &extension : enabledDeviceExtensions_) {
        enabledDeviceExtensionPointers_.push_back(extension.c_str());
    }
    VkDeviceCreateInfo deviceCreateInfo{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    deviceCreateInfo.pNext = &enabledFeatures_;
    deviceCreateInfo.queueCreateInfoCount = static_cast<uint32_t>(queueInfos.size());
    deviceCreateInfo.pQueueCreateInfos = queueInfos.data();
    deviceCreateInfo.enabledExtensionCount =
        static_cast<uint32_t>(enabledDeviceExtensionPointers_.size());
    deviceCreateInfo.ppEnabledExtensionNames = enabledDeviceExtensionPointers_.data();
    XrVulkanDeviceCreateInfoKHR xrDeviceInfo{XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR};
    xrDeviceInfo.systemId = systemId_;
    xrDeviceInfo.pfnGetInstanceProcAddr = vkGetInstanceProcAddr;
    xrDeviceInfo.vulkanPhysicalDevice = physicalDevice_;
    xrDeviceInfo.vulkanCreateInfo = &deviceCreateInfo;
    vkResult = VK_SUCCESS;
    xrResult = createVulkanDevice(xrInstance_, &xrDeviceInfo, &device_, &vkResult);
    if (XR_FAILED(xrResult) || vkResult != VK_SUCCESS || device_ == VK_NULL_HANDLE) {
        if (error) *error = "create OpenXR Vulkan device: XR=" + xrErrorName(xrInstance_, xrResult) +
            " VkResult=" + std::to_string(static_cast<int>(vkResult));
        destroy();
        return false;
    }
    vkGetDeviceQueue(device_, queueFamilyIndex_, 0, &queue_);
    deviceName_ = properties.deviceName;
    if (queue_ == VK_NULL_HANDLE) {
        if (error) *error = "OpenXR Vulkan graphics queue creation returned a null queue";
        destroy();
        return false;
    }
    std::ostringstream summary;
    summary << "OpenXR Vulkan device=" << deviceName_
            << " api=" << VK_VERSION_MAJOR(apiVersion_) << '.' << VK_VERSION_MINOR(apiVersion_)
            << " queues(gfx/compute/transfer)=" << queueFamilyIndex_ << '/'
            << computeQueueFamilyIndex_ << '/' << transferQueueFamilyIndex_
            << " hostQueryReset=enabled timelineSemaphore=enabled"
            << " dma-buf-import=" << (canImportDmaBuf ? "available" : "unavailable");
    if (canImportDmaBuf) {
        summary << " foreign-queue=" << (foreignQueue ? "available" : "unavailable");
    }
    for (const auto &extension : enabledDeviceExtensions_) summary << " enabled=" << extension;
    diagnosticSummary_ = summary.str();
    return true;
}

void OpenXrVulkanContext::populateMpvParams(mpv_vulkan_init_params *params) {
    if (!params) return;
    *params = {};
    params->instance = instance_;
    params->phys_device = physicalDevice_;
    params->device = device_;
    params->get_proc_addr = vkGetInstanceProcAddr;
    // Keep mpv's capability view consistent with the shared VkDevice.
    params->extensions = enabledDeviceExtensionPointers_.data();
    params->num_extensions = static_cast<int>(enabledDeviceExtensionPointers_.size());
    params->features = &enabledFeatures_;
    params->queue_graphics = {queueFamilyIndex_, 1};
    params->queue_compute = {computeQueueFamilyIndex_, 1};
    params->queue_transfer = {transferQueueFamilyIndex_, 1};
    params->lock_queue = lockQueue;
    params->unlock_queue = unlockQueue;
    params->queue_ctx = this;
}

XrGraphicsBindingVulkan2KHR OpenXrVulkanContext::graphicsBinding() const {
    XrGraphicsBindingVulkan2KHR binding{XR_TYPE_GRAPHICS_BINDING_VULKAN2_KHR};
    binding.instance = instance_;
    binding.physicalDevice = physicalDevice_;
    binding.device = device_;
    binding.queueFamilyIndex = queueFamilyIndex_;
    binding.queueIndex = 0;
    return binding;
}

void OpenXrVulkanContext::lockQueue(void *context, uint32_t, uint32_t) {
    static_cast<OpenXrVulkanContext *>(context)->queueMutex_.lock();
}

void OpenXrVulkanContext::unlockQueue(void *context, uint32_t, uint32_t) {
    static_cast<OpenXrVulkanContext *>(context)->queueMutex_.unlock();
}

void OpenXrVulkanContext::destroy() {
    if (device_ != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(device_);
        vkDestroyDevice(device_, nullptr);
    }
    if (instance_ != VK_NULL_HANDLE) vkDestroyInstance(instance_, nullptr);
    device_ = VK_NULL_HANDLE;
    instance_ = VK_NULL_HANDLE;
    physicalDevice_ = VK_NULL_HANDLE;
    queue_ = VK_NULL_HANDLE;
    queueFamilyIndex_ = UINT32_MAX;
    computeQueueFamilyIndex_ = UINT32_MAX;
    transferQueueFamilyIndex_ = UINT32_MAX;
    apiVersion_ = VK_API_VERSION_1_0;
    deviceName_.clear();
    diagnosticSummary_.clear();
    enabledDeviceExtensions_.clear();
    enabledDeviceExtensionPointers_.clear();
    xrInstance_ = XR_NULL_HANDLE;
    systemId_ = XR_NULL_SYSTEM_ID;
}

} // namespace nuvio
