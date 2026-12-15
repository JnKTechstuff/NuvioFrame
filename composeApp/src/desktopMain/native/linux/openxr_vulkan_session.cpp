#include "openxr_vulkan_session.h"
#include "openxr_render_model_compat.h"

#include <algorithm>
#include <chrono>
#include <thread>
#include <utility>

namespace nuvio {
namespace {

std::string xrErrorName(XrInstance instance, XrResult result) {
    char buffer[XR_MAX_RESULT_STRING_SIZE]{};
    if (instance != XR_NULL_HANDLE && XR_SUCCEEDED(xrResultToString(instance, result, buffer))) {
        return buffer;
    }
    return std::to_string(static_cast<int>(result));
}

const char *stateName(XrSessionState state) {
    switch (state) {
        case XR_SESSION_STATE_UNKNOWN: return "UNKNOWN";
        case XR_SESSION_STATE_IDLE: return "IDLE";
        case XR_SESSION_STATE_READY: return "READY";
        case XR_SESSION_STATE_SYNCHRONIZED: return "SYNCHRONIZED";
        case XR_SESSION_STATE_VISIBLE: return "VISIBLE";
        case XR_SESSION_STATE_FOCUSED: return "FOCUSED";
        case XR_SESSION_STATE_STOPPING: return "STOPPING";
        case XR_SESSION_STATE_EXITING: return "EXITING";
        case XR_SESSION_STATE_LOSS_PENDING: return "LOSS_PENDING";
        default: return "UNRECOGNIZED";
    }
}

} // namespace

OpenXrVulkanSession::~OpenXrVulkanSession() {
    destroy();
}

bool OpenXrVulkanSession::create(XrInstance instance, XrSystemId system,
                                const OpenXrVulkanContext &vulkan,
                                std::string *error) {
    destroy();
    instance_ = instance;
    system_ = system;
    if (instance_ == XR_NULL_HANDLE || system_ == XR_NULL_SYSTEM_ID ||
        vulkan.instance() == VK_NULL_HANDLE || vulkan.device() == VK_NULL_HANDLE) {
        return fail(error, "create Vulkan OpenXR session with invalid instance/system/device");
    }

    XrGraphicsBindingVulkan2KHR binding = vulkan.graphicsBinding();
    XrSessionCreateInfo sessionInfo{XR_TYPE_SESSION_CREATE_INFO};
    sessionInfo.next = &binding;
    sessionInfo.systemId = system_;
    XrResult result = xrCreateSession(instance_, &sessionInfo, &session_);
    if (XR_FAILED(result)) {
        const std::string message = "xrCreateSession(Vulkan2): " + xrErrorName(instance_, result);
        destroy();
        return fail(error, message);
    }

    uint32_t viewCount = 0;
    result = xrEnumerateViewConfigurationViews(
        instance_, system_, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
        0, &viewCount, nullptr);
    if (XR_FAILED(result) || viewCount < 2) {
        const std::string message = XR_FAILED(result)
            ? "enumerate OpenXR stereo views: " + xrErrorName(instance_, result)
            : "OpenXR runtime did not report a stereo view configuration";
        destroy();
        return fail(error, message);
    }
    views_.resize(viewCount);
    for (auto &view : views_) view.type = XR_TYPE_VIEW_CONFIGURATION_VIEW;
    result = xrEnumerateViewConfigurationViews(
        instance_, system_, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
        viewCount, &viewCount, views_.data());
    if (XR_FAILED(result) || viewCount != views_.size()) {
        const std::string message = XR_FAILED(result)
            ? "read OpenXR stereo views: " + xrErrorName(instance_, result)
            : "OpenXR stereo view count changed during enumeration";
        destroy();
        return fail(error, message);
    }

    uint32_t blendCount = 0;
    result = xrEnumerateEnvironmentBlendModes(
        instance_, system_, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
        0, &blendCount, nullptr);
    if (XR_FAILED(result)) {
        const std::string message = "enumerate OpenXR environment blend modes: " +
            xrErrorName(instance_, result);
        destroy();
        return fail(error, message);
    }
    std::vector<XrEnvironmentBlendMode> blendModes(blendCount);
    result = xrEnumerateEnvironmentBlendModes(
        instance_, system_, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
        blendCount, &blendCount, blendModes.data());
    if (XR_FAILED(result) ||
        std::find(blendModes.begin(), blendModes.end(), XR_ENVIRONMENT_BLEND_MODE_OPAQUE) == blendModes.end()) {
        const std::string message = XR_FAILED(result)
            ? "read OpenXR environment blend modes: " + xrErrorName(instance_, result)
            : "OpenXR runtime lacks opaque blend mode; passthrough must remain runtime-controlled";
        destroy();
        return fail(error, message);
    }
    blendMode_ = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;

    XrReferenceSpaceCreateInfo spaceInfo{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    spaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    spaceInfo.poseInReferenceSpace.orientation.w = 1.0f;
    result = xrCreateReferenceSpace(session_, &spaceInfo, &space_);
    if (XR_FAILED(result)) {
        const std::string message = "create OpenXR LOCAL reference space: " +
            xrErrorName(instance_, result);
        destroy();
        return fail(error, message);
    }
    log("event=OPENXR_VULKAN_SESSION_READY views=" + std::to_string(views_.size()) +
        " left-recommended=" + std::to_string(views_[0].recommendedImageRectWidth) + "x" +
        std::to_string(views_[0].recommendedImageRectHeight) +
        " blend=opaque Vulkan-device=" + vulkan.deviceName());
    return true;
}

void OpenXrVulkanSession::destroy() {
    if (session_ != XR_NULL_HANDLE && frameBegun_) {
        std::vector<XrCompositionLayerBaseHeader *> noLayers;
        finishFrame(activeFrame_, noLayers, nullptr);
    }
    if (session_ != XR_NULL_HANDLE && running_) {
        xrRequestExitSession(session_);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (running_ && std::chrono::steady_clock::now() < deadline) {
            bool exitRequested = false;
            if (!pollEvents(&exitRequested, nullptr)) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        if (running_) xrEndSession(session_);
    }
    running_ = false;
    frameBegun_ = false;
    if (space_ != XR_NULL_HANDLE) xrDestroySpace(space_);
    if (session_ != XR_NULL_HANDLE) xrDestroySession(session_);
    space_ = XR_NULL_HANDLE;
    session_ = XR_NULL_HANDLE;
    instance_ = XR_NULL_HANDLE;
    system_ = XR_NULL_SYSTEM_ID;
    state_ = XR_SESSION_STATE_UNKNOWN;
    views_.clear();
    activeFrame_ = {};
}

bool OpenXrVulkanSession::pollEvents(bool *exitRequested, std::string *error) {
    if (exitRequested) *exitRequested = false;
    if (instance_ == XR_NULL_HANDLE || session_ == XR_NULL_HANDLE) {
        return fail(error, "poll OpenXR events without an active Vulkan session");
    }
    for (;;) {
        XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
        const XrResult result = xrPollEvent(instance_, &event);
        if (result == XR_EVENT_UNAVAILABLE) return true;
        if (XR_FAILED(result)) {
            return fail(error, "xrPollEvent: " + xrErrorName(instance_, result));
        }
        if (event.type == XR_TYPE_EVENT_DATA_INTERACTION_RENDER_MODELS_CHANGED_EXT) {
            renderModelsChanged_ = true;
            log("event=OPENXR_RUNTIME_CONTROLLER_MODELS_CHANGED");
            continue;
        }
        if (event.type != XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) continue;
        const auto &changed = reinterpret_cast<const XrEventDataSessionStateChanged &>(event);
        if (changed.session != session_) continue;
        state_ = changed.state;
        log(std::string("event=OPENXR_VULKAN_SESSION_STATE state=") + stateName(state_) +
            " time=" + std::to_string(changed.time));
        if (state_ == XR_SESSION_STATE_READY && !running_) {
            XrSessionBeginInfo beginInfo{XR_TYPE_SESSION_BEGIN_INFO};
            beginInfo.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
            const XrResult beginResult = xrBeginSession(session_, &beginInfo);
            if (XR_FAILED(beginResult)) {
                return fail(error, "xrBeginSession: " + xrErrorName(instance_, beginResult));
            }
            running_ = true;
        } else if (state_ == XR_SESSION_STATE_STOPPING && running_) {
            const XrResult endResult = xrEndSession(session_);
            if (XR_FAILED(endResult)) {
                return fail(error, "xrEndSession: " + xrErrorName(instance_, endResult));
            }
            running_ = false;
        } else if (state_ == XR_SESSION_STATE_EXITING || state_ == XR_SESSION_STATE_LOSS_PENDING) {
            if (exitRequested) *exitRequested = true;
        }
    }
}

bool OpenXrVulkanSession::beginFrame(Frame *frame, std::string *error) {
    if (!frame || !running_ || frameBegun_) {
        return fail(error, "OpenXR Vulkan begin-frame called in an invalid session state");
    }
    XrFrameWaitInfo waitInfo{XR_TYPE_FRAME_WAIT_INFO};
    XrFrameState state{XR_TYPE_FRAME_STATE};
    XrResult result = xrWaitFrame(session_, &waitInfo, &state);
    if (XR_FAILED(result)) return fail(error, "xrWaitFrame: " + xrErrorName(instance_, result));
    XrFrameBeginInfo beginInfo{XR_TYPE_FRAME_BEGIN_INFO};
    result = xrBeginFrame(session_, &beginInfo);
    if (XR_FAILED(result)) return fail(error, "xrBeginFrame: " + xrErrorName(instance_, result));
    frameBegun_ = true;
    activeFrame_ = {state.predictedDisplayTime, state.predictedDisplayPeriod, state.shouldRender == XR_TRUE};
    *frame = activeFrame_;
    return true;
}

bool OpenXrVulkanSession::locateViews(XrTime displayTime, std::vector<XrView> *views,
                                      std::string *error) const {
    if (!views || session_ == XR_NULL_HANDLE || space_ == XR_NULL_HANDLE || views_.empty()) {
        return fail(error, "locate OpenXR Vulkan views without a valid session or output");
    }
    views->resize(views_.size());
    for (auto &view : *views) view.type = XR_TYPE_VIEW;
    XrViewState viewState{XR_TYPE_VIEW_STATE};
    XrViewLocateInfo locateInfo{XR_TYPE_VIEW_LOCATE_INFO};
    locateInfo.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    locateInfo.displayTime = displayTime;
    locateInfo.space = space_;
    uint32_t count = 0;
    const XrResult result = xrLocateViews(session_, &locateInfo, &viewState,
        static_cast<uint32_t>(views->size()), &count, views->data());
    if (XR_FAILED(result)) return fail(error, "xrLocateViews: " + xrErrorName(instance_, result));
    if (count != views->size() ||
        !(viewState.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT) ||
        !(viewState.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT)) {
        return fail(error, "OpenXR view count or tracking flags are invalid");
    }
    return true;
}

bool OpenXrVulkanSession::endFrame(
    const Frame &frame, const std::vector<XrCompositionLayerBaseHeader *> &layers,
    std::string *error) {
    if (!frameBegun_ || frame.predictedDisplayTime != activeFrame_.predictedDisplayTime) {
        return fail(error, "OpenXR Vulkan end-frame does not match the active frame");
    }
    return finishFrame(frame, layers, error);
}

bool OpenXrVulkanSession::finishFrame(
    const Frame &frame, const std::vector<XrCompositionLayerBaseHeader *> &layers,
    std::string *error) {
    XrFrameEndInfo endInfo{XR_TYPE_FRAME_END_INFO};
    endInfo.displayTime = frame.predictedDisplayTime;
    endInfo.environmentBlendMode = blendMode_;
    endInfo.layerCount = static_cast<uint32_t>(layers.size());
    endInfo.layers = layers.empty() ? nullptr : layers.data();
    const XrResult result = xrEndFrame(session_, &endInfo);
    if (XR_FAILED(result)) return fail(error, "xrEndFrame: " + xrErrorName(instance_, result));
    frameBegun_ = false;
    activeFrame_ = {};
    return true;
}

bool OpenXrVulkanSession::fail(std::string *error, const std::string &message) const {
    if (error) *error = message;
    log("event=OPENXR_VULKAN_SESSION_ERROR reason=" + message);
    return false;
}

void OpenXrVulkanSession::log(const std::string &message) const {
    if (log_) log_(message);
}

} // namespace nuvio
