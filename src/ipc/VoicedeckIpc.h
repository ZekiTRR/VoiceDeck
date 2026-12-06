#pragma once

// Shared-memory ABI between Voicedeck.exe (worker) and VoicedeckAPO.dll
// (audiodg.exe). Plain fixed-width types only: no STL containers, no
// pointers, no vtables. Everything is addressed by offsets from the mapping
// base because each process maps the section at a different address.
//
// Ownership rules:
//   - APO-owned fields are written by audiodg's APO instance.
//   - worker-owned fields are written by Voicedeck.exe.
//   - telemetry counters have exactly one writer each.
//   - shared memory is untrusted on the APO side: validate before use.

#include <atomic>
#include <cstdint>

namespace vd::ipc {

inline constexpr wchar_t kControlName[] = L"Global\\Voicedeck_APO_Control_v1";
inline constexpr wchar_t kDataEventName[] = L"Global\\Voicedeck_APO_DataEvent_v1";
inline constexpr wchar_t kOwnerMutexName[] = L"Global\\Voicedeck_APO_Owner_v1";

inline constexpr uint32_t kMagic = 0x56445043; // 'VDPC'
inline constexpr uint16_t kVersion = 1;
inline constexpr uint32_t kMaxChannels = 2;     // v1: mono or stereo capture endpoints
inline constexpr uint32_t kMaxQuantumFrames = 8192;

static_assert(std::atomic<uint32_t>::is_always_lock_free,
              "shared-memory atomics must be lock-free");
static_assert(std::atomic<uint64_t>::is_always_lock_free,
              "shared-memory atomics must be lock-free");

enum class State : uint32_t {
    Detached = 0,
    Attached,
    Running,
    Bypass,
    Fault,
};

// Format of every ring: interleaved float32 at the device rate and with the
// device channel count. Channel up/down-mixing for DSP/RVC happens in the
// worker, never in the APO.
struct FormatDesc {
    uint32_t sampleRate = 0;
    uint16_t channels = 0;
    uint16_t reserved = 0;
    uint32_t channelMask = 0;

    uint32_t blockAlign() const noexcept { return uint32_t(channels) * sizeof(float); }
};

// Producer and consumer live in different processes and on different cores,
// so the two indices must never share a cache line.
struct RingControl {
    alignas(64) std::atomic<uint64_t> writePos{0}; // producer-owned
    alignas(64) std::atomic<uint64_t> readPos{0};  // consumer-owned
    uint32_t capacitySamples = 0;                  // power of two, in float samples
    uint32_t dataOffset = 0;                       // bytes from the mapping base, 64-byte aligned
};

struct alignas(64) ControlBlock {
    // ------------------------------------------------------------------
    // Identity, published by the APO before magic becomes kMagic.
    // `epoch` is a seqlock for `tx`: odd while the format is rewritten.
    // ------------------------------------------------------------------
    std::atomic<uint32_t> magic{0};
    uint16_t version = 0;
    uint16_t controlSize = 0;
    uint32_t endpointHash = 0;
    std::atomic<uint32_t> epoch{0};
    FormatDesc tx;

    // ------------------------------------------------------------------
    // APO-owned (audiodg.exe)
    // ------------------------------------------------------------------
    alignas(64) std::atomic<uint32_t> apoState{0};
    std::atomic<uint32_t> apoHeartbeat{0}; // ++ on every APOProcess
    // The engine may instantiate several APOs for one endpoint (SFX per
    // stream + MFX per mode). Exactly one instance may inject: it publishes
    // its id and advances the owner tick; others stay passthrough and take
    // over only if the owner goes silent.
    std::atomic<uint32_t> apoOwnerId{0};
    std::atomic<uint32_t> apoOwnerTick{0};
    std::atomic<uint64_t> apoOwnerFrames{0};
    std::atomic<uint64_t> apoFrames{0};
    std::atomic<uint32_t> bypassGen{0};
    std::atomic<uint32_t> apoStatus{0};
    RingControl rawMic;                   // APO -> worker

    // ------------------------------------------------------------------
    // Worker-owned (Voicedeck.exe)
    // ------------------------------------------------------------------
    alignas(64) std::atomic<uint32_t> workerState{0};
    std::atomic<uint32_t> workerHeartbeat{0}; // ++ on every rendered quantum
    std::atomic<uint32_t> workerWaiting{0};   // 1 while blocked in WaitForSingleObject
    std::atomic<uint64_t> workerFrames{0};
    std::atomic<uint32_t> pipelineDelayFrames{0};
    std::atomic<uint32_t> voiceWetTarget{0}; // 0/1; written by Voicedeck.exe
    std::atomic<uint32_t> workerStatus{0};
    RingControl processedVoice;            // worker -> APO
    RingControl soundboard;               // worker -> APO

    // ------------------------------------------------------------------
    // Telemetry: each counter has exactly one writer.
    // ------------------------------------------------------------------
    alignas(64) std::atomic<uint64_t> underrunRaw{0};
    std::atomic<uint64_t> underrunVoice{0};
    std::atomic<uint64_t> underrunSfx{0};
    std::atomic<uint64_t> overrunRaw{0};
    std::atomic<uint64_t> droppedVoice{0};
};

} // namespace vd::ipc
