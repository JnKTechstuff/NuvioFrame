#define XR_USE_GRAPHICS_API_VULKAN
#include "openxr_vulkan_mpv_renderer.h"

#include "mpv_vulkan_target.h"
#include "openxr_vulkan_context.h"
#include "openxr_vulkan_session.h"
#include "openxr_vulkan_swapchain.h"
#include "openxr_render_model_compat.h"
#include "vr_vulkan_projection.h"
#include "vr_vulkan_source_image.h"
#include "vr_vulkan_controller_models.h"

#include <mpv/render.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <limits>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace nuvio {
namespace {

std::string xrErrorName(XrInstance instance, XrResult result) {
    char text[XR_MAX_RESULT_STRING_SIZE]{};
    if (instance != XR_NULL_HANDLE && XR_SUCCEEDED(xrResultToString(instance, result, text))) {
        return text;
    }
    return std::to_string(static_cast<int>(result));
}

std::string vkError(const char *operation, VkResult result) {
    return std::string(operation) + " VkResult=" + std::to_string(static_cast<int>(result));
}

bool containsExtension(const std::vector<XrExtensionProperties> &extensions, const char *name) {
    return std::any_of(extensions.begin(), extensions.end(), [name](const auto &extension) {
        return std::strcmp(extension.extensionName, name) == 0;
    });
}

std::pair<uint32_t, uint32_t> sourceSize(const VrPlaybackConfig &config) {
    uint32_t width = static_cast<uint32_t>(std::max(1, config.videoWidth));
    uint32_t height = static_cast<uint32_t>(std::max(1, config.videoHeight));
    const double scale = std::min({1.0, 4096.0 / width, 4096.0 / height,
        std::sqrt(16.0 * 1024.0 * 1024.0 / (static_cast<double>(width) * height))});
    return {std::max(1u, static_cast<uint32_t>(std::lround(width * scale))),
            std::max(1u, static_cast<uint32_t>(std::lround(height * scale)))};
}

std::pair<uint32_t, uint32_t> controllerLayerSize(
    const XrViewConfigurationView &view) {
    constexpr uint32_t maxControllerLayerDimension = 1536;
    const uint32_t width = std::max(1u, view.recommendedImageRectWidth);
    const uint32_t height = std::max(1u, view.recommendedImageRectHeight);
    const double scale = std::min(1.0, static_cast<double>(maxControllerLayerDimension) /
        std::max(width, height));
    return {std::max(1u, static_cast<uint32_t>(std::lround(width * scale))),
            std::max(1u, static_cast<uint32_t>(std::lround(height * scale)))};
}

constexpr uint32_t kUiWidth = 1280;
constexpr uint32_t kUiHeight = 720;
constexpr uint32_t kUiPanelWidth = kUiWidth / 2;
constexpr float kUiPanelMeters = 1.05f;
constexpr float kUiPanelCenterX = 0.58f;
constexpr float kUiPanelCenterY = -0.55f;
constexpr float kUiPanelDistance = 1.6f;
constexpr uint32_t kPlaybackCropY = 270;
constexpr uint32_t kPlaybackCropHeight = 180;
constexpr uint32_t kViewCropY = 60;
constexpr uint32_t kViewCropHeight = 600;

} // namespace

class OpenXrVulkanMpvRenderer::Impl {
public:
    Impl(mpv_handle *mpv, LogCallback log, InputCallback input,
         PointerCallback pointer, OutputSizeCallback outputSize)
        : mpv_(mpv), log_(std::move(log)), input_(std::move(input)),
          pointer_(std::move(pointer)), outputSize_(std::move(outputSize)) {}

    ~Impl() { stop(); }

    bool start(std::string *error) {
        thread_ = std::thread([this] { renderThread(); });
        std::unique_lock<std::mutex> lock(mutex_);
        if (!cv_.wait_for(lock, std::chrono::seconds(15), [this] { return initialized_; })) {
            lock.unlock();
            stop();
            if (error) *error = "Vulkan renderer startup timed out";
            return false;
        }
        if (!initializeError_.empty()) {
            const std::string failure = initializeError_;
            lock.unlock();
            stop();
            if (error) *error = failure;
            return false;
        }
        return true;
    }

    bool setConfig(const VrPlaybackConfig &config, std::string *error) {
        uint64_t revision;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopping_) return fail(error, "Vulkan renderer is stopping");
            config_ = config;
            revision = ++configRevision_;
        }
        cv_.notify_all();
        std::unique_lock<std::mutex> lock(mutex_);
        if (!cv_.wait_for(lock, std::chrono::seconds(10), [this, revision] {
                return stopping_ || appliedRevision_ >= revision;
            })) return fail(error, "Vulkan mode transition timed out");
        if (stopping_ || config_.mode != config.mode) {
            if (error) *error = transitionError_.empty()
                ? "Vulkan mode transition failed" : transitionError_;
            return false;
        }
        return true;
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopping_) return;
            stopping_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id()) thread_.join();
    }

    bool isRunning() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return initialized_ && !stopping_;
    }

    uint64_t videoFrameUpdateCount() const {
        return videoFrameUpdates_.load(std::memory_order_relaxed);
    }

    bool setUiFrame(const uint8_t *bgra, uint32_t width, uint32_t height,
                    uint32_t stride) {
        if (!bgra || width != kUiWidth || height != kUiHeight ||
            stride < width * 4 || stride > width * 8) return false;
        std::lock_guard<std::mutex> lock(uiFrameMutex_);
        uiFrame_.resize(static_cast<size_t>(width) * height * 4);
        for (uint32_t y = 0; y < height; ++y)
            std::memcpy(uiFrame_.data() + static_cast<size_t>(y) * width * 4,
                        bgra + static_cast<size_t>(y) * stride, width * 4);
        ++uiFrameGeneration_;
        return true;
    }

