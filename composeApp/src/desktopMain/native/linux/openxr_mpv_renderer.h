#pragma once

#include <mpv/client.h>
#include <X11/Xlib.h>

#include <memory>
#include <functional>
#include <string>

namespace nuvio {

class OpenXrMpvRendererImpl;

enum class VrDisplayMode : int { Flat = 0, Cinema = 1, Immersive = 2 };
enum class VrProjectionType : int { None = 0, Equirect180 = 1, Equirect360 = 2, Fisheye = 3 };
enum class VrStereoLayout : int {
    Mono = 0,
    SideBySide = 1,
    SideBySideReversed = 2,
    TopBottom = 3,
    TopBottomReversed = 4,
};

struct VrPlaybackConfig {
    VrDisplayMode mode = VrDisplayMode::Flat;
    VrProjectionType projection = VrProjectionType::None;
    VrStereoLayout stereo = VrStereoLayout::Mono;
    float distanceMeters = 3.0f;
    float widthMeters = 2.4f;
    float verticalOffsetMeters = 0.0f;
    float yawRadians = 0.0f;
    int videoWidth = 4096;
    int videoHeight = 2048;
};

class OpenXrMpvRenderer {
public:
    using LogCallback = std::function<void(const std::string &)>;
    static std::unique_ptr<OpenXrMpvRenderer> create(
        mpv_handle *mpv, Window hostWindow, LogCallback log, std::string *error);
    ~OpenXrMpvRenderer();

    OpenXrMpvRenderer(const OpenXrMpvRenderer &) = delete;
    OpenXrMpvRenderer &operator=(const OpenXrMpvRenderer &) = delete;

    bool setConfig(const VrPlaybackConfig &config, std::string *error);
    bool isRunning() const;
    void stop();

private:
    explicit OpenXrMpvRenderer(std::unique_ptr<OpenXrMpvRendererImpl> impl);
    std::unique_ptr<OpenXrMpvRendererImpl> impl_;
};

} // namespace nuvio
