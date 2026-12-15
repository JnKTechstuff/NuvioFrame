#pragma once

#include <mpv/client.h>
#include <X11/Xlib.h>
#include "vr_renderer.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace nuvio {

class OpenXrMpvRenderer : public VrRenderer {
public:
    using LogCallback = std::function<void(const std::string &)>;
    using InputCallback = std::function<void(const std::string &, double)>;
    using PointerCallback = std::function<void(double, double, bool)>;
    using OutputSizeCallback = std::function<void(uint32_t, uint32_t)>;
    static std::unique_ptr<OpenXrMpvRenderer> create(
        mpv_handle *mpv, Window hostWindow, LogCallback log, InputCallback input,
        PointerCallback pointer, OutputSizeCallback outputSize, std::string *error);
    ~OpenXrMpvRenderer() override;

    OpenXrMpvRenderer(const OpenXrMpvRenderer &) = delete;
    OpenXrMpvRenderer &operator=(const OpenXrMpvRenderer &) = delete;

    bool setConfig(const VrPlaybackConfig &config, std::string *error) override;
    bool isRunning() const override;
    uint64_t videoFrameUpdateCount() const override;
    void stop() override;

private:
    class Impl;
    explicit OpenXrMpvRenderer(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace nuvio