private:
    struct EyeSwapchain {
        OpenXrVulkanSwapchain swapchain;
        XrCompositionLayerProjectionView layerView{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
    };
    struct UiPanelPlacement { float x, y, z, width; };
    enum class UiDragMode { Idle, Move, Resize };
    struct UiDrag {
        UiDragMode mode = UiDragMode::Idle;
        size_t panel = 0;
        UiPanelPlacement start{};
        float controllerZ = 0.0f;
        float offsetX = 0.0f, offsetY = 0.0f;
        float hitX = 0.0f, hitY = 0.0f;
    };

    void renderThread() {
        if (!createOpenXrAndVulkan() || !createMpvTarget()) {
            finishInitialization(false, initializeError_);
            destroyGraphics();
            return;
        }
        finishInitialization(true, {});

        auto nextHealth = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!isStopping()) {
            VrPlaybackConfig config;
            uint64_t revision;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                config = config_;
                revision = configRevision_;
            }
            if (revision > appliedRevision_) {
                std::string error;
                bool ok = true;
                if (config.mode == VrDisplayMode::Flat) destroySessionResources();
                else ok = ensureSessionResources(config, &error);
                if (!ok) {
                    error = transitionError_.empty() ? error : transitionError_ + "; " + error;
                    destroySessionResources();
                    config.mode = VrDisplayMode::Flat;
                    std::lock_guard<std::mutex> lock(mutex_);
                    config_ = config;
                    transitionError_ = error;
                } else {
                    std::lock_guard<std::mutex> lock(mutex_);
                    transitionError_.clear();
                }
                lastAppliedMode_ = config.mode;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    appliedRevision_ = revision;
                }
                log(std::string("event=VULKAN_MODE_ACTIVE mode=") +
                    std::to_string(static_cast<int>(config.mode)) +
                    (error.empty() ? "" : " reason=" + error));
                cv_.notify_all();
            }

            if (config.mode != VrDisplayMode::Flat && session_ && session_->handle()) {
                if (!renderXrFrame(config)) {
                    const std::string failure = lastFrameError_.empty()
                        ? "Vulkan XR frame failed" : lastFrameError_;
                    log("event=VULKAN_FRAME_FAILED reason=" + failure);
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        config_.mode = VrDisplayMode::Flat;
                        appliedRevision_ = configRevision_;
                        transitionError_ = failure;
                    }
                    destroySessionResources();
                    cv_.notify_all();
                }
            } else {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait_for(lock, std::chrono::milliseconds(25), [this] {
                    return stopping_ || configRevision_ > appliedRevision_;
                });
            }
            if (std::chrono::steady_clock::now() >= nextHealth) {
                const auto averageMs = [](uint64_t totalNs, uint64_t samples) {
                    return samples ? static_cast<double>(totalNs) / samples / 1'000'000.0 : 0.0;
                };
                log("event=VULKAN_RENDER_HEALTH mpv-frames=" +
                    std::to_string(videoFrameUpdates_.load(std::memory_order_relaxed)) +
                    " xr-frames=" + std::to_string(xrFrameCount_) +
                    " mpv-call-avg-ms=" + std::to_string(averageMs(mpvCallNs_, mpvCallSamples_)) +
                    " mpv-call-max-ms=" + std::to_string(static_cast<double>(mpvCallMaxNs_) / 1'000'000.0) +
                    " gpu-submit-wait-avg-ms=" + std::to_string(averageMs(gpuWaitNs_, gpuWaitSamples_)) +
                    " gpu-submit-wait-max-ms=" + std::to_string(static_cast<double>(gpuWaitMaxNs_) / 1'000'000.0));
                mpvCallNs_ = mpvCallMaxNs_ = mpvCallSamples_ = 0;
                gpuWaitNs_ = gpuWaitMaxNs_ = gpuWaitSamples_ = 0;
                nextHealth = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            }
        }
        if (mpvTarget_) mpvTarget_.reset();
        destroyGraphics();
    }

    bool createOpenXrAndVulkan() {
        uint32_t extensionCount = 0;
        XrResult result = xrEnumerateInstanceExtensionProperties(nullptr, 0, &extensionCount, nullptr);
        if (XR_FAILED(result)) return failInit("enumerate OpenXR extensions: " + xrErrorName(XR_NULL_HANDLE, result));
        std::vector<XrExtensionProperties> extensions(extensionCount);
        for (auto &extension : extensions) extension.type = XR_TYPE_EXTENSION_PROPERTIES;
        result = xrEnumerateInstanceExtensionProperties(nullptr, extensionCount, &extensionCount, extensions.data());
        if (XR_FAILED(result)) return failInit("read OpenXR extensions: " + xrErrorName(XR_NULL_HANDLE, result));
        constexpr const char *vulkanEnable2 = "XR_KHR_vulkan_enable2";
        if (!containsExtension(extensions, vulkanEnable2)) {
            return failInit("Steam Frame OpenXR runtime lacks XR_KHR_vulkan_enable2");
        }
        std::vector<const char *> enabled{vulkanEnable2};
        hasSteamFrameControllers_ = containsExtension(extensions, "XR_VALVE_frame_controller_interaction");
        if (hasSteamFrameControllers_) enabled.push_back("XR_VALVE_frame_controller_interaction");
        const bool hasUuid = containsExtension(extensions, XR_EXT_UUID_EXTENSION_NAME);
        const bool hasRenderModel = containsExtension(extensions, XR_EXT_RENDER_MODEL_EXTENSION_NAME);
        const bool hasInteractionModel = containsExtension(extensions, XR_EXT_INTERACTION_RENDER_MODEL_EXTENSION_NAME);
        hasRuntimeModels_ = hasUuid && hasRenderModel && hasInteractionModel;
        if (hasRuntimeModels_) {
            enabled.push_back(XR_EXT_UUID_EXTENSION_NAME);
            enabled.push_back(XR_EXT_RENDER_MODEL_EXTENSION_NAME);
            enabled.push_back(XR_EXT_INTERACTION_RENDER_MODEL_EXTENSION_NAME);
        }
        XrInstanceCreateInfo createInfo{XR_TYPE_INSTANCE_CREATE_INFO};
        std::strncpy(createInfo.applicationInfo.applicationName, "NuvioFrame",
                     XR_MAX_APPLICATION_NAME_SIZE - 1);
        createInfo.applicationInfo.applicationVersion = 1;
        std::strncpy(createInfo.applicationInfo.engineName, "NuvioFrame",
                     XR_MAX_ENGINE_NAME_SIZE - 1);
        createInfo.applicationInfo.engineVersion = 1;
        // Steam Frame's SteamVR runtime has been tested with OpenXR 1.0 apps.
        createInfo.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
        createInfo.enabledExtensionCount = static_cast<uint32_t>(enabled.size());
        createInfo.enabledExtensionNames = enabled.data();
        result = xrCreateInstance(&createInfo, &xrInstance_);
        if (XR_FAILED(result) && hasRuntimeModels_) {
            const std::string firstFailure = xrErrorName(XR_NULL_HANDLE, result);
            log("event=VULKAN_OPTIONAL_MODEL_EXTENSIONS_REJECTED result=" + firstFailure +
                " retry=without-runtime-models");
            enabled.resize(hasSteamFrameControllers_ ? 2u : 1u);
            createInfo.enabledExtensionCount = static_cast<uint32_t>(enabled.size());
            createInfo.enabledExtensionNames = enabled.data();
            hasRuntimeModels_ = false;
            result = xrCreateInstance(&createInfo, &xrInstance_);
        }
        if (XR_FAILED(result)) return failInit("xrCreateInstance(Vulkan): " + xrErrorName(XR_NULL_HANDLE, result));
        XrSystemGetInfo systemInfo{XR_TYPE_SYSTEM_GET_INFO};
        systemInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
        result = xrGetSystem(xrInstance_, &systemInfo, &xrSystem_);
        if (XR_FAILED(result)) return failInit("xrGetSystem(Vulkan): " + xrErrorName(xrInstance_, result));
        std::string error;
        if (!vulkan_.create(xrInstance_, xrSystem_, &error)) return failInit(error);
        log("event=VULKAN_CONTEXT_READY " + vulkan_.diagnosticSummary() +
            " runtime-model-extensions=" + (hasRuntimeModels_ ? "available" : "unavailable") +
            " runtime-model-rendering=implemented");
        return true;
    }

    bool createMpvTarget() {
        std::string error;
        mpvTarget_ = MpvVulkanTarget::create(mpv_, vulkan_,
            [this](const std::string &message) { log(message); }, &error);
        if (!mpvTarget_) return failInit(error);
        return true;
    }

    bool ensureSessionResources(const VrPlaybackConfig &config, std::string *error);
    bool createVulkanResources(const VrPlaybackConfig &config, std::string *error);
    bool createActions(std::string *error);
    bool renderXrFrame(const VrPlaybackConfig &config);
    bool updateSourceImage(bool *rendered);
    bool renderImmersive(const VrPlaybackConfig &config,
                         const OpenXrVulkanSession::Frame &frame,
                         const std::vector<XrView> &views);
    bool renderCinema(const VrPlaybackConfig &config,
                      const OpenXrVulkanSession::Frame &frame,
                      const std::vector<XrView> &views);
    bool submitAndWait(bool mpvRendered, VkPipelineStageFlags waitStage, std::string *error);
    bool updateActions(XrTime displayTime, const VrPlaybackConfig &config);
    bool createUiResources(const std::vector<int64_t> &formats, std::string *error);
    bool recordUiUpload(VkCommandBuffer command, std::string *error);
    bool finishUiUpload(std::string *error);
    void anchorUiPanels(const std::vector<XrView> &views);
    void updateUiPanelPose(size_t panel);
    void destroyUiResources();
    void destroySessionResources();
    void destroyGraphics();
    void finishInitialization(bool success, const std::string &error);
    bool failInit(const std::string &reason);
    bool fail(std::string *error, const std::string &reason) const;
    bool isStopping() const;
    void log(const std::string &message) const;

    mpv_handle *mpv_ = nullptr;
    LogCallback log_;
    InputCallback input_;
    PointerCallback pointer_;
    OutputSizeCallback outputSize_;
    std::thread thread_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    bool initialized_ = false;
    bool stopping_ = false;
    std::string initializeError_;
    std::string transitionError_;
    VrPlaybackConfig config_{};
    uint64_t configRevision_ = 0;
    uint64_t appliedRevision_ = 0;
    VrDisplayMode lastAppliedMode_ = VrDisplayMode::Flat;
    VrDisplayMode resourceMode_ = VrDisplayMode::Flat;

    XrInstance xrInstance_ = XR_NULL_HANDLE;
    XrSystemId xrSystem_ = XR_NULL_SYSTEM_ID;
    bool hasSteamFrameControllers_ = false;
    bool hasRuntimeModels_ = false;
    OpenXrVulkanContext vulkan_;
    std::unique_ptr<MpvVulkanTarget> mpvTarget_;
    std::unique_ptr<OpenXrVulkanSession> session_;
    std::array<EyeSwapchain, 2> eyeSwapchains_{};
    std::array<EyeSwapchain, 2> controllerSwapchains_{};
    VrVulkanControllerModels controllerModels_;
    bool controllerOverlayReady_ = false;
    bool controllerLayerReported_ = false;
    OpenXrVulkanSwapchain cinemaSwapchain_;
    OpenXrVulkanSwapchain uiSwapchain_;
    VkBuffer uiStaging_ = VK_NULL_HANDLE;
    VkDeviceMemory uiStagingMemory_ = VK_NULL_HANDLE;
    VkFormat uiFormat_ = VK_FORMAT_UNDEFINED;
    bool uiImageValid_ = false;
    bool uiLayersReported_ = false;
    bool uiAnchored_ = false;
    XrVector3f uiAnchorOrigin_{};
    float uiYaw_ = 0.0f;
    std::array<UiPanelPlacement, 2> uiPanelPlacement_{{
        {-0.75f, kUiPanelCenterY, -kUiPanelDistance, 1.7f},
        { 0.95f, -0.20f, -kUiPanelDistance, 1.0f}}};
    std::array<UiDrag, 2> uiDrags_{};
    std::array<UiDrag, 2> screenDrags_{};
    VrPlaybackConfig screenPlacement_{};
    VrPlaybackConfig screenInput_{};
    bool screenPlacementValid_ = false;
    bool uiUploadAcquired_ = false;
    uint64_t uiUploadedGeneration_ = 0;
    std::mutex uiFrameMutex_;
    std::vector<uint8_t> uiFrame_;
    uint64_t uiFrameGeneration_ = 0;
    VrVulkanSourceImage sourceImage_;
    VrVulkanProjection projection_;
    VkCommandPool commandPool_ = VK_NULL_HANDLE;
    VkCommandBuffer commandBuffer_ = VK_NULL_HANDLE;
    VkFence frameFence_ = VK_NULL_HANDLE;
    VkSemaphore mpvReady_ = VK_NULL_HANDLE;
    VkSemaphore projectionDone_ = VK_NULL_HANDLE;
    bool projectionSemaphoreSignaled_ = false;
    bool sourceImageValid_ = false;
    bool sourceFrameSubmitted_ = false;
    bool cinemaImageValid_ = false;
    bool cinemaCursorValid_ = false;
    float cinemaCursorU_ = 0.0f;
    float cinemaCursorV_ = 0.0f;
    uint32_t cinemaImageIndex_ = 0;
    VkImageLayout sourceLayout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    uint32_t cinemaWidth_ = 0;
    uint32_t cinemaHeight_ = 0;
    uint64_t xrFrameCount_ = 0;
    std::atomic<uint64_t> videoFrameUpdates_{0};
    std::string lastFrameError_;

    XrActionSet actionSet_ = XR_NULL_HANDLE;
    XrAction aimAction_ = XR_NULL_HANDLE;
    XrAction selectAction_ = XR_NULL_HANDLE;
    XrAction triggerAction_ = XR_NULL_HANDLE;
    XrAction gripAction_ = XR_NULL_HANDLE;
    std::array<XrPath, 2> handPaths_{XR_NULL_PATH, XR_NULL_PATH};
    std::array<XrSpace, 2> aimSpaces_{XR_NULL_HANDLE, XR_NULL_HANDLE};
    std::array<XrPosef, 2> aimPoses_{};
    std::array<bool, 2> controllerClickDown_{false, false};
    std::array<bool, 2> controllerGripDown_{false, false};
    std::array<bool, 2> controllerTracked_{false, false};
    std::array<float, 2> uiRayDistances_{3.5f, 3.5f};
    bool controllerAimValid_ = false;
    XrVector3f controllerAimDirection_{0.0f, 0.0f, -1.0f};
    float cursorU_ = 0.5f;
    float cursorV_ = 0.5f;
    bool cursorValid_ = false;
    bool cursorOnUi_ = false;
    std::chrono::steady_clock::time_point lastPointerUpdate_{};
    uint64_t mpvCallNs_ = 0;
    uint64_t mpvCallMaxNs_ = 0;
    uint64_t mpvCallSamples_ = 0;
    uint64_t gpuWaitNs_ = 0;
    uint64_t gpuWaitMaxNs_ = 0;
    uint64_t gpuWaitSamples_ = 0;
    XrCompositionLayerQuad cinemaLayer_{XR_TYPE_COMPOSITION_LAYER_QUAD};
    std::array<XrCompositionLayerQuad, 2> uiLayers_{};
};

