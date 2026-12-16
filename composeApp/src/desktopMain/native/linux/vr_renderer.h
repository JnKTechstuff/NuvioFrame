#pragma once

#include <cstdint>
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

// Shared lifecycle for the current GL/libmpv renderer and the native Vulkan
// renderer. A renderer owns its thread and stops it before destruction.
class VrRenderer {
public:
    virtual ~VrRenderer() = default;
    virtual bool setConfig(const VrPlaybackConfig &config, std::string *error) = 0;
    virtual bool isRunning() const = 0;
    virtual uint64_t videoFrameUpdateCount() const = 0;
    virtual bool setUiFrame(const uint8_t *, uint32_t, uint32_t, uint32_t) { return false; }
    virtual void stop() = 0;
};

} // namespace nuvio
