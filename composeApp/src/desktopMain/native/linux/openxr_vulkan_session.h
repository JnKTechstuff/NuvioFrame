#pragma once

#include "openxr_vulkan_context.h"

#include <functional>
#include <string>
#include <vector>

namespace nuvio {

// Owns the Vulkan-bound OpenXR session and its frame lifecycle. Graphics
// objects and controller actions remain owned by the renderer using it.
class OpenXrVulkanSession {
public:
    using Log = std::function<void(const std::string &)>;
    struct Frame {
        XrTime predictedDisplayTime = 0;
        XrDuration predictedDisplayPeriod = 0;
        bool shouldRender = false;
    };

    explicit OpenXrVulkanSession(Log log = {}) : log_(std::move(log)) {}
    ~OpenXrVulkanSession();
    OpenXrVulkanSession(const OpenXrVulkanSession &) = delete;
    OpenXrVulkanSession &operator=(const OpenXrVulkanSession &) = delete;

    bool create(XrInstance instance, XrSystemId system,
                const OpenXrVulkanContext &vulkan, std::string *error);
    void destroy();
    bool pollEvents(bool *exitRequested, std::string *error);
    bool beginFrame(Frame *frame, std::string *error);
    bool locateViews(XrTime displayTime, std::vector<XrView> *views,
                     std::string *error) const;
    bool endFrame(const Frame &frame,
                  const std::vector<XrCompositionLayerBaseHeader *> &layers,
                  std::string *error);

    XrSession handle() const { return session_; }
    XrSpace space() const { return space_; }
    XrInstance instance() const { return instance_; }
    XrSystemId system() const { return system_; }
    XrSessionState state() const { return state_; }
    XrEnvironmentBlendMode blendMode() const { return blendMode_; }
    bool running() const { return running_; }
    bool frameBegun() const { return frameBegun_; }
    bool consumeRenderModelsChanged() {
        const bool changed = renderModelsChanged_;
        renderModelsChanged_ = false;
        return changed;
    }
    const std::vector<XrViewConfigurationView> &viewConfiguration() const { return views_; }

private:
    bool fail(std::string *error, const std::string &message) const;
    void log(const std::string &message) const;
    bool finishFrame(const Frame &frame,
                     const std::vector<XrCompositionLayerBaseHeader *> &layers,
                     std::string *error);

    Log log_;
    XrInstance instance_ = XR_NULL_HANDLE;
    XrSystemId system_ = XR_NULL_SYSTEM_ID;
    XrSession session_ = XR_NULL_HANDLE;
    XrSpace space_ = XR_NULL_HANDLE;
    XrSessionState state_ = XR_SESSION_STATE_UNKNOWN;
    XrEnvironmentBlendMode blendMode_ = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    bool running_ = false;
    bool frameBegun_ = false;
    bool renderModelsChanged_ = true;
    Frame activeFrame_{};
    std::vector<XrViewConfigurationView> views_;
};

} // namespace nuvio
