#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>
#include <string>

namespace nuvio {

// Stable app-owned image into which mpv renders decoded frames once. Immersive
// reprojection then samples this image for both eyes and subsequent XR frames.
class VrVulkanSourceImage {
public:
    VrVulkanSourceImage() = default;
    ~VrVulkanSourceImage();
    VrVulkanSourceImage(const VrVulkanSourceImage &) = delete;
    VrVulkanSourceImage &operator=(const VrVulkanSourceImage &) = delete;

    bool create(VkPhysicalDevice physicalDevice, VkDevice device,
                uint32_t width, uint32_t height, std::string *error);
    void destroy();

    VkImage image() const { return image_; }
    VkImageView view() const { return view_; }
    VkFormat format() const { return format_; }
    VkImageUsageFlags usage() const { return usage_; }
    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }

private:
    VkDevice device_ = VK_NULL_HANDLE;
    VkImage image_ = VK_NULL_HANDLE;
    VkDeviceMemory memory_ = VK_NULL_HANDLE;
    VkImageView view_ = VK_NULL_HANDLE;
    VkFormat format_ = VK_FORMAT_UNDEFINED;
    VkImageUsageFlags usage_ = 0;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
};

} // namespace nuvio
