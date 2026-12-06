#include "apo/VoicedeckApo.hpp"

#include "apo/ApoDiagnostics.hpp"
#include "apo/ApoGuids.h"

#include <audiomediatype.h>

#include <algorithm>
#include <cstring>

namespace {

// Tests load the APO in a normal user process and cannot create Global
// objects. VOICEDECK_APO_TEST_NAMESPACE=Local switches the session to the
// per-session namespace so the whole RT path can be exercised in-process.
vd::ipc::SessionNames sessionNames() {
    wchar_t value[16]{};
    if (GetEnvironmentVariableW(L"VOICEDECK_APO_TEST_NAMESPACE", value, 16) &&
        _wcsicmp(value, L"Local") == 0) {
        return {L"Local\\Voicedeck_APO_Control_v1",
                L"Local\\Voicedeck_APO_DataEvent_v1",
                L"Local\\Voicedeck_APO_Owner_v1"};
    }
    return {};
}

const CRegAPOProperties<1> g_regProps(
    CLSID_VoicedeckApo,
    L"VoiceDeck sAPO",
    L"Copyright (c) VoiceDeck",
    1, 0,
    __uuidof(IAudioProcessingObject),
    // APO_FLAG_DEFAULT exactly as the Microsoft SYSVAD sample declares it.
    // Claiming APO_FLAG_INPLACE made the engine validate, lock and drop the
    // APO immediately; we do not need in-place buffers (memmove handles both).
    APO_FLAG_DEFAULT);

// Offer the same stream as IEEE float so the audio engine can insert its
// format converter. Called only outside the real-time path.
std::uint32_t nextInstanceId() {
    static std::atomic<std::uint32_t> counter{0};
    return counter.fetch_add(1, std::memory_order_relaxed) + 1;
}

HRESULT suggestFloatFormat(const UNCOMPRESSEDAUDIOFORMAT& format, IAudioMediaType** out) {
    if (!out) return S_OK;
    UNCOMPRESSEDAUDIOFORMAT closest = format;
    closest.guidFormatType = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
    closest.dwBytesPerSampleContainer = sizeof(float);
    closest.dwValidBitsPerSample = 32;
    return CreateAudioMediaTypeFromUncompressedAudioFormat(&closest, out);
}

} // namespace

VoicedeckApo::VoicedeckApo(HRESULT* hr) : CBaseAudioProcessingObject(g_regProps) {
    if (hr) *hr = S_OK;
}

STDMETHODIMP VoicedeckApo::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(IAudioProcessingObject)) {
        *ppv = static_cast<IAudioProcessingObject*>(this);
    } else if (riid == __uuidof(IAudioProcessingObjectRT)) {
        *ppv = static_cast<IAudioProcessingObjectRT*>(this);
    } else if (riid == __uuidof(IAudioProcessingObjectConfiguration)) {
        *ppv = static_cast<IAudioProcessingObjectConfiguration*>(this);
    } else if (riid == __uuidof(IAudioSystemEffects)) {
        *ppv = static_cast<IAudioSystemEffects*>(this);
    } else if (riid == __uuidof(IAudioSystemEffects2)) {
        *ppv = static_cast<IAudioSystemEffects2*>(this);
    } else {
        return E_NOINTERFACE;
    }

    AddRef();
    return S_OK;
}

STDMETHODIMP_(ULONG) VoicedeckApo::AddRef() {
    return refs_.fetch_add(1, std::memory_order_relaxed) + 1;
}

STDMETHODIMP_(ULONG) VoicedeckApo::Release() {
    const ULONG refs = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (!refs) delete this;
    return refs;
}

