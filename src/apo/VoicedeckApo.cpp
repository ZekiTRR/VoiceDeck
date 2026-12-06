#include "apo/VoicedeckApo.hpp"

#include "apo/ApoGuids.h"

#include <audiomediatype.h>

#include <cstring>

namespace {

const CRegAPOProperties<1> g_regProps(
    CLSID_VoicedeckApo,
    L"VoiceDeck sAPO",
    L"Copyright (c) VoiceDeck",
    1, 0,
    __uuidof(IAudioProcessingObject),
    static_cast<APO_FLAG>(APO_FLAG_INPLACE | APO_FLAG_SAMPLESPERFRAME_MUST_MATCH |
                          APO_FLAG_FRAMESPERSECOND_MUST_MATCH |
                          APO_FLAG_BITSPERSAMPLE_MUST_MATCH));

// Offer the same stream as IEEE float so the audio engine can insert its
// format converter. Called only outside the real-time path.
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
    if (!pRequestedInputFormat) return E_POINTER;
    if (ppSupportedInputFormat) *ppSupportedInputFormat = nullptr;

    UNCOMPRESSEDAUDIOFORMAT format{};
    HRESULT hr = pRequestedInputFormat->GetUncompressedAudioFormat(&format);
    if (FAILED(hr)) return hr;

    if (format.guidFormatType != KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) {
        hr = suggestFloatFormat(format, ppSupportedInputFormat);
        return FAILED(hr) ? hr : S_FALSE;
    }
    return CBaseAudioProcessingObject::IsInputFormatSupported(
        pOutputFormat, pRequestedInputFormat, ppSupportedInputFormat);
}

HRESULT VoicedeckApo::IsOutputFormatSupported(IAudioMediaType* pInputFormat,
                                             IAudioMediaType* pRequestedOutputFormat,
                                             IAudioMediaType** ppSupportedOutputFormat) {
    if (!pRequestedOutputFormat) return E_POINTER;
    if (ppSupportedOutputFormat) *ppSupportedOutputFormat = nullptr;

    UNCOMPRESSEDAUDIOFORMAT format{};
    HRESULT hr = pRequestedOutputFormat->GetUncompressedAudioFormat(&format);
    if (FAILED(hr)) return hr;

    if (format.guidFormatType != KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) {
        hr = suggestFloatFormat(format, ppSupportedOutputFormat);
        return FAILED(hr) ? hr : S_FALSE;
    }
    return CBaseAudioProcessingObject::IsOutputFormatSupported(
        pInputFormat, pRequestedOutputFormat, ppSupportedOutputFormat);
}

HRESULT VoicedeckApo::GetLatency(HNSTIME* pTime) {
    if (!pTime) return E_POINTER;
    *pTime = 0; // APOs must not report latency; our buffering lives outside.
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
    return samplesPerFrame_ ? S_OK : E_UNEXPECTED;
}

HRESULT VoicedeckApo::UnlockForProcess() {
    samplesPerFrame_ = 0;
    return CBaseAudioProcessingObject::UnlockForProcess();
}

void VoicedeckApo::APOProcess(UINT32 u32NumInputConnections,
                              APO_CONNECTION_PROPERTY** ppInputConnections,
                              UINT32 u32NumOutputConnections,
                              APO_CONNECTION_PROPERTY** ppOutputConnections) {
    // Real-time path: no allocation, no locks, no registry/file access and no
    // exceptions. Anything not understood here degrades to passthrough.
    if (!u32NumInputConnections || !u32NumOutputConnections ||
        !ppInputConnections || !ppOutputConnections ||
        !ppInputConnections[0] || !ppOutputConnections[0]) {
        return;
    }

    const APO_CONNECTION_PROPERTY& input = *ppInputConnections[0];
    APO_CONNECTION_PROPERTY& output = *ppOutputConnections[0];
    const UINT32 frames = input.u32ValidFrameCount;

    output.u32ValidFrameCount = frames;
    if (input.u32BufferFlags == BUFFER_SILENT || !input.pBuffer || !frames) {
        output.u32BufferFlags = BUFFER_SILENT;
        return;
    }
    if (!output.pBuffer) return;

    const SIZE_T bytes = SIZE_T(frames) * samplesPerFrame_ * sizeof(float);
    // In-place APOs may receive identical input and output buffers.
    std::memmove(reinterpret_cast<void*>(output.pBuffer),
                 reinterpret_cast<const void*>(input.pBuffer), bytes);
    output.u32BufferFlags = BUFFER_VALID;
    processCalls_.fetch_add(1, std::memory_order_relaxed);
}