bool OpenXrVulkanMpvRenderer::Impl::ensureSessionResources(
    const VrPlaybackConfig &config, std::string *error) {
    if (!session_) {
        session_ = std::make_unique<OpenXrVulkanSession>(
            [this](const std::string &message) { log(message); });
        if (!session_->create(xrInstance_, xrSystem_, vulkan_, error)) {
            session_.reset();
            return false;
        }
        if (!createActions(error)) {
            destroySessionResources();
            return false;
        }
        XrSessionActionSetsAttachInfo attach{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
        attach.countActionSets = 1;
        attach.actionSets = &actionSet_;
        XrResult result = xrAttachSessionActionSets(session_->handle(), &attach);
        if (XR_FAILED(result)) {
            if (error) *error = "xrAttachSessionActionSets: " + xrErrorName(xrInstance_, result);
            destroySessionResources();
            return false;
        }
        for (size_t hand = 0; hand < handPaths_.size(); ++hand) {
            XrActionSpaceCreateInfo info{XR_TYPE_ACTION_SPACE_CREATE_INFO};
            info.action = aimAction_;
            info.subactionPath = handPaths_[hand];
            info.poseInActionSpace.orientation.w = 1.0f;
            result = xrCreateActionSpace(session_->handle(), &info, &aimSpaces_[hand]);
            if (XR_FAILED(result)) {
                log("event=VULKAN_CONTROLLER_SPACE_FAILED hand=" +
                    std::to_string(hand) + " result=" + xrErrorName(xrInstance_, result));
                aimSpaces_[hand] = XR_NULL_HANDLE;
            }
        }
    }
    return createVulkanResources(config, error);
}

bool OpenXrVulkanMpvRenderer::Impl::createActions(std::string *error) {
    XrActionSetCreateInfo setInfo{XR_TYPE_ACTION_SET_CREATE_INFO};
    std::strncpy(setInfo.actionSetName, "nuvio_controls", XR_MAX_ACTION_SET_NAME_SIZE - 1);
    std::strncpy(setInfo.localizedActionSetName, "Nuvio controls",
                 XR_MAX_LOCALIZED_ACTION_SET_NAME_SIZE - 1);
    XrResult result = xrCreateActionSet(xrInstance_, &setInfo, &actionSet_);
    if (XR_FAILED(result)) return fail(error, "xrCreateActionSet: " + xrErrorName(xrInstance_, result));
    constexpr const char *handNames[] = {"/user/hand/left", "/user/hand/right"};
    for (size_t hand = 0; hand < handPaths_.size(); ++hand) {
        result = xrStringToPath(xrInstance_, handNames[hand], &handPaths_[hand]);
        if (XR_FAILED(result)) return fail(error, "xrStringToPath(controller): " + xrErrorName(xrInstance_, result));
    }
    auto createAction = [&](XrActionType type, const char *name, const char *localized,
                            XrAction *action) {
        XrActionCreateInfo info{XR_TYPE_ACTION_CREATE_INFO};
        info.actionType = type;
        info.countSubactionPaths = static_cast<uint32_t>(handPaths_.size());
        info.subactionPaths = handPaths_.data();
        std::strncpy(info.actionName, name, XR_MAX_ACTION_NAME_SIZE - 1);
        std::strncpy(info.localizedActionName, localized,
                     XR_MAX_LOCALIZED_ACTION_NAME_SIZE - 1);
        return xrCreateAction(actionSet_, &info, action);
    };
    result = createAction(XR_ACTION_TYPE_POSE_INPUT, "aim_pose", "Aim pose", &aimAction_);
    if (XR_FAILED(result)) return fail(error, "create aim action: " + xrErrorName(xrInstance_, result));
    result = createAction(XR_ACTION_TYPE_BOOLEAN_INPUT, "select", "Select", &selectAction_);
    if (XR_FAILED(result)) return fail(error, "create select action: " + xrErrorName(xrInstance_, result));
    result = createAction(XR_ACTION_TYPE_FLOAT_INPUT, "trigger", "Trigger", &triggerAction_);
    if (XR_FAILED(result)) return fail(error, "create trigger action: " + xrErrorName(xrInstance_, result));
    result = createAction(XR_ACTION_TYPE_FLOAT_INPUT, "grip", "Grip", &gripAction_);
    if (XR_FAILED(result)) return fail(error, "create grip action: " + xrErrorName(xrInstance_, result));

    const char *profiles[] = {
        hasSteamFrameControllers_ ? "/interaction_profiles/valve/frame_controller_valve" : nullptr,
        "/interaction_profiles/oculus/touch_controller",
        "/interaction_profiles/khr/simple_controller",
    };
    bool accepted = false;
    for (const char *profile : profiles) {
        if (!profile) continue;
        XrPath profilePath = XR_NULL_PATH;
        if (XR_FAILED(xrStringToPath(xrInstance_, profile, &profilePath))) continue;
        std::vector<XrActionSuggestedBinding> bindings;
        for (size_t hand = 0; hand < handPaths_.size(); ++hand) {
            const char *handName = hand == 0 ? "left" : "right";
            const std::string prefix = std::string("/user/hand/") + handName;
            const bool simple = std::strcmp(profile, "/interaction_profiles/khr/simple_controller") == 0;
            const std::pair<const char *, XrAction> candidates[] = {
                {"/input/aim/pose", aimAction_},
                {simple ? "/input/select/click" : "/input/trigger/click", selectAction_},
                {"/input/trigger/value", triggerAction_},
            };
            for (const auto &candidate : candidates) {
                if (simple && std::strcmp(candidate.first, "/input/trigger/value") == 0) continue;
                const std::string path = prefix + candidate.first;
                XrPath bindingPath = XR_NULL_PATH;
                if (XR_SUCCEEDED(xrStringToPath(xrInstance_, path.c_str(), &bindingPath)))
                    bindings.push_back({candidate.second, bindingPath});
            }
            if (!simple) {
                XrPath gripPath = XR_NULL_PATH;
                const std::string path = prefix + "/input/squeeze/value";
                if (XR_SUCCEEDED(xrStringToPath(xrInstance_, path.c_str(), &gripPath)))
                    bindings.push_back({gripAction_, gripPath});
            }
        }
        if (bindings.empty()) continue;
        XrInteractionProfileSuggestedBinding suggested{
            XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
        suggested.interactionProfile = profilePath;
        suggested.countSuggestedBindings = static_cast<uint32_t>(bindings.size());
        suggested.suggestedBindings = bindings.data();
        result = xrSuggestInteractionProfileBindings(xrInstance_, &suggested);
        log(std::string("event=VULKAN_CONTROLLER_BINDINGS profile=") + profile +
            " count=" + std::to_string(bindings.size()) +
            " accepted=" + (XR_SUCCEEDED(result) ? "yes" : "no"));
        accepted |= XR_SUCCEEDED(result);
    }
    if (!accepted) log("event=VULKAN_CONTROLLER_INPUT_UNBOUND");
    return true;
}

bool OpenXrVulkanMpvRenderer::Impl::createVulkanResources(
    const VrPlaybackConfig &config, std::string *error) {
    // Keep allocations across XR frames; recreate only when switching modes.
    const auto expectedSize = sourceSize(config);
    const bool sourceSizeChanged = sourceImage_.image() != VK_NULL_HANDLE &&
        (sourceImage_.width() != expectedSize.first || sourceImage_.height() != expectedSize.second);
    if ((resourceMode_ != VrDisplayMode::Flat && resourceMode_ != config.mode) ||
        (resourceMode_ == config.mode && sourceSizeChanged)) {
        if (frameFence_ != VK_NULL_HANDLE)
            vkWaitForFences(vulkan_.device(), 1, &frameFence_, VK_TRUE, UINT64_MAX);
        controllerModels_.destroy();
        projection_.destroy();
        for (auto &eye : eyeSwapchains_) eye.swapchain.destroy();
        for (auto &eye : controllerSwapchains_) eye.swapchain.destroy();
        cinemaSwapchain_.destroy();
        destroyUiResources();
        sourceImage_.destroy();
        sourceImageValid_ = cinemaImageValid_ = false;
        resourceMode_ = VrDisplayMode::Flat;
    }
    if (resourceMode_ == config.mode) return true;

    const auto dimensions = sourceSize(config);
    if (!sourceImage_.create(vulkan_.physicalDevice(), vulkan_.device(),
                             dimensions.first, dimensions.second, error)) return false;
    log("event=VULKAN_SOURCE_IMAGE_READY width=" + std::to_string(dimensions.first) +
        " height=" + std::to_string(dimensions.second) +
        " format=" + std::to_string(sourceImage_.format()) +
        " usage=" + std::to_string(sourceImage_.usage()));
    uint32_t formatCount = 0;
    XrResult xrResult = xrEnumerateSwapchainFormats(
        session_->handle(), 0, &formatCount, nullptr);
    if (XR_FAILED(xrResult) || formatCount == 0)
        return fail(error, "enumerate Vulkan swapchain formats: " + xrErrorName(xrInstance_, xrResult));
    std::vector<int64_t> formats(formatCount);
    xrResult = xrEnumerateSwapchainFormats(session_->handle(), formatCount, &formatCount, formats.data());
    if (XR_FAILED(xrResult)) return fail(error, "read Vulkan swapchain formats: " + xrErrorName(xrInstance_, xrResult));
    int64_t format = 0;
    for (const VkFormat preferred : {VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_B8G8R8A8_SRGB,
                                     VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM,
                                     VK_FORMAT_R16G16B16A16_SFLOAT}) {
        if (std::find(formats.begin(), formats.end(), static_cast<int64_t>(preferred)) != formats.end()) {
            format = preferred;
            break;
        }
    }
    if (!format) {
        std::string offered;
        for (const int64_t value : formats)
            offered += (offered.empty() ? "" : ",") + std::to_string(value);
        return fail(error, "OpenXR Vulkan runtime has no supported color swapchain format offered=" + offered);
    }
    log("event=VULKAN_SWAPCHAIN_FORMAT selected=" + std::to_string(format));

    std::vector<OpenXrVulkanSwapchain *> targets;
    if (config.mode == VrDisplayMode::Immersive) {
        const auto &viewConfig = session_->viewConfiguration();
        if (viewConfig.size() != eyeSwapchains_.size())
            return fail(error, "Vulkan renderer currently requires exactly two stereo views");
        for (size_t eye = 0; eye < eyeSwapchains_.size(); ++eye) {
            const auto &view = viewConfig[eye];
            if (!eyeSwapchains_[eye].swapchain.create(
                    xrInstance_, session_->handle(), view.recommendedImageRectWidth,
                    view.recommendedImageRectHeight, format, 1, 1, 1, 1, error)) return false;
            targets.push_back(&eyeSwapchains_[eye].swapchain);
        }
        // Keep the GTK/WebKit controls overlay at the exact pixel size of the
        // Vulkan video source. Its mpv OSD is composited into this same image;
        // an independent desktop-window size can otherwise clip or shrink it
        // into a corner of the VR picture.
        if (outputSize_) outputSize_(dimensions.first, dimensions.second);
    } else {
        const auto &view = session_->viewConfiguration().front();
        const float aspect = config.videoAspect > 0.0f && std::isfinite(config.videoAspect)
            ? config.videoAspect : static_cast<float>(dimensions.first) / dimensions.second;
        uint32_t width = std::min(view.recommendedImageRectWidth, dimensions.first);
        uint32_t height = std::max(1u, static_cast<uint32_t>(std::lround(width / aspect)));
        if (height > view.maxImageRectHeight) {
            height = view.maxImageRectHeight;
            width = std::max(1u, static_cast<uint32_t>(std::lround(height * aspect)));
        }
        if (!cinemaSwapchain_.create(xrInstance_, session_->handle(), width, height,
                                     format, 1, 1, 1, 1, error)) return false;
        cinemaWidth_ = width;
        cinemaHeight_ = height;
        targets.push_back(&cinemaSwapchain_);
        if (outputSize_) outputSize_(width, height);
    }

    if (hasRuntimeModels_) {
        const auto &views = session_->viewConfiguration();
        if (views.size() != controllerSwapchains_.size()) {
            log("event=VULKAN_CONTROLLER_SWAPCHAIN_UNAVAILABLE reason=stereo-view-count");
            hasRuntimeModels_ = false;
        } else {
            std::vector<OpenXrVulkanSwapchain *> controllerTargets;
            for (size_t eye = 0; eye < controllerSwapchains_.size(); ++eye) {
                const auto [width, height] = controllerLayerSize(views[eye]);
                if (!controllerSwapchains_[eye].swapchain.create(
                        xrInstance_, session_->handle(), width, height,
                        format, 1, 1, 1, 1, error))
                    return false;
                log("event=VULKAN_CONTROLLER_LAYER_SIZE eye=" + std::to_string(eye) +
                    " width=" + std::to_string(width) + " height=" + std::to_string(height) +
                    " recommended=" + std::to_string(views[eye].recommendedImageRectWidth) +
                    "x" + std::to_string(views[eye].recommendedImageRectHeight));
                controllerTargets.push_back(&controllerSwapchains_[eye].swapchain);
            }
            std::string modelError;
            if (!controllerModels_.create(xrInstance_, session_->handle(), session_->space(),
                    vulkan_, controllerTargets,
                    [this](const std::string &message) { log(message); }, &modelError)) {
                log("event=VULKAN_CONTROLLER_MODELS_UNAVAILABLE reason=" + modelError);
                controllerModels_.destroy();
                for (auto &eye : controllerSwapchains_) eye.swapchain.destroy();
                hasRuntimeModels_ = false;
            }
        }
    }

    if (!projection_.create(vulkan_.device(), sourceImage_.view(), targets, error)) return false;
    if (!createUiResources(formats, error)) return false;
    if (commandPool_ == VK_NULL_HANDLE) {
        VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        poolInfo.queueFamilyIndex = vulkan_.queueFamilyIndex();
        poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        VkResult result = vkCreateCommandPool(vulkan_.device(), &poolInfo, nullptr, &commandPool_);
        if (result != VK_SUCCESS) return fail(error, vkError("vkCreateCommandPool", result));
        VkCommandBufferAllocateInfo allocate{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        allocate.commandPool = commandPool_;
        allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocate.commandBufferCount = 1;
        result = vkAllocateCommandBuffers(vulkan_.device(), &allocate, &commandBuffer_);
        if (result != VK_SUCCESS) return fail(error, vkError("vkAllocateCommandBuffers", result));
        VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        result = vkCreateFence(vulkan_.device(), &fenceInfo, nullptr, &frameFence_);
        if (result != VK_SUCCESS) return fail(error, vkError("vkCreateFence", result));
        VkSemaphoreCreateInfo semaphoreInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        result = vkCreateSemaphore(vulkan_.device(), &semaphoreInfo, nullptr, &mpvReady_);
        if (result != VK_SUCCESS) return fail(error, vkError("vkCreateSemaphore", result));
    }
    resourceMode_ = config.mode;
    log("event=VULKAN_TARGETS_READY mode=" + std::to_string(static_cast<int>(config.mode)) +
        " source=" + std::to_string(dimensions.first) + "x" +
        std::to_string(dimensions.second) + " format=" + std::to_string(format) +
        " source-transfer=srgb-encoded output-transfer=" +
        ((format == VK_FORMAT_R8G8B8A8_SRGB || format == VK_FORMAT_B8G8R8A8_SRGB)
            ? "srgb-decode-and-encode" : "preserve-encoded"));
    return true;
}

bool OpenXrVulkanMpvRenderer::Impl::createUiResources(
    const std::vector<int64_t> &formats, std::string *error) {
    std::string candidateError;
    for (VkFormat candidate : {VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_B8G8R8A8_UNORM,
                               VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_R8G8B8A8_UNORM}) {
        if (std::find(formats.begin(), formats.end(), static_cast<int64_t>(candidate)) == formats.end())
            continue;
        if (uiSwapchain_.create(xrInstance_, session_->handle(), kUiWidth, kUiHeight,
                candidate, 1, 1, 1, 1, &candidateError, XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT)) {
            uiFormat_ = candidate;
            break;
        }
        log("event=VULKAN_UI_FORMAT_REJECTED format=" + std::to_string(candidate) +
            " reason=" + candidateError);
    }
    if (uiFormat_ == VK_FORMAT_UNDEFINED)
        return fail(error, "OpenXR runtime has no transferable BGRA/RGBA swapchain for VR panels: " + candidateError);
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = static_cast<VkDeviceSize>(kUiWidth) * kUiHeight * 4;
    info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkResult result = vkCreateBuffer(vulkan_.device(), &info, nullptr, &uiStaging_);
    if (result != VK_SUCCESS) return fail(error, vkError("create VR UI staging buffer", result));
    VkMemoryRequirements requirements{};
    vkGetBufferMemoryRequirements(vulkan_.device(), uiStaging_, &requirements);
    VkPhysicalDeviceMemoryProperties memory{};
    vkGetPhysicalDeviceMemoryProperties(vulkan_.physicalDevice(), &memory);
    uint32_t type = memory.memoryTypeCount;
    for (uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
        if ((requirements.memoryTypeBits & (1u << i)) &&
            (memory.memoryTypes[i].propertyFlags &
             (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
             (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            type = i;
            break;
        }
    }
    if (type == memory.memoryTypeCount) return fail(error, "VR UI staging buffer needs coherent host memory");
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = type;
    result = vkAllocateMemory(vulkan_.device(), &allocation, nullptr, &uiStagingMemory_);
    if (result == VK_SUCCESS)
        result = vkBindBufferMemory(vulkan_.device(), uiStaging_, uiStagingMemory_, 0);
    if (result != VK_SUCCESS) return fail(error, vkError("allocate VR UI staging buffer", result));
    for (size_t panel = 0; panel < uiLayers_.size(); ++panel) {
        auto &layer = uiLayers_[panel];
        layer = {XR_TYPE_COMPOSITION_LAYER_QUAD};
        layer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        layer.space = session_->space();
        layer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        layer.subImage.swapchain = uiSwapchain_.handle();
        layer.subImage.imageRect.offset = {static_cast<int32_t>(panel * kUiPanelWidth),
            static_cast<int32_t>(panel == 0 ? kPlaybackCropY : kViewCropY)};
        layer.subImage.imageRect.extent = {static_cast<int32_t>(kUiPanelWidth),
            static_cast<int32_t>(panel == 0 ? kPlaybackCropHeight : kViewCropHeight)};
        updateUiPanelPose(panel);
    }
    log("event=VULKAN_UI_PANELS_READY format=" + std::to_string(uiFormat_) +
        " resolution=" + std::to_string(kUiWidth) + "x" + std::to_string(kUiHeight));
    return true;
}

bool OpenXrVulkanMpvRenderer::Impl::recordUiUpload(
    VkCommandBuffer command, std::string *error) {
    std::unique_lock<std::mutex> lock(uiFrameMutex_);
    if (uiFrameGeneration_ == uiUploadedGeneration_ ||
        uiFrame_.size() != static_cast<size_t>(kUiWidth) * kUiHeight * 4) return true;
    const uint64_t generation = uiFrameGeneration_;
    void *mapped = nullptr;
    VkResult result = vkMapMemory(vulkan_.device(), uiStagingMemory_, 0,
                                  uiFrame_.size(), 0, &mapped);
    if (result != VK_SUCCESS) return fail(error, vkError("map VR UI frame", result));
    if (uiFormat_ == VK_FORMAT_B8G8R8A8_SRGB || uiFormat_ == VK_FORMAT_B8G8R8A8_UNORM) {
        std::memcpy(mapped, uiFrame_.data(), uiFrame_.size());
    } else {
        auto *out = static_cast<uint8_t *>(mapped);
        for (size_t i = 0; i < uiFrame_.size(); i += 4) {
            out[i] = uiFrame_[i + 2]; out[i + 1] = uiFrame_[i + 1];
            out[i + 2] = uiFrame_[i]; out[i + 3] = uiFrame_[i + 3];
        }
    }
    vkUnmapMemory(vulkan_.device(), uiStagingMemory_);
    lock.unlock();
    uint32_t imageIndex = 0;
    if (!uiSwapchain_.acquire(&imageIndex, error)) return false;
    uiUploadAcquired_ = true;
    VkBufferMemoryBarrier hostBarrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    hostBarrier.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
    hostBarrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    hostBarrier.srcQueueFamilyIndex = hostBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    hostBarrier.buffer = uiStaging_;
    hostBarrier.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_HOST_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                         1, &hostBarrier, 0, nullptr);
    VkImageMemoryBarrier imageBarrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    imageBarrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    imageBarrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    imageBarrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    imageBarrier.srcQueueFamilyIndex = imageBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    imageBarrier.image = uiSwapchain_.image(imageIndex);
    imageBarrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    imageBarrier.subresourceRange.levelCount = 1;
    imageBarrier.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                         0, nullptr, 1, &imageBarrier);
    VkBufferImageCopy copy{};
    copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    copy.imageSubresource.layerCount = 1;
    copy.imageExtent = {kUiWidth, kUiHeight, 1};
    vkCmdCopyBufferToImage(command, uiStaging_, imageBarrier.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    imageBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    imageBarrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
    imageBarrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    imageBarrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr,
                         0, nullptr, 1, &imageBarrier);
    uiUploadedGeneration_ = generation;
    return true;
}

bool OpenXrVulkanMpvRenderer::Impl::finishUiUpload(std::string *error) {
    if (!uiUploadAcquired_) return true;
    uiUploadAcquired_ = false;
    if (!uiSwapchain_.release(error)) return false;
    uiImageValid_ = true;
    return true;
}

void OpenXrVulkanMpvRenderer::Impl::destroyUiResources() {
    uiSwapchain_.destroy();
    if (uiStaging_) vkDestroyBuffer(vulkan_.device(), uiStaging_, nullptr);
    if (uiStagingMemory_) vkFreeMemory(vulkan_.device(), uiStagingMemory_, nullptr);
    uiStaging_ = VK_NULL_HANDLE;
    uiStagingMemory_ = VK_NULL_HANDLE;
    uiFormat_ = VK_FORMAT_UNDEFINED;
    uiImageValid_ = false;
    uiUploadAcquired_ = false;
    uiLayersReported_ = false;
    uiAnchored_ = false;
    uiAnchorOrigin_ = {};
    uiYaw_ = 0.0f;
    uiDrags_ = {};
    screenDrags_ = {};
    screenPlacementValid_ = false;
    uiUploadedGeneration_ = 0;
}

void OpenXrVulkanMpvRenderer::Impl::anchorUiPanels(const std::vector<XrView> &views) {
    if (uiAnchored_ || views.size() < 2) return;
    uiAnchorOrigin_ = {(views[0].pose.position.x + views[1].pose.position.x) * 0.5f,
                       (views[0].pose.position.y + views[1].pose.position.y) * 0.5f,
                       (views[0].pose.position.z + views[1].pose.position.z) * 0.5f};
    const auto &q = views[0].pose.orientation;
    const float forwardX = -2.0f * (q.x * q.z + q.w * q.y);
    const float forwardZ = -(1.0f - 2.0f * (q.x * q.x + q.y * q.y));
    uiYaw_ = std::atan2(-forwardX, -forwardZ);
    for (size_t panel = 0; panel < uiLayers_.size(); ++panel) updateUiPanelPose(panel);
    uiAnchored_ = true;
    log("event=VULKAN_UI_PANELS_ANCHORED origin=" +
        std::to_string(uiAnchorOrigin_.x) + "," +
        std::to_string(uiAnchorOrigin_.y) + "," +
        std::to_string(uiAnchorOrigin_.z) + " yaw=" + std::to_string(uiYaw_));
}

void OpenXrVulkanMpvRenderer::Impl::updateUiPanelPose(size_t panel) {
    if (panel >= uiLayers_.size()) return;
    const auto &placement = uiPanelPlacement_[panel];
    const float c = std::cos(uiYaw_), s = std::sin(uiYaw_);
    auto &layer = uiLayers_[panel];
    layer.pose.position = {uiAnchorOrigin_.x + c * placement.x + s * placement.z,
                           uiAnchorOrigin_.y + placement.y,
                           uiAnchorOrigin_.z - s * placement.x + c * placement.z};
    const float yaw = uiYaw_ + std::atan2(-placement.x, -placement.z);
    layer.pose.orientation = {0.0f, std::sin(yaw * 0.5f), 0.0f,
                              std::cos(yaw * 0.5f)};
    layer.size = {placement.width,
                  placement.width * static_cast<float>(panel == 0 ? kPlaybackCropHeight : kViewCropHeight) / kUiPanelWidth};
}

bool OpenXrVulkanMpvRenderer::Impl::updateSourceImage(bool *rendered) {
    sourceFrameSubmitted_ = false;
    if (rendered) *rendered = false;
    mpv_vulkan_fbo target{};
    target.image = sourceImage_.image();
    target.format = sourceImage_.format();
    target.w = static_cast<int>(sourceImage_.width());
    target.h = static_cast<int>(sourceImage_.height());
    target.usage = sourceImage_.usage();
    target.layout = sourceLayout_;
    target.out_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    target.signal_semaphore = mpvReady_;
    std::string error;
    const auto renderStarted = std::chrono::steady_clock::now();
    const auto result = mpvTarget_->render(&target, &error);
    const auto renderNs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - renderStarted).count());
    mpvCallNs_ += renderNs;
    mpvCallMaxNs_ = std::max(mpvCallMaxNs_, renderNs);
    ++mpvCallSamples_;
    if (result == MpvVulkanTarget::RenderResult::Failed) {
        lastFrameError_ = error;
        return false;
    }
    if (result == MpvVulkanTarget::RenderResult::Submitted) {
        if (target.out_layout == VK_IMAGE_LAYOUT_UNDEFINED) {
            lastFrameError_ = "mpv returned undefined Vulkan source image layout";
            return false;
        }
        sourceLayout_ = target.out_layout;
        sourceImageValid_ = true;
        sourceFrameSubmitted_ = true;
        videoFrameUpdates_.fetch_add(1, std::memory_order_relaxed);
        if (rendered) *rendered = true;
    }
    return true;
}

bool OpenXrVulkanMpvRenderer::Impl::submitAndWait(
    bool mpvRendered, VkPipelineStageFlags waitStage, std::string *error) {
    const auto submitStarted = std::chrono::steady_clock::now();
    VkResult result = vkWaitForFences(vulkan_.device(), 1, &frameFence_, VK_TRUE, UINT64_MAX);
    if (result != VK_SUCCESS) return fail(error, vkError("vkWaitForFences", result));
    result = vkResetFences(vulkan_.device(), 1, &frameFence_);
    if (result != VK_SUCCESS) return fail(error, vkError("vkResetFences", result));
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    if (mpvRendered) {
        submit.waitSemaphoreCount = 1;
        submit.pWaitSemaphores = &mpvReady_;
        submit.pWaitDstStageMask = &waitStage;
    }
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &commandBuffer_;
    {
        std::lock_guard<std::mutex> queueLock(vulkan_.queueMutex());
        result = vkQueueSubmit(vulkan_.queue(), 1, &submit, frameFence_);
    }
    if (result != VK_SUCCESS) return fail(error, vkError("vkQueueSubmit", result));
    result = vkWaitForFences(vulkan_.device(), 1, &frameFence_, VK_TRUE, UINT64_MAX);
    if (result != VK_SUCCESS) return fail(error, vkError("wait Vulkan VR frame", result));
    const auto waitNs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - submitStarted).count());
    gpuWaitNs_ += waitNs;
    gpuWaitMaxNs_ = std::max(gpuWaitMaxNs_, waitNs);
    ++gpuWaitSamples_;
    return true;
}