HRESULT VoicedeckApo::IsInputFormatSupported(IAudioMediaType* pOutputFormat,
                                            IAudioMediaType* pRequestedInputFormat,
                                            IAudioMediaType** ppSupportedInputFormat) {
    // A null requested format is the documented "give me your preferred
    // format" query. Returning E_POINTER here makes audiodg fail the whole
    // capture graph, so delegate that case to the base implementation.
    if (!pRequestedInputFormat) {
        return CBaseAudioProcessingObject::IsInputFormatSupported(
            pOutputFormat, pRequestedInputFormat, ppSupportedInputFormat);
    }
    if (ppSupportedInputFormat) *ppSupportedInputFormat = nullptr;

    UNCOMPRESSEDAUDIOFORMAT format{};
    HRESULT hr = pRequestedInputFormat->GetUncompressedAudioFormat(&format);
    if (FAILED(hr)) {
        // Never fail the graph on a format we cannot inspect: fall back to the
        // base class instead of rejecting the stream.
        return CBaseAudioProcessingObject::IsInputFormatSupported(
            pOutputFormat, pRequestedInputFormat, ppSupportedInputFormat);
    }

    // The mix only ever runs in float32 and at most kMaxChannels wide.
    UNCOMPRESSEDAUDIOFORMAT closest = format;
    bool needsConversion = false;
    if (format.guidFormatType != KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) {
        closest.guidFormatType = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
        closest.dwBytesPerSampleContainer = sizeof(float);
        closest.dwValidBitsPerSample = 32;
        needsConversion = true;
    }
    if (format.dwSamplesPerFrame > vd::ipc::kMaxChannels) {
        closest.dwSamplesPerFrame = vd::ipc::kMaxChannels;
        needsConversion = true;
    }

    if (needsConversion) {
        if (ppSupportedInputFormat) {
            hr = CreateAudioMediaTypeFromUncompressedAudioFormat(&closest,
                                                                 ppSupportedInputFormat);
            if (FAILED(hr)) return hr;
        }
        return S_FALSE;
    }

    const HRESULT base = CBaseAudioProcessingObject::IsInputFormatSupported(
        pOutputFormat, pRequestedInputFormat, ppSupportedInputFormat);
    vd::apo::diag::logLine(L"IsInputFormatSupported: %u Hz, %u ch, f32 -> 0x%08X",
                           UINT32(format.fFramesPerSecond + 0.5f),
                           format.dwSamplesPerFrame, UINT32(base));
    return base;
}

HRESULT VoicedeckApo::IsOutputFormatSupported(IAudioMediaType* pInputFormat,
                                             IAudioMediaType* pRequestedOutputFormat,
                                             IAudioMediaType** ppSupportedOutputFormat) {
    if (!pRequestedOutputFormat) {
        return CBaseAudioProcessingObject::IsOutputFormatSupported(
            pInputFormat, pRequestedOutputFormat, ppSupportedOutputFormat);
    }
    if (ppSupportedOutputFormat) *ppSupportedOutputFormat = nullptr;

    UNCOMPRESSEDAUDIOFORMAT format{};
    HRESULT hr = pRequestedOutputFormat->GetUncompressedAudioFormat(&format);
    if (FAILED(hr)) {
        return CBaseAudioProcessingObject::IsOutputFormatSupported(
            pInputFormat, pRequestedOutputFormat, ppSupportedOutputFormat);
    }

    UNCOMPRESSEDAUDIOFORMAT closest = format;
    bool needsConversion = false;
    if (format.guidFormatType != KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) {
        closest.guidFormatType = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
        closest.dwBytesPerSampleContainer = sizeof(float);
        closest.dwValidBitsPerSample = 32;
        needsConversion = true;
    }
    if (format.dwSamplesPerFrame > vd::ipc::kMaxChannels) {
        closest.dwSamplesPerFrame = vd::ipc::kMaxChannels;
        needsConversion = true;
    }

    if (needsConversion) {
        if (ppSupportedOutputFormat) {
            hr = CreateAudioMediaTypeFromUncompressedAudioFormat(&closest,
                                                                 ppSupportedOutputFormat);
            if (FAILED(hr)) return hr;
        }
        return S_FALSE;
    }

    return CBaseAudioProcessingObject::IsOutputFormatSupported(
        pInputFormat, pRequestedOutputFormat, ppSupportedOutputFormat);
}

