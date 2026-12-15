#include "mpv_vulkan_target.h"

#include <utility>

namespace nuvio {
namespace {

std::string mpvError(int result) {
    const char *message = mpv_error_string(result);
    return message ? message : std::to_string(result);
}

bool fail(std::string *error, const std::string &message) {
    if (error) *error = message;
    return false;
}

} // namespace

std::unique_ptr<MpvVulkanTarget> MpvVulkanTarget::create(
    mpv_handle *mpv, OpenXrVulkanContext &vulkan, Log log, std::string *error) {
    if (!mpv) {
        fail(error, "create mpv Vulkan target: player handle is null");
        return nullptr;
    }
    if (!vulkan.device() || !vulkan.instance() || !vulkan.physicalDevice()) {
        fail(error, "create mpv Vulkan target: OpenXR Vulkan device is not initialized");
        return nullptr;
    }
    auto target = std::unique_ptr<MpvVulkanTarget>(
        new MpvVulkanTarget(mpv, std::move(log)));
    if (!target->initialize(vulkan, error)) return nullptr;
    return target;
}

bool MpvVulkanTarget::initialize(OpenXrVulkanContext &vulkan, std::string *error) {
    mpv_vulkan_init_params vulkanParams{};
    vulkan.populateMpvParams(&vulkanParams);
    const char *renderer = MPV_RENDER_RENDERER_GPU;
    mpv_render_param params[] = {
        {MPV_RENDER_PARAM_API_TYPE, const_cast<char *>(MPV_RENDER_API_TYPE_VULKAN)},
        {MPV_RENDER_PARAM_VULKAN_INIT_PARAMS, &vulkanParams},
        {MPV_RENDER_PARAM_RENDERER, const_cast<char *>(renderer)},
        {MPV_RENDER_PARAM_INVALID, nullptr},
    };
    // V4L2 copy decoding does not require GPU hwdec interop. The libmpv
    // default eagerly loads every interop backend during context creation.
    // Limit this setting to the new VR context; flat playback keeps its policy.
    char *previousInterop = mpv_get_property_string(mpv_, "options/gpu-hwdec-interop");
    const int interopResult = mpv_set_property_string(mpv_, "options/gpu-hwdec-interop", "no");
    if (interopResult < 0) {
        if (previousInterop) mpv_free(previousInterop);
        return fail(error, "disable eager GPU hwdec interop: " + mpvError(interopResult));
    }
    if (log_) log_("event=MPV_VULKAN_CONTEXT_CREATE_BEGIN renderer=gpu hwdec-interop=no " +
                   vulkan.diagnosticSummary());
    const int result = mpv_render_context_create(&renderContext_, mpv_, params);
    const int restoreResult = mpv_set_property_string(
        mpv_, "options/gpu-hwdec-interop", previousInterop ? previousInterop : "auto");
    if (previousInterop) mpv_free(previousInterop);
    if (restoreResult < 0 && log_)
        log_("event=MPV_HWDEC_INTEROP_RESTORE_FAILED result=" + std::to_string(restoreResult));
    if (log_) log_("event=MPV_VULKAN_CONTEXT_CREATE_RETURN result=" + std::to_string(result));
    if (result < 0 || !renderContext_) {
        return fail(error, "create mpv Vulkan render context: " + mpvError(result));
    }
    mpv_render_context_set_update_callback(renderContext_, onUpdate, this);
    if (log_) {
        log_("event=MPV_VULKAN_CONTEXT_READY renderer=gpu " +
             vulkan.diagnosticSummary());
    }
    return true;
}

MpvVulkanTarget::~MpvVulkanTarget() {
    if (renderContext_) {
        // Prevent callbacks from retaining this object after teardown begins.
        mpv_render_context_set_update_callback(renderContext_, nullptr, nullptr);
        mpv_render_context_free(renderContext_);
        renderContext_ = nullptr;
    }
}

void MpvVulkanTarget::onUpdate(void *context) {
    auto *target = static_cast<MpvVulkanTarget *>(context);
    if (target) target->updatePending_.store(true, std::memory_order_release);
}

uint64_t MpvVulkanTarget::update() {
    if (!renderContext_) return 0;
    if (!updatePending_.exchange(false, std::memory_order_acq_rel)) return 0;
    return mpv_render_context_update(renderContext_);
}

bool MpvVulkanTarget::getNextFrameInfo(mpv_render_frame_info *info) const {
    if (!renderContext_ || !info) return false;
    *info = {};
    mpv_render_param param{MPV_RENDER_PARAM_NEXT_FRAME_INFO, info};
    return mpv_render_context_get_info(renderContext_, param) >= 0;
}

int64_t MpvVulkanTarget::playerClockTimeNs() const {
    return mpv_ ? mpv_get_time_ns(mpv_) : 0;
}

MpvVulkanTarget::RenderResult MpvVulkanTarget::render(
    mpv_vulkan_fbo *target, std::string *error) {
    if (!renderContext_) {
        const std::string message = "render mpv Vulkan target: render context is not initialized";
        fail(error, message);
        if (log_) log_("event=MPV_VULKAN_RENDER_FAILED reason=" + message);
        return RenderResult::Failed;
    }
    if (!target || target->image == VK_NULL_HANDLE || target->w <= 0 || target->h <= 0 ||
        target->signal_semaphore == VK_NULL_HANDLE || target->usage == 0) {
        const std::string message =
            "render mpv Vulkan target: image, dimensions, usage, and signal semaphore are required";
        fail(error, message);
        if (log_) log_("event=MPV_VULKAN_RENDER_FAILED reason=" + message);
        return RenderResult::Failed;
    }
    const uint64_t flags = update();
    if (!(flags & MPV_RENDER_UPDATE_FRAME)) return RenderResult::Skipped;
    // OpenXR owns frame pacing. Do not let mpv block the headset render thread
    // until its audio-clock target time; the caller can inspect frame timing.
    int blockForTargetTime = 0;
    mpv_render_param params[] = {
        {MPV_RENDER_PARAM_VULKAN_FBO, target},
        {MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &blockForTargetTime},
        {MPV_RENDER_PARAM_INVALID, nullptr},
    };
    const int result = mpv_render_context_render(renderContext_, params);
    if (result < 0) {
        const std::string message = "render mpv Vulkan target failed: " + mpvError(result);
        if (error) *error = message;
        if (log_) log_("event=MPV_VULKAN_RENDER_FAILED reason=" + message);
        return RenderResult::Failed;
    }
    renderCount_.fetch_add(1, std::memory_order_relaxed);
    return RenderResult::Submitted;
}

void MpvVulkanTarget::reportSwap() {
    if (renderContext_) mpv_render_context_report_swap(renderContext_);
}

} // namespace nuvio
