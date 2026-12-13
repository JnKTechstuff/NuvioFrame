Warning: truncated output (original token count: 46111)
Total output lines: 3730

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

gboolean vrPointerTrampoline(gpointer data) {
    std::unique_ptr<VrPointerCall> call(static_cast<VrPointerCall *>(data));
    if (!playerAlive(call->player) || !call->player->webview) return G_SOURCE_REMOVE;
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
    auto *call = new VrPointerCall{player, x, y, click};
    g_main_context_invoke(nullptr, vrPointerTrampoline, call);
}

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
bool playerLoading(Player *p) {
    if (!p || !p->mpv) return true;
    return !p->firstFrameShown.load() || computeLoading(p->mpv);
}

void mpvSetDouble(mpv_handle *mpv, const char *name, double value) {
    mpv_set_property(mpv, name, MPV_FORMAT_DOUBLE, &value);
}

// mpv http-header-fields wants a comma-separated list; commas and
// backslashes inside a header value must be backslash-escaped.
std::string joinHeaderFields(const std::vector<std::string> &headers) {
    std::string joined;
    for (size_t i = 0; i < headers.size(); ++i) {
        if (i > 0) joined.push_back(',');
        for (char c : headers[i]) {
            if (c == '\\' || c == ',') joined.push_back('\\');
            joined.push_back(c);
        }
    }
    return joined;
}

Player *asPlayer(jlong handle) { return reinterpret_cast<Player *>(handle); }

// ---- WebKitGTK controls overlay -----------------------------------------
// The controls are the SAME shared HTML page macOS/Windows use. JS talks to
// us via window.webkit.messageHandlers.player.postMessage({type,value}) — a
// WebKit convention WebKitGTK implements natively — and we push state back
// via window.playerControls()/window.playerUpdate(), identical to WKWebView.

JNIEnv *attachGtkThread() {
    JNIEnv *env = nullptr;
    if (!gVm) return nullptr;
    if (gVm->GetEnv((void **)&env, JNI_VERSION_1_6) == JNI_OK) return env;
    if (gVm->AttachCurrentThread((void **)&env, nullptr) == JNI_OK) return env;
    return nullptr;
}

// Completion of the probed controls-state eval: 'missing' means the page has
// not defined window.playerControls yet — keep the payload pending; the page's
// controlsReady message (or the next update) retries it.
void onControlsEval(GObject *src, GAsyncResult *res, gpointer data) {
    auto *player = static_cast<Player *>(data);
    GError *err = nullptr;
    JSCValue *v = webkit_web_view_evaluate_javascript_finish(WEBKIT_WEB_VIEW(src), res, &err);
    if (err) {
        // A real eval failure, not the page-not-ready probe (that returns
        // 'missing' successfully). E.g. an invalid script would land here —
        // never swallow it, this is the difference between a diagnosable log
        // line and a session-long silent default theme.
        NUVIO_ERR("controls eval failed: %s", err->message);
        g_error_free(err);
    }
    if (!playerAlive(player)) {
        if (v) g_object_unref(v);
        return;
    }
    char *s = (v && jsc_value_is_string(v)) ? jsc_value_to_string(v) : nullptr;
    // Deliberately keep pendingControlsJson after a successful delivery: the
    // Kotlin side dedups by structure and may never resend, so this buffered
    // copy is the only source for a re-push after a web-process crash/reload
    // (the page's full-state merge makes re-delivery idempotent).
    if (!(s && strcmp(s, "ok") == 0)) {
        NUVIO_LOG("controls payload deferred: page not ready yet");
    }
    if (s) g_free(s);
    if (v) g_object_unref(v);
}

// Deliver the pending controls payload, probing for window.playerControls so a
// too-early push is detected and retried instead of silently short-circuited.
// GTK thread only.
void wakeSnapshots(Player *player) {
    player->snapStill = 0;
    player->snapSkip = 0;
}

void flushControlsJson(Player *player) {
    wakeSnapshots(player);
    player->lastUpdateJs.clear();
    if (!player->webview || player->pendingControlsJson.empty()) return;
    std::string script =
        "(function(){if(!window.playerControls)return 'missing';"
        "window.playerControls(JSON.parse(" + jsLiteral(player->pendingControlsJson) + "));"
        "return 'ok';})()";
    webkit_web_view_evaluate_javascript(player->webview, script.c_str(), -1, nullptr,
                                        nullptr, nullptr, onControlsEval, player);
}

// Mirror the controls page's cursor-hiding natively. The page hides the cursor
// with CSS (cursor: none) when the chrome fades out, but on Linux that never
// reaches the screen: the composite-redirected overlay window pins its own
// cursor (the mutter blank-pointer workaround), the AWT canvas underneath never
// sees the pointer (the overlay is raised above it for input), and mpv's
// autohide is explicitly disabled. Swap the overlay cursor in lockstep with
// chrome visibility instead. GTK thread only.
void setOverlayCursorHidden(Player *player, bool hidden) {
    if (player->cursorIsHidden == hidden || !player->gtkWindow) return;
    GdkCursor *cur = hidden ? player->cursorHidden : player->cursorVisible;
    if (!cur) return;
    GdkWindow *gw = gtk_widget_get_window(player->gtkWindow);
    if (gw) gdk_window_set_cursor(gw, cur);
    // The WebKit view's own event window is what actually contains the pointer
    // and may define its own cursor (KWin honors it, so the toplevel's cursor is
    // never consulted there). Set it on both; WebKit may override the visible
    // cursor again on the next pointer move, which is fine — motion re-shows it.
    GdkWindow *wvw = player->webview
        ? gtk_widget_get_window(GTK_WIDGET(player->webview)) : nullptr;
    if (wvw && wvw != gw) gdk_window_set_cursor(wvw, cur);
    if (gw) gdk_display_flush(gdk_window_get_display(gw));
    player->cursorIsHidden = hidden;
    NUVIO_LOG("overlay cursor %s", hidden ? "hidden" : "shown");
}