HRESULT VoicedeckApo::Initialize(UINT32 cbDataSize, BYTE* pbyData) {
    if (!pbyData || cbDataSize < sizeof(APOInitBaseStruct)) {
        vd::apo::diag::logLine(L"Initialize rejected: buffer %u bytes", cbDataSize);
        return E_INVALIDARG;
    }

    const auto* init = reinterpret_cast<const APOInitBaseStruct*>(pbyData);
    if (init->cbSize < sizeof(APOInitBaseStruct)) {
        vd::apo::diag::logLine(L"Initialize rejected: cbSize %u", init->cbSize);
        return E_INVALIDARG;
    }
    if (!IsEqualGUID(init->clsid, CLSID_VoicedeckApo)) {
        vd::apo::diag::logLine(L"Initialize rejected: foreign CLSID");
        return E_INVALIDARG;
    }

    // Extra fields (service provider, discovery flag, processing mode) are not
    // needed: the APO learns everything else from LockForProcess.
    m_bIsInitialized = true;
    vd::apo::diag::logLine(L"Initialize ok (payload %u, cbSize %u)", cbDataSize,
                           init->cbSize);
    return S_OK;
}

HRESULT VoicedeckApo::GetLatency(HNSTIME* pTime) {
    if (!pTime) return E_POINTER;
    *pTime = 0; // APOs must not report latency; buffering lives outside.
    return S_OK;
}

HRESULT VoicedeckApo::GetEffectsList(LPGUID* ppEffectsIds, UINT* pcEffects,
                                     HANDLE /*event*/) {
    // Non-real-time call used by the audio enhancements UI. Report this APO as
    // the single effect it applies. The caller frees the array.
    if (!ppEffectsIds || !pcEffects) return E_POINTER;
    *ppEffectsIds = nullptr;
    *pcEffects = 0;

    GUID* effects = static_cast<GUID*>(CoTaskMemAlloc(sizeof(GUID)));
    if (!effects) return E_OUTOFMEMORY;
    *effects = CLSID_VoicedeckApo;
    *ppEffectsIds = effects;
    *pcEffects = 1;
    return S_OK;
}

