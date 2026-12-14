Warning: truncated output (original token count: 47068)
Total output lines: 3815

// Linux player bridge for Nuvio Desktop.
//
// Phase 1: embed libmpv into the host AWT Canvas's X11 window (via mpv's
// "wid" option) and implement the playback/track/subtitle JNI surface the
// Kotlin NativePlayerBridge declares. Playback state is polled by the
// Kotlin side through the getter methods; the event sink is used only for
// the (stubbed) webview control overlay, so Phase 1 forwards nothing.
//
// Parity note: addon/debrid streams reach this bridge already resolved to
// a URL plus HTTP header lines. We forward headerLines verbatim to mpv's
// http-header-fields, exactly like the macOS/Windows bridges, so header-
// gated addons and debrid links behave identically.

#include <jni.h>
#include <mpv/client.h>
#include <dlfcn.h>
#if defined(__aarch64__)
#include "openxr_mpv_renderer.h"
#include <openxr/openxr.h>
#endif

#include <gtk/gtk.h>
#include <gdk/gdkx.h>
#include <webkit2/webkit2.h>
#include <X11/Xlib.h>
#include <X11/extensions/Xcomposite.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <clocale>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <fstream>
#include <filesystem>
#include <mutex>
#include <limits>
#include <memory>
#include <system_error>
#include <cstdlib>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <sys/resource.h>
#include <sys/utsname.h>
#include <unistd.h>
#include <vector>

// Diagnostic logging is opt-in via NUVIO_BRIDGE_DEBUG=1 so a normal run is quiet;
// genuine errors always log via NUVIO_ERR.
static bool nuvioDebug() {
    static const bool on = std::getenv("NUVIO_BRIDGE_DEBUG") != nullptr;
    return on;
}
// Millisecond monotonic timestamp in every line: cold-start and stall
// investigations need real deltas, and g_get_monotonic_time is cheap.
#define NUVIO_ERR(...) do { fprintf(stderr, "[nuvio-bridge %8ld] ", (long)(g_get_monotonic_time() / 1000)); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); fflush(stderr); } while (0)
#define NUVIO_LOG(...) do { if (nuvioDebug()) { NUVIO_ERR(__VA_ARGS__); } } while (0)

