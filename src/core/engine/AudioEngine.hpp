#pragma once

#include "core/ai/AiVoiceStage.hpp"
#include "core/capture/AppAudioCaptureManager.hpp"
#include "core/dsp/AmbientPlayer.hpp"
#include "core/dsp/VoiceProcessor.hpp"
#include "core/engine/CommandQueue.hpp"
#include "core/engine/DriftPath.hpp"
#include "core/engine/SpscQueue.hpp"
#include "core/soundboard/SoundBank.hpp"
#include "core/soundboard/VoiceMixer.hpp"

#include "Iir.h"
#include "signalsmith-basics/dynamics.h"

#include "miniaudio.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace vd {

namespace ipc {
class ApoClient;
class SharedSession;
} // namespace ipc

struct DeviceEntry {
    ma_device_id id{};
    std::string name;
    bool isDefault = false;
};

// Stage-1 engine: mic passthrough + soundboard mixing into a virtual cable
// (VB-CABLE "CABLE Input"), with an optional monitor output for headphones.
//
// Threading model (no locks / allocations / disk I/O in audio callbacks):
//
//   [WASAPI capture cb]  --SPSC ring-->  [WASAPI playback cb]  --SPSC ring-->  [monitor cb]
//                                        ^ command ring (SPSC)
//                                        |
//                          [dispatcher] <- inbox (mutex, CLI/hotkey threads)
//
// The playback callback is the single consumer of commands and the single
// writer of voice state. Clock drift between the physical mic and the
// virtual cable is compensated by DriftPath (adaptive ~1x resample).
//
// Stage-2 seam: the block between DriftPath (micBlock_) and the output mix
// is where the DSP chain (Signalsmith Stretch, filters, spaces) and later
// the AI stage (RVC: resample 48k->16k with ma_resampler on a worker thread,
// inference, 40/48k->48k back) will be inserted. Tensor dims will be read
// from the model config at load time (see docs/README "Stage 2 notes").
class AudioEngine {
public:
    static constexpr std::uint32_t kSampleRate = 48000;
    static constexpr std::uint32_t kChannels = 2;
    // Latency presets: (periodFrames, stretchBlock, stretchInterval).
    // 256 frames @ 48 kHz = 5.33 ms (low), 480 = 10 ms, 960 = 20 ms.
    static constexpr std::uint32_t kPeriodFrames[3] = {256, 480, 960};
    static constexpr std::uint32_t kPeriodFramesDefault = 256; // low-latency by default
    static constexpr int kStretchBlock[3] = {768, 1536, 2048};
    static constexpr int kStretchInterval[3] = {192, 384, 512};
    static constexpr std::size_t kMaxBlockFrames = 2048;
    static constexpr std::size_t kMicRingSamples = std::size_t(1) << 15; // ~341 ms
    static constexpr std::size_t kMicTargetFillFrames = 2048;            // ~43 ms
    static constexpr std::size_t kMonitorRingSamples = std::size_t(1) << 14;
    static constexpr std::size_t kMonitorTargetFillFrames = 1024;

    explicit AudioEngine(const SoundBank& bank);
    ~AudioEngine();

    AudioEngine(const AudioEngine&) = delete;
    AudioEngine& operator=(const AudioEngine&) = delete;

    bool init();
    void shutdown();

    bool refreshDevices(std::string& err);
    const std::vector<DeviceEntry>& captureDevices() const { return captureDevices_; }
    const std::vector<DeviceEntry>& playbackDevices() const { return playbackDevices_; }

    bool start(std::size_t captureIdx, std::size_t playbackIdx, std::string& err);
    void stopDevices();
    bool startMonitor(std::size_t playbackIdx, std::string& err);
    void stopMonitor();
    bool isRunning() const { return running_.load(std::memory_order_relaxed); }
    bool monitorRunning() const { return monRunning_; }

    // --- sAPO output mode ----------------------------------------------------
    // Renders the same DSP/mixer graph into the APO's shared-memory rings
    // instead of a WASAPI playback device. The physical microphone must not be
    // captured directly in this mode: the APO is the microphone source.
    bool startApo(std::string& err);
    void stopApo();
    bool apoRunning() const { return apoRunning_.load(std::memory_order_relaxed); }
    // True only when the worker is actually attached to the APO's shared
    // session (i.e. audiodg has loaded the APO for the endpoint).
    bool apoAttached() const { return apoAttached_.load(std::memory_order_relaxed); }
    // Frames the APO actually processed. Zero while attached means the engine
    // locked the APO but is not streaming through it.
    std::uint64_t apoProcessedFrames() const {
        return apoProcessedFrames_.load(std::memory_order_relaxed);
    }
    AppAudioCaptureManager& captureManager() { return captureManager_; }
    const AppAudioCaptureManager& captureManager() const { return captureManager_; }

