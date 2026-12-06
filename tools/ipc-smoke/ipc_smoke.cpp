// Exercises the sAPO IPC layer without audiodg:
//   1. SPSC ring across two different mapping bases (offset addressing).
//   2. SharedSession create/open + ApoClient wake protocol.
// The producer writes a deterministic pattern, the consumer validates every
// sample bit-exactly.
#include "ipc/ApoClient.hpp"
#include "ipc/SharedRing.hpp"
#include "ipc/SharedSession.hpp"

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

bool matchesPattern(const float* data, std::size_t count, std::size_t base) {
    for (std::size_t i = 0; i < count; ++i) {
        if (!sameBits(data[i], pattern(base + i))) return false;
    }
    return true;
}

bool testRing() {
    const std::wstring name =
        L"Local\\VoiceDeck_IpcSmoke_" + std::to_wstring(GetCurrentProcessId());
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                       0, kMappingBytes, name.c_str());
    if (!mapping) {
        wprintf(L"CreateFileMapping failed: %lu\n", GetLastError());
        return false;
    }

    // Two views of the same section: different base addresses, like two
    // processes. Everything inside the section must be offset-based.
    BYTE* viewA = static_cast<BYTE*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0));
    BYTE* viewB = static_cast<BYTE*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0));
    if (!viewA || !viewB) {
        wprintf(L"MapViewOfFile failed: %lu\n", GetLastError());
        return false;
    }

    auto* control = new (viewA) vd::ipc::RingControl{};
    control->capacitySamples = uint32_t(kRingCapacity);
    control->dataOffset = uint32_t(kRingDataOffset);

    if (!vd::ipc::validateRing(*control, kMappingBytes)) {
        wprintf(L"validateRing rejected a valid ring\n");
        return false;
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
            const std::size_t count =
                std::min<std::size_t>(1 + (index * 31) % 777, kTotalSamples - index);
            for (std::size_t i = 0; i < count; ++i) chunk[i] = pattern(index + i);
            index += ring.write(chunk, count); // retries whatever did not fit
        }
        produced = index;
        producerDone.store(true, std::memory_order_release);
    });

    std::thread consumer([&] {
        vd::ipc::RingConsumer ring(*control, reinterpret_cast<float*>(viewB));
        float chunk[1024];
        while (!producerDone.load(std::memory_order_acquire) || ring.available() > 0) {
            const std::size_t got = ring.read(chunk, sizeof(chunk) / sizeof(chunk[0]));
            if (got) {
                if (!matchesPattern(chunk, got, consumed)) dataOk = false;
                consumed += got;
            } else {
                std::this_thread::yield();
            }
        }
    });

    producer.join();
    consumer.join();

    UnmapViewOfFile(viewB);
    UnmapViewOfFile(viewA);
    CloseHandle(mapping);

    if (!dataOk || produced != kTotalSamples || consumed != kTotalSamples) {
        wprintf(L"ring FAIL: produced=%zu consumed=%zu dataOk=%d\n", produced,
                consumed, int(dataOk));
        return false;
    }
    wprintf(L"OK: %zu samples through a shared-memory SPSC ring\n", consumed);
    return true;
}

bool testSession() {
    const std::wstring suffix = std::to_wstring(GetCurrentProcessId());
    const std::wstring control = L"Local\\VoiceDeck_SessionSmoke_ctl_" + suffix;
    const std::wstring event = L"Local\\VoiceDeck_SessionSmoke_evt_" + suffix;
    const std::wstring owner = L"Local\\VoiceDeck_SessionSmoke_own_" + suffix;
    const vd::ipc::SessionNames names{control.c_str(), event.c_str(), owner.c_str()};

    vd::ipc::SessionConfig config;
    config.sampleRate = 48000;
    config.channels = 2;

    std::wstring error;
    vd::ipc::SharedSession creator;
    if (!creator.create(config, names, error)) {
        wprintf(L"session create failed: %ls\n", error.c_str());
        return false;
    }

    vd::ipc::SharedSession opener;
    if (!opener.open(names, error)) {
        wprintf(L"session open failed: %ls\n", error.c_str());
        return false;
    }

    vd::ipc::FormatDesc format{};
    if (!opener.readFormat(format) || format.sampleRate != 48000 ||
        format.channels != 2) {
        wprintf(L"session format mismatch\n");
        return false;
    }

    vd::ipc::ApoClient client(opener);
    if (!client.attach(error)) {
        wprintf(L"client attach failed: %ls\n", error.c_str());
        return false;
    }
    client.markRunning();

    vd::ipc::RingProducer raw(creator.control().rawMic, creator.audioBase());
    vd::ipc::RingConsumer voice(creator.control().processedVoice, creator.audioBase());

    float data[256];
    for (std::size_t i = 0; i < 256; ++i) data[i] = pattern(i);

    if (raw.write(data, 256) != 256 || !client.waitForData(0)) {
        wprintf(L"wake protocol failed\n");
        return false;
    }

    float received[256];
    if (client.readRaw(received, 256) != 256 ||
        !matchesPattern(received, 256, 0)) {
        wprintf(L"raw ring mismatch\n");
        return false;
    }

    if (client.writeVoice(data, 256) != 256) {
        wprintf(L"voice ring write failed\n");
        return false;
    }
    float back[256];
    if (voice.read(back, 256) != 256 || !matchesPattern(back, 256, 0)) {
        wprintf(L"voice ring mismatch\n");
        return false;
    }

    client.detach();
    opener.close();
    creator.close();
    wprintf(L"OK: SharedSession + ApoClient wake protocol\n");
    return true;
}

} // namespace

int wmain() {
    return testRing() && testSession() ? 0 : 1;
}