bool OpenXrVulkanMpvRenderer::Impl::renderImmersive(
    const VrPlaybackConfig &config, const OpenXrVulkanSession::Frame &,
    const std::vector<XrView> &views) {
    if (!sourceImageValid_ || views.size() != eyeSwapchains_.size()) return false;
    controllerOverlayReady_ = false;
    const bool renderControllers = controllerModels_.hasVisibleModels();
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VkResult result = vkResetCommandBuffer(commandBuffer_, 0);
    if (result == VK_SUCCESS) result = vkBeginCommandBuffer(commandBuffer_, &begin);
    if (result != VK_SUCCESS) {
        lastFrameError_ = vkError("begin immersive Vulkan command buffer", result);
        return false;
    }
    if (!projection_.recordSourceReadTransition(
            commandBuffer_, sourceImage_.image(), sourceLayout_, &lastFrameError_)) return false;
    sourceLayout_ = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    std::array<uint32_t, 2> imageIndices{};
    for (uint32_t eye = 0; eye < eyeSwapchains_.size(); ++eye) {
        if (!eyeSwapchains_[eye].swapchain.acquire(&imageIndices[eye], &lastFrameError_)) {
            for (uint32_t acquired = 0; acquired < eye; ++acquired)
                eyeSwapchains_[acquired].swapchain.release(nullptr);
            return false;
        }
        const auto &fov = views[eye].fov;
        VrVulkanProjectionParams params{};
        params.fovTan = {std::tan(fov.angleLeft), std::tan(fov.angleRight),
                         std::tan(fov.angleDown), std::tan(fov.angleUp)};
        params.headOrientation = {views[eye].pose.orientation.x,
                                  views[eye].pose.orientation.y,
                                  views[eye].pose.orientation.z,
                                  views[eye].pose.orientation.w};
        params.controllerAim = {controllerAimDirection_.x, controllerAimDirection_.y,
                                controllerAimDirection_.z,
                                controllerAimValid_ && !cursorOnUi_ ? 1.0f : 0.0f};
        params.contentYaw = config.yawRadians;
        params.projectionType = static_cast<int32_t>(config.projection);
        params.stereoLayout = static_cast<int32_t>(config.stereo);
        params.eyeIndex = static_cast<int32_t>(eye);
        if (!projection_.recordEye(commandBuffer_, eye, imageIndices[eye], params,
                                   &lastFrameError_)) {
            for (uint32_t acquired = 0; acquired <= eye; ++acquired)
                eyeSwapchains_[acquired].swapchain.release(nullptr);
            return false;
        }
        if (renderControllers) {
            uint32_t overlayIndex = 0;
            if (!controllerSwapchains_[eye].swapchain.acquire(&overlayIndex, &lastFrameError_) ||
                !controllerModels_.record(commandBuffer_, eye, overlayIndex, views[eye],
                                          &lastFrameError_)) {
                for (auto &target : eyeSwapchains_)
                    if (target.swapchain.isAcquired()) target.swapchain.release(nullptr);
                for (auto &target : controllerSwapchains_)
                    if (target.swapchain.isAcquired()) target.swapchain.release(nullptr);
                return false;
            }
            controllerSwapchains_[eye].layerView.pose = views[eye].pose;
            controllerSwapchains_[eye].layerView.fov = views[eye].fov;
            controllerSwapchains_[eye].layerView.subImage.swapchain =
                controllerSwapchains_[eye].swapchain.handle();
            controllerSwapchains_[eye].layerView.subImage.imageRect.offset = {0, 0};
            controllerSwapchains_[eye].layerView.subImage.imageRect.extent = {
                static_cast<int32_t>(controllerSwapchains_[eye].swapchain.width()),
                static_cast<int32_t>(controllerSwapchains_[eye].swapchain.height())};
        }
    }
    if (!recordUiUpload(commandBuffer_, &lastFrameError_)) return false;
    result = vkEndCommandBuffer(commandBuffer_);
    if (result != VK_SUCCESS) {
        for (auto &eye : eyeSwapchains_) if (eye.swapchain.isAcquired()) eye.swapchain.release(nullptr);
        for (auto &eye : controllerSwapchains_) if (eye.swapchain.isAcquired()) eye.swapchain.release(nullptr);
        lastFrameError_ = vkError("end immersive Vulkan command buffer", result);
        return false;
    }
    std::string error;
    if (!submitAndWait(sourceFrameSubmitted_, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, &error)) {
        for (auto &eye : eyeSwapchains_) if (eye.swapchain.isAcquired()) eye.swapchain.release(nullptr);
        for (auto &eye : controllerSwapchains_) if (eye.swapchain.isAcquired()) eye.swapchain.release(nullptr);
        lastFrameError_ = error;
        return false;
    }
    if (!finishUiUpload(&lastFrameError_)) return false;
    for (uint32_t eye = 0; eye < eyeSwapchains_.size(); ++eye) {
        auto &target = eyeSwapchains_[eye];
        if (!target.swapchain.release(&lastFrameError_)) return false;
        auto &layerView = target.layerView;
        layerView.pose = views[eye].pose;
        layerView.fov = views[eye].fov;
        layerView.subImage.swapchain = target.swapchain.handle();
        layerView.subImage.imageRect.offset = {0, 0};
        layerView.subImage.imageRect.extent = {
            static_cast<int32_t>(target.swapchain.width()),
            static_cast<int32_t>(target.swapchain.height())};
    }
    for (uint32_t eye = 0; eye < controllerSwapchains_.size() && renderControllers; ++eye) {
        if (!controllerSwapchains_[eye].swapchain.release(&lastFrameError_)) return false;
    }
    controllerOverlayReady_ = renderControllers;
    return true;
}

