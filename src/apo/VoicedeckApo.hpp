#pragma once

#include <audioenginebaseapo.h>
#include <baseaudioprocessingobject.h>

#include "ipc/SharedRing.hpp"
#include "ipc/SharedSession.hpp"

#include <atomic>
#include <cstdint>
#include <optional>

// VoiceDeck sAPO.
//
// It only accepts IEEE float32: the Windows Audio Engine inserts its own format
// converter around us for everything else. APOProcess runs on audiodg's
// real-time thread and must never allocate, lock, touch the registry or throw.
//
// Data flow inside APOProcess:
//   input mic --write--> rawMic ring (Voicedeck worker)
//   processedVoice ring --blend--> output (replaces the raw mic when wet)
//   soundboard ring --add-------> output
// The worker is woken through a named event only while it is blocked on it.
class VoicedeckApo final : public CBaseAudioProcessingObject, public IAudioSystemEffects2 {
public:
    explicit VoicedeckApo(HRESULT* hr);
    ~VoicedeckApo() override = default;

    // CBaseAudioProcessingObject inherits three IUnknown bases (one per APO
    // interface), so the concrete APO must provide the IUnknown methods.
    STDMETHOD(QueryInterface)(REFIID riid, void** ppv);
    STDMETHOD_(ULONG, AddRef)();
    STDMETHOD_(ULONG, Release)();

    STDMETHOD(IsInputFormatSupported)(IAudioMediaType* pOutputFormat,
                                      IAudioMediaType* pRequestedInputFormat,
                                      IAudioMediaType** ppSupportedInputFormat) override;
    STDMETHOD(IsOutputFormatSupported)(IAudioMediaType* pInputFormat,
                                       IAudioMediaType* pRequestedOutputFormat,
                                       IAudioMediaType** ppSupportedOutputFormat) override;
    // Windows 10 passes APOInitSystemEffects, Windows 11 APOInitSystemEffects2
    // or 3. The WDK base class only validates the first two layouts and
    // silently rejects the larger struct, which drops the APO from the graph.
    // We validate the common header and accept every size.
    STDMETHOD(Initialize)(UINT32 cbDataSize, BYTE* pbyData) override;
    STDMETHOD(GetLatency)(HNSTIME* pTime) override;
    STDMETHOD(LockForProcess)(UINT32 u32NumInputConnections,
                              APO_CONNECTION_DESCRIPTOR** ppInputConnections,
                              UINT32 u32NumOutputConnections,
                              APO_CONNECTION_DESCRIPTOR** ppOutputConnections) override;
    STDMETHOD(UnlockForProcess)() override;
    // IAudioSystemEffects2 (IAudioSystemEffects is a marker interface). The
    // audio engine only recognizes the DLL as a system-effects APO when this
    // interface is exposed.
    STDMETHOD(GetEffectsList)(LPGUID* ppEffectsIds, UINT* pcEffects,
                              HANDLE event) override;
    STDMETHOD_(void, APOProcess)(UINT32 u32NumInputConnections,
                                 APO_CONNECTION_PROPERTY** ppInputConnections,
                                 UINT32 u32NumOutputConnections,
                                 APO_CONNECTION_PROPERTY** ppOutputConnections) override;

private:
    static float approach(float value, float target, float step) noexcept;

    void applyVoice(float* out, UINT32 frames) noexcept;
    void applySoundboard(float* out, UINT32 frames) noexcept;

    std::atomic<ULONG> refs_{1};
    UINT32 samplesPerFrame_ = 0;
    UINT32 framesAtLock_ = 0;

    // sAPO bridge. Rings are optional: without a session the APO stays a
    // transparent passthrough.
    vd::ipc::SharedSession session_;
    std::optional<vd::ipc::RingProducer> rawRing_;
    std::optional<vd::ipc::RingConsumer> voiceRing_;
    std::optional<vd::ipc::RingConsumer> soundboardRing_;

    UINT32 sampleRate_ = 0;
    float wetGain_ = 0.0f;
    float wetStep_ = 0.0f;
    float soundboardGain_ = 0.0f;
    float soundboardStep_ = 0.0f;
    std::uint32_t lastWorkerHeartbeat_ = 0;
    std::uint64_t framesSinceHeartbeat_ = 0;
    bool bypass_ = true;

    // The audio engine may instantiate several APOs for one endpoint (SFX per
    // stream, MFX per mode). Only one may inject; see ControlBlock::apoOwnerId.
    std::uint32_t instanceId_ = 0;
    std::uint32_t lastOwnerTick_ = 0;
    std::uint64_t framesSinceOwnerTick_ = 0;
    bool owner_ = false;

    void electOwner() noexcept;
    void updateOwnership(UINT32 frames) noexcept;

    std::atomic<std::uint64_t> processCalls_{0};
};
