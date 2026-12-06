#pragma once

#include "ipc/VoicedeckIpc.h"

#include <algorithm>
#include <cstddef>
#include <cstring>

namespace vd::ipc {

// Validates a RingControl coming from shared memory before it is trusted.
// The APO side must call this for every ring: Voicedeck.exe runs at a lower
// integrity level and could otherwise feed audiodg out-of-bounds offsets.
inline bool validateRing(const RingControl& ring, std::size_t mappingSize) noexcept {
    const std::size_t capacity = ring.capacitySamples;
    if (capacity == 0 || (capacity & (capacity - 1)) != 0) return false;
    if (ring.dataOffset % 64 != 0 || ring.dataOffset > mappingSize) return false;
    if (capacity > (mappingSize - ring.dataOffset) / sizeof(float)) return false;

    const uint64_t write = ring.writePos.load(std::memory_order_acquire);
    const uint64_t read = ring.readPos.load(std::memory_order_acquire);
    return write >= read && (write - read) <= capacity;
}

// Single-producer single-consumer view over a mapped ring. Producer and
// consumer each construct their own view; nothing is allocated.
class RingProducer {
public:
    RingProducer(RingControl& control, float* mappingBase) noexcept
        : control_(control),
          data_(mappingBase + control.dataOffset / sizeof(float)),
          mask_(std::size_t(control.capacitySamples) - 1) {}

    std::size_t capacity() const noexcept { return mask_ + 1; }

    std::size_t space() const noexcept {
        const uint64_t write = control_.writePos.load(std::memory_order_relaxed);
        const uint64_t read = control_.readPos.load(std::memory_order_acquire);
        return std::size_t(control_.capacitySamples - (write - read));
    }

    // Samples written but not consumed yet.
    std::size_t pending() const noexcept { return capacity() - space(); }

    std::size_t write(const float* src, std::size_t count) noexcept {
        const uint64_t write = control_.writePos.load(std::memory_order_relaxed);
        const uint64_t read = control_.readPos.load(std::memory_order_acquire);
        const std::size_t free = std::size_t(control_.capacitySamples - (write - read));
        count = std::min(count, free);

        const std::size_t index = std::size_t(write) & mask_;
        const std::size_t first =
            std::min(count, std::size_t(control_.capacitySamples) - index);
        std::memcpy(data_ + index, src, first * sizeof(float));
        if (count > first) {
            std::memcpy(data_, src + first, (count - first) * sizeof(float));
        }
        control_.writePos.store(write + count, std::memory_order_release);
        return count;
    }

    // Writes zeros without a source buffer: silent microphone input still has
    // to advance the worker's clock.
    std::size_t writeSilence(std::size_t count) noexcept {
        const uint64_t write = control_.writePos.load(std::memory_order_relaxed);
        const uint64_t read = control_.readPos.load(std::memory_order_acquire);
        const std::size_t free = std::size_t(control_.capacitySamples - (write - read));
        count = std::min(count, free);

        const std::size_t index = std::size_t(write) & mask_;
        const std::size_t first =
            std::min(count, std::size_t(control_.capacitySamples) - index);
        std::memset(data_ + index, 0, first * sizeof(float));
        if (count > first) {
            std::memset(data_, 0, (count - first) * sizeof(float));
        }
        control_.writePos.store(write + count, std::memory_order_release);
        return count;
    }

private:
    RingControl& control_;
    float* data_;
    std::size_t mask_;
};

class RingConsumer {
public:
    RingConsumer(RingControl& control, float* mappingBase) noexcept
        : control_(control),
          data_(mappingBase + control.dataOffset / sizeof(float)),
          mask_(std::size_t(control.capacitySamples) - 1) {}

    std::size_t available() const noexcept {
        const uint64_t write = control_.writePos.load(std::memory_order_acquire);
        const uint64_t read = control_.readPos.load(std::memory_order_relaxed);
        return std::size_t(write - read);
    }

    std::size_t read(float* dst, std::size_t count) noexcept {
        const uint64_t read = control_.readPos.load(std::memory_order_relaxed);
        const uint64_t write = control_.writePos.load(std::memory_order_acquire);
        const std::size_t avail = std::size_t(write - read);
        count = std::min(count, avail);

        const std::size_t index = std::size_t(read) & mask_;
        const std::size_t first =
            std::min(count, std::size_t(control_.capacitySamples) - index);
        std::memcpy(dst, data_ + index, first * sizeof(float));
        if (count > first) {
            std::memcpy(dst + first, data_, (count - first) * sizeof(float));
        }
        control_.readPos.store(read + count, std::memory_order_release);
        return count;
    }

    std::size_t discard(std::size_t count) noexcept {
        const uint64_t read = control_.readPos.load(std::memory_order_relaxed);
        const uint64_t write = control_.writePos.load(std::memory_order_acquire);
        count = std::min(count, std::size_t(write - read));
        control_.readPos.store(read + count, std::memory_order_release);
        return count;
    }

private:
    RingControl& control_;
    float* data_;
    std::size_t mask_;
};

} // namespace vd::ipc
