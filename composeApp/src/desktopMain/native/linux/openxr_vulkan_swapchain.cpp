#include "openxr_vulkan_swapchain.h"

#include <string>

namespace nuvio {
namespace {

bool fail(std::string *error, const std::string &message) {
    if (error) *error = message;
    return false;
}

std::string xrErrorName(XrInstance instance, XrResult result) {
    char buffer[XR_MAX_RESULT_STRING_SIZE]{};
    if (instance != XR_NULL_HANDLE && XR_SUCCEEDED(xrResultToString(instance, result, buffer))) {
        return buffer;
    }
    return std::to_string(static_cast<int>(result));
}

} // namespace

OpenXrVulkanSwapchain::~OpenXrVulkanSwapchain() {
    destroy();
}

bool OpenXrVulkanSwapchain::create(
    XrInstance instance, XrSession session, uint32_t width, uint32_t height, int64_t format,
    uint32_t sampleCount, uint32_t faceCount, uint32_t arraySize,
    uint32_t mipCount, std::string *error, XrSwapchainUsageFlags extraUsage) {
    destroy();
    xrInstance_ = instance;
    if (instance == XR_NULL_HANDLE || session == XR_NULL_HANDLE || width == 0 || height == 0 ||
        sampleCount == 0 || faceCount == 0 || arraySize == 0 || mipCount == 0 ||
        format < 0 || format > static_cast<int64_t>(UINT32_MAX)) {
        destroy();
        return fail(error, "invalid OpenXR Vulkan swapchain dimensions, format, or session");
    }

    XrSwapchainCreateInfo createInfo{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    // Color attachment supports direct mpv rendering; sampled usage is needed
    // by the later immersive projection and runtime-model composition passes.
    createInfo.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT |
                            XR_SWAPCHAIN_USAGE_SAMPLED_BIT | extraUsage;
    createInfo.format = format;
    createInfo.sampleCount = sampleCount;
    createInfo.width = width;
    createInfo.height = height;
    createInfo.faceCount = faceCount;
    createInfo.arraySize = arraySize;
    createInfo.mipCount = mipCount;
    XrResult result = xrCreateSwapchain(session, &createInfo, &swapchain_);
    if (XR_FAILED(result)) {
        const std::string message = "xrCreateSwapchain(Vulkan): " +
            xrErrorName(xrInstance_, result);
        destroy();
        return fail(error, message);
    }

    uint32_t count = 0;
    result = xrEnumerateSwapchainImages(swapchain_, 0, &count, nullptr);
    if (XR_FAILED(result) || count == 0) {
        const std::string message = XR_FAILED(result)
            ? "xrEnumerateSwapchainImages(Vulkan) count: " + xrErrorName(xrInstance_, result)
            : "OpenXR Vulkan swapchain returned no images";
        destroy();
        return fail(error, message);
    }
    images_.resize(count);
    for (auto &image : images_) image.type = XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR;
    result = xrEnumerateSwapchainImages(swapchain_, count, &count,
        reinterpret_cast<XrSwapchainImageBaseHeader *>(images_.data()));
    if (XR_FAILED(result) || count != images_.size()) {
        const std::string message = XR_FAILED(result)
            ? "xrEnumerateSwapchainImages(Vulkan) data: " + xrErrorName(xrInstance_, result)
            : "OpenXR Vulkan swapchain image count changed during enumeration";
        destroy();
        return fail(error, message);
    }
    format_ = static_cast<VkFormat>(format);
    imageUsage_ = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                  ((extraUsage & XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT) ? VK_IMAGE_USAGE_TRANSFER_DST_BIT : 0);
    width_ = width;
    height_ = height;
    return true;
}

void OpenXrVulkanSwapchain::destroy() {
    if (acquired_) {
        XrSwapchainImageReleaseInfo releaseInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xrReleaseSwapchainImage(swapchain_, &releaseInfo);
    }
    acquired_ = false;
    acquiredIndex_ = 0;
    if (swapchain_ != XR_NULL_HANDLE) xrDestroySwapchain(swapchain_);
    swapchain_ = XR_NULL_HANDLE;
    xrInstance_ = XR_NULL_HANDLE;
    images_.clear();
    format_ = VK_FORMAT_UNDEFINED;
    imageUsage_ = 0;
    width_ = height_ = 0;
}

bool OpenXrVulkanSwapchain::acquire(uint32_t *index, std::string *error) {
    if (swapchain_ == XR_NULL_HANDLE || acquired_ || !index) {
        return fail(error, "OpenXR Vulkan swapchain acquire called in an invalid state");
    }
    XrSwapchainImageAcquireInfo acquireInfo{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    XrResult result = xrAcquireSwapchainImage(swapchain_, &acquireInfo, &acquiredIndex_);
    if (XR_FAILED(result)) {
        return fail(error, "xrAcquireSwapchainImage(Vulkan): " +
                           xrErrorName(xrInstance_, result));
    }
    acquired_ = true;
    XrSwapchainImageWaitInfo waitInfo{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    waitInfo.timeout = XR_INFINITE_DURATION;
    result = xrWaitSwapchainImage(swapchain_, &waitInfo);
    if (XR_FAILED(result)) {
        XrSwapchainImageReleaseInfo releaseInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        if (XR_SUCCEEDED(xrReleaseSwapchainImage(swapchain_, &releaseInfo))) acquired_ = false;
        return fail(error, "xrWaitSwapchainImage(Vulkan): " +
                           xrErrorName(xrInstance_, result));
    }
    if (acquiredIndex_ >= images_.size() || images_[acquiredIndex_].image == VK_NULL_HANDLE) {
        XrSwapchainImageReleaseInfo releaseInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        if (XR_SUCCEEDED(xrReleaseSwapchainImage(swapchain_, &releaseInfo))) acquired_ = false;
        return fail(error, "OpenXR returned an invalid Vulkan swapchain image index");
    }
    *index = acquiredIndex_;
    return true;
}

bool OpenXrVulkanSwapchain::release(std::string *error) {
    if (swapchain_ == XR_NULL_HANDLE || !acquired_) {
        return fail(error, "OpenXR Vulkan swapchain release called without an acquired image");
    }
    XrSwapchainImageReleaseInfo releaseInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    const XrResult result = xrReleaseSwapchainImage(swapchain_, &releaseInfo);
    if (XR_FAILED(result)) {
        return fail(error, "xrReleaseSwapchainImage(Vulkan): " +
                           xrErrorName(xrInstance_, result));
    }
    acquired_ = false;
    acquiredIndex_ = 0;
    return true;
}

VkImage OpenXrVulkanSwapchain::image(uint32_t index) const {
    return index < images_.size() ? images_[index].image : VK_NULL_HANDLE;
}

} // namespace nuvio
