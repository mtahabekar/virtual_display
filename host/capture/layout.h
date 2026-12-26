#pragma once
#include <cstdint>
#include <stdexcept>
namespace quest {
// Packed CPU frames must fit both the valid chunk and the mapped allocation.
inline uint32_t checkedStride(int32_t stride, uint32_t offset, uint32_t size, uint32_t capacity,
                              uint32_t rowBytes, uint32_t height) {
    if (stride < 0) throw std::runtime_error("Negative capture stride is unsupported");
    const uint32_t pitch = stride ? uint32_t(stride) : rowBytes;
    const uint64_t required = uint64_t(pitch) * (height - 1) + rowBytes;
    if (pitch < rowBytes || required > size || offset + required > capacity)
        throw std::runtime_error("Invalid or truncated BGRx capture buffer");
    return pitch;
}

}