namespace {

JavaVM *gVm = nullptr;
constexpr double kMaxVolumePercent = 200.0;
constexpr uint64_t kOverlayReplyTag = 0x6f766c79;  // 'ovly': overlay-add reply_userdata (high 32 bits)
constexpr int kDirtyReportedSnapSkipTicks = 90;

struct Player {
    mpv_handle *mpv = nullptr;
#if defined(__aarch64__)
    std::unique_ptr<nuvio::OpenXrMpvRenderer> vrRenderer;
    std::mutex vrMutex;
    Window vrHostWindow = 0;
    bool steamVrLogsCollected = false;
    std::atomic<int> vrOverlayWidth{0};
    std::atomic<int> vrOverlayHeight{0};
#endif
    std::thread eventThread;
    std::atomic<bool> running{false};
    std::atomic<bool> ended{false};
    std::atomic<uint64_t> playbackRestartCount{0};
    int decoderPriority = 1;
    jobject eventSink = nullptr;    // global ref, JS control events dispatch here
    jmethodID eventMethod = nullptr; // onPlayerEvent(String, double)
    jmethodID logMethod = nullptr;
    // Phase 2: WebKitGTK controls overlay, all touched only on the GTK thread
    GtkWidget *gtkWindow = nullptr;
    WebKitWebView *webview = nullptr;
    Window hostXid = 0;
    Window overlayXid = 0;   // controls window, composite-redirected offscreen
                             // (invisible on screen but still receives input)
    guint updateTimer = 0;    // 200ms: state push + input raise
    guint compositeTimer = 0; // fast: snapshot controls page -> mpv overlay
    guint frameTickCallback = 0; // samples GTK frame and presentation timing
    int64_t uiMetricsWindowStartUs = 0;
    int64_t uiLastCompositeTickUs = 0;
    uint64_t uiCompositeTickCount = 0;
    uint64_t uiCompositeGapSumUs = 0, uiCompositeGapMaxUs = 0, uiCompositeGapOver50ms = 0;
    uint64_t uiCompositeCallbackSumUs = 0, uiCompositeCallbackMaxUs = 0;
    uint64_t uiCompositeOver16ms = 0;
    int64_t uiLastFrameTimeUs = 0;
    int64_t uiLastPresentedTimeUs = 0;
    int64_t uiLastProcessedFrameCounter = 0;
    uint64_t uiFrameCallbackCount = 0, uiFrameIntervalSumUs = 0, uiFrameIntervalMaxUs = 0;
    uint64_t uiFrameJankEstimate = 0, uiFrameHistoryGaps = 0;
    uint64_t uiCompletedFrameCount = 0, uiPresentFeedbackCount = 0;
    uint64_t uiPresentIntervalSumUs = 0, uiPresentIntervalMaxUs = 0;
    uint64_t uiPresentLatencyMaxUs = 0, uiPresentPredictionErrorMaxUs = 0;
    uint64_t uiPresentUnavailableCount = 0, uiRefreshIntervalUs = 0;
    bool overlayActive = true;   // controls currently visible/interacting
    int fadeTicks = 0;           // extra composite ticks to render the fade-out
    bool overlayPushed = false;  // an overlay is currently set on mpv
    std::atomic<bool> audioErrorSeen{false};
    // Native mirror of the page's cursor-hiding (CSS cursor:none never takes
    // effect on the redirected overlay window — see setOverlayCursorHidden).
    GdkCursor *cursorVisible = nullptr;  // "default", owned
    GdkCursor *cursorHidden = nullptr;   // blank, owned
    bool cursorIsHidden = false;
    // Async WebKit snapshot of the controls page (premultiplied ARGB32 with real
    // alpha). Reading the redirected window's X pixmap instead is renderer- and
    // driver-dependent: on NVIDIA the dmabuf renderer leaves the pixmap empty and
    // the fallback renderer fills the page background opaque, so the overlay
    // either vanishes or blacks out the video underneath.
    cairo_surface_t *snapSurf = nullptr;      // buffer mpv's overlay points at
    cairo_surface_t *snapSurfPrev = nullptr;  // kept one push longer: mpv may
                                              // still sample it mid-frame
    // overlay-add is issued async: a synchronous mpv_command blocks the GTK thread
    // ~3.5ms per frame waiting on the busy playback core. mpv copies the pixels
    // when the command EXECUTES, so a surface must not be freed while an add that
    // points at it is still queued. Adds carry a sequence number, the event loop
    // records completions, and overlayBarrier() (a synchronous no-op; mpv runs
    // commands in order) drains the queue before any surface is freed.
    std::atomic<uint64_t> overlaySeqIssued{0};
    std::atomic<uint64_t> overlaySeqDone{0};
    int64_t overlayAsyncAt = 0;
    bool snapInFlight = false;
    int snapWaitTicks = 0;  // watchdog: ticks spent waiting on the in-flight snapshot
    // Snapshot requests are generation-stamped: a watchdog reset (or teardown)
    // bumps the generation so the abandoned request's late callback is dropped
    // instead of racing the replacement (double-clearing snapInFlight, pushing
    // overlays out of order, or rotating a surface mpv's VO still samples).
    int snapGen = 0;
    GCancellable *snapCancel = nullptr;  // cancels the in-flight snapshot, owned
    int snapCooldownTicks = 0;  // watchdog backoff before the next request
    int snapResets = 0;         // consecutive watchdog resets without a snapshot
    int snapStill = 0;          // consecutive snapshots identical to the last pushed one
    int snapSkip = 0;           // composite ticks left before the next request while still
    bool overlayDirtyReported = false;
    int64_t lastHiddenCompositeCheckUs = 0;
    std::string lastUpdateJs;
    // Controls-state payload buffering (macOS/Windows parity): the first
    // updateControls arrives before the page defines window.playerControls, so a
    // fire-and-forget eval loses it and the loading screen shows a bare spinner
    // on black (no title/artwork) until some state change forces a resend. The
    // latest payload is kept for the player's whole life (not cleared once
    // delivered): Kotlin dedups by structure and may never resend, so this is
    // also what restores the page after a web-process crash/reload.
    std::string pendingControlsJson;
    std::mutex subtitleStyleMutex;
    bool hasAppliedSubtitleStyle = false;
    bool subtitleUseLibass = true;
    bool subtitleBold = false;
    double subtitleFontSize = 54.0;
    int64_t subtitleRawPosition = 90;
    std::string appliedSubtitleAssOverride;
    std::string appliedSubtitleAssStyleOverride;
    double appliedSubtitleScale = 1.0;
    int64_t appliedSubtitlePosition = 90;
    std::atomic<bool> firstFrameShown{false};  // gates the loading-screen composite
    // Keyboard shortcuts render a small feedback toast in the page without
    // revealing the chrome, so they open the composite gate for a bounded
    // window instead of latching overlayActive (nothing would ever close it —
    // hideChrome only fires when visible chrome fades).
    int toastTicks = 0;
    // Page elements macOS/Windows show over the video while the chrome is
    // hidden (their webviews are always-visible layers). Mirrored from the
    // state JSON so the gate stays open while either is on screen.
    bool skipPromptShown = false;
    bool nextEpisodeShown = false;
    bool openingShown = false;
    // X input focus owner before the overlay grabbed it (teardown restores it;
    // 0 = nothing saved). The overlay holds real X focus while the player is
    // attached — WKWebView/WebView2 parity — so the page's own keydown
    // shortcuts work instead of a Kotlin-side reimplementation.
    Window savedFocusXid = 0;
};

// ---- Player liveness -----------------------------------------------------
// The GTK timers (compositeTick / pushPlayerUpdate) hold a Player* and run on
// the detached GTK thread. They must never touch a Player that dispose() has
// freed, nor a half-unloaded process during exit. Guard every callback: skip if
// the process is shutting down or the Player is no longer registered as live.
std::mutex gLiveMutex;
std::set<Player *> gLivePlayers;
std::atomic<bool> gShuttingDown{false};

bool playerAlive(Player *p) {
    if (gShuttingDown.load()) return false;
    std::lock_guard<std::mutex> lk(gLiveMutex);
    return gLivePlayers.find(p) != gLivePlayers.end();
}

// ---- GTK thread ----------------------------------------------------------
// GTK is not thread-safe: it is initialised on a dedicated thread that owns
// the default main context + loop, and every GTK/WebKit call is marshalled
// there via g_main_context_invoke.

std::once_flag gGtkOnce;
std::atomic<bool> gGtkReady{false};
std::thread gGtkThread;

void gtkThreadMain() {
    // Force the X11 GDK backend. On Wayland sessions (e.g. KDE Plasma) GTK would
    // otherwise pick the Wayland backend and the controls window would be a
    // Wayland surface — but we drive it with X11/XComposite (the AWT host is an
    // XWayland X11 window), which fails with BadMatch on Composite. XWayland
    // always provides X11, so this is safe and matches GDK_BACKEND=x11.
    gdk_set_allowed_backends("x11");
    gtk_init(nullptr, nullptr);
    // Grayscale text antialiasing for the controls page: it is captured with
    // transparency and scaled by mpv, which turns subpixel (LCD) antialiasing
    // into colored fringes around the text.
    g_object_set(gtk_settings_get_default(), "gtk-xft-rgba", "none", nullptr);
    gGtkReady.store(true);
    gtk_main();
}

void ensureGtk() {
    std::call_once(gGtkOnce, [] {
        gGtkThread = std::thread(gtkThreadMain);
        gGtkThread.detach();
        while (!gGtkReady.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });
}

// Escape a UTF-8 string as a JS string literal (single-quoted).
std::string jsLiteral(const std::string &s) {
    std::string out = "'";
    for (char c : s) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '\'': out += "\\'"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default: out.push_back(c);
        }
    }
    out.push_back('\'');
    return out;
}

