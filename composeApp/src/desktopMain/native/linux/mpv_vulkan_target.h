#pragma once

#include "openxr_vulkan_context.h"

#include <mpv/client.h>
#include <mpv/render.h>
#include <mpv/render_vk.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace nuvio {

// Owns the single mpv render context on the caller's render thread. mpv allows
// only one render context per core: stop/free the flat GL context before
// creating this, then recreate the flat context after destroying this one.
// The Vulkan context and all target images/semaphores must outlive this
// adapter. It does not own an OpenXR session or submit/present the target.
class MpvVulkanTarget {
public:
    using Log = std::function<void(const std::string &)>;
    enum class RenderResult { Skipped, Submitted, Failed };

    static std::unique_ptr<MpvVulkanTarget> create(
        mpv_handle *mpv, OpenXrVulkanContext &vulkan, Log log,
        std::string *error);
    ~MpvVulkanTarget();

    MpvVulkanTarget(const MpvVulkanTarget &) = delete;
    MpvVulkanTarget &operator=(const MpvVulkanTarget &) = delete;

    // Call once per render opportunity. mpv's update callback is lock-free and
    // never calls back into mpv; update/render remain serialized by the caller.
    uint64_t update();
    bool getNextFrameInfo(mpv_render_frame_info *info) const;
    int64_t playerClockTimeNs() const;
    // The target's signal semaphore is signaled only for Submitted. A Skipped
    // result means the cached source image remains valid and no semaphore wait
    // should be queued for this call.
    RenderResult render(mpv_vulkan_fbo *target, std::string *error);
    // Call after the image rendered by mpv has been presented by OpenXR.
    void reportSwap();
    uint64_t renderCount() const { return renderCount_.load(std::memory_order_relaxed); }
    bool hasPendingUpdate() const { return updatePending_.load(std::memory_order_acquire); }

private:
    MpvVulkanTarget(mpv_handle *mpv, Log log)
        : mpv_(mpv), log_(std::move(log)) {}
    bool initialize(OpenXrVulkanContext &vulkan, std::string *error);
    static void onUpdate(void *context);

    mpv_handle *mpv_ = nullptr; // borrowed; player owns the handle
    mpv_render_context *renderContext_ = nullptr;
    Log log_;
    std::atomic_bool updatePending_{true};
    std::atomic<uint64_t> renderCount_{0};
};

} // namespace nuvio
