#include "vr_vulkan_import.h"

#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <string>

namespace nuvio {
namespace {

constexpr uint32_t kDrmFormatNv12 = 0x3231564e; // DRM fourcc "NV12"
constexpr uint64_t kDrmModifierLinear = 0;

bool fail(std::string *error, const std::string &message) {
    if (error) *error = message;
    return false;
}

std::string vkError(const char *operation, VkResult result) {
    return std::string(operation) + " VkResult=" + std::to_string(static_cast<int>(result));
}

} // namespace

std::unique_ptr<VrVulkanNv12> VrVulkanNv12::import(
    VkPhysicalDevice physicalDevice, VkDevice device,
    const VrDmaFrame &frame, std::string *error) {
    if (physicalDevice == VK_NULL_HANDLE || device == VK_NULL_HANDLE || !frame.valid() ||
        frame.drmFourcc != kDrmFormatNv12 || frame.drmModifier != kDrmModifierLinear ||
        frame.planeCount != 2) {
        fail(error, "Vulkan DMA-BUF import requires a valid linear NV12 frame with two planes");
        return nullptr;
    }
    auto imported = std::unique_ptr<VrVulkanNv12>(new VrVulkanNv12(device, frame));
    if (!imported->importPlane(physicalDevice, 0, error) ||
        !imported->importPlane(physicalDevice, 1, error)) return nullptr;
    return imported;
}

bool VrVulkanNv12::importPlane(VkPhysicalDevice physicalDevice, uint32_t index,
                                std::string *error) {
    const auto &plane = frame_.planes[index];
    const VkFormat format = index == 0 ? VK_FORMAT_R8_UNORM : VK_FORMAT_R8G8_UNORM;
    const uint32_t width = index == 0 ? frame_.width : (frame_.width + 1) / 2;
    const uint32_t height = index == 0 ? frame_.height : (frame_.height + 1) / 2;

    VkPhysicalDeviceImageDrmFormatModifierInfoEXT modifierQuery{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT};
    modifierQuery.drmFormatModifier = kDrmModifierLinear;
    modifierQuery.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkPhysicalDeviceExternalImageFormatInfo externalQuery{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO};
    externalQuery.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    modifierQuery.pNext = &externalQuery;
    VkPhysicalDeviceImageFormatInfo2 formatQuery{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2};
    formatQuery.pNext = &modifierQuery;
    formatQuery.format = format;
    formatQuery.type = VK_IMAGE_TYPE_2D;
    formatQuery.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    formatQuery.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    VkExternalImageFormatProperties externalProperties{
        VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
    VkImageFormatProperties2 imageProperties{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
    imageProperties.pNext = &externalProperties;
    VkResult result = vkGetPhysicalDeviceImageFormatProperties2(
        physicalDevice, &formatQuery, &imageProperties);
    if (result != VK_SUCCESS ||
        !(externalProperties.externalMemoryProperties.externalMemoryFeatures &
          VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) ||
        width > imageProperties.imageFormatProperties.maxExtent.width ||
        height > imageProperties.imageFormatProperties.maxExtent.height) {
        return fail(error, "Vulkan GPU cannot sample this V4L2 DMA-BUF plane: " +
                           vkError("format query", result));
    }

    VkSubresourceLayout planeLayout{};
    planeLayout.offset = plane.offset;
    planeLayout.rowPitch = plane.stride;
    VkImageDrmFormatModifierExplicitCreateInfoEXT modifierInfo{
        VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT};
    modifierInfo.drmFormatModifier = kDrmModifierLinear;
    modifierInfo.drmFormatModifierPlaneCount = 1;
    modifierInfo.pPlaneLayouts = &planeLayout;
    VkExternalMemoryImageCreateInfo externalInfo{
        VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    externalInfo.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    modifierInfo.pNext = &externalInfo;
    VkImageCreateInfo imageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    imageInfo.pNext = &modifierInfo;
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = format;
    imageInfo.extent = {width, height, 1};
    imageInfo.mipLevels = 1;
    imageInfo.arrayLayers = 1;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    imageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    result = vkCreateImage(device_, &imageInfo, nullptr, &images_[index]);
    if (result != VK_SUCCESS) return fail(error, vkError("vkCreateImage", result));

    VkMemoryDedicatedRequirements dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
    VkMemoryRequirements2 requirements{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
    requirements.pNext = &dedicated;
    VkImageMemoryRequirementsInfo2 requirementsInfo{
        VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2};
    requirementsInfo.image = images_[index];
    vkGetImageMemoryRequirements2(device_, &requirementsInfo, &requirements);
    if (requirements.memoryRequirements.size > plane.allocationBytes) {
        return fail(error, "Vulkan image needs more memory than the V4L2 DMA-BUF provides");
    }

    auto getFdProperties = reinterpret_cast<PFN_vkGetMemoryFdPropertiesKHR>(
        vkGetDeviceProcAddr(device_, "vkGetMemoryFdPropertiesKHR"));
    if (!getFdProperties) return fail(error, "vkGetMemoryFdPropertiesKHR unavailable");
    VkMemoryFdPropertiesKHR fdProperties{VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
    result = getFdProperties(device_, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
                             plane.fd, &fdProperties);
    if (result != VK_SUCCESS) return fail(error, vkError("vkGetMemoryFdPropertiesKHR", result));
    VkPhysicalDeviceMemoryProperties memoryProperties{};
    vkGetPhysicalDeviceMemoryProperties(physicalDevice, &memoryProperties);
    const uint32_t usableTypes = requirements.memoryRequirements.memoryTypeBits &
                                 fdProperties.memoryTypeBits;
    uint32_t memoryType = memoryProperties.memoryTypeCount;
    for (uint32_t i = 0; i < memoryProperties.memoryTypeCount; ++i) {
        if (usableTypes & (1u << i)) {
            memoryType = i;
            if (memoryProperties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
                break;
        }
    }
    if (memoryType == memoryProperties.memoryTypeCount)
        return fail(error, "No Vulkan memory type can import the V4L2 DMA-BUF");

    const int importedFd = dup(plane.fd);
    if (importedFd < 0) return fail(error, "Could not duplicate V4L2 DMA-BUF descriptor");
    VkImportMemoryFdInfoKHR importInfo{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR};
    importInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    importInfo.fd = importedFd;
    VkMemoryDedicatedAllocateInfo dedicatedInfo{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    dedicatedInfo.image = images_[index];
    importInfo.pNext = &dedicatedInfo;
    VkMemoryAllocateInfo allocateInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocateInfo.pNext = &importInfo;
    allocateInfo.allocationSize = requirements.memoryRequirements.size;
    allocateInfo.memoryTypeIndex = memoryType;
    result = vkAllocateMemory(device_, &allocateInfo, nullptr, &memory_[index]);
    if (result != VK_SUCCESS) {
        close(importedFd);
        return fail(error, vkError("vkAllocateMemory(DMA-BUF)", result));
    }
    result = vkBindImageMemory(device_, images_[index], memory_[index], 0);
    if (result != VK_SUCCESS) return fail(error, vkError("vkBindImageMemory", result));

    VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    viewInfo.image = images_[index];
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = format;
    viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    viewInfo.subresourceRange.levelCount = 1;
    viewInfo.subresourceRange.layerCount = 1;
    result = vkCreateImageView(device_, &viewInfo, nullptr, &views_[index]);
    if (result != VK_SUCCESS) return fail(error, vkError("vkCreateImageView", result));
    return true;
}

VrVulkanNv12::~VrVulkanNv12() {
    for (size_t i = 0; i < images_.size(); ++i) {
        if (views_[i] != VK_NULL_HANDLE) vkDestroyImageView(device_, views_[i], nullptr);
        if (images_[i] != VK_NULL_HANDLE) vkDestroyImage(device_, images_[i], nullptr);
        if (memory_[i] != VK_NULL_HANDLE) vkFreeMemory(device_, memory_[i], nullptr);
    }
}

} // namespace nuvio
