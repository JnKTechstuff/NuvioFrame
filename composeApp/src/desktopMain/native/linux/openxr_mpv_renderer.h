#pragma once

#include <mpv/client.h>
#include <X11/Xlib.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace nuvio {

enum class VrDisplayMode : int { Flat = 0, Cinema = 1, Immersive = 2 };
enum class VrProjectionType : int { Default = 0, Equirect180 = 1, Equirect360 = 2, Fisheye = 3 };
enum class VrStereoLayout : int {
    Mono = 0,
    SideBySide = 1,
    SideBySideReversed = 2,
    TopBottom = 3,
    TopBottomReversed = 4,
};

struct VrPlaybackConfig {
    VrDisplayMode mode = VrDisplayMode::Flat;
    VrProjectionType projection = VrProjectionType::Default;
    VrStereoLayout stereo = VrStereoLayout::Mono;
    float distanceMeters = 3.0f;
    float widthMeters = 2.4f;
    float verticalOffsetMeters = 0.0f;
    float yawRadians = 0.0f;
    int videoWidth = 4096;
    int videoHeight = 2048;
    float videoAspect = 0.0f;
};

class OpenXrMpvRenderer {
public:
    using LogCallback = std::function<void(const std::string &)>;
    using InputCallback = std::function<void(const std::string &, double)>;
    using PointerCallback = std::function<void(double, double, bool)>;
    using OutputSizeCallback = std::function<void(uint32_t, uint32_t)>;
    static std::unique_ptr<OpenXrMpvRenderer> create(
        mpv_handle *mpv, Window hostWindow, LogCallback log, InputCallback input,
        PointerCallback pointer, OutputSizeCallback outputSize, std::string *error);
    ~OpenXrMpvRenderer();

    OpenXrMpvRenderer(const OpenXrMpvRenderer &) = delete;
    OpenXrMpvRenderer &operator=(const OpenXrMpvRenderer &) = delete;

    bool setConfig(const VrPlaybackConfig &config, std::string *error);
    bool isRunning() const;
    uint64_t videoFrameUpdateCount() const;
    void stop();

private:
    class Impl;
    explicit OpenXrMpvRenderer(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace nuvio