    // Control-thread API. The recursive mutex serialises hotkey/UI/CLI
    // producers; mutation paths hold lockControl() across drain + snapshot swap.
    std::unique_lock<std::recursive_mutex> lockControl() { return std::unique_lock<std::recursive_mutex>(controlMtx_); }
    void submit(const Command& c) {
        std::lock_guard<std::recursive_mutex> lock(controlMtx_);
        queue_.submit(c);
    }
    const VoiceMixer& mixer() const { return mixer_; }
    bool bypassEnabled() const { return bypass_.load(std::memory_order_relaxed); }
    bool duckingOn() const { return ducking_.load(std::memory_order_relaxed); }
    bool ambientEnabled() const { return ambientOn_.load(std::memory_order_relaxed); }
    bool soundFxSend() const { return soundFxSend_.load(std::memory_order_relaxed); }
    bool soundboardMonitor() const { return soundboardMonitor_.load(std::memory_order_relaxed); }
    bool voiceMonitorOn() const { return monitorVoice_.load(std::memory_order_relaxed); }

    // Voice presets: set once from the control side before audio starts.
    // Entries are immutable afterwards; the audio thread only reads them via
    // SetPreset commands.
    void setPresets(std::vector<VoicePreset> presets) {
        std::lock_guard<std::recursive_mutex> lock(controlMtx_);
        presets_ = std::move(presets);
    }
    const std::vector<VoicePreset>& presets() const { return presets_; }
    // Portable custom ambience PCM, aligned with presets_. The control thread
    // drains commands before replacing this immutable snapshot.
    void setPresetAmbients(std::vector<std::shared_ptr<const Sound>> ambients) {
        std::lock_guard<std::recursive_mutex> lock(controlMtx_);
        presetAmbients_ = std::move(ambients);
    }

    // Latency mode (0=low, 1=normal, 2=hq): changes the WASAPI period and
    // the Stretch STFT block size. Restarts devices if running.
    void setLatencyMode(int mode);
    int latencyMode() const { return latencyMode_.load(std::memory_order_relaxed); }
    std::uint32_t currentPeriodFrames() const {
        return kPeriodFrames[latencyMode_.load(std::memory_order_relaxed)];
    }
    bool dspOn() const { return dspOn_.load(std::memory_order_relaxed); }
    int voicePresetIndex() const { return voice_.targetPresetIndex(); }
    float voiceLatencyMs() const { return voice_.latencyMs(); }
    // Honest estimate of the whole mic -> virtual-cable path: device periods,
    // average mic-ring backlog, the character chain and (when active) AI.
    // It is computed from the negotiated device parameters, not just the DSP
    // block, so the UI can show the real number for pitch/formant presets.
    double endToEndLatencyMs() const;
    // Actual parameters negotiated by miniaudio/WASAPI (0 before start()).
    std::uint32_t actualCapturePeriodFrames() const {
        return capPeriodFrames_.load(std::memory_order_relaxed);
    }
    std::uint32_t actualPlaybackPeriodFrames() const {
        return playPeriodFrames_.load(std::memory_order_relaxed);
    }
    std::uint32_t actualCaptureSampleRate() const {
        return capSampleRate_.load(std::memory_order_relaxed);
    }
    std::uint32_t actualPlaybackSampleRate() const {
        return playSampleRate_.load(std::memory_order_relaxed);
    }

    // AI voice (Stage 2b). The library/service are used from control threads
    // (blocking model loads); the stage itself runs its own worker.
    VoiceLibrary& aiLibrary() { return aiLib_; }
    const VoiceLibrary& aiLibrary() const { return aiLib_; }
    AiVoiceService& aiService() { return aiService_; }
    const AiVoiceService& aiService() const { return aiService_; }
    // Live tuning knobs (lock-free atomics; CLI writes, threads read).
    AiVoiceStage::Controls& aiControls() { return aiControls_; }
    const AiVoiceStage::Controls& aiControls() const { return aiControls_; }
    AiVoiceStage::Controls& fxAiControls() { return fxAiControls_; }
    const AiVoiceStage::Controls& fxAiControls() const { return fxAiControls_; }
    bool aiEnabled() const { return aiControls_.enabled.load(std::memory_order_relaxed); }
    int aiUnderruns() const { return aiStage_.underruns(); }
    double aiLatencyMs() const { return aiStage_.latencyMs(); }
    // Wakes the AI worker after a model load/provider change (control thread).
    void notifyAiWorker() {
        aiStage_.notifyWorker();
        fxAiStage_.notifyWorker();
    }