bool OpenXrVulkanMpvRenderer::Impl::renderCinema(
    const VrPlaybackConfig &config, const OpenXrVulkanSession::Frame &,
    const std::vector<XrView> &views) {
    if (!sourceImageValid_) return false;
    controllerOverlayReady_ = false;
    const bool renderControllers = controllerModels_.hasVisibleModels() &&
        views.size() == controllerSwapchains_.size();
    const bool videoCursorValid = cursorValid_ && !cursorOnUi_;
    const bool cursorChanged = videoCursorValid != cinemaCursorValid_ ||
        (videoCursorValid && (cursorU_ != cinemaCursorU_ || cursorV_ != cinemaCursorV_));
    const bool redrawCinema = !cinemaImageValid_ || sourceFrameSubmitted_ || cursorChanged;
    uint32_t imageIndex = 0;
    if (redrawCinema && !cinemaSwapchain_.acquire(&imageIndex, &lastFrameError_)) return false;
    const auto updateCinemaLayer = [&] {
        const float aspect = config.videoAspect > 0.0f && std::isfinite(config.videoAspect)
            ? config.videoAspect : static_cast<float>(config.videoWidth) /
                std::max(1, config.videoHeight);
        cinemaLayer_ = {XR_TYPE_COMPOSITION_LAYER_QUAD};
        cinemaLayer_.space = session_->space();
        cinemaLayer_.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        cinemaLayer_.subImage.swapchain = cinemaSwapchain_.handle();
        cinemaLayer_.subImage.imageRect.offset = {0, 0};
        cinemaLayer_.subImage.imageRect.extent = {static_cast<int32_t>(cinemaWidth_),
                                                  static_cast<int32_t>(cinemaHeight_)};
        cinemaLayer_.pose.position = {-std::sin(config.yawRadians) * config.distanceMeters,
                                      config.verticalOffsetMeters,
                                      -std::cos(config.yawRadians) * config.distanceMeters};
        cinemaLayer_.pose.orientation = {0.0f, std::sin(config.yawRadians * 0.5f), 0.0f,
                                         std::cos(config.yawRadians * 0.5f)};
        cinemaLayer_.size = {config.widthMeters, config.widthMeters / aspect};
    };
    bool uiUpdateNeeded = false;
    {
        std::lock_guard<std::mutex> lock(uiFrameMutex_);
        uiUpdateNeeded = uiFrameGeneration_ != uiUploadedGeneration_;
    }
    if (!redrawCinema && !renderControllers && !uiUpdateNeeded) {
        updateCinemaLayer();
        return true;
    }
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VkResult result = vkResetCommandBuffer(commandBuffer_, 0);
    if (result == VK_SUCCESS) result = vkBeginCommandBuffer(commandBuffer_, &begin);
    if (result != VK_SUCCESS) {
        if (cinemaSwapchain_.isAcquired()) cinemaSwapchain_.release(nullptr);
        lastFrameError_ = vkError("begin cinema Vulkan command buffer", result);
        return false;
    }
    if (redrawCinema) {
        if (!projection_.recordSourceReadTransition(
                commandBuffer_, sourceImage_.image(), sourceLayout_, &lastFrameError_)) {
            cinemaSwapchain_.release(nullptr);
            return false;
        }
        sourceLayout_ = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VrVulkanProjectionParams params{};
        params.projectionType = 4;
        const float videoAspect = config.videoAspect > 0.0f && std::isfinite(config.videoAspect)
            ? config.videoAspect : static_cast<float>(config.videoWidth) /
                std::max(1, config.videoHeight);
        params.controllerAim = {cursorU_, cursorV_, videoAspect, videoCursorValid ? 1.0f : 0.0f};
        params.eyeIndex = 0;
        if (!projection_.recordEye(commandBuffer_, 0, imageIndex, params, &lastFrameError_)) {
            cinemaSwapchain_.release(nullptr);
            return false;
        }
    }
    if (renderControllers) {
        for (uint32_t eye = 0; eye < controllerSwapchains_.size(); ++eye) {
            uint32_t overlayIndex = 0;
            if (!controllerSwapchains_[eye].swapchain.acquire(&overlayIndex, &lastFrameError_) ||
                !controllerModels_.record(commandBuffer_, eye, overlayIndex, views[eye],
                                          &lastFrameError_)) {
                if (cinemaSwapchain_.isAcquired()) cinemaSwapchain_.release(nullptr);
                for (auto &target : controllerSwapchains_)
                    if (target.swapchain.isAcquired()) target.swapchain.release(nullptr);
                return false;
            }
            auto &layerView = controllerSwapchains_[eye].layerView;
            layerView.pose = views[eye].pose;
            layerView.fov = views[eye].fov;
            layerView.subImage.swapchain = controllerSwapchains_[eye].swapchain.handle();
            layerView.subImage.imageRect.offset = {0, 0};
            layerView.subImage.imageRect.extent = {
                static_cast<int32_t>(controllerSwapchains_[eye].swapchain.width()),
                static_cast<int32_t>(controllerSwapchains_[eye].swapchain.height())};
        }
    }
    if (!recordUiUpload(commandBuffer_, &lastFrameError_)) return false;
    result = vkEndCommandBuffer(commandBuffer_);
    if (result != VK_SUCCESS) {
        if (cinemaSwapchain_.isAcquired()) cinemaSwapchain_.release(nullptr);
        for (auto &target : controllerSwapchains_)
            if (target.swapchain.isAcquired()) target.swapchain.release(nullptr);
        lastFrameError_ = vkError("end cinema Vulkan command buffer", result);
        return false;
    }
    std::string error;
    if (!submitAndWait(redrawCinema && sourceFrameSubmitted_,
                       VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, &error)) {
        if (cinemaSwapchain_.isAcquired()) cinemaSwapchain_.release(nullptr);
        for (auto &target : controllerSwapchains_)
            if (target.swapchain.isAcquired()) target.swapchain.release(nullptr);
        lastFrameError_ = error;
        return false;
    }
    if (!finishUiUpload(&lastFrameError_)) return false;
    if (redrawCinema && !cinemaSwapchain_.release(&lastFrameError_)) return false;
    for (uint32_t eye = 0; eye < controllerSwapchains_.size() && renderControllers; ++eye) {
        if (!controllerSwapchains_[eye].swapchain.release(&lastFrameError_)) return false;
    }
    if (redrawCinema) {
        cinemaImageValid_ = true;
        cinemaCursorValid_ = videoCursorValid;
        cinemaCursorU_ = cursorU_;
        cinemaCursorV_ = cursorV_;
    }
    updateCinemaLayer();
    controllerOverlayReady_ = renderControllers;
    return true;
}

