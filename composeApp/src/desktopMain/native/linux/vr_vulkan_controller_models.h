#pragma once

#include "openxr_render_model_compat.h"
#include "openxr_vulkan_context.h"
#include "openxr_vulkan_swapchain.h"

#include <string>
#include <array>
#include <functional>
#include <memory>
#include <vector>

namespace nuvio {

// Loads the active controller meshes and animated state from SteamVR's
// XR_EXT_interaction_render_model assets, then draws them into a transparent
// OpenXR projection layer with Vulkan.
class VrVulkanControllerModels {
public:
    VrVulkanControllerModels();
    ~VrVulkanControllerModels();
    VrVulkanControllerModels(const VrVulkanControllerModels &) = delete;
    VrVulkanControllerModels &operator=(const VrVulkanControllerModels &) = delete;

    bool create(XrInstance instance, XrSession session, XrSpace baseSpace,
                const OpenXrVulkanContext &vulkan,
                const std::vector<OpenXrVulkanSwapchain *> &viewSwapchains,
                std::function<void(const std::string &)> logger,
                std::string *error);
    void update(XrTime displayTime, bool modelListChanged,
                const std::array<XrPosef, 2> &aimPoses,
                const std::array<bool, 2> &aimTracked,
                const std::array<float, 2> &rayDistances,
                const std::array<bool, 2> &pressed);
    bool record(VkCommandBuffer commandBuffer, uint32_t eye, uint32_t imageIndex,
                const XrView &view, std::string *error) const;
    bool available() const { return available_; }
    bool hasVisibleModels() const;
    void destroy();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    bool available_ = false;
};

} // namespace nuvio
