// Manual verification: attaches to the live sAPO session and injects a sine
// tone into the soundboard ring. Every app capturing the microphone should
// hear it. Open the microphone in Discord (or any capture app) first.
//
// usage: apo_tone [seconds] [frequency]
#include "ipc/ApoClient.hpp"
#include "ipc/SharedSession.hpp"

#include <windows.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

int wmain(int argc, wchar_t** argv) {
    const double seconds = argc > 1 ? _wtof(argv[1]) : 30.0;
    const double frequency = argc > 2 ? _wtof(argv[2]) : 440.0;
    constexpr double kPi = 3.14159265358979323846;

    vd::ipc::SharedSession session;
    std::wstring error;
    bool opened = false;
    for (int attempt = 0; attempt < 100 && !opened; ++attempt) {
        opened = session.open(vd::ipc::SessionNames{}, error);
        if (!opened) Sleep(100);
    }
    if (!opened) {
        std::printf("sAPO session not found (%ls).\n"
                    "Install the APO and open the microphone in an app first.\n",
                    error.c_str());
        return 1;
    }

    vd::ipc::ApoClient client(session);
    if (!client.attach(error)) {
        std::printf("attach failed: %ls\n", error.c_str());
        return 1;
    }
    client.markRunning();

    const vd::ipc::FormatDesc format = client.format();
    const std::size_t channels = format.channels;
    const double phaseStep = 2.0 * kPi * frequency / double(format.sampleRate);

    std::vector<float> raw(std::size_t(4096) * channels);
    std::vector<float> tone(raw.size());
    double phase = 0.0;

    std::printf("injecting %.0f Hz for %.0f s into %u Hz / %u ch\n", frequency,
                seconds, format.sampleRate, unsigned(format.channels));

    const ULONGLONG start = GetTickCount64();
    const ULONGLONG end = start + ULONGLONG(seconds * 1000.0);

    while (GetTickCount64() < end) {
        if (!client.waitForData(100)) continue;

        const std::size_t got = client.readRaw(raw.data(), raw.size());
        if (!got) continue;

        const std::size_t frames = got / channels;
        // Fade out during the last 100 ms to avoid a click on exit.
        const double remaining = double(end - GetTickCount64()) / 1000.0;
        const float envelope = float(std::min(1.0, remaining / 0.1));

        for (std::size_t frame = 0; frame < frames; ++frame) {
            const float value = 0.2f * envelope * float(std::sin(phase));
            phase += phaseStep;
            for (std::size_t channel = 0; channel < channels; ++channel) {
                tone[frame * channels + channel] = value;
            }
        }
        client.writeSoundboard(tone.data(), frames * channels);
        client.heartbeat();
    }

    client.detach();
    std::printf("done\n");
    return 0;
}