void evalJs(WebKitWebView *webview, const std::string &script) {
    if (!webview) return;
    webkit_web_view_evaluate_javascript(webview, script.c_str(), -1, nullptr,
                                        nullptr, nullptr, nullptr, nullptr);
}

struct VrPointerCall {
    Player *player;
    double x;
    double y;
    bool click;
};

void wakeSnapshots(Player *player);
void releaseSnapshots(Player *player);

gboolean vrPointerTrampoline(gpointer data) {
    std::unique_ptr<VrPointerCall> call(static_cast<VrPointerCall *>(data));
    if (!playerAlive(call->player) || !call->player->webview) return G_SOURCE_REMOVE;
    if (call->click) {
        NUVIO_LOG("VR pointer click dispatched x=%.3f y=%.3f webview=%dx%d",
                  call->x, call->y,
                  gtk_widget_get_allocated_width(GTK_WIDGET(call->player->webview)),
                  gtk_widget_get_allocated_height(GTK_WIDGET(call->player->webview)));
    }
    char script[160];
    std::snprintf(script, sizeof(script),
                  "window.playerVrPointer&&window.playerVrPointer(%.6f,%.6f,%s)",
                  std::clamp(call->x, 0.0, 1.0), std::clamp(call->y, 0.0, 1.0),
                  call->click ? "true" : "false");
    evalJs(call->player->webview, script);
    return G_SOURCE_REMOVE;
}

void dispatchVrPointer(Player *player, double x, double y, bool click) {
    if (!player || !gGtkReady.load()) return;
    if (click) NUVIO_LOG("VR pointer click queued x=%.3f y=%.3f", x, y);
    auto *call = new VrPointerCall{player, x, y, click};
    g_main_context_invoke(nullptr, vrPointerTrampoline, call);
}

#if defined(__aarch64__)
gboolean refreshVrOverlayGeometry(gpointer data) {
    auto *player = static_cast<Player *>(data);
    if (!playerAlive(player) || !player->mpv) return G_SOURCE_REMOVE;
    if (player->overlayPushed) {
        const char *remove[] = {"overlay-remove", "0", nullptr};
        mpv_command(player->mpv, remove);
        player->overlayPushed = false;
        releaseSnapshots(player);
    }
    player->snapStill = 0;
    player->snapSkip = 0;
    wakeSnapshots(player);
    NUVIO_LOG("VR controls overlay geometry refreshed target=%dx%d",
              player->vrOverlayWidth.load(std::memory_order_relaxed),
              player->vrOverlayHeight.load(std::memory_order_relaxed));
    return G_SOURCE_REMOVE;
}

void setVrOverlayTargetSize(Player *player, uint32_t width, uint32_t height) {
    if (!player) return;
    const int newWidth = static_cast<int>(width);
    const int newHeight = static_cast<int>(height);
    const int oldWidth = player->vrOverlayWidth.exchange(newWidth, std::memory_order_relaxed);
    const int oldHeight = player->vrOverlayHeight.exchange(newHeight, std::memory_order_relaxed);
    if (oldWidth == newWidth && oldHeight == newHeight) return;
    if (gGtkReady.load()) g_main_context_invoke(nullptr, refreshVrOverlayGeometry, player);
}
#endif

// Run fn on the GTK thread and block until it completes.
struct SyncCall {
    std::function<void()> fn;
    std::mutex m;
    std::condition_variable cv;
    bool done = false;
};

gboolean syncTrampoline(gpointer data) {
    auto *s = static_cast<SyncCall *>(data);
    s->fn();
    {
        std::lock_guard<std::mutex> lock(s->m);
        s->done = true;
    }
    s->cv.notify_one();
    return G_SOURCE_REMOVE;
}

void gtkSync(std::function<void()> fn) {
    if (!gGtkReady.load()) return;
    SyncCall s;
    s.fn = std::move(fn);
    g_main_context_invoke(nullptr, syncTrampoline, &s);
    std::unique_lock<std::mutex> lock(s.m);
    s.cv.wait(lock, [&] { return s.done; });
}

// ---- X error handler -----------------------------------------------------
// libmpv's X11 VO resets the process-wide X error handler to NULL (Xlib's
// default, which exits on any X error) when it shuts down. Put the app's
// handler back after each mpv instance is destroyed. Both steps run on the
// GTK thread so a GDK error trap can't capture or undo the change.