bool OpenXrVulkanMpvRenderer::Impl::updateActions(
    XrTime displayTime, const VrPlaybackConfig &config) {
    if (actionSet_ == XR_NULL_HANDLE || !session_ || !session_->running()) return true;
    XrActiveActionSet active{actionSet_, XR_NULL_PATH};
    XrActionsSyncInfo sync{XR_TYPE_ACTIONS_SYNC_INFO};
    sync.countActiveActionSets = 1;
    sync.activeActionSets = &active;
    XrResult result = xrSyncActions(session_->handle(), &sync);
    if (XR_FAILED(result)) {
        log("event=VULKAN_ACTION_SYNC_FAILED result=" + xrErrorName(xrInstance_, result));
        return true;
    }
    std::array<bool, 2> pressed{};
    std::array<bool, 2> cursorHit{};
    std::array<bool, 2> uiHit{};
    std::array<float, 2> cursorX{0.5f, 0.5f}, cursorY{0.5f, 0.5f};
    controllerAimValid_ = false;
    for (size_t hand = 0; hand < handPaths_.size(); ++hand) {
        uiRayDistances_[hand] = 3.5f;
        controllerTracked_[hand] = false;
        XrActionStateGetInfo selectInfo{XR_TYPE_ACTION_STATE_GET_INFO};
        selectInfo.action = selectAction_;
        selectInfo.subactionPath = handPaths_[hand];
        XrActionStateBoolean select{XR_TYPE_ACTION_STATE_BOOLEAN};
        const XrResult selectResult = xrGetActionStateBoolean(session_->handle(), &selectInfo, &select);
        XrActionStateGetInfo triggerInfo{XR_TYPE_ACTION_STATE_GET_INFO};
        triggerInfo.action = triggerAction_;
        triggerInfo.subactionPath = handPaths_[hand];
        XrActionStateFloat trigger{XR_TYPE_ACTION_STATE_FLOAT};
        const XrResult triggerResult = xrGetActionStateFloat(session_->handle(), &triggerInfo, &trigger);
        const bool down = (XR_SUCCEEDED(selectResult) && select.isActive && select.currentState) ||
            (XR_SUCCEEDED(triggerResult) && trigger.isActive && trigger.currentState >= 0.65f);
        XrActionStateGetInfo gripInfo{XR_TYPE_ACTION_STATE_GET_INFO};
        gripInfo.action = gripAction_;
        gripInfo.subactionPath = handPaths_[hand];
        XrActionStateFloat grip{XR_TYPE_ACTION_STATE_FLOAT};
        const XrResult gripResult = xrGetActionStateFloat(session_->handle(), &gripInfo, &grip);
        const bool gripDown = XR_SUCCEEDED(gripResult) && grip.isActive &&
            grip.currentState >= (controllerGripDown_[hand] ? 0.55f : 0.75f);
        const bool gripPressed = gripDown && !controllerGripDown_[hand];
        controllerGripDown_[hand] = gripDown;
        pressed[hand] = down && !controllerClickDown_[hand] && !gripDown;
        controllerClickDown_[hand] = down;
        if (!gripDown && !down) screenDrags_[hand] = {};
        if (!gripDown && !down && uiDrags_[hand].mode != UiDragMode::Idle) {
            const auto &panel = uiPanelPlacement_[uiDrags_[hand].panel];
            log("event=VULKAN_UI_PANEL_DRAG_END panel=" +
                std::to_string(uiDrags_[hand].panel) + " width=" +
                std::to_string(panel.width) + " position=" +
                std::to_string(panel.x) + "," + std::to_string(panel.y) + "," +
                std::to_string(panel.z));
            uiDrags_[hand] = {};
        }
        if (aimSpaces_[hand] == XR_NULL_HANDLE) continue;
        XrActionStateGetInfo poseInfo{XR_TYPE_ACTION_STATE_GET_INFO};
        poseInfo.action = aimAction_;
        poseInfo.subactionPath = handPaths_[hand];
        XrActionStatePose poseState{XR_TYPE_ACTION_STATE_POSE};
        if (XR_FAILED(xrGetActionStatePose(session_->handle(), &poseInfo, &poseState)) ||
            !poseState.isActive) continue;
        XrSpaceLocation location{XR_TYPE_SPACE_LOCATION};
        if (XR_FAILED(xrLocateSpace(aimSpaces_[hand], session_->space(), displayTime, &location)) ||
            (location.locationFlags & (XR_SPACE_LOCATION_POSITION_VALID_BIT |
                                       XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) !=
                (XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) continue;
        controllerTracked_[hand] = true;
        aimPoses_[hand] = location.pose;
        const auto &q = location.pose.orientation;
        const XrVector3f direction{
            -2.0f * (q.x * q.z + q.w * q.y),
            -2.0f * (q.y * q.z - q.w * q.x),
            -(1.0f - 2.0f * (q.x * q.x + q.y * q.y))};
        if (hand == 1 || !controllerAimValid_) {
            controllerAimDirection_ = direction;
            controllerAimValid_ = true;
        }
        const float cUi = std::cos(uiYaw_), sUi = std::sin(uiYaw_);
        const float localOriginX = cUi * (location.pose.position.x - uiAnchorOrigin_.x) -
                                   sUi * (location.pose.position.z - uiAnchorOrigin_.z);
        const float localOriginY = location.pose.position.y - uiAnchorOrigin_.y;
        const float localOriginZ = sUi * (location.pose.position.x - uiAnchorOrigin_.x) +
                                   cUi * (location.pose.position.z - uiAnchorOrigin_.z);
        const float localDirectionX = cUi * direction.x - sUi * direction.z;
        const float localDirectionZ = sUi * direction.x + cUi * direction.z;
        auto &screenDrag = screenDrags_[hand];
        if (screenDrag.mode != UiDragMode::Idle) {
            const auto &start = screenDrag.start;
            const float yaw = std::atan2(-start.x, -start.z);
            const float c = std::cos(yaw), s = std::sin(yaw);
            const float ox = location.pose.position.x - start.x;
            const float oz = location.pose.position.z - start.z;
            const float dz = s * direction.x + c * direction.z;
            if (std::abs(dz) > 0.001f) {
                const float t = -(s * ox + c * oz) / dz;
                if (t > 0.0f) {
                    const float x = location.pose.position.x + t * direction.x;
                    const float y = location.pose.position.y + t * direction.y;
                    const float z = location.pose.position.z + t * direction.z;
                    if (screenDrag.mode == UiDragMode::Move) {
                        const float nx = x - screenDrag.offsetX;
                        const float nz = z - screenDrag.controllerZ;
                        screenPlacement_.distanceMeters = std::clamp(std::hypot(nx, nz), 0.5f, 12.0f);
                        screenPlacement_.yawRadians = std::atan2(-nx, -nz);
                        screenPlacement_.verticalOffsetMeters = std::clamp(y - screenDrag.offsetY, -2.0f, 2.0f);
                    } else {
                        const float dx = x - start.x, dy = y - start.y, zz = z - start.z;
                        const float radius = std::hypot(c * dx - s * zz, dy);
                        const float initial = std::hypot(screenDrag.hitX, screenDrag.hitY);
                        if (initial > 0.01f)
                            screenPlacement_.widthMeters = std::clamp(start.width * radius / initial, 0.5f, 8.0f);
                    }
                    uiRayDistances_[hand] = std::max(0.02f, t - 0.01f);
                }
            }
            continue;
        }
        auto &drag = uiDrags_[hand];
        if (drag.mode != UiDragMode::Idle) {
            if (localDirectionZ < -0.001f) {
                auto &panel = uiPanelPlacement_[drag.panel];
                if (drag.mode == UiDragMode::Move) {
                    panel.z = std::clamp(drag.start.z + localOriginZ - drag.controllerZ,
                                         -4.0f, -0.65f);
                    const float distance = (panel.z - localOriginZ) / localDirectionZ;
                    if (distance > 0.0f) {
                        panel.x = std::clamp(localOriginX + distance * localDirectionX -
                                             drag.offsetX, -3.0f, 3.0f);
                        panel.y = std::clamp(localOriginY + distance * direction.y -
                                             drag.offsetY, -2.0f, 2.0f);
                        uiRayDistances_[hand] = distance;
                    }
                } else {
                    const float distance = (panel.z - localOriginZ) / localDirectionZ;
                    if (distance > 0.0f) {
                        const float x = localOriginX + distance * localDirectionX;
                        const float y = localOriginY + distance * direction.y;
                        const float sx = drag.hitX >= drag.start.x ? 1.0f : -1.0f;
                        const float sy = drag.hitY >= drag.start.y ? 1.0f : -1.0f;
                        panel.width = std::clamp(drag.start.width + 1.2f *
                            (sx * (x - drag.hitX) + sy * (y - drag.hitY)), 0.55f, 2.4f);
                        uiRayDistances_[hand] = distance;
                    }
                }
                updateUiPanelPose(drag.panel);
            }
            continue;
        }
        if (uiAnchored_ && uiImageValid_ && localDirectionZ < -0.001f) {
            size_t bestPanel = uiLayers_.size();
            float bestDistance = std::numeric_limits<float>::infinity();
            float bestX = 0.0f, bestY = 0.0f, bestU = 0.0f, bestV = 0.0f;
            for (size_t panelIndex = 0; panelIndex < uiLayers_.size(); ++panelIndex) {
                const auto &panel = uiPanelPlacement_[panelIndex];
                const float yaw = std::atan2(-panel.x, -panel.z);
                const float c = std::cos(yaw), s = std::sin(yaw);
                const float ox = localOriginX - panel.x, oz = localOriginZ - panel.z;
                const float planeOriginZ = s * ox + c * oz;
                const float planeDirectionZ = s * localDirectionX + c * localDirectionZ;
                if (std::abs(planeDirectionZ) < 0.001f) continue;
                const float distance = -planeOriginZ / planeDirectionZ;
                if (distance <= 0.0f || distance >= bestDistance) continue;
                const float x = localOriginX + distance * localDirectionX;
                const float y = localOriginY + distance * direction.y;
                const float halfWidth = panel.width * 0.5f;
                const float halfHeight = halfWidth * (panelIndex == 0 ? kPlaybackCropHeight : kViewCropHeight) / kUiPanelWidth;
                const float planeX = c * (x - panel.x) - s *
                    (localOriginZ + distance * localDirectionZ - panel.z);
                const bool nearBottom = y < panel.y - halfHeight &&
                    y >= panel.y - halfHeight - 0.08f && std::abs(planeX) < panel.width * 0.20f;
                if (std::abs(planeX) > halfWidth ||
                    (std::abs(y - panel.y) > halfHeight && !nearBottom)) continue;
                bestPanel = panelIndex;
                bestDistance = distance;
                bestX = x; bestY = y;
                bestU = 0.5f + planeX / panel.width;
                bestV = std::clamp(0.5f - (y - panel.y) / (2.0f * halfHeight), 0.0f, 1.0f);
            }
            if (bestPanel < uiLayers_.size()) {
                cursorHit[hand] = uiHit[hand] = true;
                uiRayDistances_[hand] = std::max(0.02f, bestDistance - 0.01f);
                cursorX[hand] = (static_cast<float>(bestPanel) + bestU) * 0.5f;
                cursorY[hand] = bestPanel == 0 ?
                    (kPlaybackCropY + bestV * kPlaybackCropHeight) / kUiHeight :
                    (kViewCropY + bestV * kViewCropHeight) / kUiHeight;
                const bool corner = (bestU < 0.12f || bestU > 0.88f) &&
                                    (bestV < 0.18f || bestV > 0.82f);
                const bool rail = bestV > 0.88f && bestU > 0.30f && bestU < 0.70f;
                if (gripPressed || (pressed[hand] && (corner || rail))) {
                    drag.mode = corner ? UiDragMode::Resize : UiDragMode::Move;
                    drag.panel = bestPanel;
                    drag.start = uiPanelPlacement_[bestPanel];
                    drag.controllerZ = localOriginZ;
                    drag.offsetX = bestX - drag.start.x;
                    drag.offsetY = bestY - drag.start.y;
                    drag.hitX = bestX; drag.hitY = bestY;
                    log("event=VULKAN_UI_PANEL_DRAG_START panel=" +
                        std::to_string(bestPanel) + " mode=" +
                        (drag.mode == UiDragMode::Move ? "move" : "resize") +
                        " hand=" + std::to_string(hand));
                }
                continue;
            }
        }
        if (config.mode == VrDisplayMode::Cinema) {
            const float c = std::cos(config.yawRadians), s = std::sin(config.yawRadians);
            const XrVector3f center{-s * config.distanceMeters, config.verticalOffsetMeters,
                                    -c * config.distanceMeters};
            const float ox = c * (location.pose.position.x - center.x) -
                             s * (location.pose.position.z - center.z);
            const float oy = location.pose.position.y - center.y;
            const float oz = s * (location.pose.position.x - center.x) +
                             c * (location.pose.position.z - center.z);
            const float dx = c * direction.x - s * direction.z;
            const float dy = direction.y;
            const float dz = s * direction.x + c * direction.z;
            if (dz < -0.001f) {
                const float distance = -oz / dz;
                const float aspect = config.videoAspect > 0.0f ? config.videoAspect :
                    static_cast<float>(config.videoWidth) / std::max(1, config.videoHeight);
                const float panelHeight = config.widthMeters / aspect;
                const float x = ox + distance * dx, y = oy + distance * dy;
                if (distance > 0.0f && std::abs(x) <= config.widthMeters * 0.5f &&
                    std::abs(y) <= panelHeight * 0.5f) {
                    uiRayDistances_[hand] = std::max(0.02f, distance - 0.01f);
                    const bool corner = std::abs(x) > config.widthMeters * 0.42f &&
                                        std::abs(y) > panelHeight * 0.36f;
                    const bool rail = y > panelHeight * 0.40f;
                    if (gripPressed || (pressed[hand] && (corner || rail))) {
                        auto &d = screenDrags_[hand];
                        d.mode = corner ? UiDragMode::Resize : UiDragMode::Move;
                        d.start = {center.x, center.y, center.z, config.widthMeters};
                        const float hx = location.pose.position.x + distance * direction.x;
                        const float hy = location.pose.position.y + distance * direction.y;
                        const float hz = location.pose.position.z + distance * direction.z;
                        d.offsetX = hx - center.x; d.offsetY = hy - center.y;
                        d.controllerZ = hz - center.z;
                        d.hitX = x; d.hitY = y;
                        log(std::string("event=VULKAN_SCREEN_DRAG_START mode=") +
                            (corner ? "resize" : "move"));
                        continue;
                    }
                    cursorHit[hand] = true;
                    cursorX[hand] = 0.5f + x / config.widthMeters;
                    cursorY[hand] = 0.5f - y / panelHeight;
                }
            }
        } else {
            const float cy = std::cos(config.yawRadians), sy = std::sin(config.yawRadians);
            const float x = cy * direction.x + sy * direction.z;
            const float y = direction.y;
            const float z = -sy * direction.x + cy * direction.z;
            float u = 0.5f, v = 0.5f;
            if (config.projection == VrProjectionType::Fisheye) {
                const float theta = std::acos(std::clamp(-z, -1.0f, 1.0f));
                const float radius = theta / 1.57079632679f;
                if (radius <= 1.0f) {
                    const float angle = std::atan2(y, x);
                    u += radius * std::cos(angle) * 0.5f;
                    v -= radius * std::sin(angle) * 0.5f;
                    cursorHit[hand] = true;
                }
            } else {
                const float longitude = std::atan2(x, -z);
                if (config.projection != VrProjectionType::Equirect180 ||
                    std::abs(longitude) <= 1.57079632679f) {
                    const float span = config.projection == VrProjectionType::Equirect180
                        ? 3.14159265359f : 6.28318530718f;
                    u = longitude / span + 0.5f;
                    v = 0.5f - std::asin(std::clamp(y, -1.0f, 1.0f)) / 3.14159265359f;
                    cursorHit[hand] = true;
                }
            }
            if (cursorHit[hand] && (config.stereo == VrStereoLayout::SideBySide ||
                                    config.stereo == VrStereoLayout::SideBySideReversed))
                u = (config.stereo == VrStereoLayout::SideBySide ? 0.0f : 0.5f) + u * 0.5f;
            else if (cursorHit[hand] && (config.stereo == VrStereoLayout::TopBottom ||
                                         config.stereo == VrStereoLayout::TopBottomReversed))
                v = (config.stereo == VrStereoLayout::TopBottom ? 0.5f : 0.0f) + v * 0.5f;
            cursorX[hand] = u;
            cursorY[hand] = v;
        }
    }
    const size_t pointerHand = cursorHit[1] ? 1 : cursorHit[0] ? 0 : 2;
    const bool wasOnUi = cursorOnUi_;
    cursorValid_ = pointerHand < handPaths_.size();
    cursorOnUi_ = cursorValid_ && uiHit[pointerHand];
    if (wasOnUi && !cursorOnUi_ && pointer_) pointer_(-1.0, -1.0, false);
    if (cursorValid_) {
        cursorU_ = cursorX[pointerHand];
        cursorV_ = cursorY[pointerHand];
        const auto now = std::chrono::steady_clock::now();
        if (cursorOnUi_ && pointer_ &&
            (now - lastPointerUpdate_ >= std::chrono::milliseconds(11))) {
            pointer_(cursorU_, cursorV_, false);
            lastPointerUpdate_ = now;
        }
    }
    for (size_t hand = 0; hand < pressed.size(); ++hand) {
        if (!pressed[hand]) continue;
        if (uiDrags_[hand].mode != UiDragMode::Idle || screenDrags_[hand].mode != UiDragMode::Idle) continue;
        if (uiHit[hand] && pointer_) pointer_(cursorX[hand], cursorY[hand], true);
        else if (hand == 1) {
            // The XR render thread must never wait for the mpv core, which
            // can itself be waiting for this thread to render a frame.
            const char *command[] = {"cycle", "pause", nullptr};
            const int result = mpv_command_async(mpv_, 0, command);
            if (result < 0) log("event=VULKAN_CONTROLLER_PAUSE_FAILED result=" +
                                std::to_string(result));
        } else if (input_) input_("seekBack", 0.0);
    }
    return true;
}

bool OpenXrVulkanMpvRenderer::Impl::renderXrFrame(const VrPlaybackConfig &input) {
    if (!screenPlacementValid_ || input.distanceMeters != screenInput_.distanceMeters ||
        input.widthMeters != screenInput_.widthMeters ||
        input.verticalOffsetMeters != screenInput_.verticalOffsetMeters ||
        input.yawRadians != screenInput_.yawRadians) {
        screenPlacement_ = input;
        screenInput_ = input;
        screenPlacementValid_ = true;
    }
    VrPlaybackConfig config = input;
    config.distanceMeters = screenPlacement_.distanceMeters;
    config.widthMeters = screenPlacement_.widthMeters;
    config.verticalOffsetMeters = screenPlacement_.verticalOffsetMeters;
    config.yawRadians = screenPlacement_.yawRadians;
    bool exitRequested = false;
    if (!session_->pollEvents(&exitRequested, &lastFrameError_)) return false;
    if (exitRequested) {
        lastFrameError_ = "OpenXR runtime requested session exit";
        return false;
    }
    if (!session_->running()) return true;
    OpenXrVulkanSession::Frame frame;
    if (!session_->beginFrame(&frame, &lastFrameError_)) return false;
    const bool modelsChanged = session_->consumeRenderModelsChanged();
    if (modelsChanged) log("event=VULKAN_CONTROLLER_REFRESH stage=actions");
    if (!updateActions(frame.predictedDisplayTime, config)) {
        session_->endFrame(frame, {}, nullptr);
        return false;
    }
    config.distanceMeters = screenPlacement_.distanceMeters;
    config.widthMeters = screenPlacement_.widthMeters;
    config.verticalOffsetMeters = screenPlacement_.verticalOffsetMeters;
    config.yawRadians = screenPlacement_.yawRadians;
    if (modelsChanged) log("event=VULKAN_CONTROLLER_REFRESH stage=models");
    controllerModels_.update(frame.predictedDisplayTime, modelsChanged,
                             aimPoses_, controllerTracked_, uiRayDistances_, controllerClickDown_);
    if (modelsChanged) log("event=VULKAN_CONTROLLER_REFRESH stage=complete");
    if (!frame.shouldRender) return session_->endFrame(frame, {}, &lastFrameError_);
    bool mpvRendered = false;
    if (!updateSourceImage(&mpvRendered)) {
        session_->endFrame(frame, {}, nullptr);
        return false;
    }
    if (!sourceImageValid_) return session_->endFrame(frame, {}, &lastFrameError_);
    std::vector<XrCompositionLayerBaseHeader *> layers;
    std::array<XrCompositionLayerProjectionView, 2> controllerProjectionViews{};
    XrCompositionLayerProjection controllerProjection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    if (config.mode == VrDisplayMode::Cinema) {
        std::vector<XrView> views;
        if (!session_->locateViews(frame.predictedDisplayTime, &views, &lastFrameError_)) {
            session_->endFrame(frame, {}, nullptr);
            return false;
        }
        anchorUiPanels(views);
        if (!renderCinema(config, frame, views)) {
            session_->endFrame(frame, {}, nullptr);
            return false;
        }
        layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader *>(&cinemaLayer_));
        if (controllerOverlayReady_) {
            if (!controllerLayerReported_) {
                log("event=VULKAN_CONTROLLER_LAYER_SUBMITTED mode=cinema tracked-left=" +
                    std::to_string(controllerTracked_[0]) + " tracked-right=" +
                    std::to_string(controllerTracked_[1]));
                controllerLayerReported_ = true;
            }
            controllerProjectionViews = {controllerSwapchains_[0].layerView,
                                         controllerSwapchains_[1].layerView};
            controllerProjection.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            controllerProjection.space = session_->space();
            controllerProjection.viewCount = static_cast<uint32_t>(controllerProjectionViews.size());
            controllerProjection.views = controllerProjectionViews.data();
            layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader *>(&controllerProjection));
        }
        if (uiImageValid_) {
            for (auto &layer : uiLayers_)
                layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader *>(&layer));
            if (!uiLayersReported_) {
                log("event=VULKAN_UI_PANELS_SUBMITTED count=2 mode=cinema");
                uiLayersReported_ = true;
            }
        }
        if (controllerOverlayReady_ && uiImageValid_) {
            // Composite the tracked hands/rays in front of both floating panels.
            auto *controller = layers[layers.size() - 3];
            layers.erase(layers.end() - 3);
            layers.push_back(controller);
        }
    } else {
        std::vector<XrView> views;
        if (!session_->locateViews(frame.predictedDisplayTime, &views, &lastFrameError_) ||
            !renderImmersive(config, frame, views)) {
            session_->endFrame(frame, {}, nullptr);
            return false;
        }
        anchorUiPanels(views);
        XrCompositionLayerProjection projectionLayer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        projectionLayer.space = session_->space();
        projectionLayer.viewCount = static_cast<uint32_t>(eyeSwapchains_.size());
        projectionLayer.views = &eyeSwapchains_[0].layerView;
        // Eye views are not contiguous because the swapchain wrapper sits
        // between them; build the OpenXR view array explicitly.
        std::array<XrCompositionLayerProjectionView, 2> layerViews{
            eyeSwapchains_[0].layerView, eyeSwapchains_[1].layerView};
        projectionLayer.views = layerViews.data();
        layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader *>(&projectionLayer));
        if (controllerOverlayReady_) {
            if (!controllerLayerReported_) {
                log("event=VULKAN_CONTROLLER_LAYER_SUBMITTED mode=immersive tracked-left=" +
                    std::to_string(controllerTracked_[0]) + " tracked-right=" +
                    std::to_string(controllerTracked_[1]));
                controllerLayerReported_ = true;
            }
            controllerProjectionViews = {controllerSwapchains_[0].layerView,
                                         controllerSwapchains_[1].layerView};
            controllerProjection.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            controllerProjection.space = session_->space();
            controllerProjection.viewCount = static_cast<uint32_t>(controllerProjectionViews.size());
            controllerProjection.views = controllerProjectionViews.data();
            layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader *>(&controllerProjection));
        }
        if (uiImageValid_) {
            for (auto &layer : uiLayers_)
                layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader *>(&layer));
            if (!uiLayersReported_) {
                log("event=VULKAN_UI_PANELS_SUBMITTED count=2 mode=immersive");
                uiLayersReported_ = true;
            }
        }
        if (controllerOverlayReady_ && uiImageValid_) {
            // Keep the runtime controller visuals above the floating UI.
            auto *controller = layers[layers.size() - 3];
            layers.erase(layers.end() - 3);
            layers.push_back(controller);
        }
        if (!session_->endFrame(frame, layers, &lastFrameError_)) return false;
        if (mpvRendered) mpvTarget_->reportSwap();
        ++xrFrameCount_;
        return true;
    }
    if (!session_->endFrame(frame, layers, &lastFrameError_)) return false;
    if (mpvRendered) mpvTarget_->reportSwap();
    ++xrFrameCount_;
    return true;
}