// Top-level ancestor of w (the root's direct child containing it), or 0 if w
// is gone. Caller must hold an X error trap: w may belong to another client.
Window x11ToplevelOf(Display *dpy, Window w) {
    while (w) {
        Window root = 0, parent = 0, *kids = nullptr;
        unsigned int nkids = 0;
        if (!XQueryTree(dpy, w, &root, &parent, &kids, &nkids)) return 0;
        if (kids) XFree(kids);
        if (parent == root || parent == 0) return w;
        w = parent;
    }
    return 0;
}

// Give the overlay window real X input focus so the page's keydown handlers
// run — the same position WKWebView (first responder) and WebView2 (SetFocus/
// MoveFocus) hold on macOS/Windows. The overlay is composite-redirected but
// still a viewable X window, so it can own the keyboard; error-trapped because
// a not-yet-viewable window makes XSetInputFocus throw BadMatch.
void focusOverlay(Player *player) {
    if (!player->gtkWindow || !player->overlayXid) return;
    GdkWindow *gw = gtk_widget_get_window(player->gtkWindow);
    if (!gw) return;
    Display *dpy = GDK_WINDOW_XDISPLAY(gw);
    GdkDisplay *gdpy = gdk_window_get_display(gw);
    // Only move the keyboard within Nuvio, never take it from another app.
    // XSetInputFocus bypasses the window manager, so on XWayland the
    // compositor keeps showing the other app (e.g. a game on another monitor)
    // as active while its keypresses land here (#729). This runs on every
    // overlay creation, i.e. each new playback and auto-next episode, so only
    // grab when X focus is already inside the Nuvio toplevel hosting the
    // player. None/PointerRoot (e.g. a Wayland-native app is focused) count as
    // "not ours". If skipped, the window focus listener re-grants focus once
    // the user activates Nuvio.
    Window cur = 0;
    int revert = 0;
    XGetInputFocus(dpy, &cur, &revert);
    if (cur != player->overlayXid) {
        bool ours = false;
        if (cur != None && cur != PointerRoot) {
            gdk_x11_display_error_trap_push(gdpy);
            Window focusTop = x11ToplevelOf(dpy, cur);
            ours = focusTop && focusTop == x11ToplevelOf(dpy, player->hostXid);
            gdk_x11_display_error_trap_pop_ignored(gdpy);
        }
        if (!ours) {
            NUVIO_LOG("input focus 0x%lx is outside Nuvio; not grabbing", cur);
            return;
        }
        // Remember the previous focus owner (normally the AWT toplevel) so
        // teardown can hand the keyboard back. Only on the first grab:
        // re-grabs (fullscreen toggles, window refocus) keep the original.
        if (!player->savedFocusXid) player->savedFocusXid = cur;
    }
    // Route GTK-side key delivery to the webkit widget once the X events arrive.
    if (player->webview) gtk_widget_grab_focus(GTK_WIDGET(player->webview));
    gdk_x11_display_error_trap_push(gdpy);
    XSetInputFocus(dpy, player->overlayXid, RevertToParent, CurrentTime);
    XFlush(dpy);
    if (gdk_x11_display_error_trap_pop(gdpy)) {
        NUVIO_ERR("XSetInputFocus overlay 0x%lx failed", player->overlayXid);
    } else {
        NUVIO_LOG("input focus -> overlay 0x%lx", player->overlayXid);
    }
}

// JS -> native: forward {type, value} to NativePlayerEventSink.onPlayerEvent.
void onPlayerMessage(WebKitUserContentManager *, WebKitJavascriptResult *js, gpointer data) {
    auto *player = static_cast<Player *>(data);
    // WebKit delivers script messages through queued main-loop IPC: one posted
    // just before close (cursorActivity fires on every mouse move) can land
    // after dispose() freed the Player. playerAlive compares the pointer value
    // against the live set — safe on a freed pointer.
    if (!playerAlive(player)) return;
    if (!player->eventSink || !player->eventMethod) return;
    JSCValue *msg = webkit_javascript_result_get_js_value(js);
    if (!msg || !jsc_value_is_object(msg)) return;
    JSCValue *typeV = jsc_value_object_get_property(msg, "type");
    JSCValue *valV = jsc_value_object_get_property(msg, "value");
    char *type = typeV ? jsc_value_to_string(typeV) : nullptr;
    double value = (valV && jsc_value_is_number(valV)) ? jsc_value_to_double(valV) : 0.0;
    // Track whether the controls chrome is on screen so we only pay the pixmap
    // readback + overlay cost while it is actually visible. hideChrome means the
    // chrome faded out; every other event (cursor/keep-visible/toggle/...) means
    // it is up. cursorActivity also arrives while hidden (mouse woke the UI) and
    // must re-activate compositing so the fade-in is actually shown.
    if (type) wakeSnapshots(player);
    if (type) player->lastUpdateJs.clear();
    if (type) {
        if (strcmp(type, "setPlaybackState") == 0 ||
            strcmp(type, "setPlaybackStateQuiet") == 0) {
            bool shouldPlay = value >= 0.5;
            if (shouldPlay && (player->ended.load() || mpvGetFlag(player->mpv, "eof-reached"))) {
                const char *cmd[] = {"seek", "0", "absolute", nullptr};
                mpv_command(player->mpv, cmd);
                player->ended.store(false);
            }
            mpvSetFlag(player->mpv, "pause", !shouldPlay);
        } else if (strncmp(type, "keyboard", 8) == 0) {
            // Keyboard shortcuts (page keydown, real X focus): the page renders
            // its feedback toast without revealing the chrome, so neither latch
            // overlayActive (nothing would ever unlatch it — hideChrome only
            // fires when visible chrome fades) nor touch the cursor (a keypress
            // must not un-hide it). Composite through a bounded window covering
            // the toast's 1400ms + fade at the 33ms tick.
            player->toastTicks = 55;
        } else if (strcmp(type, "hideChrome") == 0) {
            player->overlayActive = false;
            player->fadeTicks = 18;  // keep compositing ~0.5s to render the fade-out
            // Cursor follows chrome: hidden on hideChrome, back on any activity
            // (cursorActivity also re-shows the chrome via the Kotlin side).
            setOverlayCursorHidden(player, true);
        } else {
            player->overlayActive = true;
            player->fadeTicks = 0;
            setOverlayCursorHidden(player, false);
        }
        // The page just defined its API surface — deliver any controls payload
        // that arrived before the page finished loading (macOS/Windows parity).
        if (strcmp(type, "controlsReady") == 0) flushControlsJson(player);
    }
    JNIEnv *env = attachGtkThread();
    if (env && type) {
        jstring jtype = env->NewStringUTF(type);
        env->CallVoidMethod(player->eventSink, player->eventMethod, jtype, (jdouble)value);
        env->DeleteLocalRef(jtype);
    }
    if (type) g_free(type);
    if (typeV) g_object_unref(typeV);
    if (valV) g_object_unref(valV);
}

