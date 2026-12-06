#pragma once

#include <filesystem>
#include <string>

namespace vd {

// Persisted engine settings. Everything lives in a portable "data" folder
// next to the executable (nothing is written to the system drive's
// %APPDATA%).
struct Settings {
    std::string captureDevice;  // exact device name, "" = auto
    std::string playbackDevice; // exact device name, "" = auto (CABLE Input preferred)
    std::string monitorDevice; // exact device name, "" = monitor off
    // Output routing: "cable" = virtual audio cable, "apo" = direct mic
    // injection through the VoiceDeck sAPO.
    std::string outputMode = "cable";
    // Make the virtual cable the system default recording device so Discord,
    // games and OBS pick up voice + soundboard with no manual setup. The
    // previous defaults are saved so the change can be undone.
    bool cableAsDefaultMic = false;
    std::string savedDefaultCapture;
    std::string savedDefaultCommunications;
    bool bypass = true;
    bool ducking = false;
    // VAD-gated preset ambiences and soundboard -> current voice/RVC routing.
    bool ambientEnabled = true;
    bool soundFxSend = false;
    // Hear the main soundboard on the original output in addition to the cable.
    bool soundboardMonitor = false;
    // UI language: "ru" (default) or "en".
    std::string language = "ru";

    // AI voice tuning (detailed settings, persisted).
    std::string aiProvider = "auto"; // auto | cuda | dml | cpu
    int aiPrimeMarginMs = 20;        // extra buffered delay beyond one block
                                     // (v2 50 ms block + 20 ms + 10 ms xfade = ~80 ms)
    int aiFadeMs = 30;               // wet/dry crossfade on (de)activation
    bool aiAutoLimit = true;         // auto-disable on audible dropouts
    int aiFlapLimit = 8;             // ...after N dropouts per 30 s

    // Voice-activity gate: below this level for ~300 ms the DSP/AI branch
    // sleeps (the soundboard keeps playing). -60..-20 dBFS.
    float vadThresholdDb = -48.0f;

    // Latency mode: 0 = low (256 frames + 20ms Stretch), 1 = normal (480 + 40ms),
    // 2 = high quality (960 + 53ms). Trade CPU load for delay.
    int latencyMode = 0;

    // Windows integration. `runAsAdmin` relaunches the app through UAC on
    // startup; `autoStart` lives in HKCU\...\Run (see AutoStart.hpp).
    bool runAsAdmin = false;
    // Normal GUI launches create no visible console by default. CLI mode is
    // unaffected and always opens/attaches one.
    bool hideConsole = true;

    // Extra global hotkeys.
    std::string voiceHotkey; // toggles the DSP chain
    std::string aiHotkey;    // toggles the AI voice

    // Exe-relative portable data folder (created on demand). All configs,
    // the sound library and the AI models live here.
    static std::filesystem::path appDataDir();

    bool load(const std::filesystem::path& file);
    bool save(const std::filesystem::path& file) const;
};

} // namespace vd