void OpenXrVulkanMpvRenderer::Impl::destroySessionResources() {
    if (vulkan_.device() != VK_NULL_HANDLE) {
        std::lock_guard<std::mutex> queueLock(vulkan_.queueMutex());
        vkDeviceWaitIdle(vulkan_.device());
    }
    controllerModels_.destroy();
    projection_.destroy();
    for (auto &eye : eyeSwapchains_) eye.swapchain.destroy();
    for (auto &eye : controllerSwapchains_) eye.swapchain.destroy();
    cinemaSwapchain_.destroy();
    destroyUiResources();
    sourceImage_.destroy();
    for (auto &space : aimSpaces_) {
        if (space != XR_NULL_HANDLE) xrDestroySpace(space);
        space = XR_NULL_HANDLE;
    }
    if (session_) session_->destroy();
    session_.reset();
    if (actionSet_ != XR_NULL_HANDLE) xrDestroyActionSet(actionSet_);
    actionSet_ = XR_NULL_HANDLE;
    aimAction_ = selectAction_ = triggerAction_ = gripAction_ = XR_NULL_HANDLE;
    if (commandPool_ != VK_NULL_HANDLE) vkDestroyCommandPool(vulkan_.device(), commandPool_, nullptr);
    commandPool_ = VK_NULL_HANDLE;
    commandBuffer_ = VK_NULL_HANDLE;
    if (frameFence_ != VK_NULL_HANDLE) vkDestroyFence(vulkan_.device(), frameFence_, nullptr);
    frameFence_ = VK_NULL_HANDLE;
    if (mpvReady_ != VK_NULL_HANDLE) vkDestroySemaphore(vulkan_.device(), mpvReady_, nullptr);
    mpvReady_ = VK_NULL_HANDLE;
    sourceImageValid_ = cinemaImageValid_ = false;
    controllerOverlayReady_ = false;
    controllerLayerReported_ = false;
    sourceFrameSubmitted_ = false;
    sourceLayout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    resourceMode_ = VrDisplayMode::Flat;
    if (outputSize_) outputSize_(0, 0);
}