void onOverlayDirty(WebKitUserContentManager *, WebKitJavascriptResult *, gpointer data) {
    auto *player = static_cast<Player *>(data);
    if (!playerAlive(player)) return;
    player->overlayDirtyReported = true;
    wakeSnapshots(player);
}

// The overlay toplevel is a child of the AWT canvas at the X level, and player
// close races Compose's canvas teardown against dispose(): when AWT destroys
// the canvas first, X cascade-destroys the overlay's window, GDK reports it
// "unexpectedly destroyed", and GTK reacts to the external GDK_DESTROY by
// gtk_widget_destroy()ing — finalizing — the toplevel itself. Track that here
// so the queued teardown never touches the freed widget (every user of these
// fields is null-guarded).
void onOverlayDestroyed(GtkWidget *, gpointer data) {
    auto *player = static_cast<Player *>(data);
    NUVIO_LOG("overlay toplevel destroyed (host teardown or dispose)");
    player->gtkWindow = nullptr;
    player->webview = nullptr;
    player->overlayXid = 0;
}

// Free the snapshot buffers (safe to call with none allocated). Only after
// overlay-remove or teardown — mpv's overlay points into snapSurf's data.
bool overlayBusy(Player *player) {
    return player->overlaySeqIssued.load() > player->overlaySeqDone.load();
}

void markOverlayDone(Player *player, uint64_t seq) {
    uint64_t cur = player->overlaySeqDone.load();
    while (cur < seq && !player->overlaySeqDone.compare_exchange_weak(cur, seq)) {}
}

// Block until every queued overlay-add has executed (and copied its pixels).
void overlayBarrier(Player *player) {
    if (!player->mpv || !overlayBusy(player)) return;
    uint64_t issued = player->overlaySeqIssued.load();
    const char *noop[] = {"ignore", nullptr};
    mpv_command(player->mpv, noop);
    markOverlayDone(player, issued);
}

void releaseSnapshots(Player *player) {
    overlayBarrier(player);
    if (player->snapSurf) cairo_surface_destroy(player->snapSurf);
    if (player->snapSurfPrev) cairo_surface_destroy(player->snapSurfPrev);
    player->snapSurf = player->snapSurfPrev = nullptr;
}

// Ties a snapshot request to the generation it was issued under, so callbacks
// from abandoned (watchdog-reset / torn-down) requests can be told apart from
// the live one and dropped without touching any player state.
struct SnapCtx {
    Player *player;
    int gen;
};

void presentOverlaySurface(Player *player, cairo_surface_t *surf);

// Completion of the async controls snapshot: hand the premultiplied BGRA pixels
// to mpv as an OSD overlay. Runs on the GTK thread like the tick that issued it.
void onOverlaySnapshot(GObject *src, GAsyncResult *res, gpointer data) {
    auto *ctx = static_cast<SnapCtx *>(data);
    Player *player = ctx->player;
    int gen = ctx->gen;
    delete ctx;
    GError *err = nullptr;
    cairo_surface_t *surf =
        webkit_web_view_get_snapshot_finish(WEBKIT_WEB_VIEW(src), res, &err);
    if (err) g_error_free(err);
    if (!playerAlive(player)) {
        if (surf) cairo_surface_destroy(surf);
        return;
    }
    if (gen != player->snapGen) {
        // Abandoned request draining late (after a watchdog reset or a
        // cancellation). Touch nothing: clearing snapInFlight here would let
        // requests pile up concurrently, and pushing the (older) pixels would
        // rewind the overlay and rotate a surface mpv may still be sampling.
        NUVIO_LOG("stale snapshot (gen %d != %d) dropped", gen, player->snapGen);
        if (surf) cairo_surface_destroy(surf);
        return;
    }
    player->snapInFlight = false;
    player->snapResets = 0;
    if (!surf) return;
    presentOverlaySurface(player, surf);
}

