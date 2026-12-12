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
    gl_FragColor = texture2D(videoTexture, sampleUv);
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
    Impl(mpv_handle *mpv, Window hostWindow, LogCallback log)
        : mpv_(mpv), hostWindow_(hostWindow), log_(std::move(log)) {}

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
        log("mpv OpenGL render context ready; GL=" + std::string(glVersion ? glVersion : "unknown") +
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
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (!stopping_) {
                        config_.mode = VrDisplayMode::Flat;
                        appliedRevision_ = configRevision_;
                    }
                    log("OpenXR frame failed; returning to flat playback");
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

    bool ensureOpenXr(const VrPlaybackConfig &config, std::string *error) {
        if (xrSession_ != XR_NULL_HANDLE) {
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
        if (!hasOpenGl) {
            if (error) *error = "The Steam Frame OpenXR runtime does not expose XR_KHR_opengl_enable";
            return false;
        }

        const char *enabled[] = {XR_KHR_OPENGL_ENABLE_EXTENSION_NAME};
        XrInstanceCreateInfo instanceInfo{XR_TYPE_INSTANCE_CREATE_INFO};
        std::strncpy(instanceInfo.applicationInfo.applicationName, "NuvioFrame", XR_MAX_APPLICATION_NAME_SIZE - 1);
        instanceInfo.applicationInfo.applicationVersion = 1;
        std::strncpy(instanceInfo.applicationInfo.engineName, "Nuvio native Linux", XR_MAX_ENGINE_NAME_SIZE - 1);
        instanceInfo.applicationInfo.engineVersion = 1;
        // Steam Frame's SteamVR runtime currently negotiates OpenXR 1.0.
        instanceInfo.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
        instanceInfo.enabledExtensionCount = 1;
        instanceInfo.enabledExtensionNames = enabled;
        result = xrCreateInstance(&instanceInfo, &xrInstance_);
        if (XR_FAILED(result)) return failXr(error, "create OpenXR instance", result);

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
        if (!framebuffer_) glGenFramebuffers(1, &framebuffer_);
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
        if (!pollXrEvents()) return false;
        if (!sessionRunning_) return true;
        if (config.mode == VrDisplayMode::Immersive && !ensureImmersiveResources(config, nullptr)) return false;
        XrFrameWaitInfo waitInfo{XR_TYPE_FRAME_WAIT_INFO};
        XrFrameState frameState{XR_TYPE_FRAME_STATE};
        XrResult result = xrWaitFrame(xrSession_, &waitInfo, &frameState);
        if (XR_FAILED(result)) return false;
        XrFrameBeginInfo beginInfo{XR_TYPE_FRAME_BEGIN_INFO};
        result = xrBeginFrame(xrSession_, &beginInfo);
        if (XR_FAILED(result)) return false;
        auto failFrame = [this, &frameState] {
            XrFrameEndInfo emptyEndInfo{XR_TYPE_FRAME_END_INFO};
            emptyEndInfo.displayTime = frameState.predictedDisplayTime;
            emptyEndInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
            xrEndFrame(xrSession_, &emptyEndInfo);
            return false;
        };
        if (!frameState.shouldRender) {
            XrFrameEndInfo emptyEndInfo{XR_TYPE_FRAME_END_INFO};
            emptyEndInfo.displayTime = frameState.predictedDisplayTime;
            emptyEndInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
            return XR_SUCCEEDED(xrEndFrame(xrSession_, &emptyEndInfo));
        }

        std::vector<XrCompositionLayerBaseHeader *> layers;
        XrCompositionLayerProjection projectionLayer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        XrCompositionLayerQuad quadLayer{XR_TYPE_COMPOSITION_LAYER_QUAD};
        std::vector<XrCompositionLayerProjectionView> projectionViews(viewConfig_.size());
        std::vector<XrView> locatedViews(viewConfig_.size());
        for (auto &view : locatedViews) view.type = XR_TYPE_VIEW;

        if (config.mode == VrDisplayMode::Cinema) {
            if (!renderMpvToSwapchain(0)) return failFrame();
            quadLayer.space = xrSpace_;
            quadLayer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            quadLayer.subImage.swapchain = swapchains_[0].handle;
            quadLayer.subImage.imageRect.offset = {0, 0};
            quadLayer.subImage.imageRect.extent = {
                static_cast<int32_t>(swapchains_[0].width),
                static_cast<int32_t>(swapchains_[0].height)};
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
                (viewState.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT) == 0) return failFrame();
            if (!renderMpvToVideoTexture()) return failFrame();
            projectionLayer.space = xrSpace_;
            for (uint32_t eye = 0; eye < count; ++eye) {
                uint32_t imageIndex = 0;
                if (!acquireSwapchainImage(eye, &imageIndex)) return failFrame();
                const auto &swapchain = swapchains_[eye];
                if (!renderProjectionEye(swapchain.images[imageIndex].image, swapchain, locatedViews[eye], eye, config)) {
                    XrSwapchainImageReleaseInfo releaseInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
                    xrReleaseSwapchainImage(swapchain.handle, &releaseInfo);
                    return failFrame();
                }
                XrSwapchainImageReleaseInfo releaseInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
                if (XR_FAILED(xrReleaseSwapchainImage(swapchain.handle, &releaseInfo))) return failFrame();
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
        endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        endInfo.layerCount = static_cast<uint32_t>(layers.size());
        endInfo.layers = layers.data();
        result = xrEndFrame(xrSession_, &endInfo);
        if (XR_SUCCEEDED(result)) mpv_render_context_report_swap(mpvRender_);
        return XR_SUCCEEDED(result);
    }

    bool renderMpvToSwapchain(size_t index) {
        uint32_t imageIndex = 0;
        if (!acquireSwapchainImage(index, &imageIndex)) return false;
        const auto &swapchain = swapchains_[index];
        const GLuint image = swapchain.images[imageIndex].image;
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer_);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, image, 0);
        const bool complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        int renderResult = -1;
        if (complete) {
            mpv_opengl_fbo fbo{static_cast<int>(framebuffer_), static_cast<int>(swapchain.width),
                               static_cast<int>(swapchain.height), 0};
            mpv_render_param params[] = {
                {MPV_RENDER_PARAM_OPENGL_FBO, &fbo},
                {MPV_RENDER_PARAM_INVALID, nullptr},
            };
            renderResult = mpv_render_context_render(mpvRender_, params);
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        XrSwapchainImageReleaseInfo releaseInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        const XrResult releaseResult = xrReleaseSwapchainImage(swapchain.handle, &releaseInfo);
        return complete && renderResult >= 0 && XR_SUCCEEDED(releaseResult);
    }

    bool renderMpvToVideoTexture() {
        if (!videoFramebuffer_ || !videoTexture_) return false;
        glViewport(0, 0, videoTextureWidth_, videoTextureHeight_);
        glBindFramebuffer(GL_FRAMEBUFFER, videoFramebuffer_);
        mpv_opengl_fbo fbo{static_cast<int>(videoFramebuffer_), videoTextureWidth_, videoTextureHeight_, 0};
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_OPENGL_FBO, &fbo},
            {MPV_RENDER_PARAM_INVALID, nullptr},
        };
        const int result = mpv_render_context_render(mpvRender_, params);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        return result >= 0;
    }

    bool acquireSwapchainImage(size_t index, uint32_t *imageIndex) {
        XrSwapchainImageAcquireInfo acquireInfo{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        if (XR_FAILED(xrAcquireSwapchainImage(swapchains_[index].handle, &acquireInfo, imageIndex))) return false;
        XrSwapchainImageWaitInfo waitInfo{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        waitInfo.timeout = XR_INFINITE_DURATION;
        if (XR_SUCCEEDED(xrWaitSwapchainImage(swapchains_[index].handle, &waitInfo))) return true;
        XrSwapchainImageReleaseInfo releaseInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xrReleaseSwapchainImage(swapchains_[index].handle, &releaseInfo);
        return false;
    }

    bool renderProjectionEye(GLuint image, const Swapchain &swapchain, const XrView &view,
                             uint32_t eye, const VrPlaybackConfig &config) {
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer_);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, image, 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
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
        glBegin(GL_QUADS);
        glVertex2f(-1.0f, -1.0f);
        glVertex2f(1.0f, -1.0f);
        glVertex2f(1.0f, 1.0f);
        glVertex2f(-1.0f, 1.0f);
        glEnd();
        glUseProgram(0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        return glGetError() == GL_NO_ERROR;
    }

    bool pollXrEvents() {
        XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
        while (xrPollEvent(xrInstance_, &event) == XR_SUCCESS) {
            if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
                const auto *changed = reinterpret_cast<const XrEventDataSessionStateChanged *>(&event);
                sessionState_ = changed->state;
                if (sessionState_ == XR_SESSION_STATE_READY && !sessionRunning_) {
                    XrSessionBeginInfo beginInfo{XR_TYPE_SESSION_BEGIN_INFO};
                    beginInfo.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                    if (XR_FAILED(xrBeginSession(xrSession_, &beginInfo))) return false;
                    sessionRunning_ = true;
                    log("OpenXR session entered READY and began");
                } else if (sessionState_ == XR_SESSION_STATE_STOPPING && sessionRunning_) {
                    xrEndSession(xrSession_);
                    sessionRunning_ = false;
                    log("OpenXR session stopped");
                } else if (sessionState_ == XR_SESSION_STATE_EXITING ||
                           sessionState_ == XR_SESSION_STATE_LOSS_PENDING) {
                    return false;
                }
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
        if (mpv_render_context_render(mpvRender_, params) < 0) return false;
        glXSwapBuffers(display_, glxWindow_);
        mpv_render_context_report_swap(mpvRender_);
        return true;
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
            if (xrSpace_ != XR_NULL_HANDLE) xrDestroySpace(xrSpace_);
            xrSpace_ = XR_NULL_HANDLE;
            xrDestroySession(xrSession_);
            xrSession_ = XR_NULL_HANDLE;
        }
        sessionRunning_ = false;
        sessionState_ = XR_SESSION_STATE_UNKNOWN;
        if (xrInstance_ != XR_NULL_HANDLE) xrDestroyInstance(xrInstance_);
        xrInstance_ = XR_NULL_HANDLE;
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
    XrSessionState sessionState_ = XR_SESSION_STATE_UNKNOWN;
    bool sessionRunning_ = false;
    std::vector<XrViewConfigurationView> viewConfig_;
    std::vector<Swapchain> swapchains_;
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
    bool initialized_ = false;
    bool stopping_ = false;
    std::atomic<bool> frameDirty_{true};
};

OpenXrMpvRenderer::OpenXrMpvRenderer(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

std::unique_ptr<OpenXrMpvRenderer> OpenXrMpvRenderer::create(
    mpv_handle *mpv, Window hostWindow, LogCallback log, std::string *error) {
    if (!mpv || hostWindow == 0) {
        if (error) *error = "OpenXR renderer requires an initialized mpv player and X11 host window";
        return nullptr;
    }
    auto impl = std::make_unique<Impl>(mpv, hostWindow, std::move(log));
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

void OpenXrMpvRenderer::stop() {
    if (impl_) impl_->stop();
}

} // namespace nuvio
