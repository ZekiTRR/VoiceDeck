#pragma once

#include <audioenginebaseapo.h>
#include <baseaudioprocessingobject.h>

#include <atomic>
#include <cstdint>

// Minimal VoiceDeck sAPO: a real-time safe float32 passthrough.
//
// It intentionally accepts IEEE float only. For any other format the APO
// returns S_FALSE with a suggested float format, and the Windows Audio Engine
// inserts its own format converter around us. This keeps the DLL free of
// PCM16/PCM24 bit arithmetic.
//
// The shared-memory injection loop is added on top of this object in phase 2;
// APOProcess must stay allocation/lock/syscall free except for the bounded
// worker wake-up described in docs/apo/PLAN.md.
class VoicedeckApo final : public CBaseAudioProcessingObject {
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
    STDMETHOD(GetLatency)(HNSTIME* pTime) override;
    STDMETHOD(LockForProcess)(UINT32 u32NumInputConnections,
                              APO_CONNECTION_DESCRIPTOR** ppInputConnections,
                              UINT32 u32NumOutputConnections,
                              APO_CONNECTION_DESCRIPTOR** ppOutputConnections) override;
    STDMETHOD(UnlockForProcess)() override;
    STDMETHOD_(void, APOProcess)(UINT32 u32NumInputConnections,
                                 APO_CONNECTION_PROPERTY** ppInputConnections,
                                 UINT32 u32NumOutputConnections,
                                 APO_CONNECTION_PROPERTY** ppOutputConnections) override;

private:
    std::atomic<ULONG> refs_{1};
    UINT32 samplesPerFrame_ = 0;
    std::atomic<std::uint64_t> processCalls_{0};
};