void presentOverlaySurface(Player *player, cairo_surface_t *surf) {
    if (cairo_image_surface_get_format(surf) != CAIRO_FORMAT_ARGB32 ||
        cairo_image_surface_get_width(surf) <= 0 ||
        cairo_image_surface_get_height(surf) <= 0 || !player->mpv) {
        cairo_surface_destroy(surf);
        return;
    }
    int displayW = cairo_image_surface_get_width(surf);
    int displayH = cairo_image_surface_get_height(surf);
    // Drop snapshots taken at a stale size (requested mid-resize): pushing one
    // would paint mis-scaled controls over the video. The overlay was already
    // removed when the mismatch was detected; the next tick requests a fresh
    // snapshot at the settled size.
    if (player->gtkWindow) {
        GdkWindow *ovGw = gtk_widget_get_window(player->gtkWindow);
        XWindowAttributes wa;
        if (ovGw && player->overlayXid &&
            XGetWindowAttributes(GDK_WINDOW_XDISPLAY(ovGw), player->overlayXid, &wa)) {
            const int scale = gdk_window_get_scale_factor(ovGw);
            if (cairo_image_surface_get_width(surf) !=
                    gtk_widget_get_allocated_width(GTK_WIDGET(player->webview)) * scale ||
                cairo_image_surface_get_height(surf) !=
                    gtk_widget_get_allocated_height(GTK_WIDGET(player->webview)) * scale) {
                cairo_surface_destroy(surf);
                return;
            }
            displayW = wa.width;
            displayH = wa.height;
        }
    }
    cairo_surface_flush(surf);
    cairo_surface_t *cur = player->snapSurf;
    if (cur && player->overlayPushed &&
        cairo_image_surface_get_width(cur) == cairo_image_surface_get_width(surf) &&
        cairo_image_surface_get_height(cur) == cairo_image_surface_get_height(surf) &&
        cairo_image_surface_get_stride(cur) == cairo_image_surface_get_stride(surf) &&
        memcmp(cairo_image_surface_get_data(cur), cairo_image_surface_get_data(surf),
               (size_t)cairo_image_surface_get_stride(surf) *
                   cairo_image_surface_get_height(surf)) == 0) {
        cairo_surface_destroy(surf);
        if (player->snapStill < 1000) player->snapStill++;
        if (player->snapStill >= 3) {
            player->snapSkip = player->overlayDirtyReported
                                   ? std::min(player->snapStill * 8, kDirtyReportedSnapSkipTicks)
                                   : std::min(player->snapStill * 2, 15);
        }
        return;
    }
    player->snapStill = 0;
    player->snapSkip = 0;
    if (overlayBusy(player)) {
        if (g_get_monotonic_time() - player->overlayAsyncAt < 500000) {
            // The previous add is still queued in mpv: drop this frame. The next
            // capture differs from snapSurf, so it is pushed a tick later.
            cairo_surface_destroy(surf);
            return;
        }
        overlayBarrier(player);  // reply overdue: drain the queue synchronously
    }
    char addr[32], sw[16], sh[16], sstride[16], dw[16], dh[16];
    snprintf(addr, sizeof addr, "&%zu",
             (size_t)(uintptr_t)cairo_image_surface_get_data(surf));
    snprintf(sw, sizeof sw, "%d", cairo_image_surface_get_width(surf));
    snprintf(sh, sizeof sh, "%d", cairo_image_surface_get_height(surf));
    snprintf(sstride, sizeof sstride, "%d", cairo_image_surface_get_stride(surf));
    snprintf(dw, sizeof dw, "%d", displayW);
    snprintf(dh, sizeof dh, "%d", displayH);
    const char *cmd[] = {"overlay-add", "0", "0", "0", addr, "0",
                         "bgra", sw, sh, sstride, dw, dh, nullptr};
    // No add is queued (checked above), so every earlier add has copied its
    // pixels and snapSurfPrev can be freed below.
    uint64_t seq = player->overlaySeqIssued.fetch_add(1) + 1;
    player->overlayAsyncAt = g_get_monotonic_time();
    if (mpv_command_async(player->mpv, (kOverlayReplyTag << 32) | (seq & 0xffffffffu), cmd) < 0)
        markOverlayDone(player, seq);
    player->overlayPushed = true;
    if (player->snapSurfPrev) cairo_surface_destroy(player->snapSurfPrev);
    player->snapSurfPrev = player->snapSurf;
    player->snapSurf = surf;
}

// Snapshot the controls page (premultiplied BGRA with real alpha) and hand it
// to mpv as an OSD overlay, so mpv blends the HTML controls over the video in its
// single window (XWayland won't alpha-blend sibling windows; mpv does the compose
// that Core Animation / DWM do on macOS / Windows). Only runs while the chrome is
// visible (plus a short fade-out grace) so normal watching pays nothing.
void compositeOverlay(Player *player) {
    if (!player->overlayXid || !player->mpv || !player->gtkWindow) return;
    GdkWindow *gw = gtk_widget_get_window(player->gtkWindow);
    if (!gw) return;
    Display *dpy = GDK_WINDOW_XDISPLAY(gw);
    // Hidden playback does not need a 30 Hz X11/mpv polling loop. Keep an
    // 8 Hz check for pause/loading and host resize; visible controls retain
    // the 30 Hz snapshot cadence. Avoid delaying removal of a pushed overlay.
    const bool overlayRequested = player->overlayActive || player->fadeTicks > 0 ||
                                  player->toastTicks > 0 || player->skipPromptShown ||
                                  player->nextEpisodeShown || player->openingShown;
    if (!overlayRequested && !player->overlayPushed) {
        const int64_t nowUs = g_get_monotonic_time();
        if (player->lastHiddenCompositeCheckUs > 0 &&
            nowUs - player->lastHiddenCompositeCheckUs < 125000) return;
        player->lastHiddenCompositeCheckUs = nowUs;
    } else {
        player->lastHiddenCompositeCheckUs = 0;
    }
    // Also composite while loading (before the first frame, or during a rebuffer)
    // so Nuvio's loading screen — poster, title, spinner — shows over mpv's black
    // instead of a bare black screen. mpv is not decoding then, so it is free.
    bool loading = playerLoading(player);
    // Also composite while paused: the "You're watching" pau…26111 tokens truncated…eCount() > frameUpdatesBefore
                : videoClockAdvanced && std::chrono::steady_clock::now() - lastVideoProgress < std::chrono::milliseconds(750));
            if (decoderReady && videoAdvancing) {
                appendHardwareDiagnosticLine("info", "nuvio-vr",
                    std::string("event=OUTPUT_REFRESH_COMPLETE vo=") + expectedVo +
                    " hwdec=" + hwdec + " decoder=" + codec +
                    " hwdec-required=" + (player->decoderPriority == 2 ? "no" : "yes") +
                    " video-frame-updates=" + (hasVideo && frameRenderer
                        ? std::to_string(frameRenderer->videoFrameUpdateCount() - frameUpdatesBefore)
                        : "n/a") +
                    " video-advancing=" + (hasVideo ? "yes" : "n/a") + " ready=yes");
                restorePause();
                return true;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    appendHardwareDiagnosticLine("error", "nuvio-vr",
        std::string("event=OUTPUT_REFRESH_TIMEOUT vo=") + expectedVo +
        " restart-count=" + std::to_string(player->playbackRestartCount.load(std::memory_order_relaxed) - restartCountBeforeSeek) +
        " hwdec=" + diagnosticProperty(player->mpv, "hwdec-current") +
        " hwdec-required=" + (player->decoderPriority == 2 ? "no" : "yes") +
        " decoder=" + diagnosticProperty(player->mpv, "video-codec") +
        " video-frame-updates=" + (frameRenderer
            ? std::to_string(frameRenderer->videoFrameUpdateCount() - frameUpdatesBefore)
            : "n/a") +
        " video-advancing=" + ((frameRenderer
            ? frameRenderer->videoFrameUpdateCount() > frameUpdatesBefore
            : videoClockAdvanced) ? "yes" : "no") +
        " last-position=" + std::to_string(lastVideoPosition));
    restorePause();
    return false;
}
#endif