    // Voice-activity gate: silence threshold in dBFS (-60..-20, default -48).
    // The gate only sleeps the voice branch (DSP + AI); the soundboard keeps
    // playing and the AI pre-roll keeps recording.
    void setVadThresholdDb(float db);
    float vadThresholdDb() const {
        return 20.0f * std::log10(std::max(1e-6f, vadThresholdLinear_.load(std::memory_order_relaxed)));
    }
    bool vadSleeping() const { return vadSleeping_.load(std::memory_order_relaxed); }

    // Control threads: wait until all submitted commands have been applied
    // by the playback callback (queue empty + one audio block passed). False
    // means the caller must not replace snapshots referenced by the callback.
    bool drainCommands(int timeoutMs = 200);

    // Lock-free status meters (any thread).
    float micLevel() const { return micLevel_.load(std::memory_order_relaxed); }
    std::uint64_t micUnderruns() const { return micUnderruns_.load(std::memory_order_relaxed); }
    std::uint64_t playTicks() const { return playTicks_.load(std::memory_order_relaxed); }
    std::uint64_t capTicks() const { return capTicks_.load(std::memory_order_relaxed); }
    std::uint64_t capFramesTotal() const {
        return capFramesTotal_.load(std::memory_order_relaxed);
    }
    std::uint64_t playFramesTotal() const {
        return playFramesTotal_.load(std::memory_order_relaxed);
    }

    std::uint32_t playbackMaxFrames() const {
        return playbackMaxFrames_.load(std::memory_order_relaxed);
    }
    std::uint32_t lastUnderrunFrames() const {
        return lastUnderrunFrames_.load(std::memory_order_relaxed);
    }
    double lastUnderrunFill() const {
        return lastUnderrunFill_.load(std::memory_order_relaxed);
    }
    double micFillMin() const { return micPath_.minFillFrames(); }
    double micFillMax() const { return micPath_.maxFillFrames(); }
    double micDriftStep() const { return micPath_.step(); }
    double micTargetFrames() const { return micPath_.targetFrames(); }
    std::uint64_t captureOverflows() const { return capOverflows_.load(std::memory_order_relaxed); }
    std::uint64_t monitorUnderruns() const { return monUnderruns_.load(std::memory_order_relaxed); }

    std::size_t currentCaptureIdx() const { return curCaptureIdx_; }
    std::size_t currentPlaybackIdx() const { return curPlaybackIdx_; }
    std::size_t currentMonitorIdx() const { return curMonitorIdx_; }
    std::string currentCaptureName() const;
    std::string currentPlaybackName() const;

private:
    static void captureDataCb(ma_device* pDevice, void* pOutput, const void* pInput,
                              ma_uint32 frameCount);
    static void playbackDataCb(ma_device* pDevice, void* pOutput, const void* pInput,
                               ma_uint32 frameCount);
    static void monitorDataCb(ma_device* pDevice, void* pOutput, const void* pInput,
                              ma_uint32 frameCount);
    // Device-independent render pass shared by the WASAPI playback callback
    // and the sAPO worker thread.
    void renderBlock(float* out, std::size_t frames);

    // sAPO worker internals.
    void apoWorkerLoop();
    // Keeps the DSP graph, command queue and monitor running while the APO
    // endpoint is idle or the session is not attached yet.
    void apoIdleTick();
    bool apoAttach(std::wstring& error);
    void apoDetach();
    void apoConfigure(std::uint32_t sampleRate, std::uint16_t channels);
    void apoReleaseResamplers();
    std::size_t apoEngineToDevice(const float* source, std::size_t frames,
                                 ma_resampler& resampler, float* stereoScratch,
                                 std::vector<float>& destination);
    float duckingStep(std::size_t frames);
    // Audio thread: enhancement params follow the active preset.
    void configureEnhancement(const VoicePreset& p);
    void processEnhance(const float* in, float* out, std::size_t frames);
    void configureFxEnhancement(const VoicePreset& p);
    void processFxEnhancement(const float* in, float* out, std::size_t frames);

    const SoundBank& bank_;
    ma_context ctx_{};
    bool ctxOk_ = false;

    ma_device capDev_{};
    ma_device playDev_{};
    ma_device monDev_{};
    bool capRunning_ = false;
    bool playRunning_ = false;
    bool monRunning_ = false;