HRESULT VoicedeckApo::LockForProcess(UINT32 u32NumInputConnections,
                                    APO_CONNECTION_DESCRIPTOR** ppInputConnections,
                                    UINT32 u32NumOutputConnections,
                                    APO_CONNECTION_DESCRIPTOR** ppOutputConnections) {
    const HRESULT hr = CBaseAudioProcessingObject::LockForProcess(
        u32NumInputConnections, ppInputConnections,
        u32NumOutputConnections, ppOutputConnections);
    if (FAILED(hr)) return hr;

    samplesPerFrame_ = GetSamplesPerFrame();
    framesAtLock_ = (ppInputConnections && ppInputConnections[0])
                        ? ppInputConnections[0]->u32MaxFrameCount
                        : 0;

    // Never fail the caller's stream because of our own diagnostics: an APO
    // that rejects LockForProcess makes the whole capture endpoint unusable.
    if (!samplesPerFrame_) samplesPerFrame_ = 2;
    if (!ppInputConnections || !ppInputConnections[0] || !ppInputConnections[0]->pFormat) {
        vd::apo::diag::logLine(L"LockForProcess: no descriptors, passthrough");
        bypass_ = true;
        return S_OK;
    }

    UNCOMPRESSEDAUDIOFORMAT format{};
    if (FAILED(ppInputConnections[0]->pFormat->GetUncompressedAudioFormat(&format)) ||
        format.guidFormatType != KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) {
        vd::apo::diag::logLine(L"LockForProcess: non-float format, passthrough");
        bypass_ = true;
        return S_OK;
    }

    sampleRate_ = UINT32(format.fFramesPerSecond + 0.5f);
    if (!sampleRate_) {
        vd::apo::diag::logLine(L"LockForProcess: unknown rate, passthrough");
        bypass_ = true;
        return S_OK;
    }

    const float fadeSeconds = 0.005f;
    wetStep_ = 1.0f / std::max(1.0f, fadeSeconds * float(sampleRate_));
    soundboardStep_ = wetStep_;

    vd::ipc::SessionConfig config;
    config.sampleRate = sampleRate_;
    config.channels = uint16_t(format.dwSamplesPerFrame);
    config.channelMask = format.dwChannelMask;

    std::wstring error;
    if (vd::ipc::validSessionConfig(config) &&
        session_.create(config, sessionNames(), error)) {
        rawRing_.emplace(session_.control().rawMic, session_.audioBase());
        voiceRing_.emplace(session_.control().processedVoice, session_.audioBase());
        soundboardRing_.emplace(session_.control().soundboard, session_.audioBase());
        lastWorkerHeartbeat_ =
            session_.control().workerHeartbeat.load(std::memory_order_acquire);
        framesSinceHeartbeat_ = 0;
        bypass_ = true;

        // The engine creates SFX for every stream and MFX once per mode, and
        // the newest instance is the one that ended up last in the chain.
        instanceId_ = nextInstanceId();
        lastOwnerTick_ = session_.control().apoOwnerTick.load(std::memory_order_acquire);
        framesSinceOwnerTick_ = 0;
        owner_ = true;
        session_.control().apoOwnerId.store(instanceId_, std::memory_order_release);
        session_.control().apoOwnerTick.store(lastOwnerTick_ + 1,
                                              std::memory_order_release);
        session_.control().apoStatus.store(0, std::memory_order_relaxed);
        vd::apo::diag::logLine(L"session attached (instance %u, owner)", instanceId_);
    } else {
        // No injection session (another instance owns it, or creation failed):
        // stay a transparent APO instead of breaking the microphone.
        bypass_ = true;
        vd::apo::diag::logLine(L"LockForProcess: session unavailable (%ls), passthrough",
                               error.c_str());
    }
    vd::apo::diag::logLine(L"LockForProcess: %u Hz, %u ch, %u frames",
                           sampleRate_, samplesPerFrame_, framesAtLock_);
    return S_OK;
}

HRESULT VoicedeckApo::UnlockForProcess() {
    rawRing_.reset();
    voiceRing_.reset();
    soundboardRing_.reset();
    if (session_.valid()) {
        session_.control().apoState.store(uint32_t(vd::ipc::State::Detached),
                                          std::memory_order_release);
    }
    session_.close();
    wetGain_ = 0.0f;
    soundboardGain_ = 0.0f;
    bypass_ = true;
    samplesPerFrame_ = 0;
    sampleRate_ = 0;
    framesAtLock_ = 0;
    vd::apo::diag::logLine(L"UnlockForProcess");
    return CBaseAudioProcessingObject::UnlockForProcess();
}

float VoicedeckApo::approach(float value, float target, float step) noexcept {
    if (value < target) return (value + step < target) ? value + step : target;
    return (value - step > target) ? value - step : target;
}

