#pragma once

#include "vr_dma_frame.h"

#include <vulkan/vulkan.h>

#include <array>
#include <memory>
#include <string>
#include <utility>

namespace nuvio {

// Imports a borrowed linear NV12 V4L2 buffer as two sampled Vulkan images.
// The caller must acquire ownership from the decoder queue family and
// release it before dropping this object or allowing V4L2 to reuse it.
class VrVulkanNv12 {
public:
    static std::unique_ptr<VrVulkanNv12> import(
        VkPhysicalDevice physicalDevice, VkDevice device,
        const VrDmaFrame &frame, std::string *error);
    ~VrVulkanNv12();

    VrVulkanNv12(const VrVulkanNv12 &) = delete;
    VrVulkanNv12 &operator=(const VrVulkanNv12 &) = delete;

    const std::array<VkImageView, 2> &views() const { return views_; }
    const std::array<VkImage, 2> &images() const { return images_; }
    const VrDmaFrame &frame() const { return frame_; }

private:
    VrVulkanNv12(VkDevice device, VrDmaFrame frame)
        : device_(device), frame_(std::move(frame)) {}
    bool importPlane(VkPhysicalDevice physicalDevice, uint32_t index,
                     std::string *error);

    VkDevice device_ = VK_NULL_HANDLE;
    VrDmaFrame frame_;
    std::array<VkImage, 2> images_{VK_NULL_HANDLE, VK_NULL_HANDLE};
    std::array<VkImageView, 2> views_{VK_NULL_HANDLE, VK_NULL_HANDLE};
    std::array<VkDeviceMemory, 2> memory_{VK_NULL_HANDLE, VK_NULL_HANDLE};
};

} // namespace nuvio
