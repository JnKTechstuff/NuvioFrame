#pragma once

#include "openxr_vulkan_swapchain.h"
#include "vr_renderer.h"

#include <array>
#include <string>
#include <vector>

namespace nuvio {

struct VrVulkanProjectionParams {
    std::array<float, 4> fovTan{};
    std::array<float, 4> headOrientation{0.0f, 0.0f, 0.0f, 1.0f};
    std::array<float, 4> controllerAim{};
    float contentYaw = 0.0f;
    int32_t projectionType = 0;
    int32_t stereoLayout = 0;
    int32_t eyeIndex = 0;
    int32_t outputSrgb = 0;
};

// GPU-only equirectangular/fisheye projection from a cached mpv Vulkan image
// into runtime-owned OpenXR eye swapchain images.
class VrVulkanProjection {
public:
    VrVulkanProjection() = default;
    ~VrVulkanProjection();
    VrVulkanProjection(const VrVulkanProjection &) = delete;
    VrVulkanProjection &operator=(const VrVulkanProjection &) = delete;

    bool create(VkDevice device, VkImageView sourceView,
                const std::vector<OpenXrVulkanSwapchain *> &eyeSwapchains,
                std::string *error);
    void destroy();
    bool recordSourceReadTransition(VkCommandBuffer commandBuffer, VkImage sourceImage,
                                    VkImageLayout previousLayout,
                                    std::string *error) const;
    bool recordEye(VkCommandBuffer commandBuffer, uint32_t eye,
                   uint32_t imageIndex, const VrVulkanProjectionParams &params,
                   std::string *error) const;

private:
    struct EyeTargets {
        uint32_t width = 0;
        uint32_t height = 0;
        std::vector<VkImageView> views;
        std::vector<VkFramebuffer> framebuffers;
    };

    VkDevice device_ = VK_NULL_HANDLE;
    VkSampler sourceSampler_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout descriptorLayout_ = VK_NULL_HANDLE;
    VkDescriptorPool descriptorPool_ = VK_NULL_HANDLE;
    VkDescriptorSet descriptorSet_ = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout_ = VK_NULL_HANDLE;
    VkRenderPass renderPass_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    bool outputSrgb_ = false;
    std::vector<EyeTargets> eyes_;
};

} // namespace nuvio
