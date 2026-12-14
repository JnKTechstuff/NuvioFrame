#define XR_USE_GRAPHICS_API_OPENGL
#define XR_USE_PLATFORM_XLIB
#define GL_GLEXT_PROTOTYPES

#include "openxr_mpv_renderer.h"

#include <GL/gl.h>
#include <GL/glext.h>
#include <GL/glx.h>
#include <X11/Xutil.h>
#include <mpv/render.h>
#include <mpv/render_gl.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace nuvio {
namespace {

constexpr int kMaxSourceTextureDimension = 4096;
constexpr int64_t kMaxSourceTexturePixels = 16 * 1024 * 1024;
constexpr int64_t kGlRgba8 = 0x8058;

void *getGlProc(void *, const char *name) {
    return reinterpret_cast<void *>(glXGetProcAddressARB(
        reinterpret_cast<const GLubyte *>(name)));
}

std::pair<int, int> sourceTextureSize(int width, int height) {
    width = std::clamp(width, 1, kMaxSourceTextureDimension);
    height = std::clamp(height, 1, kMaxSourceTextureDimension);
    const double scale = std::min(1.0, std::sqrt(
        static_cast<double>(kMaxSourceTexturePixels) / (static_cast<double>(width) * height)));
    return {std::max(1, static_cast<int>(width * scale)),
            std::max(1, static_cast<int>(height * scale))};
}

std::string xrError(XrInstance instance, XrResult result) {
    char text[XR_MAX_RESULT_STRING_SIZE]{};
    if (instance != XR_NULL_HANDLE && XR_SUCCEEDED(xrResultToString(instance, result, text))) {
        return text;
    }
    return std::to_string(static_cast<int>(result));
}

const char *xrSessionStateName(XrSessionState state) {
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

GLuint compileShader(GLenum type, const char *source, std::string *error) {
    const GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint compiled = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    if (compiled == GL_TRUE) return shader;
    GLint length = 0;
    glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &length);
    std::string log(static_cast<size_t>(std::max(1, length)), '\0');
    glGetShaderInfoLog(shader, length, nullptr, log.data());
    if (error) *error = "OpenGL shader compile failed: " + log;
    glDeleteShader(shader);
    return 0;
}

GLuint createProjectionProgram(std::string *error) {
    static constexpr char vertexSource[] = R"GLSL(
#version 120
varying vec2 uv;
void main() {
    gl_Position = gl_Vertex;
    uv = gl_Vertex.xy * 0.5 + 0.5;
}
)GLSL";
    static constexpr char fragmentSource[] = R"GLSL(
#version 120
uniform sampler2D videoTexture;
uniform int projectionType;
uniform int stereoLayout;
uniform int eyeIndex;
uniform vec4 fovTan;
uniform vec4 headOrientation;
uniform float contentYaw;
uniform vec4 controllerAim;
varying vec2 uv;
void main() {
    float tx = mix(fovTan.x, fovTan.y, uv.x);
    float ty = mix(fovTan.z, fovTan.w, uv.y);
    vec3 ray = normalize(vec3(tx, ty, -1.0));
    ray += 2.0 * cross(headOrientation.xyz,
                       cross(headOrientation.xyz, ray) + headOrientation.w * ray);
    float cy = cos(contentYaw);
    float sy = sin(contentYaw);
    ray = vec3(cy * ray.x + sy * ray.z, ray.y, -sy * ray.x + cy * ray.z);
    vec2 sampleUv;
    if (projectionType == 3) {
        float theta = acos(clamp(-ray.z, -1.0, 1.0));
        float radius = theta / 1.57079632679;
        if (radius > 1.0) { gl_FragColor = vec4(0.0, 0.0, 0.0, 1.0); return; }
        float azimuth = atan(ray.y, ray.x);
        sampleUv = vec2(0.5 + radius * cos(azimuth) * 0.5,
                        0.5 + radius * sin(azimuth) * 0.5);
    } else {
        float longitude = atan(ray.x, -ray.z);
        float latitude = asin(clamp(ray.y, -1.0, 1.0));
        if (projectionType == 1 && abs(longitude) > 1.57079632679) {
            gl_FragColor = vec4(0.0, 0.0, 0.0, 1.0); return;
        }
        float span = projectionType == 1 ? 3.14159265359 : 6.28318530718;
        sampleUv = vec2(longitude / span + 0.5,
                        0.5 + latitude / 3.14159265359);
    }
    if (stereoLayout == 1 || stereoLayout == 2) {
        float leftEye = stereoLayout == 1 ? 0.0 : 1.0;
        float eyeStart = (float(eyeIndex) == leftEye) ? 0.0 : 0.5;
        sampleUv.x = eyeStart + sampleUv.x * 0.5;
    } else if (stereoLayout == 3 || stereoLayout == 4) {
        float leftEyeTop = stereoLayout == 3 ? 0.0 : 1.0;
        float eyeStart = (float(eyeIndex) == leftEyeTop) ? 0.5 : 0.0;
        sampleUv.y = eyeStart + sampleUv.y * 0.5;
    }
    if (sampleUv.x < 0.0 || sampleUv.x > 1.0 || sampleUv.y < 0.0 || sampleUv.y > 1.0) {
        gl_FragColor = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }
    vec4 color = texture2D(videoTexture, sampleUv);
    vec3 aimRay = vec3(cy * controllerAim.x + sy * controllerAim.z,
                       controllerAim.y,
                       -sy * controllerAim.x + cy * controllerAim.z);
    if (controllerAim.w > 0.5 && dot(ray, normalize(aimRay)) > 0.99975) {
        color = vec4(0.15, 0.95, 0.75, 1.0);
    }
    gl_FragColor = color;
}
)GLSL";
    GLuint vertex = compileShader(GL_VERTEX_SHADER, vertexSource, error);
    if (!vertex) return 0;
    GLuint fragment = compileShader(GL_FRAGMENT_SHADER, fragmentSource, error);
    if (!fragment) {
        glDeleteShader(vertex);
        return 0;
    }
    GLuint program = glCreateProgram();
    glAttachShader(program, vertex);
    glAttachShader(program, fragment);
    glLinkProgram(program);
    glDeleteShader(vertex);
    glDeleteShader(fragment);
    GLint linked = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (linked == GL_TRUE) return program;
    GLint length = 0;
    glGetProgramiv(program, GL_INFO_LOG_LENGTH, &length);
    std::string log(static_cast<size_t>(std::max(1, length)), '\0');
    glGetProgramInfoLog(program, length, nullptr, log.data());
    if (error) *error = "OpenGL projection program link failed: " + log;
    glDeleteProgram(program);
    return 0;
}

} // namespace

class OpenXrMpvRenderer::Impl {
public:
    Impl(mpv_handle *mpv, Window hostWindow, LogCallback log, InputCallback input, PointerCallback pointer)
        : mpv_(mpv), hostWindow_(hostWindow), log_(std::move(log)),
          input_(std::move(input)), pointer_(std::move(pointer)) {}

    ~Impl() { stop(); }

    bool start(std::string *error) {
        thread_ = std::thread([this] { renderThread(); });
        std::unique_lock<std::mutex> lock(mutex_);
        if (!cv_.wait_for(lock, std::chrono::seconds(10), [this] { return initialized_; })) {
            lock.unlock();
            stop();
            if (error) *error = "OpenGL render thread startup timed out";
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
        uint64_t requestedRevision;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopping_) {
                if (error) *error = "OpenXR renderer is stopping";
                return false;
            }
            config_ = config;
            requestedRevision = ++configRevision_;
        }
        cv_.notify_all();
        std::unique_lock<std::mutex> lock(mutex_);
        if (!cv_.wait_for(lock, std::chrono::seconds(10), [this, requestedRevision] {
                return stopping_ || appliedRevision_ >= requestedRevision;
            })) {
            if (error) *error = "OpenXR mode transition timed out";
            return false;
        }
        if (stopping_ || config_.mode != config.mode) {
            if (error) *error = transitionError_.empty() ? "OpenXR mode transition failed" : transitionError_;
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
        if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id()) {
            thread_.join();
        }
    }

    bool isRunning() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return !stopping_ && initialized_;
    }

    uint64_t videoFrameUpdateCount() const {
        return videoFrameUpdateCount_.load(std::memory_order_relaxed);
    }