XErrorHandler gAppXErrorHandler = nullptr;
std::once_flag gAppXErrorHandlerOnce;

int ignoreXError(Display *, XErrorEvent *) { return 0; }

void rememberAppXErrorHandler() {
    std::call_once(gAppXErrorHandlerOnce, [] {
        ensureGtk();
        gtkSync([] {
            // Xlib has no getter: swap in a no-op handler to read the current one.
            XErrorHandler current = XSetErrorHandler(ignoreXError);
            XSetErrorHandler(current);
            gAppXErrorHandler = current;
        });
    });
}

void restoreAppXErrorHandler() {
    if (!gAppXErrorHandler) return;
    gtkSync([] { XSetErrorHandler(gAppXErrorHandler); });
}

// ---- small helpers -------------------------------------------------------

std::string jstringToUtf8(JNIEnv *env, jstring value) {
    if (value == nullptr) return {};
    // Not GetStringUTFChars: that returns Modified UTF-8 (CESU-8), where any
    // non-BMP character (emoji in an episode overview, decorative characters in
    // stream names) becomes a 6-byte surrogate-pair encoding that is NOT valid
    // UTF-8. WebKit then rejects the whole controls eval script, and since the
    // Kotlin side dedups payloads, the page can stay on defaults (no theme, no
    // episode list) for the entire session. Convert from UTF-16 like the
    // macOS/Windows bridges do.
    const jchar *chars = env->GetStringChars(value, nullptr);
    if (!chars) return {};
    jsize len = env->GetStringLength(value);
    glong written = 0;
    gchar *utf8 = g_utf16_to_utf8(reinterpret_cast<const gunichar2 *>(chars),
                                  len, nullptr, &written, nullptr);
    env->ReleaseStringChars(value, chars);
    if (!utf8) {
        NUVIO_ERR("jstringToUtf8: UTF-16 -> UTF-8 conversion failed (len=%d)", (int)len);
        return {};
    }
    std::string result(utf8, (size_t)written);
    g_free(utf8);
    return result;
}

jstring utf8ToJstring(JNIEnv *env, const std::string &value) {
    return env->NewStringUTF(value.c_str());
}

jstring utf8ToJstringChecked(JNIEnv *env, const char *value) {
    glong length = 0;
    gunichar2 *utf16 = g_utf8_to_utf16(value ? value : "", -1, nullptr, &length, nullptr);
    if (!utf16) return nullptr;
    jstring result = env->NewString(reinterpret_cast<const jchar *>(utf16), (jsize)length);
    g_free(utf16);
    return result;
}

double mpvGetDouble(mpv_handle *mpv, const char *name) {
    double out = 0.0;
    if (mpv_get_property(mpv, name, MPV_FORMAT_DOUBLE, &out) < 0) return 0.0;
    return out;
}

int64_t mpvGetInt(mpv_handle *mpv, const char *name) {
    int64_t out = 0;
    if (mpv_get_property(mpv, name, MPV_FORMAT_INT64, &out) < 0) return 0;
    return out;
}

bool mpvGetFlag(mpv_handle *mpv, const char *name) {
    int flag = 0;
    if (mpv_get_property(mpv, name, MPV_FORMAT_FLAG, &flag) < 0) return false;
    return flag != 0;
}

void mpvSetFlag(mpv_handle *mpv, const char *name, bool value) {
    int flag = value ? 1 : 0;
    mpv_set_property(mpv, name, MPV_FORMAT_FLAG, &flag);
}

// "Loading" for the UI, mirroring the macOS bridge (rawLoadingWithPaused). Stays
// true through the whole file-open phase (no duration/tracks yet) so Nuvio keeps
// its loading screen up instead of revealing mpv's black frame — e.g. while a
// non-faststart MP4 fetches its moov and seeks to the resume point.
bool computeLoading(mpv_handle *mpv) {
    if (!mpv) return true;
    bool paused = mpvGetFlag(mpv, "pause");
    bool eof = mpvGetFlag(mpv, "eof-reached");
    bool idle = mpvGetFlag(mpv, "core-idle");
    bool bufferingCache = mpvGetFlag(mpv, "paused-for-cache");
    bool fileReady = mpvGetDouble(mpv, "duration") > 0.0 ||
                     mpvGetInt(mpv, "track-list/count") > 0;
    return !fileReady || (idle && !paused && !eof) || bufferingCache;
}

// Loading for the whole initial open: stay true until the FIRST FRAME is actually
// shown, so Nuvio's opening overlay (dismissed the first time isLoading is false,
// a one-way latch) survives mpv's flag flicker during open + resume-seek. After
// the first frame, fall back to computeLoading so mid-playback rebuffers still show.
…37068 tokens truncated…ow != 0 ? JNI_TRUE : JNI_FALSE;
#else
    (void)handle;
    return JNI_FALSE;
#endif
}