JNIEXPORT jlong JNICALL NP(create)(
    JNIEnv *env, jobject /*thiz*/, jlong hostViewPtr, jstring sourceUrl,
    jobjectArray headerLines, jstring lavfOptions, jboolean playWhenReady, jlong initialPositionMs,
    jstring controlsPageUrl, jint decoderPriority,
    jboolean /*nvidiaRtxSuperResolutionEnabled*/, jboolean /*nvidiaRtxHdrEnabled*/, jobject eventSink) {

    // libmpv requires LC_NUMERIC=C (e.g. non-"C" locales with comma
    // decimals make mpv_create fail); the JVM uses java.util.Locale, so
    // this C-level change does not affect Java number formatting.
    setlocale(LC_NUMERIC, "C");

    Dl_info mpvLibrary{};
    Dl_info codecLibrary{};
    const void *codecVersionSymbol = dlsym(RTLD_DEFAULT, "avcodec_version");
    const bool foundMpv = dladdr(reinterpret_cast<void *>(mpv_create), &mpvLibrary) != 0;
    const bool foundCodec = codecVersionSymbol && dladdr(codecVersionSymbol, &codecLibrary) != 0;
    appendHardwareDiagnosticLine(
        "info", "nuvio-runtime",
        std::string("diagnostic-build=0.1.62-frame-vr mpv=") +
        (foundMpv && mpvLibrary.dli_fname ? mpvLibrary.dli_fname : "unresolved") +
        " avcodec=" +
        (foundCodec && codecLibrary.dli_fname ? codecLibrary.dli_fname : "unresolved"));

    rememberAppXErrorHandler();
    auto *player = new Player();
    player->decoderPriority = decoderPriority;
#if defined(__aarch64__)
    player->vrHostWindow = static_cast<Window>(hostViewPtr);
#endif
    player->mpv = mpv_create();
    if (!player->mpv) {
        NUVIO_ERR("mpv_create() returned NULL");
        delete player;
        return 0;
    }
    // Config shared by both init attempts (see below).
    std::string wid;
    if (hostViewPtr != 0) {
        wid = std::to_string(static_cast<int64_t>(hostViewPtr));
        NUVIO_LOG("embedding into X11 wid=%s", wid.c_str());
    } else {
        NUVIO_ERR("hostViewPtr is 0 — no window to embed into");
    }

    // Forward addon/debrid HTTP headers verbatim.
    std::string headerFields;
    if (headerLines != nullptr) {
        jsize count = env->GetArrayLength(headerLines);
        std::vector<std::string> headers;
        headers.reserve(count);
        for (jsize i = 0; i < count; ++i) {
            auto line = static_cast<jstring>(env->GetObjectArrayElement(headerLines, i));
            headers.push_back(jstringToUtf8(env, line));
            if (line) env->DeleteLocalRef(line);
        }
        if (!headers.empty()) headerFields = joinHeaderFields(headers);
    }
    // ClearKey keys for FFmpeg's DASH/MP4/HLS demuxers (see clearKeyLavfOptions). Never logged.
    const std::string lavf = lavfOptions ? jstringToUtf8(env, lavfOptions) : std::string();

    auto configure = [&](mpv_handle *m, const char *gpuCtx, const char *hwdec, const char *videoOutput) {
        // Surface mpv's own diagnostics (drained by the event thread).
        // Temporary Steam Frame diagnostics: request verbose mpv messages. Only
        // hardware/video/render/cache lines are written to the sanitized file;
        // verbose messages are not forwarded into the app's general log sink.
        mpv_request_log_messages(m, steamFrameDiagnosticsEnabled() ? "v" : "warn");
        // Embed into the host AWT Canvas's X11 window.
        if (!wid.empty() && std::strcmp(videoOutput, "gpu") == 0) mpv_set_option_string(m, "wid", wid.c_str());

        // Nuvio renders its own controls; keep mpv silent and non-interactive.
        mpv_set_option_string(m, "osc", "no");
        mpv_set_option_string(m, "osd-level", "0");
        mpv_set_option_string(m, "input-default-bindings", "no");
        mpv_set_option_string(m, "input-vo-keyboard", "no");
        mpv_set_option_string(m, "input-cursor", "no");
        mpv_set_option_string(m, "cursor-autohide", "no");
        mpv_set_option_string(m, "keep-open", "yes");
        mpv_set_option_string(m, "sub-ass-override", "no");
        mpv_set_option_string(m, "stop-playback-on-init-failure", "no");
        mpv_set_option_string(m, "volume-max", "200");
        mpv_set_option_string(m, "idle", "yes");
        mpv_set_option_string(m, "vo", videoOutput);
        // Bring the VO/OSD up immediately (before the first decoded frame) so the
        // controls overlay — including the loading screen — can render via
        // overlay-add while a slow/non-faststart file is still opening, instead of
        // a black gap. (This also makes mpv_initialize itself surface GPU-context
        // failures, which the attempt loop below relies on.)
        if (std::strcmp(videoOutput, "gpu") == 0) mpv_set_option_string(m, "force-window", "immediate");
        // Force an X11 GPU context so mpv embeds into the host window's X11
        // "wid". Under a Wayland session mpv would otherwise pick its native
        // Wayland backend, which cannot embed into a foreign surface and opens
        // a separate window instead. The host AWT window is X11 (XWayland), so
        // X11 embedding composites correctly inside the Nuvio window.
        if (std::strcmp(videoOutput, "gpu") == 0 && gpuCtx && *gpuCtx) {
            mpv_set_option_string(m, "gpu-context", gpuCtx);
        }
        mpv_set_option_string(m, "force-seekable", "yes");

        // Decoder config mirrors the macOS bridge for parity (mac: hwdec=auto +
        // gpu-hwdec-interop=auto + decoderPriority handling). gpu-hwdec-interop=auto
        // lets vo=gpu use direct hardware decode instead of the slow copy-back path.
        mpv_set_option_string(m, "audio-channels", "auto");
        // NUVIO_MPV_AUDIO_DEVICE pins mpv's audio output device (names from
        // `mpv --audio-device=help`) for HDMI/passthrough testing — same role
        // as the GPU_CONTEXT/HWDEC overrides below. Unset = mpv's default
        // routing (the system default sink).
        const char *audioDevEnv = getenv("NUVIO_MPV_AUDIO_DEVICE");
        if (audioDevEnv && *audioDevEnv) {
            mpv_set_option_string(m, "audio-device", audioDevEnv);
        }
        mpv_set_option_string(m, "hwdec", hwdec);
        mpv_set_option_string(m, "gpu-hwdec-interop", "auto");
        if (decoderPriority == 0) {
            mpv_set_option_string(m, "hwdec-software-fallback", "no");
        } else if (decoderPriority == 2) {
            mpv_set_option_string(m, "hwdec", "no");
            mpv_set_option_string(m, "hwdec-software-fallback", "yes");
        } else {
            mpv_set_option_string(m, "hwdec-software-fallback", "yes");
        }
        mpv_set_option_string(m, "vd-lavc-threads", "0");
        mpv_set_option_string(m, "target-colorspace-hint", "yes");
        mpv_set_option_string(m, "target-colorspace-hint-mode", "source");

        if (!headerFields.empty()) {
            mpv_set_option_string(m, "http-header-fields", headerFields.c_str());
        }
        if (!lavf.empty()) {
            mpv_set_option_string(m, "demuxer-lavf-o", lavf.c_str());
        }
        if (initialPositionMs > 0) {
            std::string start = std::to_string(initialPositionMs / 1000.0);
            mpv_set_option_string(m, "start", start.c_str());
        }
        if (!playWhenReady) {
            mpv_set_option_string(m, "pause", "yes");
        }
    };

    // Steam Frame device testing showed smooth 4K HEVC playback with the X11
    // Vulkan context and V4L2 copy-back decoding. Keep EGL as the ARM64 fallback;
    // other Linux architectures retain their existing EGL-first preference.
    // NUVIO_MPV_GPU_CONTEXT pins a single context for troubleshooting.
    const char *gpuCtxEnv = getenv("NUVIO_MPV_GPU_CONTEXT");
    const char *hwdecEnv = getenv("NUVIO_MPV_HWDEC");
    bool ctxPinned = gpuCtxEnv && *gpuCtxEnv;
#if defined(__aarch64__)
    // Steam Frame's Qualcomm decoder is exposed through stateful V4L2. Try the
    // copy-back path first, then let mpv safely fall back if this stream or
    // runtime does not expose a compatible V4L2 decoder.
    const char *nativeHwdec = "v4l2m2m-copy,auto-safe";
    const char *preferredGpuCtx = "x11vk";
    const char *fallbackGpuCtx = "x11egl";
#else
    const char *nativeHwdec = "auto";
    const char *preferredGpuCtx = "x11egl";
    const char *fallbackGpuCtx = "x11vk";
#endif
    struct Attempt { const char *ctx; const char *hwdec; const char *videoOutput; };
    Attempt attempts[2] = {
        {ctxPinned ? gpuCtxEnv : preferredGpuCtx, (hwdecEnv && *hwdecEnv) ? hwdecEnv : nativeHwdec, "gpu"},
        {fallbackGpuCtx, (hwdecEnv && *hwdecEnv) ? hwdecEnv : nativeHwdec, "gpu"},
    };
    int nAttempts = ctxPinned ? 1 : 2;
    int initResult = MPV_ERROR_GENERIC;
    for (int a = 0; a < nAttempts; ++a) {
        if (!player->mpv) player->mpv = mpv_create();
        if (!player->mpv) {
            NUVIO_ERR("mpv_create() returned NULL on retry");
            break;
        }
        appendHardwareDiagnosticLine("info", "nuvio",
            std::string("initializing mpv: vo=") + attempts[a].videoOutput + " gpu-context=" + attempts[a].ctx +
            " hwdec=" + attempts[a].hwdec +
            " decoder-priority=" + std::to_string(static_cast<int>(decoderPriority)));
        configure(player->mpv, attempts[a].ctx, attempts[a].hwdec, attempts[a].videoOutput);
        initResult = mpv_initialize(player->mpv);
        if (initResult >= 0) {
            appendHardwareDiagnosticLine("info", "nuvio",
                std::string("mpv initialized: vo=") + attempts[a].videoOutput + " gpu-context=" + attempts[a].ctx +
                " hwdec=" + attempts[a].hwdec);
            if (a > 0) {
                NUVIO_ERR("video output %s failed to initialize; using %s with gpu-context %s",
                          attempts[0].videoOutput, attempts[a].videoOutput, attempts[a].ctx);
            }
            break;
        }
        const std::string initFailure =
            std::string("mpv_initialize failed (vo=") + attempts[a].videoOutput + ", gpu-context=" + attempts[a].ctx +
            "): " + mpv_error_string(initResult);
        appendHardwareDiagnosticLine("error", "nuvio", initFailure);
        NUVIO_ERR("%s", initFailure.c_str());
        // Drain any queued log messages explaining the failure.
        for (int i = 0; i < 50; ++i) {
            mpv_event *ev = mpv_wait_event(player->mpv, 0.0);
            if (!ev || ev->event_id == MPV_EVENT_NONE) break;
            if (ev->event_id == MPV_EVENT_LOG_MESSAGE) {
                auto *m = static_cast<mpv_event_log_message *>(ev->data);
                if (m) {
                    appendHardwareDiagnostic(m);
                    NUVIO_LOG("mpv[%s] %s: %s", m->level, m->prefix, m->text);
                }
            }
        }
        mpv_destroy(player->mpv);
        player->mpv = nullptr;
        restoreAppXErrorHandler();
    }
    if (!player->mpv || initResult < 0) {
        delete player;
        return 0;
    }
    NUVIO_LOG("mpv initialized OK");

    if (eventSink != nullptr) {
        player->eventSink = env->NewGlobalRef(eventSink);
        jclass sinkClass = env->GetObjectClass(eventSink);
        player->eventMethod = env->GetMethodID(sinkClass, "onPlayerEvent", "(Ljava/lang/String;D)V");
        player->logMethod = env->GetMethodID(sinkClass, "onPlayerLog", "(Ljava/lang/String;ILjava/lang/String;)V");
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            player->logMethod = nullptr;
        }
        env->DeleteLocalRef(sinkClass);
    }

    // Register as live before starting the event thread / overlay timers so their
    // callbacks can validate the pointer (see playerAlive).
    {
        std::lock_guard<std::mutex> lk(gLiveMutex);
        gLivePlayers.insert(player);
    }

    player->running.store(true);
    player->eventThread = std::thread(runEventLoop, player);

    player->audioErrorSeen.store(false);
    std::string url = jstringToUtf8(env, sourceUrl);
    const auto loadStarted = std::chrono::steady_clock::now();
    const char *cmd[] = {"loadfile", url.c_str(), nullptr};
    const int loadResult = mpv_command(player->mpv, cmd);
    const auto loadElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - loadStarted).count();
    appendHardwareDiagnosticLine(
        loadResult < 0 ? "error" : (loadElapsedMs >= 5000 ? "warn" : "info"),
        "nuvio-startup",
        "event=LOADFILE_COMMAND result=" + std::to_string(loadResult) +
        " duration-ms=" + std::to_string(loadElapsedMs) +
        " source=" + (url.empty() ? "empty" : "present"));

    // Bring up the WebKitGTK controls overlay now so it can render the loading
    // screen (poster + title + spinner) over mpv's black frame while the stream
    // buffers, matching macOS / Windows.
    if (hostViewPtr != 0) {
        ensureGtk();
        auto *setup = new WebviewSetup{player, static_cast<Window>(hostViewPtr),
                                       jstringToUtf8(env, controlsPageUrl)};
        g_main_context_invoke(nullptr, createWebviewOnGtk, setup);
    }

    return reinterpret_cast<jlong>(player);
}