private:
    struct Swapchain {
        XrSwapchain handle = XR_NULL_HANDLE;
        uint32_t width = 0;
        uint32_t height = 0;
        std::vector<XrSwapchainImageOpenGLKHR> images;
    };

    static void mpvUpdate(void *opaque) {
        auto *self = static_cast<Impl *>(opaque);
        self->frameDirty_.store(true);
        self->cv_.notify_one();
    }

    void renderThread() {
        if (!createGlx()) {
            finishInitialization(false, initializeError_);
            destroyGlx();
            return;
        }
        const char *apiType = MPV_RENDER_API_TYPE_OPENGL;
        mpv_opengl_init_params glParams{getGlProc, nullptr};
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_API_TYPE, const_cast<char *>(apiType)},
            {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &glParams},
            {MPV_RENDER_PARAM_INVALID, nullptr},
        };
        const int createResult = mpv_render_context_create(&mpvRender_, mpv_, params);
        if (createResult < 0 || !mpvRender_) {
            initializeError_ = std::string("mpv OpenGL render context failed: ") +
                               mpv_error_string(createResult);
            finishInitialization(false, initializeError_);
            destroyGlx();
            return;
        }
        mpv_render_context_set_update_callback(mpvRender_, mpvUpdate, this);
        const char *glVersion = reinterpret_cast<const char *>(glGetString(GL_VERSION));
        const char *glVendor = reinterpret_cast<const char *>(glGetString(GL_VENDOR));
        const char *glRenderer = reinterpret_cast<const char *>(glGetString(GL_RENDERER));
        log("event=MPV_RENDER_CONTEXT_READY api=opengl GL=" + std::string(glVersion ? glVersion : "unknown") +
            " vendor=" + (glVendor ? glVendor : "unknown") +
            " renderer=" + (glRenderer ? glRenderer : "unknown"));
        finishInitialization(true, {});

        auto nextFlatFrame = std::chrono::steady_clock::now();
        auto nextRenderHealth = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        uint64_t flatFrames = 0;
        uint64_t xrFrames = 0;
        uint64_t renderFailures = 0;
        double totalRenderMs = 0.0;
        double maxRenderMs = 0.0;
        while (!isStopping()) {
            VrPlaybackConfig config;
            uint64_t revision = 0;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                config = config_;
                revision = configRevision_;
            }

            if (revision > appliedRevision_) {
                const bool modeChanged = config.mode != lastAppliedMode_;
                std::string transitionError;
                bool applied = true;
                if (config.mode == VrDisplayMode::Flat) {
                    destroyOpenXr();
                } else {
                    applied = ensureOpenXr(config, &transitionError);
                }
                if (!applied) {
                    destroyOpenXr();
                    log("OpenXR activation failed: " + transitionError + "; reverting to flat output");
                    config.mode = VrDisplayMode::Flat;
                    std::lock_guard<std::mutex> lock(mutex_);
                    config_ = config;
                }
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    transitionError_ = transitionError;
                    appliedRevision_ = revision;
                }
                lastAppliedMode_ = config.mode;
                if (applied && modeChanged) {
                    if (config.mode == VrDisplayMode::Flat) {
                        log("playback returned to flat mode");
                    } else {
                        log("OpenXR playback mode active: " + std::to_string(static_cast<int>(config.mode)));
                    }
                }
                cv_.notify_all();
            }

            if (config.mode != VrDisplayMode::Flat && xrSession_ != XR_NULL_HANDLE) {
                const bool wasRunning = sessionRunning_;
                const auto frameStart = std::chrono::steady_clock::now();
                const bool rendered = renderXrFrame(config);
                const double renderMs = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - frameStart).count();
                if (rendered && wasRunning) {
                    ++xrFrames;
                    totalRenderMs += renderMs;
                    maxRenderMs = std::max(maxRenderMs, renderMs);
                }
                if (!rendered) {
                    ++renderFailures;
                    bool notifyPlaybackFailure = false;
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        if (!stopping_) {
                            config_.mode = VrDisplayMode::Flat;
                            appliedRevision_ = configRevision_;
                            notifyPlaybackFailure = true;
                        }
                    }
                    lastAppliedMode_ = VrDisplayMode::Flat;
                    log("OpenXR frame failed: " + (lastFrameFailure_.empty()
                        ? std::string("unspecified renderer failure") : lastFrameFailure_) +
                        "; returning to flat playback");
                    if (notifyPlaybackFailure && input_) input_("vrPlaybackFailed", 0.0);
                    cv_.notify_all();
                }
                if (!sessionRunning_) std::this_thread::sleep_for(std::chrono::milliseconds(8));
            } else {
                if (xrSession_ != XR_NULL_HANDLE) destroyOpenXr();
                const auto now = std::chrono::steady_clock::now();
                bool dirty = frameDirty_.exchange(false) || now >= nextFlatFrame;
                if (dirty) {
                    const auto frameStart = std::chrono::steady_clock::now();
                    const bool rendered = renderFlatFrame();
                    const double renderMs = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - frameStart).count();
                    if (rendered) {
                        ++flatFrames;
                        totalRenderMs += renderMs;
                        maxRenderMs = std::max(maxRenderMs, renderMs);
                    } else {
                        ++renderFailures;
                    }
                    nextFlatFrame = now + std::chrono::milliseconds(16);
                }
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait_for(lock, std::chrono::milliseconds(12), [this] {
                    return stopping_ || frameDirty_.load() || configRevision_ > appliedRevision_;
                });
            }
            if (std::chrono::steady_clock::now() >= nextRenderHealth) {
                const uint64_t frameCount = flatFrames + xrFrames;
                log("render-health mode=" + std::to_string(static_cast<int>(config.mode)) +
                    " flat-frames=" + std::to_string(flatFrames) +
                    " xr-frames=" + std::to_string(xrFrames) +
                    " failures=" + std::to_string(renderFailures) +
                    " avg-ms=" + std::to_string(frameCount ? totalRenderMs / frameCount : 0.0) +
                    " max-ms=" + std::to_string(maxRenderMs));
                flatFrames = xrFrames = renderFailures = 0;
                totalRenderMs = maxRenderMs = 0.0;
                nextRenderHealth = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            }
        }

        if (mpvRender_) {
            mpv_render_context_set_update_callback(mpvRender_, nullptr, nullptr);
            mpv_render_context_free(mpvRender_);
            mpvRender_ = nullptr;
        }
        destroyOpenXr();
        destroyGlResources();
        destroyGlx();
    }

    bool createGlx() {
        display_ = XOpenDisplay(nullptr);
        if (!display_) return failInit("XOpenDisplay failed for Steam Frame video renderer");
        XWindowAttributes hostAttributes{};
        if (!XGetWindowAttributes(display_, hostWindow_, &hostAttributes)) {
            return failInit("could not inspect the Nuvio video window");
        }
        const VisualID hostVisual = XVisualIDFromVisual(hostAttributes.visual);
        int attributes[] = {
            GLX_VISUAL_ID, static_cast<int>(hostVisual),
            GLX_DRAWABLE_TYPE, GLX_WINDOW_BIT | GLX_PBUFFER_BIT,
            GLX_RENDER_TYPE, GLX_RGBA_BIT,
            GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, GLX_ALPHA_SIZE, 8,
            GLX_DOUBLEBUFFER, True,
            None,
        };
        int count = 0;
        GLXFBConfig *configs = glXChooseFBConfig(
            display_, XScreenNumberOfScreen(hostAttributes.screen), attributes, &count);
        if (!configs || count == 0) {
            if (configs) XFree(configs);
            return failInit("Steam Frame window has no compatible GLX framebuffer configuration");
        }
        fbConfig_ = configs[0];
        XVisualInfo *visualInfo = glXGetVisualFromFBConfig(display_, fbConfig_);
        if (!visualInfo) {
            XFree(configs);
            return failInit("GLX framebuffer configuration has no X11 visual");
        }
        XSetWindowAttributes windowAttributes{};
        colormap_ = XCreateColormap(display_, hostWindow_, visualInfo->visual, AllocNone);
        windowAttributes.colormap = colormap_;
        windowAttributes.border_pixel = 0;
        windowAttributes.event_mask = ExposureMask | StructureNotifyMask;
        const unsigned long windowMask = CWColormap | CWBorderPixel | CWEventMask;
        const unsigned int width = static_cast<unsigned int>(std::max(1, hostAttributes.width));
        const unsigned int height = static_cast<unsigned int>(std::max(1, hostAttributes.height));
        window_ = XCreateWindow(
            display_, hostWindow_, 0, 0, width, height, 0, visualInfo->depth,
            InputOutput, visualInfo->visual, windowMask, &windowAttributes);
        XFree(visualInfo);
        XFree(configs);
        if (!window_) return failInit("could not create the OpenGL video child window");
        XMapWindow(display_, window_);
        glxWindow_ = glXCreateWindow(display_, fbConfig_, window_, nullptr);
        if (!glxWindow_) return failInit("glXCreateWindow failed for the video surface");

        int pbufferAttributes[] = {GLX_PBUFFER_WIDTH, 16, GLX_PBUFFER_HEIGHT, 16, None};
        pbuffer_ = glXCreatePbuffer(display_, fbConfig_, pbufferAttributes);
        if (!pbuffer_) return failInit("glXCreatePbuffer failed for the OpenXR context");
        context_ = glXCreateNewContext(display_, fbConfig_, GLX_RGBA_TYPE, nullptr, True);
        if (!context_) return failInit("glXCreateNewContext failed for the OpenXR context");
        if (!glXMakeCurrent(display_, glxWindow_, context_)) {
            return failInit("glXMakeCurrent failed for the video surface");
        }
        const char *version = reinterpret_cast<const char *>(glGetString(GL_VERSION));
        if (!version) return failInit("OpenGL context did not report a version");
        return true;
    }

    bool createControllerActions(bool hasSteamFrameControllers) {
        XrActionSetCreateInfo setInfo{XR_TYPE_ACTION_SET_CREATE_INFO};
        std::strncpy(setInfo.actionSetName, "nuvio_controls", XR_MAX_ACTION_SET_NAME_SIZE - 1);
        std::strncpy(setInfo.localizedActionSetName, "Nuvio controls", XR_MAX_LOCALIZED_ACTION_SET_NAME_SIZE - 1);
        setInfo.priority = 0;
        XrResult result = xrCreateActionSet(xrInstance_, &setInfo, &actionSet_);
        if (XR_FAILED(result)) {
            log("OpenXR controller action-set creation failed: " + xrError(xrInstance_, result));
            return false;
        }

        const char *handNames[] = {"/user/hand/left", "/user/hand/right"};
        for (size_t hand = 0; hand < handPaths_.size(); ++hand) {
            result = xrStringToPath(xrInstance_, handNames[hand], &handPaths_[hand]);
            if (XR_FAILED(result)) {
                log(std::string("OpenXR controller path creation failed path=") + handNames[hand] +
                    ": " + xrError(xrInstance_, result));
                return false;
            }
        }
        XrActionCreateInfo aimInfo{XR_TYPE_ACTION_CREATE_INFO};
        aimInfo.actionType = XR_ACTION_TYPE_POSE_INPUT;
        aimInfo.countSubactionPaths = static_cast<uint32_t>(handPaths_.size());
        aimInfo.subactionPaths = handPaths_.data();
        std::strncpy(aimInfo.actionName, "aim_pose", XR_MAX_ACTION_NAME_SIZE - 1);
        std::strncpy(aimInfo.localizedActionName, "Aim pose", XR_MAX_LOCALIZED_ACTION_NAME_SIZE - 1);
        result = xrCreateAction(actionSet_, &aimInfo, &aimAction_);
        if (XR_FAILED(result)) {
            log("OpenXR controller aim-action creation failed: " + xrError(xrInstance_, result));
            return false;
        }

        XrActionCreateInfo selectInfo{XR_TYPE_ACTION_CREATE_INFO};
        selectInfo.actionType = XR_ACTION_TYPE_BOOLEAN_INPUT;
        selectInfo.countSubactionPaths = static_cast<uint32_t>(handPaths_.size());
        selectInfo.subactionPaths = handPaths_.data();
        std::strncpy(selectInfo.actionName, "select", XR_MAX_ACTION_NAME_SIZE - 1);
        std::strncpy(selectInfo.localizedActionName, "Select", XR_MAX_LOCALIZED_ACTION_NAME_SIZE - 1);
        result = xrCreateAction(actionSet_, &selectInfo, &selectAction_);
        if (XR_FAILED(result)) {
            log("OpenXR controller select-action creation failed: " + xrError(xrInstance_, result));
            return false;
        }

        XrActionCreateInfo triggerInfo{XR_TYPE_ACTION_CREATE_INFO};
        triggerInfo.actionType = XR_ACTION_TYPE_FLOAT_INPUT;
        triggerInfo.countSubactionPaths = static_cast<uint32_t>(handPaths_.size());
        triggerInfo.subactionPaths = handPaths_.data();
        std::strncpy(triggerInfo.actionName, "trigger", XR_MAX_ACTION_NAME_SIZE - 1);
        std::strncpy(triggerInfo.localizedActionName, "Trigger", XR_MAX_LOCALIZED_ACTION_NAME_SIZE - 1);
        result = xrCreateAction(actionSet_, &triggerInfo, &triggerAction_);
        if (XR_FAILED(result)) {
            log("OpenXR controller trigger-action creation failed: " + xrError(xrInstance_, result));
            return false;
        }

        auto makePath = [this](const char *path, XrPath *out) {
            return XR_SUCCEEDED(xrStringToPath(xrInstance_, path, out));
        };
        const char *profiles[] = {
            hasSteamFrameControllers ? "/interaction_profiles/valve/frame_controller_valve" : nullptr,
            "/interaction_profiles/oculus/touch_controller",
            "/interaction_profiles/khr/simple_controller",
        };
        bool hasBindings = false;
        for (const char *profile : profiles) {
            if (!profile) continue;
            XrPath profilePath = XR_NULL_PATH;
            if (!makePath(profile, &profilePath)) continue;
            std::vector<XrActionSuggestedBinding> profileBindings;
            for (size_t hand = 0; hand < handPaths_.size(); ++hand) {
                const char *handName = hand == 0 ? "left" : "right";
                const std::string prefix = std::string("/user/hand/") + handName;
                const bool simple = std::strcmp(profile, "/interaction_profiles/khr/simple_controller") == 0;
                const char *components[] = {"/input/aim/pose", simple ? "/input/select/click" : "/input/trigger/value"};
                XrAction actions[] = {aimAction_, simple ? selectAction_ : triggerAction_};
                for (size_t component = 0; component < 2; ++component) {
                    const std::string fullPath = prefix + components[component];
                    XrPath path = XR_NULL_PATH;
                    if (!makePath(fullPath.c_str(), &path)) continue;
                    XrActionSuggestedBinding candidate{actions[component], path};
                    XrInteractionProfileSuggestedBinding probe{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
                    probe.interactionProfile = profilePath;
                    probe.countSuggestedBindings = 1;
                    probe.suggestedBindings = &candidate;
                    const XrResult probeResult = xrSuggestInteractionProfileBindings(xrInstance_, &probe);
                    if (XR_SUCCEEDED(probeResult)) profileBindings.push_back(candidate);
                    else appendControllerBindingFailure(profile, fullPath, probeResult);
                }
            }
            if (!profileBindings.empty()) {
                XrInteractionProfileSuggestedBinding suggested{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
                suggested.interactionProfile = profilePath;
                suggested.countSuggestedBindings = static_cast<uint32_t>(profileBindings.size());
                suggested.suggestedBindings = profileBindings.data();
                const XrResult bindingResult = xrSuggestInteractionProfileBindings(xrInstance_, &suggested);
                log(std::string("OpenXR controller bindings profile=") + profile +
                    " result=" + xrError(xrInstance_, bindingResult));
                hasBindings |= XR_SUCCEEDED(bindingResult);
            }
        }
        if (!hasBindings) log("OpenXR controller actions have no accepted interaction-profile bindings");
        return hasBindings;
    }

    void appendControllerBindingFailure(const char *profile, const std::string &path, XrResult result) {
        log(std::string("OpenXR controller binding rejected profile=") + profile +
            " path=" + path + " result=" + xrError(xrInstance_, result));
    }

    bool ensureOpenXr(const VrPlaybackConfig &config, std::string *error) {
        if (xrSession_ != XR_NULL_HANDLE) {
            if (config.mode == VrDisplayMode::Cinema) return ensureCinemaSwapchain(config, error);
            return config.mode != VrDisplayMode::Immersive || ensureImmersiveResources(config, error);
        }
        uint32_t extensionCount = 0;
        XrResult result = xrEnumerateInstanceExtensionProperties(
            nullptr, 0, &extensionCount, nullptr);
        if (XR_FAILED(result)) return failXr(error, "enumerate OpenXR extensions", result);
        std::vector<XrExtensionProperties> extensions(extensionCount);
        for (auto &extension : extensions) extension.type = XR_TYPE_EXTENSION_PROPERTIES;
        result = xrEnumerateInstanceExtensionProperties(
            nullptr, extensionCount, &extensionCount, extensions.data());
        if (XR_FAILED(result)) return failXr(error, "read OpenXR extensions", result);
        const bool hasOpenGl = std::any_of(extensions.begin(), extensions.end(), [](const auto &extension) {
            return std::strcmp(extension.extensionName, XR_KHR_OPENGL_ENABLE_EXTENSION_NAME) == 0;
        });
        const bool hasSteamFrameControllers = std::any_of(extensions.begin(), extensions.end(), [](const auto &extension) {
            return std::strcmp(extension.extensionName, "XR_VALVE_frame_controller_interaction") == 0;
        });
        if (!hasOpenGl) {
            if (error) *error = "The Steam Frame OpenXR runtime does not expose XR_KHR_opengl_enable";
            return false;
        }

        std::vector<const char *> enabled{XR_KHR_OPENGL_ENABLE_EXTENSION_NAME};
        if (hasSteamFrameControllers) enabled.push_back("XR_VALVE_frame_controller_interaction");
        XrInstanceCreateInfo instanceInfo{XR_TYPE_INSTANCE_CREATE_INFO};
        std::strncpy(instanceInfo.applicationInfo.applicationName, "NuvioFrame", XR_MAX_APPLICATION_NAME_SIZE - 1);
        instanceInfo.applicationInfo.applicationVersion = 1;
        std::strncpy(instanceInfo.applicationInfo.engineName, "Nuvio native Linux", XR_MAX_ENGINE_NAME_SIZE - 1);
        instanceInfo.applicationInfo.engineVersion = 1;
        // Steam Frame's SteamVR runtime currently negotiates OpenXR 1.0.
        instanceInfo.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
        instanceInfo.enabledExtensionCount = static_cast<uint32_t>(enabled.size());
        instanceInfo.enabledExtensionNames = enabled.data();
        result = xrCreateInstance(&instanceInfo, &xrInstance_);
        if (XR_FAILED(result)) return failXr(error, "create OpenXR instance", result);
        if (!createControllerActions(hasSteamFrameControllers)) {
            log("OpenXR controller actions unavailable; controller input disabled");
            destroyControllerActions();
        }

        XrSystemGetInfo systemInfo{XR_TYPE_SYSTEM_GET_INFO};
        systemInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
        result = xrGetSystem(xrInstance_, &systemInfo, &xrSystem_);
        if (XR_FAILED(result)) return failXr(error, "get OpenXR headset system", result);

        PFN_xrGetOpenGLGraphicsRequirementsKHR getRequirements = nullptr;
        result = xrGetInstanceProcAddr(
            xrInstance_, "xrGetOpenGLGraphicsRequirementsKHR",
            reinterpret_cast<PFN_xrVoidFunction *>(&getRequirements));
        if (XR_FAILED(result) || !getRequirements) {
            if (error) *error = "OpenXR OpenGL graphics requirements function is unavailable";
            return false;
        }
        XrGraphicsRequirementsOpenGLKHR requirements{XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_KHR};
        result = getRequirements(xrInstance_, xrSystem_, &requirements);
        if (XR_FAILED(result)) return failXr(error, "query OpenXR OpenGL requirements", result);
        GLint glMajor = 0, glMinor = 0;
        const char *glVersion = reinterpret_cast<const char *>(glGetString(GL_VERSION));
        if (!glVersion || std::sscanf(glVersion, "%d.%d", &glMajor, &glMinor) != 2) {
            if (error) *error = "could not read the OpenGL context version for OpenXR";
            return false;
        }
        const XrVersion contextVersion = XR_MAKE_VERSION(glMajor, glMinor, 0);
        if (contextVersion < requirements.minApiVersionSupported ||
            contextVersion > requirements.maxApiVersionSupported) {
            if (error) *error = "GLX context version is outside the OpenXR runtime's supported range";
            return false;
        }

        int visualId = 0;
        glXGetFBConfigAttrib(display_, fbConfig_, GLX_VISUAL_ID, &visualId);
        XrGraphicsBindingOpenGLXlibKHR binding{XR_TYPE_GRAPHICS_BINDING_OPENGL_XLIB_KHR};
        binding.xDisplay = display_;
        binding.visualid = static_cast<uint32_t>(visualId);
        binding.glxFBConfig = fbConfig_;
        binding.glxDrawable = pbuffer_;
        binding.glxContext = context_;
        if (!glXMakeCurrent(display_, pbuffer_, context_)) {
            if (error) *error = "could not bind the OpenGL context to the OpenXR pbuffer";
            return false;
        }
        XrSessionCreateInfo sessionInfo{XR_TYPE_SESSION_CREATE_INFO};
        sessionInfo.next = &binding;
        sessionInfo.systemId = xrSystem_;
        result = xrCreateSession(xrInstance_, &sessionInfo, &xrSession_);
        if (XR_FAILED(result)) return failXr(error, "create OpenXR session", result);
        log("OpenXR session created with GLX graphics binding");

        if (actionSet_ != XR_NULL_HANDLE) {
            XrSessionActionSetsAttachInfo attachInfo{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
            attachInfo.countActionSets = 1;
            attachInfo.actionSets = &actionSet_;
            result = xrAttachSessionActionSets(xrSession_, &attachInfo);
            if (XR_FAILED(result)) {
                log("OpenXR controller action attach failed: " + xrError(xrInstance_, result));
                destroyControllerActions();
            } else {
                for (size_t hand = 0; hand < handPaths_.size(); ++hand) {
                    XrActionSpaceCreateInfo aimInfo{XR_TYPE_ACTION_SPACE_CREATE_INFO};
                    aimInfo.action = aimAction_;
                    aimInfo.subactionPath = handPaths_[hand];
                    aimInfo.poseInActionSpace.orientation.w = 1.0f;
                    const XrResult spaceResult = xrCreateActionSpace(xrSession_, &aimInfo, &aimSpaces_[hand]);
                    if (XR_FAILED(spaceResult)) {
                        aimSpaces_[hand] = XR_NULL_HANDLE;
                        log(std::string("OpenXR controller aim-space creation failed hand=") +
                            (hand == 0 ? "left" : "right") + ": " +
                            xrError(xrInstance_, spaceResult));
                    }
                }
                log(std::string("OpenXR controller actions attached profile=") +
                    (hasSteamFrameControllers ? "SteamFrame" : "generic"));
            }
        }

        XrReferenceSpaceCreateInfo spaceInfo{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
        spaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
        spaceInfo.poseInReferenceSpace.orientation.w = 1.0f;
        result = xrCreateReferenceSpace(xrSession_, &spaceInfo, &xrSpace_);
        if (XR_FAILED(result)) return failXr(error, "create OpenXR reference space", result);

        result = createSwapchains(error);
        if (XR_FAILED(result)) return false;
        uint32_t blendModeCount = 0;
        result = xrEnumerateEnvironmentBlendModes(
            xrInstance_, xrSystem_, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
            0, &blendModeCount, nullptr);
        if (XR_FAILED(result)) return failXr(error, "enumerate OpenXR blend modes", result);
        std::vector<XrEnvironmentBlendMode> blendModes(blendModeCount);
        result = xrEnumerateEnvironmentBlendModes(
            xrInstance_, xrSystem_, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
            blendModeCount, &blendModeCount, blendModes.data());
        if (XR_FAILED(result)) return failXr(error, "read OpenXR blend modes", result);
        if (std::find(blendModes.begin(), blendModes.end(), XR_ENVIRONMENT_BLEND_MODE_OPAQUE) == blendModes.end()) {
            if (error) *error = "Steam Frame OpenXR runtime does not support opaque composition";
            return false;
        }
        compositionBlendMode_ = std::find(blendModes.begin(), blendModes.end(),
            XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND) != blendModes.end()
                ? XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND : XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        log(std::string("OpenXR controller visuals=tracked-body+laser cinema-overlay=") +
            (compositionBlendMode_ == XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND ? "enabled" : "unavailable-alpha-blend"));
        if (!framebuffer_) glGenFramebuffers(1, &framebuffer_);
        if (config.mode == VrDisplayMode::Cinema && !ensureCinemaSwapchain(config, error)) return false;
        if (config.mode == VrDisplayMode::Immersive && !ensureImmersiveResources(config, error)) return false;
        log("OpenXR swapchains ready: views=" + std::to_string(viewCountSafe()) +
            " left=" + std::to_string(swapchains_[0].width) + "x" + std::to_string(swapchains_[0].height));
        return true;
    }

    uint32_t viewCountSafe() const { return static_cast<uint32_t>(swapchains_.size()); }

    bool ensureImmersiveResources(const VrPlaybackConfig &config, std::string *error) {
        if (!projectionProgram_) {
            projectionProgram_ = createProjectionProgram(error);
            if (!projectionProgram_) return false;
        }
        const auto sourceSize = sourceTextureSize(config.videoWidth, config.videoHeight);
        if (sourceSize.first != videoTextureWidth_ || sourceSize.second != videoTextureHeight_) {
            return createVideoTexture(sourceSize.first, sourceSize.second, error);
        }
        return true;
    }

    bool ensureCinemaSwapchain(const VrPlaybackConfig &config, std::string *error) {
        if (xrSession_ == XR_NULL_HANDLE || viewConfig_.empty() || swapchainFormat_ == 0) {
            if (error) *error = "OpenXR cinema swapchain requested before session setup";
            return false;
        }
        const double aspect = static_cast<double>(config.videoWidth) /
                              static_cast<double>(std::max(1, config.videoHeight));
        const auto &view = viewConfig_.front();
        const uint32_t maxWidth = view.maxImageRectWidth ? view.maxImageRectWidth
                                                        : view.recommendedImageRectWidth;
        const uint32_t maxHeight = view.maxImageRectHeight ? view.maxImageRectHeight
                                                          : view.recommendedImageRectHeight;
        uint32_t width = std::min(view.recommendedImageRectWidth, maxWidth);
        uint32_t height = static_cast<uint32_t>(std::max(1.0, std::round(width / aspect)));
        if (height > maxHeight) {
            height = maxHeight;
            width = static_cast<uint32_t>(std::max(1.0, std::round(height * aspect)));
        }
        if (width > maxWidth) {
            width = maxWidth;
            height = static_cast<uint32_t>(std::max(1.0, std::round(width / aspect)));
        }
        if (cinemaSwapchain_.handle != XR_NULL_HANDLE &&
            cinemaSwapchain_.width == width && cinemaSwapchain_.height == height) return true;
        destroySwapchain(cinemaSwapchain_);
        XrSwapchainCreateInfo createInfo{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        createInfo.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
        createInfo.format = swapchainFormat_;
        createInfo.sampleCount = 1;
        createInfo.width = width;
        createInfo.height = height;
        createInfo.faceCount = 1;
        createInfo.arraySize = 1;
        createInfo.mipCount = 1;
        XrResult result = xrCreateSwapchain(xrSession_, &createInfo, &cinemaSwapchain_.handle);
        if (XR_FAILED(result)) return failXr(error, "create aspect-matched cinema swapchain", result);
        cinemaSwapchain_.width = width;
        cinemaSwapchain_.height = height;
        uint32_t imageCount = 0;
        result = xrEnumerateSwapchainImages(cinemaSwapchain_.handle, 0, &imageCount, nullptr);
        if (XR_FAILED(result) || imageCount == 0) {
            destroySwapchain(cinemaSwapchain_);
            return failXr(error, "enumerate cinema swapchain images",
                           XR_FAILED(result) ? result : XR_ERROR_RUNTIME_FAILURE);
        }
        cinemaSwapchain_.images.resize(imageCount);
        for (auto &image : cinemaSwapchain_.images) image.type = XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_KHR;
        result = xrEnumerateSwapchainImages(
            cinemaSwapchain_.handle, imageCount, &imageCount,
            reinterpret_cast<XrSwapchainImageBaseHeader *>(cinemaSwapchain_.images.data()));
        if (XR_FAILED(result)) {
            destroySwapchain(cinemaSwapchain_);
            return failXr(error, "read cinema swapchain images", result);
        }
        log("OpenXR cinema swapchain ready: " + std::to_string(width) + "x" +
            std::to_string(height) + " aspect=" + std::to_string(aspect));
        return true;
    }

    void destroySwapchain(Swapchain &swapchain) {
        if (swapchain.handle != XR_NULL_HANDLE) xrDestroySwapchain(swapchain.handle);
        swapchain.handle = XR_NULL_HANDLE;
        swapchain.images.clear();
        swapchain.width = swapchain.height = 0;
    }

    XrResult createSwapchains(std::string *error) {
        uint32_t viewCount = 0;
        XrResult result = xrEnumerateViewConfigurationViews(
            xrInstance_, xrSystem_, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
            0, &viewCount, nullptr);
        if (XR_FAILED(result) || viewCount < 2) {
            failXr(error, "enumerate stereo views", result);
            return XR_FAILED(result) ? result : XR_ERROR_VIEW_CONFIGURATION_TYPE_UNSUPPORTED;
        }
        viewConfig_.resize(viewCount);
        for (auto &view : viewConfig_) view.type = XR_TYPE_VIEW_CONFIGURATION_VIEW;
        result = xrEnumerateViewConfigurationViews(
            xrInstance_, xrSystem_, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
            viewCount, &viewCount, viewConfig_.data());
        if (XR_FAILED(result)) {
            failXr(error, "read stereo view configuration", result);
            return result;
        }

        uint32_t formatCount = 0;
        result = xrEnumerateSwapchainFormats(xrSession_, 0, &formatCount, nullptr);
        if (XR_FAILED(result)) {
            failXr(error, "enumerate swapchain formats", result);
            return result;
        }
        std::vector<int64_t> formats(formatCount);
        result = xrEnumerateSwapchainFormats(xrSession_, formatCount, &formatCount, formats.data());
        if (XR_FAILED(result)) {
            failXr(error, "read swapchain formats", result);
            return result;
        }
        const int64_t format = std::find(formats.begin(), formats.end(), kGlRgba8) != formats.end()
            ? kGlRgba8 : (formats.empty() ? 0 : formats.front());
        if (format == 0) {
            if (error) *error = "OpenXR runtime returned no compatible color swapchain formats";
            return XR_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED;
        }
        swapchainFormat_ = format;

        swapchains_.resize(viewCount);
        for (uint32_t eye = 0; eye < viewCount; ++eye) {
            auto &swapchain = swapchains_[eye];
            swapchain.width = viewConfig_[eye].recommendedImageRectWidth;
            swapchain.height = viewConfig_[eye].recommendedImageRectHeight;
            XrSwapchainCreateInfo createInfo{XR_TYPE_SWAPCHAIN_CREATE_INFO};
            createInfo.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
            createInfo.format = format;
            createInfo.sampleCount = 1;
            createInfo.width = swapchain.width;
            createInfo.height = swapchain.height;
            createInfo.faceCount = 1;
            createInfo.arraySize = 1;
            createInfo.mipCount = 1;
            result = xrCreateSwapchain(xrSession_, &createInfo, &swapchain.handle);
            if (XR_FAILED(result)) {
                failXr(error, "create OpenXR swapchain", result);
                return result;
            }
            uint32_t imageCount = 0;
            result = xrEnumerateSwapchainImages(swapchain.handle, 0, &imageCount, nullptr);
            if (XR_FAILED(result)) {
                failXr(error, "enumerate OpenXR swapchain images", result);
                return result;
            }
            if (imageCount == 0) {
                if (error) *error = "OpenXR created a swapchain with no images";
                return XR_ERROR_RUNTIME_FAILURE;
            }
            swapchain.images.resize(imageCount);
            for (auto &image : swapchain.images) image.type = XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_KHR;
            result = xrEnumerateSwapchainImages(
                swapchain.handle, imageCount, &imageCount,
                reinterpret_cast<XrSwapchainImageBaseHeader *>(swapchain.images.data()));
            if (XR_FAILED(result)) {
                failXr(error, "read OpenXR swapchain images", result);
                return result;
            }
        }
        return XR_SUCCESS;
    }

    bool createVideoTexture(int width, int height, std::string *error) {
        if (!framebuffer_) glGenFramebuffers(1, &framebuffer_);
        if (!videoFramebuffer_) glGenFramebuffers(1, &videoFramebuffer_);
        if (videoTexture_) glDeleteTextures(1, &videoTexture_);
        glGenTextures(1, &videoTexture_);
        glBindTexture(GL_TEXTURE_2D, videoTexture_);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        videoTextureWidth_ = width;
        videoTextureHeight_ = height;
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, videoTextureWidth_, videoTextureHeight_,
                     0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glBindFramebuffer(GL_FRAMEBUFFER, videoFramebuffer_);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, videoTexture_, 0);
        const bool complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        if (!complete && error) *error = "Could not create the VR video frame texture";
        return complete;
    }

    bool renderXrFrame(const VrPlaybackConfig &config) {
        lastFrameFailure_.clear();
        if (!pollXrEvents()) {
            if (lastFrameFailure_.empty()) lastFrameFailure_ = "OpenXR session exited or was lost";
            return false;
        }
        if (!sessionRunning_) return true;
        if (config.mode == VrDisplayMode::Immersive) {
            std::string resourceError;
            if (!ensureImmersiveResources(config, &resourceError)) {
                lastFrameFailure_ = "immersive resources: " + resourceError;
                return false;
            }
        }
        XrFrameWaitInfo waitInfo{XR_TYPE_FRAME_WAIT_INFO};
        XrFrameState frameState{XR_TYPE_FRAME_STATE};
        XrResult result = xrWaitFrame(xrSession_, &waitInfo, &frameState);
        if (XR_FAILED(result)) {
            lastFrameFailure_ = "xrWaitFrame: " + xrError(xrInstance_, result);
            return false;
        }
        XrFrameBeginInfo beginInfo{XR_TYPE_FRAME_BEGIN_INFO};
        result = xrBeginFrame(xrSession_, &beginInfo);
        if (XR_FAILED(result)) {
            lastFrameFailure_ = "xrBeginFrame: " + xrError(xrInstance_, result);
            return false;
        }
        auto failFrame = [this, &frameState](const std::string &reason) {
            XrFrameEndInfo emptyEndInfo{XR_TYPE_FRAME_END_INFO};
            emptyEndInfo.displayTime = frameState.predictedDisplayTime;
            emptyEndInfo.environmentBlendMode = compositionBlendMode_;
            const XrResult endResult = xrEndFrame(xrSession_, &emptyEndInfo);
            lastFrameFailure_ = lastFrameFailure_.empty() ? reason : reason + "; " + lastFrameFailure_;
            if (XR_FAILED(endResult)) {
                lastFrameFailure_ += "; xrEndFrame: " + xrError(xrInstance_, endResult);
            }
            return false;
        };
        // Controller input remains useful while the runtime suppresses eye
        // rendering (for example while the headset is not presenting this
        // session). Sync actions before the shouldRender early return.
        updateControllerInput(frameState.predictedDisplayTime, config);
        if (!shouldRenderKnown_ || lastShouldRender_ != frameState.shouldRender) {
            lastShouldRender_ = frameState.shouldRender;
            shouldRenderKnown_ = true;
            log(std::string("OpenXR frame visibility should-render=") +
                (frameState.shouldRender ? "yes" : "no"));
        }
        if (!frameState.shouldRender) {
            XrFrameEndInfo emptyEndInfo{XR_TYPE_FRAME_END_INFO};
            emptyEndInfo.displayTime = frameState.predictedDisplayTime;
            emptyEndInfo.environmentBlendMode = compositionBlendMode_;
            result = xrEndFrame(xrSession_, &emptyEndInfo);
            if (XR_FAILED(result)) lastFrameFailure_ = "xrEndFrame(no-render): " + xrError(xrInstance_, result);
            return XR_SUCCEEDED(result);
        }
        std::vector<XrCompositionLayerBaseHeader *> layers;
        XrCompositionLayerProjection projectionLayer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        XrCompositionLayerQuad quadLayer{XR_TYPE_COMPOSITION_LAYER_QUAD};
        std::vector<XrCompositionLayerProjectionView> projectionViews(viewConfig_.size());
        std::vector<XrView> locatedViews(viewConfig_.size());
        for (auto &view : locatedViews) view.type = XR_TYPE_VIEW;

        if (config.mode == VrDisplayMode::Cinema) {
            if (!renderMpvToSwapchain(cinemaSwapchain_)) {
                return failFrame("mpv render to cinema swapchain failed");
            }
            quadLayer.space = xrSpace_;
            quadLayer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            quadLayer.subImage.swapchain = cinemaSwapchain_.handle;
            quadLayer.subImage.imageRect.offset = {0, 0};
            quadLayer.subImage.imageRect.extent = {
                static_cast<int32_t>(cinemaSwapchain_.width),
                static_cast<int32_t>(cinemaSwapchain_.height)};
            quadLayer.pose.position = {
                -std::sin(config.yawRadians) * config.distanceMeters,
                config.verticalOffsetMeters,
                -std::cos(config.yawRadians) * config.distanceMeters};
            quadLayer.pose.orientation = {0.0f, std::sin(config.yawRadians * 0.5f),
                                          0.0f, std::cos(config.yawRadians * 0.5f)};
            const float videoAspect = static_cast<float>(config.videoWidth) /
                                      static_cast<float>(config.videoHeight);
            quadLayer.size = {config.widthMeters, config.widthMeters / videoAspect};
            layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader *>(&quadLayer));
            if (compositionBlendMode_ == XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND) {
                XrViewState viewState{XR_TYPE_VIEW_STATE};
                XrViewLocateInfo locateInfo{XR_TYPE_VIEW_LOCATE_INFO};
                locateInfo.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                locateInfo.displayTime = frameState.predictedDisplayTime;
                locateInfo.space = xrSpace_;
                uint32_t count = 0;
                result = xrLocateViews(xrSession_, &locateInfo, &viewState,
                                       static_cast<uint32_t>(locatedViews.size()), &count,
                                       locatedViews.data());
                if (XR_FAILED(result) || count != locatedViews.size() ||
                    (viewState.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT) == 0 ||
                    (viewState.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT) == 0) {
                    std::string locateFailure = XR_FAILED(result) ? xrError(xrInstance_, result)
                        : "view count or pose flags invalid";
                    return failFrame("xrLocateViews for controller overlay: " + locateFailure);
                }
                projectionLayer.space = xrSpace_;
                projectionLayer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                for (uint32_t eye = 0; eye < count; ++eye) {
                    uint32_t imageIndex = 0;
                    if (!acquireSwapchainImage(eye, &imageIndex)) {
                        return failFrame("acquire controller overlay swapchain image failed");
                    }
                    const auto &swapchain = swapchains_[eye];
                    if (!renderControllerOverlayEye(swapchain.images[imageIndex].image,
                                                    swapchain, locatedViews[eye])) {
                        XrSwapchainImageReleaseInfo releaseInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
                        xrReleaseSwapchainImage(swapchain.handle, &releaseInfo);
                        return failFrame("controller overlay render failed for eye " + std::to_string(eye));
                    }
                    XrSwapchainImageReleaseInfo releaseInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
                    result = xrReleaseSwapchainImage(swapchain.handle, &releaseInfo);
                    if (XR_FAILED(result)) {
                        return failFrame("release controller overlay swapchain: " + xrError(xrInstance_, result));
                    }
                    auto &view = projectionViews[eye];
                    view.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
                    view.pose = locatedViews[eye].pose;
                    view.fov = locatedViews[eye].fov;
                    view.subImage.swapchain = swapchain.handle;
                    view.subImage.imageRect.offset = {0, 0};
                    view.subImage.imageRect.extent = {
                        static_cast<int32_t>(swapchain.width), static_cast<int32_t>(swapchain.height)};
                }
                projectionLayer.viewCount = count;
                projectionLayer.views = projectionViews.data();
                layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader *>(&projectionLayer));
            }
        } else {
            XrViewState viewState{XR_TYPE_VIEW_STATE};
            XrViewLocateInfo locateInfo{XR_TYPE_VIEW_LOCATE_INFO};
            locateInfo.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
            locateInfo.displayTime = frameState.predictedDisplayTime;
            locateInfo.space = xrSpace_;
            uint32_t count = 0;
            result = xrLocateViews(xrSession_, &locateInfo, &viewState,
                                   static_cast<uint32_t>(locatedViews.size()), &count,
                                   locatedViews.data());
            if (XR_FAILED(result) || count != locatedViews.size() ||
                (viewState.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT) == 0 ||
                (viewState.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT) == 0) {
                std::string locateFailure = XR_FAILED(result) ? xrError(xrInstance_, result)
                    : "view count or pose flags invalid";
                return failFrame("xrLocateViews: " + locateFailure);
            }
            if (!renderMpvToVideoTexture()) return failFrame("mpv render to immersive texture failed");
            projectionLayer.space = xrSpace_;
            for (uint32_t eye = 0; eye < count; ++eye) {
                uint32_t imageIndex = 0;
                if (!acquireSwapchainImage(eye, &imageIndex)) {
                    return failFrame("acquire/wait OpenXR eye swapchain image failed");
                }
                const auto &swapchain = swapchains_[eye];
                if (!renderProjectionEye(swapchain.images[imageIndex].image, swapchain, locatedViews[eye], eye, config)) {
                    XrSwapchainImageReleaseInfo releaseInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
                    xrReleaseSwapchainImage(swapchain.handle, &releaseInfo);
                    return failFrame("OpenGL projection render failed for eye " + std::to_string(eye));
                }
                XrSwapchainImageReleaseInfo releaseInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
                result = xrReleaseSwapchainImage(swapchain.handle, &releaseInfo);
                if (XR_FAILED(result)) {
                    return failFrame("xrReleaseSwapchainImage: " + xrError(xrInstance_, result));
                }
                auto &view = projectionViews[eye];
                view.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
                view.pose = locatedViews[eye].pose;
                view.fov = locatedViews[eye].fov;
                view.subImage.swapchain = swapchain.handle;
                view.subImage.imageRect.offset = {0, 0};
                view.subImage.imageRect.extent = {
                    static_cast<int32_t>(swapchain.width), static_cast<int32_t>(swapchain.height)};
            }
            projectionLayer.viewCount = static_cast<uint32_t>(projectionViews.size());
            projectionLayer.views = projectionViews.data();
            layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader *>(&projectionLayer));
        }

        XrFrameEndInfo endInfo{XR_TYPE_FRAME_END_INFO};
        endInfo.displayTime = frameState.predictedDisplayTime;
        endInfo.environmentBlendMode = compositionBlendMode_;
        endInfo.layerCount = static_cast<uint32_t>(layers.size());
        endInfo.layers = layers.data();
        result = xrEndFrame(xrSession_, &endInfo);
        if (XR_SUCCEEDED(result)) mpv_render_context_report_swap(mpvRender_);
        else lastFrameFailure_ = "xrEndFrame: " + xrError(xrInstance_, result);
        return XR_SUCCEEDED(result);
    }

    bool renderMpvToSwapchain(Swapchain &swapchain) {
        uint32_t imageIndex = 0;
        if (!acquireSwapchainImage(swapchain, &imageIndex)) return false;
        const GLuint image = swapchain.images[imageIndex].image;
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer_);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, image, 0);
        const bool complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        if (!complete) {
            lastFrameFailure_ = "cinema framebuffer incomplete status=" +
                std::to_string(glCheckFramebufferStatus(GL_FRAMEBUFFER));
        }
        int renderResult = -1;
        if (complete) {
            glViewport(0, 0, static_cast<GLsizei>(swapchain.width), static_cast<GLsizei>(swapchain.height));
            mpv_opengl_fbo fbo{static_cast<int>(framebuffer_), static_cast<int>(swapchain.width),
                               static_cast<int>(swapchain.height), 0};
            // Match flat playback's orientation correction. This flips decoded
            // video during mpv rendering, not the OpenXR swapchain image.
            int flipY = 1;
            mpv_render_param params[] = {
                {MPV_RENDER_PARAM_OPENGL_FBO, &fbo},
                {MPV_RENDER_PARAM_FLIP_Y, &flipY},
                {MPV_RENDER_PARAM_INVALID, nullptr},
            };
            noteMpvFrameUpdate();
            renderResult = mpv_render_context_render(mpvRender_, params);
            if (renderResult < 0) {
                lastFrameFailure_ = std::string("mpv cinema render: ") + mpv_error_string(renderResult);
            }
            if (renderResult >= 0 && configCursorValid_) drawControllerCursor(swapchain.width, swapchain.height);
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        XrSwapchainImageReleaseInfo releaseInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        const XrResult releaseResult = xrReleaseSwapchainImage(swapchain.handle, &releaseInfo);
        if (XR_FAILED(releaseResult)) {
            lastFrameFailure_ = "release cinema swapchain image: " + xrError(xrInstance_, releaseResult);
        }
        return complete && renderResult >= 0 && XR_SUCCEEDED(releaseResult);
    }

    void updateControllerInput(XrTime displayTime, const VrPlaybackConfig &config) {
        configCursorValid_ = false;
        controllerAimValid_ = false;
        if (actionSet_ == XR_NULL_HANDLE || xrSession_ == XR_NULL_HANDLE) return;
        XrActiveActionSet active{actionSet_, XR_NULL_PATH};
        XrActionsSyncInfo sync{XR_TYPE_ACTIONS_SYNC_INFO};
        sync.countActiveActionSets = 1;
        sync.activeActionSets = &active;
        const XrResult syncResult = xrSyncActions(xrSession_, &sync);
        if (XR_FAILED(syncResult)) {
            if (!controllerSyncErrorLogged_) {
                log("OpenXR controller sync failed: " + xrError(xrInstance_, syncResult));
                controllerSyncErrorLogged_ = true;
            }
            return;
        }
        controllerSyncErrorLogged_ = false;
        bool rightSelectPressed = false;
        bool leftSelectPressed = false;
        for (size_t hand = 0; hand < handPaths_.size(); ++hand) {
            // Trigger input does not depend on pose tracking. Query it even if
            // the runtime failed to create this hand's aim space.
            XrActionStateGetInfo stateInfo{XR_TYPE_ACTION_STATE_GET_INFO};
            stateInfo.action = selectAction_;
            stateInfo.subactionPath = handPaths_[hand];
            XrActionStateBoolean selectState{XR_TYPE_ACTION_STATE_BOOLEAN};
            const XrResult selectResult = xrGetActionStateBoolean(xrSession_, &stateInfo, &selectState);
            const bool selectActive = XR_SUCCEEDED(selectResult) && selectState.isActive;
            if (!selectActionKnown_[hand] || selectActive != selectActionActive_[hand]) {
                selectActionKnown_[hand] = true;
                selectActionActive_[hand] = selectActive;
                log(std::string("Steam Frame controller select input hand=") +
                    (hand == 0 ? "left" : "right") + " active=" +
                    (selectActive ? "yes" : "no") +
                    (selectActive ? std::string(" pressed=") + (selectState.currentState ? "yes" : "no") : ""));
            }
            if (XR_FAILED(selectResult) && !selectActionErrorLogged_[hand]) {
                log(std::string("OpenXR select action query failed hand=") +
                    (hand == 0 ? "left" : "right") + ": " + xrError(xrInstance_, selectResult));
                selectActionErrorLogged_[hand] = true;
            } else if (XR_SUCCEEDED(selectResult)) {
                selectActionErrorLogged_[hand] = false;
            }
            if (selectActive && selectState.changedSinceLastSync && selectState.currentState) {
                if (hand == 1) rightSelectPressed = true;
                else leftSelectPressed = true;
            }
            XrActionStateGetInfo triggerInfo{XR_TYPE_ACTION_STATE_GET_INFO};
            triggerInfo.action = triggerAction_;
            triggerInfo.subactionPath = handPaths_[hand];
            XrActionStateFloat triggerState{XR_TYPE_ACTION_STATE_FLOAT};
            const XrResult triggerResult = xrGetActionStateFloat(xrSession_, &triggerInfo, &triggerState);
            const bool triggerActive = XR_SUCCEEDED(triggerResult) && triggerState.isActive;
            if (triggerActive && triggerState.currentState >= 0.65f && !triggerDown_[hand]) {
                if (hand == 1) rightSelectPressed = true;
                else leftSelectPressed = true;
                log(std::string("Steam Frame controller trigger pressed hand=") +
                    (hand == 0 ? "left" : "right") + " value=" +
                    std::to_string(triggerState.currentState));
            }
            if (triggerActive) triggerDown_[hand] = triggerState.currentState >= 0.45f;
            else triggerDown_[hand] = false;
            if (!triggerActionKnown_[hand] || triggerActive != triggerActionActive_[hand]) {
                triggerActionKnown_[hand] = true;
                triggerActionActive_[hand] = triggerActive;
                log(std::string("Steam Frame controller analog trigger hand=") +
                    (hand == 0 ? "left" : "right") + " active=" +
                    (triggerActive ? "yes value=" + std::to_string(triggerState.currentState) : "no"));
            }
            if (XR_FAILED(triggerResult) && !triggerActionErrorLogged_[hand]) {
                log(std::string("OpenXR analog trigger query failed hand=") +
                    (hand == 0 ? "left" : "right") + ": " + xrError(xrInstance_, triggerResult));
                triggerActionErrorLogged_[hand] = true;
            } else if (XR_SUCCEEDED(triggerResult)) {
                triggerActionErrorLogged_[hand] = false;
            }
            if (aimSpaces_[hand] == XR_NULL_HANDLE) {
                setControllerTracking(hand, false);
                continue;
            }
            XrActionStateGetInfo poseInfo{XR_TYPE_ACTION_STATE_GET_INFO};
            poseInfo.action = aimAction_;
            poseInfo.subactionPath = handPaths_[hand];
            XrActionStatePose poseState{XR_TYPE_ACTION_STATE_POSE};
            const XrResult poseResult = xrGetActionStatePose(xrSession_, &poseInfo, &poseState);
            const bool poseActive = XR_SUCCEEDED(poseResult) && poseState.isActive;
            if (!aimActionKnown_[hand] || poseActive != aimActionActive_[hand]) {
                aimActionKnown_[hand] = true;
                aimActionActive_[hand] = poseActive;
                log(std::string("Steam Frame controller aim input hand=") +
                    (hand == 0 ? "left" : "right") + " active=" + (poseActive ? "yes" : "no"));
            }
            if (XR_FAILED(poseResult) && !aimActionErrorLogged_[hand]) {
                log(std::string("OpenXR aim action query failed hand=") +
                    (hand == 0 ? "left" : "right") + ": " + xrError(xrInstance_, poseResult));
                aimActionErrorLogged_[hand] = true;
            } else if (XR_SUCCEEDED(poseResult)) {
                aimActionErrorLogged_[hand] = false;
            }
            if (!poseActive) {
                setControllerTracking(hand, false);
                continue;
            }
            XrSpaceLocation location{XR_TYPE_SPACE_LOCATION};
            if (XR_FAILED(xrLocateSpace(aimSpaces_[hand], xrSpace_, displayTime, &location)) ||
                (location.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) == 0 ||
                (location.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) == 0) {
                setControllerTracking(hand, false);
                continue;
            }
            setControllerTracking(hand, true);
            controllerPoses_[hand] = location.pose;
            if (hand == 1) {
                const auto &q = location.pose.orientation;
                controllerAimDirection_ = {
                    -2.0f * (q.x * q.z + q.w * q.y),
                    -2.0f * (q.y * q.z - q.w * q.x),
                    -(1.0f - 2.0f * (q.x * q.x + q.y * q.y)),
                };
                controllerAimValid_ = true;
            }
            if (hand == 1 && config.mode == VrDisplayMode::Cinema) {
                updateCinemaCursor(location.pose, config);
            } else if (hand == 1 && config.mode == VrDisplayMode::Immersive) {
                updateImmersiveCursor(config);
            }
        }
        if (!cursorValidityKnown_ || lastCursorValid_ != configCursorValid_) {
            cursorValidityKnown_ = true;
            lastCursorValid_ = configCursorValid_;
            log(std::string("Steam Frame controller pointer target=") +
                (configCursorValid_ ? "hit" : "miss") +
                " mode=" + std::to_string(static_cast<int>(config.mode)) +
                (configCursorValid_ ? " u=" + std::to_string(cursorU_) +
                                      " v=" + std::to_string(cursorV_) : ""));
        }
        if (rightSelectPressed) {
            if (config.mode != VrDisplayMode::Flat && configCursorValid_ && pointer_) {
                log("Steam Frame right trigger clicked VR controls");
                pointer_(cursorU_, cursorV_, true);
            } else {
                int paused = 0;
                if (mpv_get_property(mpv_, "pause", MPV_FORMAT_FLAG, &paused) >= 0) {
                    paused = !paused;
                    mpv_set_property(mpv_, "pause", MPV_FORMAT_FLAG, &paused);
                    log(std::string("Steam Frame right trigger toggled playback paused=") + (paused ? "yes" : "no"));
                    if (input_) input_("setPlaybackState", paused ? 0.0 : 1.0);
                }
            }
        }
        if (leftSelectPressed && input_) {
            log("Steam Frame left trigger requested seek back");
            input_("seekBack", 0.0);
        }
        if (config.mode != VrDisplayMode::Flat && configCursorValid_ && pointer_) {
            const auto now = std::chrono::steady_clock::now();
            const bool moved = !pointerPositionSent_ ||
                std::abs(cursorU_ - lastPointerU_) >= 0.001f ||
                std::abs(cursorV_ - lastPointerV_) >= 0.001f;
            if (moved && now - lastPointerUpdate_ >= std::chrono::milliseconds(33)) {
                pointer_(cursorU_, cursorV_, false);
                lastPointerU_ = cursorU_;
                lastPointerV_ = cursorV_;
                pointerPositionSent_ = true;
                lastPointerUpdate_ = now;
            }
        }
    }

    void setControllerTracking(size_t hand, bool tracked) {
        if (controllerTrackingKnown_[hand] && controllerTracked_[hand] == tracked) return;
        controllerTrackingKnown_[hand] = true;
        controllerTracked_[hand] = tracked;
        log(std::string("Steam Frame controller hand=") + (hand == 0 ? "left" : "right") +
            " tracking=" + (tracked ? "yes" : "no"));
    }

    void logInteractionProfiles() {
        for (size_t hand = 0; hand < handPaths_.size(); ++hand) {
            XrInteractionProfileState profileState{XR_TYPE_INTERACTION_PROFILE_STATE};
            if (XR_FAILED(xrGetCurrentInteractionProfile(xrSession_, handPaths_[hand], &profileState))) continue;
            if (interactionProfileQueried_[hand] &&
                profileState.interactionProfile == currentInteractionProfiles_[hand]) continue;
            interactionProfileQueried_[hand] = true;
            currentInteractionProfiles_[hand] = profileState.interactionProfile;
            char path[XR_MAX_PATH_LENGTH]{};
            uint32_t length = 0;
            if (profileState.interactionProfile != XR_NULL_PATH &&
                XR_SUCCEEDED(xrPathToString(xrInstance_, profileState.interactionProfile,
                                           sizeof(path), &length, path))) {
                log(std::string("OpenXR active interaction profile hand=") +
                    (hand == 0 ? "left" : "right") + " path=" + path);
            } else {
                log(std::string("OpenXR active interaction profile hand=") +
                    (hand == 0 ? "left" : "right") + " path=none");
            }
        }
    }

    void updateCinemaCursor(const XrPosef &aim, const VrPlaybackConfig &config) {
        const float c = std::cos(config.yawRadians), s = std::sin(config.yawRadians);
        const XrVector3f center{-std::sin(config.yawRadians) * config.distanceMeters,
                                config.verticalOffsetMeters,
                                -std::cos(config.yawRadians) * config.distanceMeters};
        const float dx = aim.position.x - center.x;
        const float dy = aim.position.y - center.y;
        const float dz = aim.position.z - center.z;
        const float originX = c * dx - s * dz;
        const float originY = dy;
        const float originZ = s * dx + c * dz;
        const auto &q = aim.orientation;
        const float dirX = -2.0f * (q.x * q.z + q.w * q.y);
        const float dirY = -2.0f * (q.y * q.z - q.w * q.x);
        const float dirZ = -(1.0f - 2.0f * (q.x * q.x + q.y * q.y));
        const float localDirX = c * dirX - s * dirZ;
        const float localDirY = dirY;
        const float localDirZ = s * dirX + c * dirZ;
        if (localDirZ >= -0.001f) return;
        const float distance = -originZ / localDirZ;
        if (distance <= 0.0f) return;
        const float x = originX + distance * localDirX;
        const float y = originY + distance * localDirY;
        const float height = config.widthMeters * static_cast<float>(config.videoHeight) /
                             static_cast<float>(std::max(1, config.videoWidth));
        if (std::abs(x) > config.widthMeters * 0.5f || std::abs(y) > height * 0.5f) return;
        cursorU_ = 0.5f + x / config.widthMeters;
        cursorV_ = 0.5f - y / height;
        configCursorValid_ = true;
    }

    void updateImmersiveCursor(const VrPlaybackConfig &config) {
        const float cy = std::cos(config.yawRadians), sy = std::sin(config.yawRadians);
        const auto &direction = controllerAimDirection_;
        const float x = cy * direction.x + sy * direction.z;
        const float y = direction.y;
        const float z = -sy * direction.x + cy * direction.z;
        float u = 0.5f, v = 0.5f;
        if (config.projection == VrProjectionType::Fisheye) {
            const float theta = std::acos(std::clamp(-z, -1.0f, 1.0f));
            const float radius = theta / 1.57079632679f;
            if (radius > 1.0f) return;
            const float azimuth = std::atan2(y, x);
            u += radius * std::cos(azimuth) * 0.5f;
            // OpenGL video UVs grow upward; the controls WebView's pointer
            // coordinates grow downward.
            v -= radius * std::sin(azimuth) * 0.5f;
        } else {
            const float longitude = std::atan2(x, -z);
            if (config.projection == VrProjectionType::Equirect180 &&
                std::abs(longitude) > 1.57079632679f) return;
            const float span = config.projection == VrProjectionType::Equirect180
                ? 3.14159265359f : 6.28318530718f;
            u = longitude / span + 0.5f;
            v = 0.5f - std::asin(std::clamp(y, -1.0f, 1.0f)) / 3.14159265359f;
        }
        if (config.stereo == VrStereoLayout::SideBySide ||
            config.stereo == VrStereoLayout::SideBySideReversed) {
            u = (config.stereo == VrStereoLayout::SideBySide ? 0.0f : 0.5f) + u * 0.5f;
        } else if (config.stereo == VrStereoLayout::TopBottom ||
                   config.stereo == VrStereoLayout::TopBottomReversed) {
            const bool leftEyeTop = config.stereo == VrStereoLayout::TopBottom;
            v = leftEyeTop ? v * 0.5f : 0.5f + v * 0.5f;
        }
        cursorU_ = u;
        cursorV_ = v;
        configCursorValid_ = true;
    }

    void drawControllerCursor(uint32_t width, uint32_t height) {
        const int x = static_cast<int>(cursorU_ * static_cast<float>(width));
        const int y = static_cast<int>((1.0f - cursorV_) * static_cast<float>(height));
        constexpr int arm = 14, thickness = 3;
        glEnable(GL_SCISSOR_TEST);
        glClearColor(0.15f, 0.95f, 0.75f, 1.0f);
        glScissor(x - arm, y - thickness / 2, arm * 2, thickness);
        glClear(GL_COLOR_BUFFER_BIT);
        glScissor(x - thickness / 2, y - arm, thickness, arm * 2);
        glClear(GL_COLOR_BUFFER_BIT);
        glDisable(GL_SCISSOR_TEST);
    }

    bool renderMpvToVideoTexture() {
        if (!videoFramebuffer_ || !videoTexture_) {
            lastFrameFailure_ = "immersive video texture resources are missing";
            return false;
        }
        glViewport(0, 0, videoTextureWidth_, videoTextureHeight_);
        glBindFramebuffer(GL_FRAMEBUFFER, videoFramebuffer_);
        mpv_opengl_fbo fbo{static_cast<int>(videoFramebuffer_), videoTextureWidth_, videoTextureHeight_, 0};
        int flipY = 1;
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_OPENGL_FBO, &fbo},
            {MPV_RENDER_PARAM_FLIP_Y, &flipY},
            {MPV_RENDER_PARAM_INVALID, nullptr},
        };
        noteMpvFrameUpdate();
        const int result = mpv_render_context_render(mpvRender_, params);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        if (result < 0) lastFrameFailure_ = std::string("mpv immersive render: ") + mpv_error_string(result);
        return result >= 0;
    }

    bool acquireSwapchainImage(Swapchain &swapchain, uint32_t *imageIndex) {
        XrSwapchainImageAcquireInfo acquireInfo{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        XrResult result = xrAcquireSwapchainImage(swapchain.handle, &acquireInfo, imageIndex);
        if (XR_FAILED(result)) {
            lastFrameFailure_ = "xrAcquireSwapchainImage: " + xrError(xrInstance_, result);
            return false;
        }
        XrSwapchainImageWaitInfo waitInfo{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        waitInfo.timeout = XR_INFINITE_DURATION;
        result = xrWaitSwapchainImage(swapchain.handle, &waitInfo);
        if (XR_SUCCEEDED(result)) return true;
        XrSwapchainImageReleaseInfo releaseInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xrReleaseSwapchainImage(swapchain.handle, &releaseInfo);
        lastFrameFailure_ = "xrWaitSwapchainImage: " + xrError(xrInstance_, result);
        return false;
    }

    bool acquireSwapchainImage(size_t index, uint32_t *imageIndex) {
        return index < swapchains_.size() && acquireSwapchainImage(swapchains_[index], imageIndex);
    }

    static void drawControllerEllipsoid(float rx, float ry, float rz) {
        constexpr int rings = 8;
        constexpr int segments = 12;
        for (int ring = 0; ring < rings; ++ring) {
            const float a0 = -1.57079632679f + 3.14159265359f * ring / rings;
            const float a1 = -1.57079632679f + 3.14159265359f * (ring + 1) / rings;
            glBegin(GL_QUAD_STRIP);
            for (int segment = 0; segment <= segments; ++segment) {
                const float theta = 6.28318530718f * segment / segments;
                const float cosTheta = std::cos(theta), sinTheta = std::sin(theta);
                glVertex3f(rx * std::cos(a0) * cosTheta, ry * std::sin(a0), rz * std::cos(a0) * sinTheta);
                glVertex3f(rx * std::cos(a1) * cosTheta, ry * std::sin(a1), rz * std::cos(a1) * sinTheta);
            }
            glEnd();
        }
    }

    static void multiplyInversePose(const XrPosef &pose) {
        const auto &q = pose.orientation;
        const float sinHalf = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z);
        if (sinHalf > 1e-6f) {
            const float angle = 2.0f * std::atan2(sinHalf, q.w) * 57.2957795131f;
            glRotatef(angle, -q.x / sinHalf, -q.y / sinHalf, -q.z / sinHalf);
        }
        glTranslatef(-pose.position.x, -pose.position.y, -pose.position.z);
    }

    void drawTrackedControllers(const XrView &view) {
        if (!controllerTracked_[0] && !controllerTracked_[1]) return;
        glPushAttrib(GL_ALL_ATTRIB_BITS);
        const float nearPlane = 0.05f;
        glMatrixMode(GL_PROJECTION);
        glPushMatrix();
        glLoadIdentity();
        glFrustum(std::tan(view.fov.angleLeft) * nearPlane,
                  std::tan(view.fov.angleRight) * nearPlane,
                  std::tan(view.fov.angleDown) * nearPlane,
                  std::tan(view.fov.angleUp) * nearPlane,
                  nearPlane, 30.0f);
        glMatrixMode(GL_MODELVIEW);
        glPushMatrix();
        glLoadIdentity();
        multiplyInversePose(view.pose);
        glDisable(GL_TEXTURE_2D);
        glDisable(GL_CULL_FACE);
        glDisable(GL_DEPTH_TEST);
        glUseProgram(0);
        for (size_t hand = 0; hand < controllerTracked_.size(); ++hand) {
            if (!controllerTracked_[hand]) continue;
            const XrPosef &pose = controllerPoses_[hand];
            glPushMatrix();
            glTranslatef(pose.position.x, pose.position.y, pose.position.z);
            const auto &q = pose.orientation;
            const float sinHalf = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z);
            if (sinHalf > 1e-6f) {
                glRotatef(2.0f * std::atan2(sinHalf, q.w) * 57.2957795131f,
                          q.x / sinHalf, q.y / sinHalf, q.z / sinHalf);
            }
            // Monotone native silhouette of each tracked Steam Frame controller.
            glColor4f(0.79f, 0.83f, 0.87f, 1.0f);
            glPushMatrix();
            glTranslatef(0.0f, 0.0f, 0.047f);
            drawControllerEllipsoid(0.036f, 0.014f, 0.040f);
            glPopMatrix();
            glPushMatrix();
            glTranslatef(0.0f, -0.052f, 0.072f);
            glRotatef(-9.0f, 1.0f, 0.0f, 0.0f);
            drawControllerEllipsoid(0.021f, 0.052f, 0.024f);
            glPopMatrix();
            glColor4f(0.20f, 0.24f, 0.28f, 1.0f);
            glPushMatrix();
            glTranslatef(hand == 0 ? -0.016f : 0.016f, 0.012f, 0.045f);
            drawControllerEllipsoid(0.008f, 0.004f, 0.008f);
            glPopMatrix();
            glLineWidth(2.0f);
            glColor4f(0.15f, 0.95f, 0.78f, 0.9f);
            glBegin(GL_LINES);
            glVertex3f(0.0f, 0.0f, 0.0f);
            glVertex3f(0.0f, 0.0f, -15.0f);
            glEnd();
            glPopMatrix();
        }
        glPopMatrix();
        glMatrixMode(GL_PROJECTION);
        glPopMatrix();
        glMatrixMode(GL_MODELVIEW);
        glPopAttrib();
    }

    bool renderControllerOverlayEye(GLuint image, const Swapchain &swapchain, const XrView &view) {
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer_);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, image, 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            lastFrameFailure_ = "controller overlay framebuffer incomplete";
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            return false;
        }
        glViewport(0, 0, static_cast<GLsizei>(swapchain.width), static_cast<GLsizei>(swapchain.height));
        glPushAttrib(GL_COLOR_BUFFER_BIT | GL_ENABLE_BIT);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_BLEND);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        drawTrackedControllers(view);
        glPopAttrib();
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        const GLenum glError = glGetError();
        if (glError != GL_NO_ERROR) lastFrameFailure_ = "OpenGL controller overlay error=" + std::to_string(glError);
        return glError == GL_NO_ERROR;
    }

    bool renderProjectionEye(GLuint image, const Swapchain &swapchain, const XrView &view,
                             uint32_t eye, const VrPlaybackConfig &config) {
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer_);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, image, 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            lastFrameFailure_ = "immersive eye framebuffer incomplete status=" +
                std::to_string(glCheckFramebufferStatus(GL_FRAMEBUFFER));
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            return false;
        }
        glViewport(0, 0, static_cast<GLsizei>(swapchain.width), static_cast<GLsizei>(swapchain.height));
        glDisable(GL_DEPTH_TEST);
        glUseProgram(projectionProgram_);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, videoTexture_);
        glUniform1i(glGetUniformLocation(projectionProgram_, "videoTexture"), 0);
        glUniform1i(glGetUniformLocation(projectionProgram_, "projectionType"), static_cast<int>(config.projection));
        glUniform1i(glGetUniformLocation(projectionProgram_, "stereoLayout"), static_cast<int>(config.stereo));
        glUniform1i(glGetUniformLocation(projectionProgram_, "eyeIndex"), static_cast<GLint>(eye));
        glUniform4f(glGetUniformLocation(projectionProgram_, "fovTan"),
                    std::tan(view.fov.angleLeft), std::tan(view.fov.angleRight),
                    std::tan(view.fov.angleDown), std::tan(view.fov.angleUp));
        glUniform4f(glGetUniformLocation(projectionProgram_, "headOrientation"),
                    view.pose.orientation.x, view.pose.orientation.y,
                    view.pose.orientation.z, view.pose.orientation.w);
        glUniform1f(glGetUniformLocation(projectionProgram_, "contentYaw"), config.yawRadians);
        glUniform4f(glGetUniformLocation(projectionProgram_, "controllerAim"),
                    controllerAimDirection_.x, controllerAimDirection_.y,
                    controllerAimDirection_.z, controllerAimValid_ ? 1.0f : 0.0f);
        glBegin(GL_QUADS);
        glVertex2f(-1.0f, -1.0f);
        glVertex2f(1.0f, -1.0f);
        glVertex2f(1.0f, 1.0f);
        glVertex2f(-1.0f, 1.0f);
        glEnd();
        drawTrackedControllers(view);
        glUseProgram(0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        const GLenum glError = glGetError();
        if (glError != GL_NO_ERROR) {
            lastFrameFailure_ = "OpenGL projection render error=" + std::to_string(glError);
        }
        return glError == GL_NO_ERROR;
    }

    bool pollXrEvents() {
        XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
        while (true) {
            const XrResult pollResult = xrPollEvent(xrInstance_, &event);
            if (pollResult != XR_SUCCESS && pollResult != XR_EVENT_UNAVAILABLE) {
                if (!XR_FAILED(pollResult)) break;
                lastFrameFailure_ = "xrPollEvent: " + xrError(xrInstance_, pollResult);
                log(lastFrameFailure_);
                return false;
            }
            if (pollResult == XR_EVENT_UNAVAILABLE) break;
            if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
                const auto *changed = reinterpret_cast<const XrEventDataSessionStateChanged *>(&event);
                sessionState_ = changed->state;
                log(std::string("OpenXR session lifecycle state=") +
                    xrSessionStateName(sessionState_) +
                    " event-time=" + std::to_string(changed->time));
                if (sessionState_ == XR_SESSION_STATE_READY && !sessionRunning_) {
                    XrSessionBeginInfo beginInfo{XR_TYPE_SESSION_BEGIN_INFO};
                    beginInfo.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                    const XrResult beginResult = xrBeginSession(xrSession_, &beginInfo);
                    if (XR_FAILED(beginResult)) {
                        lastFrameFailure_ = "xrBeginSession: " + xrError(xrInstance_, beginResult);
                        log(lastFrameFailure_);
                        return false;
                    }
                    sessionRunning_ = true;
                    log("OpenXR session entered READY and began");
                } else if (sessionState_ == XR_SESSION_STATE_STOPPING && sessionRunning_) {
                    const XrResult endResult = xrEndSession(xrSession_);
                    if (XR_FAILED(endResult)) {
                        lastFrameFailure_ = "xrEndSession: " + xrError(xrInstance_, endResult);
                        log(lastFrameFailure_);
                        return false;
                    }
                    sessionRunning_ = false;
                    log("OpenXR session ended in STOPPING; waiting for the next READY state");
                } else if (sessionState_ == XR_SESSION_STATE_FOCUSED) {
                    logInteractionProfiles();
                } else if (sessionState_ == XR_SESSION_STATE_EXITING ||
                           sessionState_ == XR_SESSION_STATE_LOSS_PENDING) {
                    lastFrameFailure_ = std::string("OpenXR session state ") +
                        (sessionState_ == XR_SESSION_STATE_EXITING ? "EXITING" : "LOSS_PENDING");
                    log(lastFrameFailure_);
                    return false;
                }
            } else if (event.type == XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED) {
                logInteractionProfiles();
            }
            event = {XR_TYPE_EVENT_DATA_BUFFER};
        }
        return true;
    }

    bool renderFlatFrame() {
        if (!display_ || !glxWindow_ || !context_ || !mpvRender_) return false;
        XWindowAttributes attributes{};
        if (!XGetWindowAttributes(display_, hostWindow_, &attributes) ||
            attributes.width <= 0 || attributes.height <= 0) return false;
        XMoveResizeWindow(display_, window_, 0, 0,
                          static_cast<unsigned int>(attributes.width),
                          static_cast<unsigned int>(attributes.height));
        XRaiseWindow(display_, window_);
        glXMakeCurrent(display_, glxWindow_, context_);
        glViewport(0, 0, attributes.width, attributes.height);
        mpv_opengl_fbo fbo{0, attributes.width, attributes.height, 0};
        int flipY = 1;
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_OPENGL_FBO, &fbo},
            {MPV_RENDER_PARAM_FLIP_Y, &flipY},
            {MPV_RENDER_PARAM_INVALID, nullptr},
        };
        noteMpvFrameUpdate();
        if (mpv_render_context_render(mpvRender_, params) < 0) return false;
        glXSwapBuffers(display_, glxWindow_);
        mpv_render_context_report_swap(mpvRender_);
        return true;
    }

    void noteMpvFrameUpdate() {
        const uint64_t updates = mpv_render_context_update(mpvRender_);
        if (updates & MPV_RENDER_UPDATE_FRAME) {
            videoFrameUpdateCount_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void destroyOpenXr() {
        if (xrSession_ != XR_NULL_HANDLE) {
            if (sessionRunning_) {
                xrRequestExitSession(xrSession_);
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
                while (sessionRunning_ && std::chrono::steady_clock::now() < deadline) {
                    if (!pollXrEvents()) break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
            }
            for (auto &swapchain : swapchains_) {
                if (swapchain.handle != XR_NULL_HANDLE) xrDestroySwapchain(swapchain.handle);
            }
            swapchains_.clear();
            destroySwapchain(cinemaSwapchain_);
            for (auto &space : aimSpaces_) {
                if (space != XR_NULL_HANDLE) xrDestroySpace(space);
                space = XR_NULL_HANDLE;
            }
            if (xrSpace_ != XR_NULL_HANDLE) xrDestroySpace(xrSpace_);
            xrSpace_ = XR_NULL_HANDLE;
            xrDestroySession(xrSession_);
            xrSession_ = XR_NULL_HANDLE;
        }
        swapchainFormat_ = 0;
        sessionRunning_ = false;
        sessionState_ = XR_SESSION_STATE_UNKNOWN;
        currentInteractionProfiles_.fill(XR_NULL_PATH);
        interactionProfileQueried_.fill(false);
        controllerTracked_.fill(false);
        destroyControllerActions();
        if (xrInstance_ != XR_NULL_HANDLE) xrDestroyInstance(xrInstance_);
        xrInstance_ = XR_NULL_HANDLE;
    }

    void destroyControllerActions() {
        if (selectAction_ != XR_NULL_HANDLE) xrDestroyAction(selectAction_);
        if (triggerAction_ != XR_NULL_HANDLE) xrDestroyAction(triggerAction_);
        if (aimAction_ != XR_NULL_HANDLE) xrDestroyAction(aimAction_);
        if (actionSet_ != XR_NULL_HANDLE) xrDestroyActionSet(actionSet_);
        selectAction_ = XR_NULL_HANDLE;
        triggerAction_ = XR_NULL_HANDLE;
        aimAction_ = XR_NULL_HANDLE;
        actionSet_ = XR_NULL_HANDLE;
        triggerActionKnown_.fill(false);
        triggerDown_.fill(false);
        selectActionKnown_.fill(false);
        aimActionKnown_.fill(false);
    }

    void destroyGlResources() {
        if (projectionProgram_) glDeleteProgram(projectionProgram_);
        projectionProgram_ = 0;
        if (videoFramebuffer_) glDeleteFramebuffers(1, &videoFramebuffer_);
        videoFramebuffer_ = 0;
        if (videoTexture_) glDeleteTextures(1, &videoTexture_);
        videoTexture_ = 0;
        if (framebuffer_) glDeleteFramebuffers(1, &framebuffer_);
        framebuffer_ = 0;
    }

    void destroyGlx() {
        if (display_ && context_) glXMakeCurrent(display_, None, nullptr);
        if (display_ && context_) glXDestroyContext(display_, context_);
        context_ = nullptr;
        if (display_ && pbuffer_) glXDestroyPbuffer(display_, pbuffer_);
        pbuffer_ = 0;
        if (display_ && glxWindow_) glXDestroyWindow(display_, glxWindow_);
        glxWindow_ = 0;
        if (display_ && window_) XDestroyWindow(display_, window_);
        window_ = 0;
        if (display_ && colormap_) XFreeColormap(display_, colormap_);
        colormap_ = 0;
        if (display_) XCloseDisplay(display_);
        display_ = nullptr;
    }

    bool failInit(const std::string &reason) {
        initializeError_ = reason;
        return false;
    }

    bool failXr(std::string *error, const char *operation, XrResult result) {
        if (error) *error = std::string(operation) + " failed: " + xrError(xrInstance_, result);
        destroyOpenXr();
        return false;
    }

    void finishInitialization(bool success, const std::string &error) {
        std::lock_guard<std::mutex> lock(mutex_);
        initialized_ = true;
        if (!success && initializeError_.empty()) initializeError_ = error;
        cv_.notify_all();
    }

    bool isStopping() {
        std::lock_guard<std::mutex> lock(mutex_);
        return stopping_;
    }

    void log(const std::string &message) const {
        if (log_) log_(message);
    }

    mpv_handle *mpv_ = nullptr;
    Window hostWindow_ = 0;
    LogCallback log_;
    InputCallback input_;
    PointerCallback pointer_;
    Display *display_ = nullptr;
    GLXFBConfig fbConfig_ = nullptr;
    Window window_ = 0;
    Colormap colormap_ = 0;
    GLXWindow glxWindow_ = 0;
    GLXPbuffer pbuffer_ = 0;
    GLXContext context_ = nullptr;
    mpv_render_context *mpvRender_ = nullptr;
    XrInstance xrInstance_ = XR_NULL_HANDLE;
    XrSystemId xrSystem_ = XR_NULL_SYSTEM_ID;
    XrSession xrSession_ = XR_NULL_HANDLE;
    XrSpace xrSpace_ = XR_NULL_HANDLE;
    XrEnvironmentBlendMode compositionBlendMode_ = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    XrActionSet actionSet_ = XR_NULL_HANDLE;
    XrAction aimAction_ = XR_NULL_HANDLE;
    XrAction selectAction_ = XR_NULL_HANDLE;
    XrAction triggerAction_ = XR_NULL_HANDLE;
    std::array<XrPath, 2> handPaths_{XR_NULL_PATH, XR_NULL_PATH};
    std::array<XrSpace, 2> aimSpaces_{XR_NULL_HANDLE, XR_NULL_HANDLE};
    XrSessionState sessionState_ = XR_SESSION_STATE_UNKNOWN;
    bool sessionRunning_ = false;
    std::vector<XrViewConfigurationView> viewConfig_;
    std::vector<Swapchain> swapchains_;
    Swapchain cinemaSwapchain_;
    int64_t swapchainFormat_ = 0;
    GLuint framebuffer_ = 0;
    GLuint videoTexture_ = 0;
    GLuint videoFramebuffer_ = 0;
    GLuint projectionProgram_ = 0;
    int videoTextureWidth_ = 0;
    int videoTextureHeight_ = 0;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::thread thread_;
    VrPlaybackConfig config_;
    VrDisplayMode lastAppliedMode_ = VrDisplayMode::Flat;
    uint64_t configRevision_ = 0;
    uint64_t appliedRevision_ = 0;
    std::string initializeError_;
    std::string transitionError_;
    std::string lastFrameFailure_;
    bool initialized_ = false;
    bool stopping_ = false;
    std::atomic<bool> frameDirty_{true};
    std::atomic<uint64_t> videoFrameUpdateCount_{0};
    bool controllerSyncErrorLogged_ = false;
    std::array<bool, 2> controllerTracked_{false, false};
    std::array<bool, 2> controllerTrackingKnown_{false, false};
    std::array<XrPosef, 2> controllerPoses_{};
    std::array<bool, 2> selectActionActive_{false, false};
    std::array<bool, 2> selectActionKnown_{false, false};
    std::array<bool, 2> selectActionErrorLogged_{false, false};
    std::array<bool, 2> triggerActionActive_{false, false};
    std::array<bool, 2> triggerActionKnown_{false, false};
    std::array<bool, 2> triggerActionErrorLogged_{false, false};
    std::array<bool, 2> triggerDown_{false, false};
    std::array<bool, 2> aimActionActive_{false, false};
    std::array<bool, 2> aimActionKnown_{false, false};
    std::array<bool, 2> aimActionErrorLogged_{false, false};
    std::array<XrPath, 2> currentInteractionProfiles_{XR_NULL_PATH, XR_NULL_PATH};
    std::array<bool, 2> interactionProfileQueried_{false, false};
    bool cursorValidityKnown_ = false;
    bool lastCursorValid_ = false;
    bool shouldRenderKnown_ = false;
    bool lastShouldRender_ = false;
    bool configCursorValid_ = false;
    float cursorU_ = 0.5f;
    float cursorV_ = 0.5f;
    float lastPointerU_ = 0.5f;
    float lastPointerV_ = 0.5f;
    bool pointerPositionSent_ = false;
    XrVector3f controllerAimDirection_{0.0f, 0.0f, -1.0f};
    bool controllerAimValid_ = false;
    std::chrono::steady_clock::time_point lastPointerUpdate_{};
};

OpenXrMpvRenderer::OpenXrMpvRenderer(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

std::unique_ptr<OpenXrMpvRenderer> OpenXrMpvRenderer::create(
    mpv_handle *mpv, Window hostWindow, LogCallback log, InputCallback input,
    PointerCallback pointer, std::string *error) {
    if (!mpv || hostWindow == 0) {
        if (error) *error = "OpenXR renderer requires an initialized mpv player and X11 host window";
        return nullptr;
    }
    auto impl = std::make_unique<Impl>(mpv, hostWindow, std::move(log),
                                       std::move(input), std::move(pointer));
    if (!impl->start(error)) return nullptr;
    return std::unique_ptr<OpenXrMpvRenderer>(new OpenXrMpvRenderer(std::move(impl)));
}

OpenXrMpvRenderer::~OpenXrMpvRenderer() = default;

bool OpenXrMpvRenderer::setConfig(const VrPlaybackConfig &config, std::string *error) {
    return impl_ && impl_->setConfig(config, error);
}

bool OpenXrMpvRenderer::isRunning() const {
    return impl_ && impl_->isRunning();
}

uint64_t OpenXrMpvRenderer::videoFrameUpdateCount() const {
    return impl_ ? impl_->videoFrameUpdateCount() : 0;
}

void OpenXrMpvRenderer::stop() {
    if (impl_) impl_->stop();
}

} // namespace nuvio