JNIEXPORT jboolean JNICALL NP(setVrPlayback)(JNIEnv *, jobject, jlong handle, jint mode,
                                              jint projection, jint stereo, jfloat distance,
                                              jfloat width, jfloat height, jfloat yaw,
                                              jint videoWidth, jint videoHeight) {
#if defined(__aarch64__)
    Player *p = asPlayer(handle);
    if (!p) return JNI_FALSE;
    if (mode < 0 || mode > 2 || projection < 0 || projection > 3 || stereo < 0 || stereo > 4 ||
        !std::isfinite(distance) || !std::isfinite(width) || !std::isfinite(height) ||
        !std::isfinite(yaw) || videoWidth <= 0 || videoHeight <= 0) return JNI_FALSE;
    std::lock_guard<std::mutex> lock(p->vrMutex);
    nuvio::VrPlaybackConfig config;
    config.mode = static_cast<nuvio::VrDisplayMode>(mode);
    config.projection = static_cast<nuvio::VrProjectionType>(projection);
    config.stereo = static_cast<nuvio::VrStereoLayout>(stereo);
    config.distanceMeters = distance;
    config.widthMeters = width;
    config.verticalOffsetMeters = height;
    config.yawRadians = yaw;
    config.videoWidth = videoWidth;
    config.videoHeight = videoHeight;
    std::string error;
    auto createRenderer = [p](std::string *rendererError) {
        return nuvio::OpenXrMpvRenderer::create(
            p->mpv, p->vrHostWindow,
            [](const std::string &message) {
                appendHardwareDiagnosticLine("info", "nuvio-vr", message);
            },
            [p](const std::string &type, double value) {
                sendPlayerEventFromNativeThread(p, type.c_str(), value);
            },
            [p](double x, double y, bool click) {
                dispatchVrPointer(p, x, y, click);
            },
            [p](uint32_t width, uint32_t height) {
                setVrOverlayTargetSize(p, width, height);
            }, rendererError);
    };
    auto keepFlatRendererIfNeeded = [&]() {
        auto fallback = createRenderer(&error);
        if (!fallback) {
            appendHardwareDiagnosticLine("error", "nuvio-vr",
                "event=FLAT_RENDER_FALLBACK_FAILED reason=" + error);
            return;
        }
        appendHardwareDiagnosticLine("info", "nuvio-vr",
            "event=MPV_RENDER_CONTEXT_READY stage=flat-fallback current-vo=" +
            diagnosticProperty(p->mpv, "current-vo"));
        const int libmpvResult = mpv_set_property_string(p->mpv, "options/vo", "libmpv");
        if (libmpvResult < 0 || !waitForVideoOutput(p->mpv, "libmpv")) {
            fallback->stop();
            appendHardwareDiagnosticLine("error", "nuvio-vr",
                "event=FLAT_RENDER_FALLBACK_OUTPUT_FAILED result=" + std::to_string(libmpvResult) +
                " current-vo=" + diagnosticProperty(p->mpv, "current-vo"));
            return;
        }
        const bool recovered = refreshPlaybackAfterOutputChange(p, "libmpv", fallback.get());
        p->vrRenderer = std::move(fallback);
        appendHardwareDiagnosticLine("warning", "nuvio-vr",
            "event=FLAT_RENDER_FALLBACK vo=" + diagnosticProperty(p->mpv, "current-vo") +
            " playback-recovered=" + (recovered ? "yes" : "no"));
    };
    auto restoreGpuOutput = [&](const char *event) {
        const int result = mpv_set_property_string(p->mpv, "options/vo", "gpu");
        if (result < 0 || !waitForVideoOutput(p->mpv, "gpu")) {
            appendHardwareDiagnosticLine("error", "nuvio-vr",
                std::string("event=") + event + " reason=gpu-output-restore result=" +
                std::to_string(result) + " current-vo=" + diagnosticProperty(p->mpv, "current-vo"));
            keepFlatRendererIfNeeded();
            return false;
        }
        if (!refreshPlaybackAfterOutputChange(p, "gpu")) {
            appendHardwareDiagnosticLine("error", "nuvio-vr",
                std::string("event=") + event + " reason=gpu-playback-refresh-failed");
            keepFlatRendererIfNeeded();
            return false;
        }
        appendHardwareDiagnosticLine("info", "nuvio-vr",
            std::string("event=") + event + " vo=gpu hwdec=" +
            diagnosticProperty(p->mpv, "hwdec-current"));
        return true;
    };
    if (mode == 0) {
        if (!p->vrRenderer) return JNI_TRUE;
        // Switch the VO while libmpv's render context is still alive. The
        // renderer is stopped immediately afterward, before playback refresh.
        const int gpuResult = mpv_set_property_string(p->mpv, "options/vo", "gpu");
        const bool gpuReady = gpuResult >= 0 && waitForVideoOutput(p->mpv, "gpu");
        if (!gpuReady) {
            appendHardwareDiagnosticLine("error", "nuvio-vr",
                "event=EXIT_GPU_SWITCH_FAILED result=" + std::to_string(gpuResult) +
                " current-vo=" + diagnosticProperty(p->mpv, "current-vo"));
        }
        p->vrRenderer->stop();
        p->vrRenderer.reset();
        if (!gpuReady) {
            if (!restoreGpuOutput("EXIT_FALLBACK")) return JNI_TRUE;
        } else if (!refreshPlaybackAfterOutputChange(p, "gpu")) {
            appendHardwareDiagnosticLine("error", "nuvio-vr",
                "event=EXIT_PLAYBACK_REFRESH_FAILED vo=" + diagnosticProperty(p->mpv, "current-vo"));
            keepFlatRendererIfNeeded();
            return JNI_TRUE;
        }
        appendHardwareDiagnosticLine("info", "nuvio-vr", "event=EXIT_COMPLETE vo=gpu");
        return JNI_TRUE;
    }

    if (!p->vrRenderer) {
        appendHardwareDiagnosticLine("info", "nuvio-vr",
            "event=ACTIVATE_REQUESTED mode=" + std::to_string(mode));
        const char *runtimeManifest = std::getenv("XR_RUNTIME_JSON");
        std::error_code pathError;
        const bool manifestVisible = runtimeManifest && *runtimeManifest &&
            std::filesystem::is_regular_file(runtimeManifest, pathError);
        const bool clientVisible = std::filesystem::is_regular_file(
            "/opt/steamvr/bin/linuxarm64/vrclient.so", pathError);
        appendHardwareDiagnosticLine("info", "nuvio-vr",
            "event=RUNTIME_CHECK manifest-configured=" + std::string(runtimeManifest && *runtimeManifest ? "yes" : "no") +
            " manifest-visible=" + (manifestVisible ? "yes" : "no") +
            " steamvr-client-visible=" + (clientVisible ? "yes" : "no"));
        const XrResult runtimeResult = probeVrRuntime();
        if (XR_FAILED(runtimeResult)) {
            appendHardwareDiagnosticLine("error", "nuvio-vr",
                "event=ACTIVATE_FAILED stage=runtime result=" +
                std::to_string(static_cast<int>(runtimeResult)) +
                " name=" + openXrResultName(runtimeResult));
            if (!p->steamVrLogsCollected) {
                p->steamVrLogsCollected = true;
                collectSteamVrFailureLogs();
            }
            return JNI_FALSE;
        }
        // mpv's libmpv VO requires an existing render context. Create that
        // context first, then switch outputs and explicitly recover playback.
        auto renderer = createRenderer(&error);
        if (!renderer) {
            appendHardwareDiagnosticLine("error", "nuvio-vr",
                "event=ACTIVATE_FAILED stage=renderer reason=" + error);
            return JNI_FALSE;
        }
        appendHardwareDiagnosticLine("info", "nuvio-vr",
            "event=MPV_RENDER_CONTEXT_READY stage=activate current-vo=" +
            diagnosticProperty(p->mpv, "current-vo"));
        const int voResult = mpv_set_property_string(p->mpv, "options/vo", "libmpv");
        if (voResult < 0 || !waitForVideoOutput(p->mpv, "libmpv")) {
            appendHardwareDiagnosticLine("error", "nuvio-vr",
                "event=ACTIVATE_FAILED stage=video-output result=" + std::to_string(voResult) +
                " current-vo=" + diagnosticProperty(p->mpv, "current-vo"));
            renderer->stop();
            restoreGpuOutput("ACTIVATE_FALLBACK");
            return JNI_FALSE;
        }
        appendHardwareDiagnosticLine("info", "nuvio-vr", "event=VIDEO_OUTPUT_READY vo=libmpv");
        if (!refreshPlaybackAfterOutputChange(p, "libmpv", renderer.get())) {
            appendHardwareDiagnosticLine("error", "nuvio-vr",
                "event=ACTIVATE_FAILED stage=video-frame-refresh; restoring baseline gpu output");
            renderer->stop();
            restoreGpuOutput("ACTIVATE_FALLBACK");
            return JNI_FALSE;
        }
        if (!renderer->setConfig(config, &error)) {
            renderer->stop();
            const bool gpuRestored = restoreGpuOutput("ACTIVATE_FALLBACK");
            appendHardwareDiagnosticLine("error", "nuvio-vr",
                "event=ACTIVATE_FAILED stage=openxr reason=" + error +
                " gpu-restored=" + (gpuRestored ? "yes" : "no"));
            return JNI_FALSE;
        }
        p->vrRenderer = std::move(renderer);
        appendHardwareDiagnosticLine("info", "nuvio-vr",
            "event=ACTIVATE_COMPLETE mode=" + std::to_string(mode));
        return JNI_TRUE;
    }
    if (!p->vrRenderer->setConfig(config, &error)) {
        appendHardwareDiagnosticLine("error", "nuvio-vr", "event=MODE_CHANGE_FAILED reason=" + error);
        return JNI_FALSE;
    }
    appendHardwareDiagnosticLine("info", "nuvio-vr", "event=MODE_CHANGE_COMPLETE mode=" + std::to_string(mode));
    return JNI_TRUE;
#else
    (void)handle; (void)mode; (void)projection; (void)stereo;
    (void)distance; (void)width; (void)height; (void)yaw; (void)videoWidth; (void)videoHeight;
    return JNI_FALSE;
#endif
}

