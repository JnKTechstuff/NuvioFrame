#pragma once

#include "openxr_vulkan_context.h"

#include <cstdint>
#include <string>
#include <vector>

namespace nuvio {

// Runtime-owned Vulkan images for one OpenXR view or composition surface.
// Wait for in-flight GPU work before release/destroy; destroy this before its
// session and the shared Vulkan context.
class OpenXrVulkanSwapchain {
public:
    OpenXrVulkanSwapchain() = default;
    ~OpenXrVulkanSwapchain();
    OpenXrVulkanSwapchain(const OpenXrVulkanSwapchain &) = delete;
    OpenXrVulkanSwapchain &operator=(const OpenXrVulkanSwapchain &) = delete;

    bool create(XrInstance instance, XrSession session,
                uint32_t width, uint32_t height,
                int64_t format, uint32_t sampleCount, uint32_t faceCount,
                uint32_t arraySize, uint32_t mipCount, std::string *error,
                XrSwapchainUsageFlags extraUsage = 0);
    void destroy();
    bool acquire(uint32_t *index, std::string *error);
    // Before release, the caller must wait for every Vulkan submission that
    // reads/writes this image; OpenXR may consume it as soon as release returns.
    bool release(std::string *error);

    XrSwapchain handle() const { return swapchain_; }
    VkImage image(uint32_t index) const;
    VkFormat format() const { return format_; }
    VkImageUsageFlags imageUsage() const { return imageUsage_; }
    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }
    size_t imageCount() const { return images_.size(); }
    bool isAcquired() const { return acquired_; }

private:
    XrInstance xrInstance_ = XR_NULL_HANDLE;
    XrSwapchain swapchain_ = XR_NULL_HANDLE;
    VkFormat format_ = VK_FORMAT_UNDEFINED;
    VkImageUsageFlags imageUsage_ = 0;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t acquiredIndex_ = 0;
    bool acquired_ = false;
    std::vector<XrSwapchainImageVulkanKHR> images_;
};

} // namespace nuvio
