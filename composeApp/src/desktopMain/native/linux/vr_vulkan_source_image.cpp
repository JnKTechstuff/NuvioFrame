#include "vr_vulkan_source_image.h"

#include <string>

namespace nuvio {
namespace {

bool fail(std::string *error, const std::string &message) {
    if (error) *error = message;
    return false;
}

std::string vkError(const char *operation, VkResult result) {
    return std::string(operation) + " VkResult=" + std::to_string(static_cast<int>(result));
}

} // namespace

VrVulkanSourceImage::~VrVulkanSourceImage() {
    destroy();
}

bool VrVulkanSourceImage::create(VkPhysicalDevice physicalDevice, VkDevice device,
                                 uint32_t width, uint32_t height, std::string *error) {
    destroy();
    if (physicalDevice == VK_NULL_HANDLE || device == VK_NULL_HANDLE || width == 0 || height == 0) {
        return fail(error, "Vulkan source image requires a device and nonzero dimensions");
    }
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(physicalDevice, &properties);
    if (width > properties.limits.maxImageDimension2D ||
        height > properties.limits.maxImageDimension2D ||
        uint64_t(width) * uint64_t(height) > 16ull * 1024ull * 1024ull) {
        return fail(error, "Vulkan source image dimensions exceed the renderer allocation limit");
    }

    device_ = device;
    format_ = VK_FORMAT_R8G8B8A8_UNORM;
    VkFormatProperties formatProperties{};
    vkGetPhysicalDeviceFormatProperties(physicalDevice, format_, &formatProperties);
    const VkFormatFeatureFlags supported = formatProperties.optimalTilingFeatures;
    const VkFormatFeatureFlags required = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
                                          VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    if ((supported & required) != required) {
        destroy();
        return fail(error, "Vulkan device cannot render and sample RGBA8 optimal images");
    }
    // mpv/libplacebo clears this target before drawing. Its Vulkan wrapper
    // requires blit_dst, which is inferred from TRANSFER_DST on the image.
    usage_ = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
             VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (supported & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) usage_ |= VK_IMAGE_USAGE_STORAGE_BIT;

    VkImageCreateInfo imageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = format_;
    imageInfo.extent = {width, height, 1};
    imageInfo.mipLevels = 1;
    imageInfo.arrayLayers = 1;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = usage_;
    imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkResult result = vkCreateImage(device_, &imageInfo, nullptr, &image_);
    if (result != VK_SUCCESS) {
        destroy();
        return fail(error, vkError("vkCreateImage(VR source)", result));
    }

    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(device_, image_, &requirements);
    VkPhysicalDeviceMemoryProperties memoryProperties{};
    vkGetPhysicalDeviceMemoryProperties(physicalDevice, &memoryProperties);
    uint32_t memoryType = memoryProperties.memoryTypeCount;
    for (uint32_t index = 0; index < memoryProperties.memoryTypeCount; ++index) {
        if (!(requirements.memoryTypeBits & (1u << index))) continue;
        memoryType = index;
        if (memoryProperties.memoryTypes[index].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) break;
    }
    if (memoryType == memoryProperties.memoryTypeCount) {
        destroy();
        return fail(error, "Vulkan device has no compatible memory type for the VR source image");
    }
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = memoryType;
    result = vkAllocateMemory(device_, &allocation, nullptr, &memory_);
    if (result != VK_SUCCESS) {
        destroy();
        return fail(error, vkError("vkAllocateMemory(VR source)", result));
    }
    result = vkBindImageMemory(device_, image_, memory_, 0);
    if (result != VK_SUCCESS) {
        destroy();
        return fail(error, vkError("vkBindImageMemory(VR source)", result));
    }

    VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    viewInfo.image = image_;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = format_;
    viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    viewInfo.subresourceRange.levelCount = 1;
    viewInfo.subresourceRange.layerCount = 1;
    result = vkCreateImageView(device_, &viewInfo, nullptr, &view_);
    if (result != VK_SUCCESS) {
        destroy();
        return fail(error, vkError("vkCreateImageView(VR source)", result));
    }
    width_ = width;
    height_ = height;
    return true;
}

void VrVulkanSourceImage::destroy() {
    if (device_ != VK_NULL_HANDLE) {
        if (view_ != VK_NULL_HANDLE) vkDestroyImageView(device_, view_, nullptr);
        if (image_ != VK_NULL_HANDLE) vkDestroyImage(device_, image_, nullptr);
        if (memory_ != VK_NULL_HANDLE) vkFreeMemory(device_, memory_, nullptr);
    }
    device_ = VK_NULL_HANDLE;
    image_ = VK_NULL_HANDLE;
    memory_ = VK_NULL_HANDLE;
    view_ = VK_NULL_HANDLE;
    format_ = VK_FORMAT_UNDEFINED;
    usage_ = 0;
    width_ = height_ = 0;
}

} // namespace nuvio