JNIEXPORT void JNICALL NP(dispose)(JNIEnv *env, jobject, jlong handle) {
    Player *player = asPlayer(handle);
    if (!player) return;
    // Mark not-live first so any in-flight GTK timer bails before we free it.
    // The erase doubles as an idempotency gate: a second dispose of the same
    // handle must not re-run teardown on freed memory.
    {
        std::lock_guard<std::mutex> lk(gLiveMutex);
        if (gLivePlayers.erase(player) == 0) return;
    }
    // Tear the overlay down on the GTK thread before freeing the player.
    // Unconditionally: gtkWindow is written by the GTK thread, so reading it
    // here races a still-queued createWebviewOnGtk (fast open->close). The
    // invoke queue is FIFO — a pending create bails on !playerAlive first, and
    // destroyWebviewOnGtk checks every field it touches.
    gtkSync([player] { destroyWebviewOnGtk(player); });
    player->running.store(false);
    if (player->mpv) mpv_wakeup(player->mpv);
    if (player->eventThread.joinable()) player->eventThread.join();
#if defined(__aarch64__)
    {
        std::lock_guard<std::mutex> lock(player->vrMutex);
        if (player->vrRenderer) player->vrRenderer->stop();
    }
#endif
    if (player->eventSink) env->DeleteGlobalRef(player->eventSink);
    if (player->mpv) mpv_terminate_destroy(player->mpv);
    restoreAppXErrorHandler();
    delete player;
}

