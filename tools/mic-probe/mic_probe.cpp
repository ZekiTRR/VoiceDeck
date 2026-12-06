// End-to-end check for sAPO injection without Discord/OBS:
// opens the microphone through WASAPI (shared mode) and prints the input level.
// Run it together with apo_tone.exe: if the APO injects, the probe's RMS jumps.
//
// usage: mic_probe [seconds]
#include "miniaudio.h"

#include <windows.h>
#include <objbase.h>

#include <atomic>
#include <cmath>
#include <cstdio>

namespace {

std::atomic<double> g_rms{0.0};

void dataCallback(ma_device* device, void*, const void* input, ma_uint32 frames) {
    if (!input || !frames) return;
    const auto* samples = static_cast<const float*>(input);
    const ma_uint32 channels = device->capture.channels;
    double sum = 0.0;
    const std::size_t count = std::size_t(frames) * channels;
    for (std::size_t i = 0; i < count; ++i) sum += double(samples[i]) * double(samples[i]);
    g_rms.store(std::sqrt(sum / double(count)), std::memory_order_relaxed);
}

} // namespace

int main(int argc, char** argv) {
    const double seconds = argc > 1 ? std::atof(argv[1]) : 15.0;

    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    ma_context context;
    if (ma_context_init(nullptr, 0, nullptr, &context) != MA_SUCCESS) {
        std::printf("audio context init failed\n");
        return 1;
    }

    ma_device_info* captureInfos = nullptr;
    ma_uint32 captureCount = 0;
    ma_context_get_devices(&context, nullptr, nullptr, &captureInfos, &captureCount);
    std::printf("capture devices:\n");
    for (ma_uint32 i = 0; i < captureCount; ++i) {
        std::printf("  [%u] %s%s\n", i, captureInfos[i].name,
                    captureInfos[i].isDefault ? "  [default]" : "");
    }

    // Native format: the sAPO path is exercised regardless of the endpoint's
    // rate/channel count, and miniaudio converts for us.
    ma_device_config config = ma_device_config_init(ma_device_type_capture);
    config.capture.format = ma_format_f32;
    config.capture.channels = 2; // let miniaudio convert from the device format
    config.sampleRate = 48000;
    config.periodSizeInMilliseconds = 10;
    config.capture.pDeviceID = captureCount ? &captureInfos[0].id : nullptr;
    config.dataCallback = dataCallback;

    ma_device device;
    const ma_result initResult = ma_device_init(&context, &config, &device);
    if (initResult != MA_SUCCESS) {
        std::printf("capture device init failed: %d (%s)\n", int(initResult),
                    ma_result_description(initResult));
        ma_context_uninit(&context);
        return 1;
    }
    ma_device_start(&device);

    std::printf("capturing %u Hz / %u ch for %.0f s\n", device.capture.internalSampleRate,
                device.capture.internalChannels, seconds);

    const ULONGLONG end = GetTickCount64() + ULONGLONG(seconds * 1000.0);
    while (GetTickCount64() < end) {
        const double rms = g_rms.load(std::memory_order_relaxed);
        const double db = rms > 1e-7 ? 20.0 * std::log10(rms) : -140.0;
        std::printf("rms %.6f (%6.1f dBFS)\n", rms, db);
        Sleep(500);
    }

    ma_device_uninit(&device);
    ma_context_uninit(&context);
    return 0;
}