// ---- tracks & subtitles (mpv properties) --------------------------------

JNIEXPORT jstring JNICALL NP(audioTracksJson)(JNIEnv *env, jobject, jlong handle) {
    Player *p = asPlayer(handle);
    if (!p) return utf8ToJstring(env, "[]");
    return utf8ToJstring(env, buildTracksJson(p->mpv, "audio"));
}

JNIEXPORT jstring JNICALL NP(stringProperty)(JNIEnv *env, jobject, jlong handle, jstring name) {
    Player *p = asPlayer(handle);
    if (!p) return utf8ToJstring(env, "");
    return utf8ToJstring(env, mpvGetStr(p->mpv, jstringToUtf8(env, name)));
}

JNIEXPORT jstring JNICALL NP(subtitleTracksJson)(JNIEnv *env, jobject, jlong handle) {
    Player *p = asPlayer(handle);
    if (!p) return utf8ToJstring(env, "[]");
    return utf8ToJstring(env, buildTracksJson(p->mpv, "sub"));
}

JNIEXPORT void JNICALL NP(selectAudioTrack)(JNIEnv *, jobject, jlong handle, jint trackId) {
    Player *p = asPlayer(handle);
    if (!p) return;
    int64_t id = trackId;
    if (trackId < 0) mpv_set_property_string(p->mpv, "aid", "no");
    else mpv_set_property(p->mpv, "aid", MPV_FORMAT_INT64, &id);
}