    // Stable storage for the ids of the devices currently opened
    // (pDeviceID points here for the device's lifetime).
    ma_device_id activeCaptureId_{};
    ma_device_id activePlaybackId_{};
    ma_device_id activeMonitorId_{};

    std::vector<DeviceEntry> captureDevices_;
    std::vector<DeviceEntry> playbackDevices_;
    std::size_t curCaptureIdx_ = std::size_t(-1);
    std::size_t curPlaybackIdx_ = std::size_t(-1);
    std::size_t curMonitorIdx_ = std::size_t(-1);

    // Audio plumbing.
    std::recursive_mutex controlMtx_; // serialises command producers and snapshot mutations
    CommandQueue queue_;
    RingBuffer micRing_{kMicRingSamples};
    RingBuffer monitorRing_{kMonitorRingSamples};
    DriftPath micPath_{kMaxBlockFrames, kMicTargetFillFrames};
    DriftPath monPath_{kMaxBlockFrames, kMonitorTargetFillFrames};
    VoiceMixer mixer_;
    AppAudioCaptureManager captureManager_;

    std::atomic<bool> running_{false};
    std::atomic<bool> monitorActive_{false};

    // sAPO worker (thread + shared-memory client). Devices stay stopped.
    std::thread apoThread_;
    std::atomic<bool> apoQuit_{false};
    std::atomic<bool> apoRunning_{false};
    std::atomic<bool> apoAttached_{false};
    std::atomic<std::uint64_t> apoProcessedFrames_{0};
    std::unique_ptr<ipc::SharedSession> apoSession_;
    std::unique_ptr<ipc::ApoClient> apoClient_;
    ma_resampler apoRawTo48_{};
    ma_resampler apoVoiceToDev_{};
    ma_resampler apoSfxToDev_{};
    bool apoResamplersReady_ = false;
    bool apoWet_ = false;
    std::uint32_t apoDeviceRate_ = 0;
    std::uint16_t apoDeviceChannels_ = 0;
    std::atomic<double> apoLatencyMs_{0.0}; // UI-readable estimate
    std::size_t apoReadFrames_ = 0;
    std::uint64_t apoLastTickMs_ = 0;
    std::vector<float> apoIdleSilence_;
    std::vector<float> apoRawDev_;
    std::vector<float> apoRawStereo_;
    std::vector<float> apoRaw48_;
    std::vector<float> apoMix48_;
    std::vector<float> apoVoiceStereo_;
    std::vector<float> apoSfxStereo_;
    std::vector<float> apoVoiceDev_;
    std::vector<float> apoSfxDev_;
    std::atomic<bool> bypass_{true};
    std::atomic<int> latencyMode_{0};
    std::atomic<bool> ducking_{false};
    std::atomic<bool> ambientOn_{true};
    std::atomic<bool> soundFxSend_{false};
    std::atomic<bool> soundboardMonitor_{false};
    std::atomic<bool> monitorVoice_{false};
    std::atomic<bool> dspOn_{true};
    std::atomic<float> micLevel_{0.0f};
    std::atomic<std::uint64_t> capOverflows_{0};
    std::atomic<std::uint64_t> micUnderruns_{0};
    std::atomic<std::uint32_t> playbackMaxFrames_{0};
    std::atomic<std::uint32_t> lastUnderrunFrames_{0};
    std::atomic<double> lastUnderrunFill_{0.0};
    std::atomic<std::uint64_t> monUnderruns_{0};
    std::atomic<std::uint64_t> monOverflows_{0};
    std::atomic<std::uint64_t> playTicks_{0};
    std::atomic<std::uint64_t> capTicks_{0};
    std::atomic<std::uint64_t> capFramesTotal_{0};
    std::atomic<std::uint64_t> playFramesTotal_{0};
    // Negotiated device parameters (set in start(), read by the UI/CLI).
    std::atomic<std::uint32_t> capPeriodFrames_{0};
    std::atomic<std::uint32_t> playPeriodFrames_{0};
    std::atomic<std::uint32_t> capBufferFrames_{0};
    std::atomic<std::uint32_t> playBufferFrames_{0};
    std::atomic<std::uint32_t> capSampleRate_{0};
    std::atomic<std::uint32_t> playSampleRate_{0};

    // Preview mixer: sounds played only to the original output (monitor).
    VoiceMixer previewMixer_;
    float previewBlock_[kMaxBlockFrames * kChannels] = {};
public:
    std::atomic<bool> monitorPreviewOnly_{false};
private:

    // Audio-thread scratch (fixed size - the callback never allocates).
    float micBlock_[kMaxBlockFrames * kChannels] = {};
    float dspBlock_[kMaxBlockFrames * kChannels] = {};
    float voiceBlock_[kMaxBlockFrames * kChannels] = {};
    float soundBlock_[kMaxBlockFrames * kChannels] = {};
    float soundboardBlock_[kMaxBlockFrames * kChannels] = {};
    float fxEnhBlock_[kMaxBlockFrames * kChannels] = {};
    float fxAiBlock_[kMaxBlockFrames * kChannels] = {};
    float fxDspBlock_[kMaxBlockFrames * kChannels] = {};
    float ambientBlock_[kMaxBlockFrames * kChannels] = {};
    float monBlock_[kMaxBlockFrames * kChannels] = {};
    float duck_ = 1.0f;  // audio-thread only
    float dspFade_ = 0.0f; // audio-thread only
    float fxSendGain_ = 0.0f; // audio-thread only, click-free send enable
    // VAD / sleep state (audio thread owns the counters; atomics are read by UI).
    std::atomic<float> vadThresholdLinear_{0.003981f}; // -48 dBFS
    std::atomic<bool> vadSleeping_{false};
    std::uint64_t vadQuietFrames_ = 0;
    bool vadSleepState_ = false;
    bool vadPhraseActive_ = false; // distinguishes real speech from startup silence
    float vadWakeGain_ = 0.0f; // 10 ms fade-in after wake (audio thread)
    double micTargetFrames_ = double(kMicTargetFillFrames);
    std::uint64_t lastClockCap_ = 0;  // audio thread: callback-rate sampling
    std::uint64_t lastClockPlay_ = 0;

    // Voice chain (audio-thread only) + preset storage (immutable at runtime).
    VoiceProcessor voice_{double(kSampleRate)};
    // Independent state for soundboard FX Send: the mic and soundboard may be
    // processed at the same time without sharing Stretch/reverb/delay history.
    VoiceProcessor fxVoice_{double(kSampleRate)};
    std::vector<VoicePreset> presets_;
    std::vector<std::shared_ptr<const Sound>> presetAmbients_;
    AmbientPlayer ambient_;

    // AI voice: shared models + the lock-free worker bridge.
    VoiceLibrary aiLib_;
    AiVoiceService aiService_;
    AiVoiceStage::Controls aiControls_{};
    AiVoiceStage aiStage_;
    // A second stage feeds the same loaded RVC model from the soundboard. The
    // service serialises inference; this stage never shares audio-thread state
    // with the live microphone stage.
    AiVoiceStage::Controls fxAiControls_{};
    AiVoiceStage fxAiStage_;
    std::uint64_t fxSoundTailFrames_ = 0; // DSP delay/reverb tail
    std::uint64_t fxAiTailFrames_ = 0;    // shorter RVC worker tail

    // Engine-level enhancement, applied before the AI stage and the character
    // chain (gate + compressor + rumble cut + timbre shelves + 8-band EQ).
    Iir::RBJ::HighPass enhHpf_[2];
    Iir::RBJ::LowShelf enhShelfLow_[2];
    Iir::RBJ::HighShelf enhShelfHigh_[2];
    // Hand-rolled peaking biquads: [band][channel][b0..a2] and state.
    float eqCoef_[8][2][5] = {};  // b0, b1, b2, a1, a2
    float eqX_[8][2][3] = {};     // input history
    float eqY_[8][2][3] = {};     // output history
    float eqGains_[8] = {};       // cached per-band gains (skip zero-gain)
    signalsmith::basics::DynamicsFloat enhDyn_;
    float enhBlock_[kMaxBlockFrames * kChannels] = {};
    float aiBlock_[kMaxBlockFrames * kChannels] = {};
    float enhL_[kMaxBlockFrames] = {};
    float enhR_[kMaxBlockFrames] = {};
    float enhOutL_[kMaxBlockFrames] = {};
    float enhOutR_[kMaxBlockFrames] = {};

    // Soundboard enhancement is separate from the mic path. The noise gate is
    // intentionally open for clips; EQ/timbre/compression still follow the
    // current character.
    Iir::RBJ::HighPass fxEnhHpf_[2];
    Iir::RBJ::LowShelf fxEnhShelfLow_[2];
    Iir::RBJ::HighShelf fxEnhShelfHigh_[2];
    float fxEqCoef_[8][2][5] = {};
    float fxEqX_[8][2][3] = {};
    float fxEqY_[8][2][3] = {};
    float fxEqGains_[8] = {};
    signalsmith::basics::DynamicsFloat fxEnhDyn_;
};

} // namespace vd