JNIEXPORT void JNICALL NP(setPaused)(JNIEnv *, jobject, jlong handle, jboolean paused) {
    Player *p = asPlayer(handle);
    if (p) mpvSetFlag(p->mpv, "pause", paused == JNI_TRUE);
}

JNIEXPORT void JNICALL NP(seekTo)(JNIEnv *, jobject, jlong handle, jlong positionMs) {
    Player *p = asPlayer(handle);
    if (!p) return;
    std::string target = std::to_string(positionMs / 1000.0);
    const char *cmd[] = {"seek", target.c_str(), "absolute", nullptr};
    mpv_command(p->mpv, cmd);
    p->ended.store(false);
}

// Exact: mpv keeps relative seeks on keyframes by default, which can overshoot by
// up to one GOP (often ~10 s).
JNIEXPORT void JNICALL NP(seekBy)(JNIEnv *, jobject, jlong handle, jlong offsetMs) {
    Player *p = asPlayer(handle);
    if (!p) return;
    std::string delta = std::to_string(offsetMs / 1000.0);
    const char *cmd[] = {"seek", delta.c_str(), "relative+exact", nullptr};
    mpv_command(p->mpv, cmd);
    p->ended.store(false);
}

JNIEXPORT void JNICALL NP(setSpeed)(JNIEnv *, jobject, jlong handle, jfloat speed) {
    Player *p = asPlayer(handle);
    if (p) mpvSetDouble(p->mpv, "speed", speed);
}

JNIEXPORT void JNICALL NP(setVolume)(JNIEnv *, jobject, jlong handle, jfloat level) {
    Player *p = asPlayer(handle);
    if (!p) return;
    double next = level * 100.0;
    if (next < 0) next = 0;
    if (next > kMaxVolumePercent) next = kMaxVolumePercent;
    mpvSetDouble(p->mpv, "volume", next);
}

JNIEXPORT void JNICALL NP(adjustVolume)(JNIEnv *, jobject, jlong handle, jfloat delta) {
    Player *p = asPlayer(handle);
    if (!p) return;
    double current = mpvGetDouble(p->mpv, "volume");
    double next = current + delta * 100.0;
    if (next < 0) next = 0;
    if (next > kMaxVolumePercent) next = kMaxVolumePercent;
    mpvSetDouble(p->mpv, "volume", next);
}

JNIEXPORT jfloat JNICALL NP(volume)(JNIEnv *, jobject, jlong handle) {
    Player *p = asPlayer(handle);
    if (!p) return 0.0f;
    return static_cast<jfloat>(mpvGetDouble(p->mpv, "volume") / 100.0);
}

