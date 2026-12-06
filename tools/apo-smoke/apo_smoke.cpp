// Bring-up check for VoicedeckAPO.dll: load the DLL without registering it,
// create one APO instance through DllGetClassObject, then run a real
// LockForProcess / APOProcess pass with a 48 kHz stereo float format.
#include <windows.h>
#include <objbase.h>

#include <audioenginebaseapo.h>
#include <audiomediatype.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

constexpr wchar_t kApoClsid[] = L"{28A46BDF-3981-4E38-A381-D525866304B0}";
constexpr UINT32 kFrames = 480; // 10 ms at 48 kHz
constexpr UINT32 kChannels = 2;

int fail(const wchar_t* what, HRESULT hr = S_OK) {
    fwprintf(stderr, L"%s (0x%08X)\n", what, unsigned(hr));
    return 1;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) {
        fwprintf(stderr, L"usage: apo_smoke <path to VoicedeckAPO.dll>\n");
        return 2;
    }

    const HRESULT comInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(comInit)) return fail(L"CoInitializeEx failed", comInit);

    HMODULE module = LoadLibraryW(argv[1]);
    if (!module) {
        fwprintf(stderr, L"LoadLibrary failed: %lu\n", GetLastError());
        CoUninitialize();
        return 4;
    }

    using GetClassObjectFn = HRESULT(STDAPICALLTYPE*)(REFCLSID, REFIID, void**);
    auto getClassObject = reinterpret_cast<GetClassObjectFn>(
        reinterpret_cast<void*>(GetProcAddress(module, "DllGetClassObject")));
    if (!getClassObject) {
        fwprintf(stderr, L"DllGetClassObject not exported\n");
        FreeLibrary(module);
        CoUninitialize();
        return 5;
    }

    CLSID clsid{};
    HRESULT hr = CLSIDFromString(kApoClsid, &clsid);
    if (FAILED(hr)) return fail(L"CLSIDFromString failed", hr);

    IClassFactory* factory = nullptr;
    hr = getClassObject(clsid, IID_IClassFactory, reinterpret_cast<void**>(&factory));
    if (FAILED(hr) || !factory) return fail(L"DllGetClassObject failed", hr);

    IUnknown* instance = nullptr;
    hr = factory->CreateInstance(nullptr, IID_IUnknown, reinterpret_cast<void**>(&instance));
    factory->Release();
    if (FAILED(hr) || !instance) return fail(L"CreateInstance failed", hr);

    IAudioProcessingObjectConfiguration* configuration = nullptr;
    hr = instance->QueryInterface(__uuidof(IAudioProcessingObjectConfiguration),
                                  reinterpret_cast<void**>(&configuration));
    if (FAILED(hr) || !configuration) {
        instance->Release();
        return fail(L"IAudioProcessingObjectConfiguration not available", hr);
    }

    IAudioProcessingObjectRT* realtime = nullptr;
    hr = instance->QueryInterface(__uuidof(IAudioProcessingObjectRT),
                                  reinterpret_cast<void**>(&realtime));
    if (FAILED(hr) || !realtime) {
        configuration->Release();
        instance->Release();
        return fail(L"IAudioProcessingObjectRT not available", hr);
    }

    WAVEFORMATEX format{};
    format.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    format.nChannels = kChannels;
    format.nSamplesPerSec = 48000;
    format.wBitsPerSample = 32;
    format.nBlockAlign = format.nChannels * sizeof(float);
    format.nAvgBytesPerSec = format.nSamplesPerSec * format.nBlockAlign;

    IAudioMediaType* mediaType = nullptr;
    hr = CreateAudioMediaType(&format, sizeof(format), &mediaType);
    if (FAILED(hr) || !mediaType) {
        realtime->Release();
        configuration->Release();
        instance->Release();
        return fail(L"CreateAudioMediaType failed", hr);
    }

    std::vector<float> input(std::size_t(kFrames) * kChannels);
    std::vector<float> output(input.size(), 0.0f);
    for (std::size_t i = 0; i < input.size(); ++i) {
        input[i] = float(std::sin(double(i) * 0.01));
    }

    APO_CONNECTION_DESCRIPTOR inputDescriptor{};
    inputDescriptor.Type = APO_CONNECTION_BUFFER_TYPE_EXTERNAL;
    inputDescriptor.pBuffer = reinterpret_cast<UINT_PTR>(input.data());
    inputDescriptor.u32MaxFrameCount = kFrames;
    inputDescriptor.pFormat = mediaType;
    inputDescriptor.u32Signature = APO_CONNECTION_DESCRIPTOR_SIGNATURE;

    APO_CONNECTION_DESCRIPTOR outputDescriptor = inputDescriptor;
    outputDescriptor.pBuffer = reinterpret_cast<UINT_PTR>(output.data());

    APO_CONNECTION_DESCRIPTOR* inputs[] = {&inputDescriptor};
    APO_CONNECTION_DESCRIPTOR* outputs[] = {&outputDescriptor};

    hr = configuration->LockForProcess(1, inputs, 1, outputs);
    if (FAILED(hr)) {
        realtime->Release();
        configuration->Release();
        instance->Release();
        return fail(L"LockForProcess failed", hr);
    }

    APO_CONNECTION_PROPERTY inputProperty{};
    inputProperty.pBuffer = reinterpret_cast<UINT_PTR>(input.data());
    inputProperty.u32ValidFrameCount = kFrames;
    inputProperty.u32BufferFlags = BUFFER_VALID;
    inputProperty.u32Signature = APO_CONNECTION_PROPERTY_SIGNATURE;

    APO_CONNECTION_PROPERTY outputProperty{};
    outputProperty.pBuffer = reinterpret_cast<UINT_PTR>(output.data());
    outputProperty.u32BufferFlags = BUFFER_INVALID;
    outputProperty.u32Signature = APO_CONNECTION_PROPERTY_SIGNATURE;

    APO_CONNECTION_PROPERTY* processInputs[] = {&inputProperty};
    APO_CONNECTION_PROPERTY* processOutputs[] = {&outputProperty};
    realtime->APOProcess(1, processInputs, 1, processOutputs);

    bool ok = outputProperty.u32ValidFrameCount == kFrames &&
              outputProperty.u32BufferFlags == BUFFER_VALID &&
              std::memcmp(input.data(), output.data(), input.size() * sizeof(float)) == 0;

    // Silent input must stay silent and not touch the buffer.
    inputProperty.u32BufferFlags = BUFFER_SILENT;
    outputProperty.u32BufferFlags = BUFFER_INVALID;
    realtime->APOProcess(1, processInputs, 1, processOutputs);
    ok = ok && outputProperty.u32BufferFlags == BUFFER_SILENT;

    hr = configuration->UnlockForProcess();
    ok = ok && SUCCEEDED(hr);

    mediaType->Release();
    realtime->Release();
    configuration->Release();
    instance->Release();
    FreeLibrary(module);
    CoUninitialize();

    if (!ok) return fail(L"APOProcess passthrough mismatch");
    wprintf(L"OK: APO COM object created and passthrough verified\n");
    return 0;
}
