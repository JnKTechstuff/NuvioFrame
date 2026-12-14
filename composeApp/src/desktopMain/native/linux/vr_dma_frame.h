#pragma once

#include <array>
#include <cstdint>
#include <memory>

namespace nuvio {

// A decoded V4L2 capture buffer lent to the Vulkan renderer. The decoder
// must not queue the buffer for reuse until lease is destroyed. File
// descriptors remain owned by the decoder for the entire lease lifetime.
struct VrDmaPlane {
    int fd = -1;
    uint64_t allocationBytes = 0;
    uint64_t offset = 0;
    uint32_t stride = 0;
};

struct VrDmaFrame {
    uint64_t serial = 0;
    int64_t ptsNanoseconds = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t drmFourcc = 0;
    uint64_t drmModifier = 0;
    uint32_t planeCount = 0;
    std::array<VrDmaPlane, 4> planes{};
    std::shared_ptr<void> lease;

    bool valid() const {
        if (!lease || width == 0 || height == 0 || planeCount != 2 ||
            planeCount > planes.size()) return false;
        for (uint32_t i = 0; i < planeCount; ++i) {
            const uint64_t rowBytes = i == 0 ? width : ((uint64_t(width) + 1) / 2) * 2;
            const uint64_t rows = i == 0 ? height : (uint64_t(height) + 1) / 2;
            if (planes[i].fd < 0 || planes[i].allocationBytes == 0 ||
                planes[i].stride < rowBytes ||
                planes[i].offset >= planes[i].allocationBytes ||
                rows > (planes[i].allocationBytes - planes[i].offset) /
                    planes[i].stride) return false;
        }
        return true;
    }
};

} // namespace nuvio
