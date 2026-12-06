// Bring-up check for VoicedeckAPO.dll, without audiodg or administrator rights:
//   1. load the DLL without registering it and create the COM object;
//   2. LockForProcess / APOProcess passthrough with 48 kHz stereo float;
//   3. full injection path: the APO creates a Local test session, a worker-side
//      ApoClient attaches and feeds the soundboard/voice rings, and the APO
//      output is validated sample by sample.
#include <windows.h>
#include <objbase.h>

#include <audioenginebaseapo.h>
#include <audiomediatype.h>

#include "ipc/ApoClient.hpp"
#include "ipc/SharedSession.hpp"

#include <algorithm>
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

bool closeEnough(float a, float b) {
    return std::fabs(a - b) <= 1e-4f;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) {
        fwprintf(stderr, L"usage: apo_smoke <path to VoicedeckAPO.dll>\n");
        return 2;
    }

    // The test process is not LOCAL SERVICE and cannot create Global objects.
    SetEnvironmentVariableW(L"VOICEDECK_APO_TEST_NAMESPACE", L"Local");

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

    // The audio engine only treats the DLL as a system-effects APO when
    // IAudioSystemEffects is exposed (IAudioSystemEffects2 here).
    IAudioSystemEffects2* effects = nullptr;
    hr = instance->QueryInterface(__uuidof(IAudioSystemEffects2),
                                  reinterpret_cast<void**>(&effects));
    bool effectsOk = SUCCEEDED(hr) && effects;
    if (effectsOk) {
        LPGUID ids = nullptr;
        UINT count = 0;
        hr = effects->GetEffectsList(&ids, &count, nullptr);
        effectsOk = SUCCEEDED(hr) && count == 1 && ids && IsEqualGUID(ids[0], clsid);
        CoTaskMemFree(ids);
        effects->Release();
    }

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

    auto runProcess = [&](const std::vector<float>& source, std::vector<float>& dest) {
        APO_CONNECTION_PROPERTY inProperty{};
        inProperty.pBuffer = reinterpret_cast<UINT_PTR>(source.data());
        inProperty.u32ValidFrameCount = kFrames;
        inProperty.u32BufferFlags = BUFFER_VALID;
        inProperty.u32Signature = APO_CONNECTION_PROPERTY_SIGNATURE;

        APO_CONNECTION_PROPERTY outProperty{};
        outProperty.pBuffer = reinterpret_cast<UINT_PTR>(dest.data());
        outProperty.u32BufferFlags = BUFFER_INVALID;
        outProperty.u32Signature = APO_CONNECTION_PROPERTY_SIGNATURE;

        APO_CONNECTION_PROPERTY* processInputs[] = {&inProperty};
        APO_CONNECTION_PROPERTY* processOutputs[] = {&outProperty};
        realtime->APOProcess(1, processInputs, 1, processOutputs);
        return outProperty.u32BufferFlags;
    };

    bool ok = effectsOk;

    // 1. Plain passthrough.
    ok = ok && runProcess(input, output) == BUFFER_VALID &&
         std::memcmp(input.data(), output.data(), input.size() * sizeof(float)) == 0;

    // 2. Injection path through the shared-memory session.
    const vd::ipc::SessionNames testNames{
        L"Local\\Voicedeck_APO_Control_v1",
        L"Local\\Voicedeck_APO_DataEvent_v1",
        L"Local\\Voicedeck_APO_Owner_v1"};

    vd::ipc::SharedSession session;
    std::wstring error;
    bool opened = false;
    for (int attempt = 0; attempt < 50 && !opened; ++attempt) {
        opened = session.open(testNames, error);
        if (!opened) Sleep(10);
    }
    if (!opened) {
        fwprintf(stderr, L"worker could not open the APO session: %ls\n", error.c_str());
        ok = false;
    }

    bool injectionOk = opened;
    if (opened) {
        vd::ipc::ApoClient client(session);
        injectionOk = client.attach(error);
        if (injectionOk) {
            client.markRunning();

            std::vector<float> tone(input.size());
            std::vector<float> processed(input.size());
            for (std::size_t i = 0; i < input.size(); ++i) {
                tone[i] = 0.25f * float(std::sin(double(i) * 0.03));
                processed[i] = 0.5f * float(std::sin(double(i) * 0.05));
            }

            // First pass after the heartbeat leaves watchdog bypass. The APO
            // discards stale ring content at that point, so inject afterwards.
            client.heartbeat();
            runProcess(input, output);

            // Soundboard is added on top of the raw microphone. The 5 ms
            // fade-in completes after 240 frames.
            injectionOk = injectionOk &&
                client.writeSoundboard(tone.data(), tone.size()) == tone.size();
            runProcess(input, output);
            for (std::size_t i = 240 * kChannels; i < output.size() && injectionOk; ++i) {
                const float expected =
                    std::clamp(input[i] + tone[i], -1.0f, 1.0f);
                injectionOk = closeEnough(output[i], expected);
            }

            // Voice fully replaces the microphone once wet.
            client.setVoiceWet(true);
            injectionOk = injectionOk &&
                client.writeVoice(processed.data(), processed.size()) == processed.size();
            runProcess(input, output);
            for (std::size_t i = 240 * kChannels; i < output.size() && injectionOk; ++i) {
                injectionOk = closeEnough(output[i], processed[i]);
            }

            client.setVoiceWet(false);
            client.detach();
        }
        session.close();
    }
    ok = ok && injectionOk;

    // 3. Silent input stays silent.
    APO_CONNECTION_PROPERTY silentInput{};
    silentInput.pBuffer = reinterpret_cast<UINT_PTR>(input.data());
    silentInput.u32ValidFrameCount = kFrames;
    silentInput.u32BufferFlags = BUFFER_SILENT;
    silentInput.u32Signature = APO_CONNECTION_PROPERTY_SIGNATURE;
    APO_CONNECTION_PROPERTY silentOutput{};
    silentOutput.pBuffer = reinterpret_cast<UINT_PTR>(output.data());
    silentOutput.u32BufferFlags = BUFFER_INVALID;
    silentOutput.u32Signature = APO_CONNECTION_PROPERTY_SIGNATURE;
    APO_CONNECTION_PROPERTY* silentInputs[] = {&silentInput};
    APO_CONNECTION_PROPERTY* silentOutputs[] = {&silentOutput};
    std::fill(output.begin(), output.end(), 1.0f);
    realtime->APOProcess(1, silentInputs, 1, silentOutputs);
    // With a live session the APO still mixes the (empty) rings, so the output
    // is valid zeros; without a session it can short-circuit to SILENT.
    const bool silentZeros = std::all_of(output.begin(), output.end(),
                                         [](float value) { return value == 0.0f; });
    ok = ok && (silentOutput.u32BufferFlags == BUFFER_SILENT ||
                (silentOutput.u32BufferFlags == BUFFER_VALID && silentZeros));

    hr = configuration->UnlockForProcess();
    ok = ok && SUCCEEDED(hr);

    mediaType->Release();
    realtime->Release();
    configuration->Release();
    instance->Release();
    FreeLibrary(module);
    CoUninitialize();

    if (!ok) return fail(L"APO verification failed");
    wprintf(L"OK: passthrough and shared-memory injection verified\n");
    return 0;
}
