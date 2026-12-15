#pragma once

#define XR_USE_GRAPHICS_API_VULKAN
#include <vulkan/vulkan.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <mpv/render_vk.h>

#include <mutex>
#include <string>
#include <vector>

namespace nuvio {

// Owns the runtime-compatible Vulkan instance/device shared by OpenXR and
// libmpv. Destroy the OpenXR session before destroying this context.
class OpenXrVulkanContext {
public:
    OpenXrVulkanContext() = default;
    ~OpenXrVulkanContext();
    OpenXrVulkanContext(const OpenXrVulkanContext &) = delete;
    OpenXrVulkanContext &operator=(const OpenXrVulkanContext &) = delete;

    bool create(XrInstance xrInstance, XrSystemId systemId, std::string *error);
    void destroy();
    void populateMpvParams(mpv_vulkan_init_params *params);
    XrGraphicsBindingVulkan2KHR graphicsBinding() const;
    std::mutex &queueMutex() { return queueMutex_; }

    VkInstance instance() const { return instance_; }
    VkPhysicalDevice physicalDevice() const { return physicalDevice_; }
    VkDevice device() const { return device_; }
    VkQueue queue() const { return queue_; }
    uint32_t queueFamilyIndex() const { return queueFamilyIndex_; }
    uint32_t computeQueueFamilyIndex() const { return computeQueueFamilyIndex_; }
    uint32_t transferQueueFamilyIndex() const { return transferQueueFamilyIndex_; }
    uint32_t apiVersion() const { return apiVersion_; }
    uint32_t queueIndex() const { return 0; }
    const std::string &deviceName() const { return deviceName_; }
    const std::string &diagnosticSummary() const { return diagnosticSummary_; }
    const std::vector<std::string> &enabledExtensions() const { return enabledDeviceExtensions_; }

private:
    static void lockQueue(void *context, uint32_t family, uint32_t index);
    static void unlockQueue(void *context, uint32_t family, uint32_t index);

    XrInstance xrInstance_ = XR_NULL_HANDLE;
    XrSystemId systemId_ = XR_NULL_SYSTEM_ID;
    VkInstance instance_ = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    uint32_t queueFamilyIndex_ = UINT32_MAX;
    uint32_t computeQueueFamilyIndex_ = UINT32_MAX;
    uint32_t transferQueueFamilyIndex_ = UINT32_MAX;
    uint32_t apiVersion_ = VK_API_VERSION_1_0;
    // The same enabled feature chain is supplied to Vulkan and libplacebo.
    VkPhysicalDeviceFeatures2 enabledFeatures_{};
    VkPhysicalDeviceVulkan11Features enabledFeatures11_{};
    VkPhysicalDeviceVulkan12Features enabledFeatures12_{};
    std::string deviceName_;
    std::string diagnosticSummary_;
    std::vector<std::string> enabledDeviceExtensions_;
    std::vector<const char *> enabledDeviceExtensionPointers_;
    std::mutex queueMutex_;
};

} // namespace nuvio
