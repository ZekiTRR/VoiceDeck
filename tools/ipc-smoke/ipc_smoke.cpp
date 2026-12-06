// Exercises the shared-memory SPSC ring across two different mapping bases
// (the same situation as audiodg.exe and Voicedeck.exe mapping one section at
// different addresses). The producer writes a deterministic pattern, the
// consumer validates every sample bit-exactly.
#include "ipc/SharedRing.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

namespace {

constexpr std::size_t kMappingBytes = 1u << 20;
constexpr std::size_t kRingDataOffset = 4096;
constexpr std::size_t kRingCapacity = 1u << 15; // float samples
constexpr std::size_t kTotalSamples = 4u << 20;

float pattern(std::size_t index) {
    const uint32_t bits = uint32_t(index) * 2654435761u;
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

bool sameBits(float a, float b) {
    return std::memcmp(&a, &b, sizeof(float)) == 0;
}

} // namespace

int wmain() {
    const std::wstring name =
        L"Local\\VoiceDeck_IpcSmoke_" + std::to_wstring(GetCurrentProcessId());
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                       0, kMappingBytes, name.c_str());
    if (!mapping) {
        wprintf(L"CreateFileMapping failed: %lu\n", GetLastError());
        return 1;
    }

    // Two views of the same section: different base addresses, like two
    // processes. Everything inside the section must be offset-based.
    BYTE* viewA = static_cast<BYTE*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0));
    BYTE* viewB = static_cast<BYTE*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0));
    if (!viewA || !viewB) {
        wprintf(L"MapViewOfFile failed: %lu\n", GetLastError());
        return 1;
    }

    auto* control = new (viewA) vd::ipc::RingControl{};
    control->capacitySamples = uint32_t(kRingCapacity);
    control->dataOffset = uint32_t(kRingDataOffset);

    if (!vd::ipc::validateRing(*control, kMappingBytes)) {
        wprintf(L"validateRing rejected a valid ring\n");
        return 1;
    }

    std::atomic<bool> producerDone{false};
    std::size_t produced = 0;
    std::size_t consumed = 0;
    bool dataOk = true;

    std::thread producer([&] {
        vd::ipc::RingProducer ring(*control, reinterpret_cast<float*>(viewA));
        std::size_t index = 0;
        while (index < kTotalSamples) {
            float chunk[777];
            const std::size_t count = std::min<std::size_t>(1 + (index * 31) % 777,
                                                            kTotalSamples - index);
            for (std::size_t i = 0; i < count; ++i) chunk[i] = pattern(index + i);
            index += ring.write(chunk, count); // overwrite-safe: retries the rest
        }
        produced = index;
        producerDone.store(true, std::memory_order_release);
    });

    std::thread consumer([&] {
        vd::ipc::RingConsumer ring(*control, reinterpret_cast<float*>(viewB));
        float chunk[1024];
        while (!producerDone.load(std::memory_order_acquire) || ring.available() > 0) {
            const std::size_t got = ring.read(chunk, sizeof(chunk) / sizeof(chunk[0]));
            for (std::size_t i = 0; i < got; ++i) {
                if (!sameBits(chunk[i], pattern(consumed + i))) dataOk = false;
            }
            consumed += got;
            if (!got) std::this_thread::yield();
        }
    });

    producer.join();
    consumer.join();

    UnmapViewOfFile(viewB);
    UnmapViewOfFile(viewA);
    CloseHandle(mapping);

    if (!dataOk || produced != kTotalSamples || consumed != kTotalSamples) {
        wprintf(L"FAIL: produced=%zu consumed=%zu dataOk=%d\n", produced, consumed, int(dataOk));
        return 1;
    }
    wprintf(L"OK: %zu samples through a shared-memory SPSC ring\n", consumed);
    return 0;
}