void VoicedeckApo::APOProcess(UINT32 u32NumInputConnections,
                              APO_CONNECTION_PROPERTY** ppInputConnections,
                              UINT32 u32NumOutputConnections,
                              APO_CONNECTION_PROPERTY** ppOutputConnections) {
    // Real-time path: no allocation, no locks, no registry/file access and no
    // exceptions. Anything not understood degrades to passthrough.
    if (!u32NumInputConnections || !u32NumOutputConnections ||
        !ppInputConnections || !ppOutputConnections ||
        !ppInputConnections[0] || !ppOutputConnections[0]) {
        return;
    }

    APO_CONNECTION_PROPERTY& input = *ppInputConnections[0];
    APO_CONNECTION_PROPERTY& output = *ppOutputConnections[0];
    const UINT32 frames = input.u32ValidFrameCount;
    output.u32ValidFrameCount = frames;
    if (!frames || !output.pBuffer) return;

    // A silent microphone must not stop the soundboard: the rings are still
    // mixed and the worker still gets a clock tick (zeros).
    const bool silent = input.u32BufferFlags == BUFFER_SILENT || !input.pBuffer;
    const auto* in = silent ? nullptr : reinterpret_cast<const float*>(input.pBuffer);
    auto* out = reinterpret_cast<float*>(output.pBuffer);
    const std::size_t samples = std::size_t(frames) * samplesPerFrame_;

    if (!session_.valid() || !rawRing_ || !voiceRing_ || !soundboardRing_) {
        if (silent) {
            output.u32BufferFlags = BUFFER_SILENT;
            return;
        }
        std::memmove(out, in, samples * sizeof(float));
        output.u32BufferFlags = BUFFER_VALID;
        return;
    }

    vd::ipc::ControlBlock& control = session_.control();

    // Raw microphone to the worker. The ring is bounded: a dead worker only
    // causes drops, never unbounded writes or blocking.
    const std::size_t written =
        silent ? rawRing_->writeSilence(samples) : rawRing_->write(in, samples);
    if (written != samples) {
        control.overrunRaw.fetch_add(1, std::memory_order_relaxed);
    }

    // Wake the worker only while it is actually blocked on the event.
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (control.workerWaiting.load(std::memory_order_seq_cst) != 0) {
        SetEvent(session_.dataEvent());
    }

    // Watchdog: measured in processed frames, so no QPC syscall in RT.
    const std::uint32_t heartbeat =
        control.workerHeartbeat.load(std::memory_order_acquire);
    if (heartbeat != lastWorkerHeartbeat_) {
        const bool wasBypassed = bypass_;
        lastWorkerHeartbeat_ = heartbeat;
        framesSinceHeartbeat_ = 0;
        bypass_ = false;
        if (wasBypassed) {
            // The worker was gone: drop whatever it queued meanwhile and
            // re-prime, otherwise we would play stale voice.
            voiceRing_->discard(voiceRing_->available());
            soundboardRing_->discard(soundboardRing_->available());
            wetGain_ = 0.0f;
            soundboardGain_ = 0.0f;
        }
    } else {
        framesSinceHeartbeat_ += frames;
        if (framesSinceHeartbeat_ > std::uint64_t(sampleRate_) / 5) { // 200 ms
            bypass_ = true;
        }
    }

    if (silent) std::memset(out, 0, samples * sizeof(float));
    else std::memmove(out, in, samples * sizeof(float));

    updateOwnership(frames);

    if (!bypass_ && owner_) {
        applyVoice(out, frames);
        applySoundboard(out, frames);
    } else {
        // Click-free bypass: let both envelopes fall to zero.
        for (UINT32 frame = 0; frame < frames; ++frame) {
            wetGain_ = approach(wetGain_, 0.0f, wetStep_);
            soundboardGain_ = approach(soundboardGain_, 0.0f, soundboardStep_);
        }
    }

    output.u32BufferFlags = BUFFER_VALID;
    control.apoFrames.fetch_add(frames, std::memory_order_relaxed);
    control.apoHeartbeat.fetch_add(1, std::memory_order_relaxed);
    if (processCalls_.fetch_add(1, std::memory_order_relaxed) == 0) {
        // One-off, outside the steady-state path: proves that audio actually
        // flows through the APO (as opposed to being locked and dropped).
        vd::apo::diag::logLine(L"APOProcess first block: %u frames, %u ch, bypass %d",
                               frames, samplesPerFrame_, bypass_ ? 1 : 0);
    }
}

void VoicedeckApo::electOwner() noexcept {
    vd::ipc::ControlBlock& control = session_.control();
    instanceId_ = nextInstanceId();
    owner_ = true;
    lastOwnerTick_ = control.apoOwnerTick.load(std::memory_order_acquire);
    framesSinceOwnerTick_ = 0;
    control.apoOwnerId.store(instanceId_, std::memory_order_release);
    control.apoOwnerTick.fetch_add(1, std::memory_order_release);
}