JNIEXPORT void JNICALL NP(setAudioLanguages)(JNIEnv *env, jobject, jlong handle, jstring languages) {
    Player *p = asPlayer(handle);
    if (!p) return;
    std::string value = jstringToUtf8(env, languages);
    mpv_set_property_string(p->mpv, "alang", value.c_str());
    mpv_set_property_string(p->mpv, "aid", "auto");
}

JNIEXPORT void JNICALL NP(selectSubtitleTrack)(JNIEnv *, jobject, jlong handle, jint trackId) {
    Player *p = asPlayer(handle);
    if (!p) return;
    int64_t id = trackId;
    if (trackId < 0) mpv_set_property_string(p->mpv, "sid", "no");
    else mpv_set_property(p->mpv, "sid", MPV_FORMAT_INT64, &id);
}

JNIEXPORT void JNICALL NP(addSubtitleUrl)(JNIEnv *env, jobject, jlong handle, jstring url) {
    Player *p = asPlayer(handle);
    if (!p) return;
    std::string sub = jstringToUtf8(env, url);
    const char *cmd[] = {"sub-add", sub.c_str(), "select", nullptr};
    mpv_command(p->mpv, cmd);
}

JNIEXPORT void JNICALL NP(clearExternalSubtitles)(JNIEnv *, jobject, jlong handle) {
    Player *p = asPlayer(handle);
    if (!p) return;
    const char *cmd[] = {"sub-remove", nullptr};
    mpv_command(p->mpv, cmd);
}

JNIEXPORT void JNICALL NP(clearExternalSubtitlesAndSelect)(JNIEnv *, jobject, jlong handle, jint trackId) {
    Player *p = asPlayer(handle);
    if (!p) return;
    const char *cmd[] = {"sub-remove", nullptr};
    mpv_command(p->mpv, cmd);
    int64_t id = trackId;
    if (trackId < 0) mpv_set_property_string(p->mpv, "sid", "no");
    else mpv_set_property(p->mpv, "sid", MPV_FORMAT_INT64, &id);
}

JNIEXPORT void JNICALL NP(setSubtitleVisible)(JNIEnv *, jobject, jlong handle, jboolean visible) {
    Player *p = asPlayer(handle);
    if (p) mpv_set_property_string(p->mpv, "sub-visibility", visible ? "yes" : "no");
}

JNIEXPORT void JNICALL NP(setSubtitleDelayMs)(JNIEnv *, jobject, jlong handle, jint delayMs) {
    Player *p = asPlayer(handle);
    if (p) mpvSetDouble(p->mpv, "sub-delay", delayMs / 1000.0);
}

JNIEXPORT void JNICALL NP(applySubtitleStyle)(
    JNIEnv *env, jobject, jlong handle, jstring textColor, jstring backgroundColor,
    jstring outlineColor, jfloat outlineSize, jboolean bold, jfloat fontSize, jint subPos,
    jboolean useLibass, jboolean stripSdh) {
    Player *p = asPlayer(handle);
    if (!p) return;
    double size = std::max(18.0, std::min(120.0, static_cast<double>(fontSize)));
    int64_t position = std::max(0, std::min(150, static_cast<int>(subPos)));
    {
        std::lock_guard<std::mutex> lock(p->subtitleStyleMutex);
        p->hasAppliedSubtitleStyle = true;
        p->subtitleUseLibass = useLibass == JNI_TRUE;
        p->subtitleBold = bold == JNI_TRUE;
        p->subtitleFontSize = size;
        p->subtitleRawPosition = position;
    }
    syncLinuxSubtitleTrackOverride(p, true);
    mpv_set_property_string(p->mpv, "sub-color", jstringToUtf8(env, textColor).c_str());
    mpv_set_property_string(p->mpv, "sub-border-color", jstringToUtf8(env, outlineColor).c_str());
    std::string background = jstringToUtf8(env, backgroundColor);
    if (background.empty()) background = "#00000000";
    mpv_set_property_string(p->mpv, "sub-back-color", background.c_str());
    mpv_set_property_string(p->mpv, "sub-border-style",
                            background.rfind("#00", 0) == 0 ? "outline-and-shadow" : "background-box");
    std::string border = std::to_string(outlineSize);
    mpv_set_property_string(p->mpv, "sub-border-size", border.c_str());
    mpv_set_property_string(p->mpv, "sub-bold", bold == JNI_TRUE ? "yes" : "no");
    mpvSetDouble(p->mpv, "sub-font-size", size);
    // Strip captions written for deaf and hard-of-hearing viewers.
    mpv_set_property_string(p->mpv, "sub-filter-sdh", stripSdh == JNI_TRUE ? "yes" : "no");
    mpv_set_property_string(p->mpv, "sub-filter-sdh-harder", stripSdh == JNI_TRUE ? "yes" : "no");
}