void OpenXrVulkanMpvRenderer::Impl::destroyGraphics() {
    destroySessionResources();
    mpvTarget_.reset();
    vulkan_.destroy();
    if (xrInstance_ != XR_NULL_HANDLE) xrDestroyInstance(xrInstance_);
    xrInstance_ = XR_NULL_HANDLE;
    xrSystem_ = XR_NULL_SYSTEM_ID;
}

void OpenXrVulkanMpvRenderer::Impl::finishInitialization(
    bool success, const std::string &error) {
    std::lock_guard<std::mutex> lock(mutex_);
    initialized_ = true;
    if (!success) initializeError_ = error;
    cv_.notify_all();
}

bool OpenXrVulkanMpvRenderer::Impl::failInit(const std::string &reason) {
    initializeError_ = reason;
    log("event=VULKAN_RENDERER_INIT_FAILED reason=" + reason);
    return false;
}

bool OpenXrVulkanMpvRenderer::Impl::fail(
    std::string *error, const std::string &reason) const {
    if (error) *error = reason;
    return false;
}

bool OpenXrVulkanMpvRenderer::Impl::isStopping() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stopping_;
}

void OpenXrVulkanMpvRenderer::Impl::log(const std::string &message) const {
    if (log_) log_(message);
}

OpenXrVulkanMpvRenderer::OpenXrVulkanMpvRenderer(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

OpenXrVulkanMpvRenderer::~OpenXrVulkanMpvRenderer() = default;

std::unique_ptr<OpenXrVulkanMpvRenderer> OpenXrVulkanMpvRenderer::create(
    mpv_handle *mpv, Window, LogCallback log, InputCallback input,
    PointerCallback pointer, OutputSizeCallback outputSize, std::string *error) {
    if (!mpv) {
        if (error) *error = "Vulkan renderer requires an mpv handle";
        return nullptr;
    }
    auto impl = std::make_unique<Impl>(mpv, std::move(log), std::move(input),
                                       std::move(pointer), std::move(outputSize));
    if (!impl->start(error)) return nullptr;
    return std::unique_ptr<OpenXrVulkanMpvRenderer>(
        new OpenXrVulkanMpvRenderer(std::move(impl)));
}

bool OpenXrVulkanMpvRenderer::setConfig(const VrPlaybackConfig &config, std::string *error) {
    return impl_ && impl_->setConfig(config, error);
}

bool OpenXrVulkanMpvRenderer::isRunning() const {
    return impl_ && impl_->isRunning();
}

uint64_t OpenXrVulkanMpvRenderer::videoFrameUpdateCount() const {
    return impl_ ? impl_->videoFrameUpdateCount() : 0;
}

bool OpenXrVulkanMpvRenderer::setUiFrame(
    const uint8_t *bgra, uint32_t width, uint32_t height, uint32_t stride) {
    return impl_ && impl_->setUiFrame(bgra, width, height, stride);
}

void OpenXrVulkanMpvRenderer::stop() {
    if (impl_) impl_->stop();
}

} // namespace nuvio