void VoicedeckApo::updateOwnership(UINT32 frames) noexcept {
    if (!session_.valid()) return;
    vd::ipc::ControlBlock& control = session_.control();
    const std::uint32_t tick = control.apoOwnerTick.load(std::memory_order_acquire);
    const std::uint32_t ownerId = control.apoOwnerId.load(std::memory_order_acquire);

    if (owner_ && ownerId != instanceId_) {
        // Another instance took over; stop injecting to avoid double mixing.
        owner_ = false;
        wetGain_ = 0.0f;
        soundboardGain_ = 0.0f;
    }

    if (tick != lastOwnerTick_) {
        lastOwnerTick_ = tick;
        framesSinceOwnerTick_ = 0;
        return;
    }

    framesSinceOwnerTick_ += frames;
    if (!owner_ && framesSinceOwnerTick_ > std::uint64_t(sampleRate_) / 2) {
        // The current owner has been silent for 500 ms: take over. Happens when
        // a stream reuses one instance while another one held the claim.
        electOwner();
        lastWorkerHeartbeat_ =
            control.workerHeartbeat.load(std::memory_order_acquire);
        framesSinceHeartbeat_ = 0;
    }
}

void VoicedeckApo::applyVoice(float* out, UINT32 frames) noexcept {
    if (!voiceRing_) return;

    const UINT32 channels = samplesPerFrame_;
    const float target =
        session_.control().voiceWetTarget.load(std::memory_order_acquire) ? 1.0f : 0.0f;

    float scratch[256 * vd::ipc::kMaxChannels];
    UINT32 available = 0;
    UINT32 position = 0;
    bool starved = false;

    for (UINT32 frame = 0; frame < frames; ++frame) {
        if (!starved && position == available) {
            available = UINT32(voiceRing_->read(scratch, std::size_t(256) * channels) /
                               channels);
            position = 0;
            if (!available) starved = true;
        }

        wetGain_ = approach(wetGain_, target, wetStep_);
        if (starved) continue;

        const std::size_t src = std::size_t(position) * channels;
        const std::size_t dst = std::size_t(frame) * channels;
        for (UINT32 channel = 0; channel < channels; ++channel) {
            out[dst + channel] +=
                wetGain_ * (scratch[src + channel] - out[dst + channel]);
        }
        ++position;
    }

    if (starved && target > 0.0f) {
        session_.control().underrunVoice.fetch_add(1, std::memory_order_relaxed);
    }
}

void VoicedeckApo::applySoundboard(float* out, UINT32 frames) noexcept {
    if (!soundboardRing_) return;

    const UINT32 channels = samplesPerFrame_;
    // Fade out when the worker has nothing queued: avoids a click on stop.
    const float target = soundboardRing_->available() > 0 ? 1.0f : 0.0f;

    float scratch[256 * vd::ipc::kMaxChannels];
    UINT32 available = 0;
    UINT32 position = 0;
    bool starved = false;

    for (UINT32 frame = 0; frame < frames; ++frame) {
        if (!starved && position == available) {
            available = UINT32(
                soundboardRing_->read(scratch, std::size_t(256) * channels) / channels);
            position = 0;
            if (!available) starved = true;
        }

        soundboardGain_ = approach(soundboardGain_, target, soundboardStep_);
        if (starved) continue;

        const std::size_t src = std::size_t(position) * channels;
        const std::size_t dst = std::size_t(frame) * channels;
        for (UINT32 channel = 0; channel < channels; ++channel) {
            out[dst + channel] = std::clamp(
                out[dst + channel] + soundboardGain_ * scratch[src + channel],
                -1.0f, 1.0f);
        }
        ++position;
    }

    if (starved && target > 0.0f) {
        session_.control().underrunSfx.fetch_add(1, std::memory_order_relaxed);
    }
}