JNIEXPORT void JNICALL NP(setSubtitleAppearance)(
    JNIEnv *env, jobject, jlong handle, jstring font, jstring fontsDir, jstring shadowColor,
    jfloat shadowOffset, jfloat shadowBlur) {
    Player *p = asPlayer(handle);
    if (!p) return;
    std::string dir = jstringToUtf8(env, fontsDir);
    if (!dir.empty()) mpv_set_property_string(p->mpv, "sub-fonts-dir", dir.c_str());
    mpv_set_property_string(p->mpv, "sub-font", jstringToUtf8(env, font).c_str());
    mpv_set_property_string(p->mpv, "sub-shadow-color", jstringToUtf8(env, shadowColor).c_str());
    std::string offset = std::to_string(shadowOffset);
    mpv_set_property_string(p->mpv, "sub-shadow-offset", offset.c_str());
    std::string blur = std::to_string(shadowBlur);
    mpv_set_property_string(p->mpv, "sub-blur", blur.c_str());
}

// ---- Phase 2 stubs: webview controls / window chrome / focus ------------

JNIEXPORT void JNICALL NP(updateControls)(JNIEnv *env, jobject, jlong handle, jstring controlsJson) {
    Player *p = asPlayer(handle);
    // No webview check: the webview is created asynchronously after create()
    // returns, and the first (often only) payload with the loading-screen
    // metadata arrives in exactly that window. Buffer it; the flush delivers it
    // once the page is up.
    if (!p) return;
    auto *u = new ControlsUpdate{p, jstringToUtf8(env, controlsJson)};
    g_main_context_invoke(nullptr, applyControlsOnGtk, u);
}
// Re-grant the overlay X input focus (initial grab happens at webview
// creation; Kotlin calls this on fullscreen changes and window refocus).
// focusOverlay ignores it unless X focus is already inside Nuvio.
JNIEXPORT void JNICALL NP(requestFocus)(JNIEnv *, jobject, jlong handle) {
    auto *player = reinterpret_cast<Player *>(handle);
    if (!player) return;
    g_main_context_invoke(nullptr,
                          +[](gpointer data) -> gboolean {
                              auto *p = static_cast<Player *>(data);
                              if (playerAlive(p)) focusOverlay(p);
                              return G_SOURCE_REMOVE;
                          },
                          player);
}
JNIEXPORT void JNICALL NP(applyWindowChrome)(JNIEnv *, jobject, jlong, jboolean, jint, jint, jint) {}
JNIEXPORT void JNICALL NP(setWindowBorderlessFullscreen)(
    JNIEnv *, jobject, jlong, jboolean, jint, jint, jint, jint) {}
// Named for its WebView2 origin; on Linux it warms the WebKitGTK engine (the
// JNI name is shared across the desktop bridges). Blocks up to 5s like the
// Windows implementation — Kotlin calls it from a daemon preload thread.
JNIEXPORT jboolean JNICALL NP(warmupWebView2)(JNIEnv *env, jobject, jstring controlsPageUrl) {
    {
        std::lock_guard<std::mutex> lock(gWarmupMutex);
        if (gWarmupStarted) return (gWarmupDone && gWarmupSucceeded) ? JNI_TRUE : JNI_FALSE;
        gWarmupStarted = true;
    }
    ensureGtk();
    g_main_context_invoke(nullptr, warmupOnGtk,
                          new std::string(jstringToUtf8(env, controlsPageUrl)));
    std::unique_lock<std::mutex> lock(gWarmupMutex);
    bool completed = gWarmupCv.wait_for(lock, std::chrono::seconds(5),
                                        [] { return gWarmupDone; });
    NUVIO_LOG("webview warmup %s",
              !completed ? "timed out" : gWarmupSucceeded ? "ready" : "failed");
    return (completed && gWarmupSucceeded) ? JNI_TRUE : JNI_FALSE;
}
JNIEXPORT void JNICALL NP(shutdownWebView2Warmup)(JNIEnv *, jobject) {
    if (gShuttingDown.load()) return;
    g_main_context_invoke(nullptr,
                          +[](gpointer) -> gboolean {
                              if (gWarmupWindow) {
                                  // Same fatal-X-error exposure as the overlay
                                  // teardown (see destroyWebviewOnGtk): the
                                  // webview's dispose queries the pointer
                                  // position while this window is dying.
                                  GdkDisplay *d =
                                      gtk_widget_get_display(gWarmupWindow);
                                  gdk_x11_display_error_trap_push(d);
                                  gtk_widget_destroy(gWarmupWindow);
                                  gdk_x11_display_error_trap_pop_ignored(d);
                                  // The view/ucm die with their window — null
                                  // them too or the adoption gate could later
                                  // read dangling pointers.
                                  gWarmupWindow = nullptr;
                                  gWarmupView = nullptr;
                                  gWarmupUcm = nullptr;
                              }
                              return G_SOURCE_REMOVE;
                          },
                          nullptr);
}
JNIEXPORT jboolean JNICALL NP(setWindowsDisplaySleepInhibited)(JNIEnv *, jobject, jboolean) {
    return JNI_FALSE;
}
JNIEXPORT void JNICALL NP(beginWindowDrag)(JNIEnv *, jobject, jlong) {}
JNIEXPORT void JNICALL NP(setWindowResizable)(JNIEnv *, jobject, jlong, jboolean) {}
JNIEXPORT void JNICALL NP(setWindowAspectRatio)(JNIEnv *, jobject, jlong, jfloat) {}
JNIEXPORT void JNICALL NP(layoutNativeSubviews)(JNIEnv *, jobject, jlong) {}
JNIEXPORT void JNICALL NP(reparentSurfaceNative)(JNIEnv *, jobject, jlong, jlong) {}

#undef NP
} // extern "C"