JNIEXPORT jlong JNICALL NP(durationMs)(JNIEnv *, jobject, jlong handle) {
    Player *p = asPlayer(handle);
    if (!p) return 0;
    return static_cast<jlong>(mpvGetDouble(p->mpv, "duration") * 1000.0);
}

JNIEXPORT jlong JNICALL NP(positionMs)(JNIEnv *, jobject, jlong handle) {
    Player *p = asPlayer(handle);
    if (!p) return 0;
    return static_cast<jlong>(mpvGetDouble(p->mpv, "time-pos") * 1000.0);
}

JNIEXPORT jlong JNICALL NP(bufferedPositionMs)(JNIEnv *, jobject, jlong handle) {
    Player *p = asPlayer(handle);
    if (!p) return 0;
    double pos = mpvGetDouble(p->mpv, "time-pos");
    double cache = mpvGetDouble(p->mpv, "demuxer-cache-time");
    double buffered = cache > pos ? cache : pos;
    return static_cast<jlong>(buffered * 1000.0);
}

JNIEXPORT jboolean JNICALL NP(isLoading)(JNIEnv *, jobject, jlong handle) {
    Player *p = asPlayer(handle);
    if (!p) return JNI_TRUE;
    return playerLoading(p) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL NP(isEnded)(JNIEnv *, jobject, jlong handle) {
    Player *p = asPlayer(handle);
    if (!p) return JNI_FALSE;
    // keep-open=yes makes mpv PAUSE at EOF instead of unloading, so
    // MPV_EVENT_END_FILE never fires — the `eof-reached` property is what flips.
    // Mirror the macOS bridge (rawIsEnded reads eof-reached) so Nuvio's
    // next-episode / autoplay logic actually triggers at the end of a file.
    return (mpvGetFlag(p->mpv, "eof-reached") || p->ended.load()) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL NP(isPaused)(JNIEnv *, jobject, jlong handle) {
    Player *p = asPlayer(handle);
    if (!p) return JNI_FALSE;
    return mpvGetFlag(p->mpv, "pause") ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jfloat JNICALL NP(speed)(JNIEnv *, jobject, jlong handle) {
    Player *p = asPlayer(handle);
    if (!p) return 1.0f;
    return static_cast<jfloat>(mpvGetDouble(p->mpv, "speed"));
}

JNIEXPORT void JNICALL NP(setResizeMode)(JNIEnv *, jobject, jlong handle, jint mode) {
    Player *p = asPlayer(handle);
    if (!p) return;
    // 0 fit, 1 fill, 2 zoom, 3 stretch
    switch (mode) {
        case 3: mpv_set_property_string(p->mpv, "keepaspect", "no");
                mpv_set_property_string(p->mpv, "panscan", "0.0");
                mpv_set_property_string(p->mpv, "video-unscaled", "no"); break;
        case 1:
        case 2: mpv_set_property_string(p->mpv, "keepaspect", "yes");
                mpv_set_property_string(p->mpv, "panscan", "1.0");
                mpv_set_property_string(p->mpv, "video-unscaled", "no"); break;
        default: mpv_set_property_string(p->mpv, "keepaspect", "yes");
                 mpv_set_property_string(p->mpv, "panscan", "0.0");
                 mpv_set_property_string(p->mpv, "video-unscaled", "no"); break;
    }
}

JNIEXPORT jboolean JNICALL NP(supportsVrPlayback)(JNIEnv *, jobject, jlong handle) {
#if defined(__aarch64__)
    Player *p = asPlayer(handle);
    return p && p->vrHostWindow != 0 ? JNI_TRUE : JNI_FALSE;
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
            }, rendererError);
    };
    auto keepFlatRendererIfNeeded = [&]() {
        const int libmpvResult = mpv_set_property_string(p->mpv, "options/vo", "libmpv");
        if (libmpvResult < 0 || !waitForVideoOutput(p->mpv, "libmpv")) {
            appendHardwareDiagnosticLine("error", "nuvio-vr",
                "event=FLAT_RENDER_FALLBACK_OUTPUT_FAILED result=" + std::to_string(libmpvResult) +
                " current-vo=" + diagnosticProperty(p->mpv, "current-vo"));
            return;
        }
        auto fallback = createRenderer(&error);
        if (fallback) {
            const bool recovered = refreshPlaybackAfterOutputChange(p, "libmpv", fallback.get());
            p->vrRenderer = std::move(fallback);
            appendHardwareDiagnosticLine("warning", "nuvio-vr",
                "event=FLAT_RENDER_FALLBACK vo=" + diagnosticProperty(p->mpv, "current-vo") +
                " playback-recovered=" + (recovered ? "yes" : "no"));
        } else {
            appendHardwareDiagnosticLine("error", "nuvio-vr",
                "event=FLAT_RENDER_FALLBACK_FAILED reason=" + error);
        }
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
        // Free mpv's render API before returning to the baseline GPU VO. This
        // avoids changing video outputs while the OpenGL render context is live.
        p->vrRenderer->stop();
        p->vrRenderer.reset();
        if (!restoreGpuOutput("EXIT_FALLBACK")) return JNI_TRUE;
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
        // Select libmpv before creating its render context. Switching VO after
        // context creation forces a live V4L2 queue reconfiguration on Frame.
        const int voResult = mpv_set_property_string(p->mpv, "options/vo", "libmpv");
        if (voResult < 0 || !waitForVideoOutput(p->mpv, "libmpv")) {
            appendHardwareDiagnosticLine("error", "nuvio-vr",
                "event=ACTIVATE_FAILED stage=video-output result=" + std::to_string(voResult) +
                " current-vo=" + diagnosticProperty(p->mpv, "current-vo"));
            restoreGpuOutput("ACTIVATE_FALLBACK");
            return JNI_FALSE;
        }
        appendHardwareDiagnosticLine("info", "nuvio-vr", "event=VIDEO_OUTPUT_READY vo=libmpv");
        auto renderer = createRenderer(&error);
        if (!renderer) {
            appendHardwareDiagnosticLine("error", "nuvio-vr", "event=ACTIVATE_FAILED stage=renderer reason=" + error);
            restoreGpuOutput("ACTIVATE_FALLBACK");
            return JNI_FALSE;
        }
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
