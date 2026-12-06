// Shared-mode WASAPI capture probe.
//
// Opens the default capture endpoint exactly the way Discord/OBS do (shared
// mode, no RAW flag) and prints the input level. Used to verify that the sAPO
// is in the capture graph and that injection reaches the client:
//   wasapi_probe 15        (then run apo_tone.exe 8 440 in parallel)
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <objbase.h>

#include <functiondiscoverykeys_devpkey.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

namespace {

void printError(const char* what, HRESULT hr) {
    wchar_t* text = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                       FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, DWORD(hr), 0, reinterpret_cast<wchar_t*>(&text), 0, nullptr);
    std::printf("%s failed: 0x%08lX %ls\n", what, static_cast<unsigned long>(hr),
                text ? text : L"");
    LocalFree(text);
}

} // namespace

int main(int argc, char** argv) {
    const double seconds = argc > 1 ? std::atof(argv[1]) : 10.0;

    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    IMMDeviceEnumerator* enumerator = nullptr;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                  IID_PPV_ARGS(&enumerator));
    if (FAILED(hr)) {
        printError("CoCreateInstance(MMDeviceEnumerator)", hr);
        return 1;
    }

    // --render performs the same probe on the default playback endpoint: that
    // path never touches the sAPO, so it isolates a broken APO from a broken
    // audio stack.
    const bool renderMode = (argc > 1 && std::strcmp(argv[1], "--render") == 0);

    IMMDevice* device = nullptr;
    if (renderMode) {
        hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
        if (FAILED(hr)) {
            printError("GetDefaultAudioEndpoint(render)", hr);
            return 1;
        }
    } else if (argc > 2) {
        // Pick a capture endpoint whose friendly name contains argv[2].
        const int len = MultiByteToWideChar(CP_UTF8, 0, argv[2], -1, nullptr, 0);
        std::wstring needle(size_t(len), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, argv[2], -1, needle.data(), len);

        IMMDeviceCollection* collection = nullptr;
        if (SUCCEEDED(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE,
                                                     &collection))) {
            UINT count = 0;
            collection->GetCount(&count);
            for (UINT i = 0; i < count && !device; ++i) {
                IMMDevice* candidate = nullptr;
                if (FAILED(collection->Item(i, &candidate))) continue;
                IPropertyStore* store = nullptr;
                if (SUCCEEDED(candidate->OpenPropertyStore(STGM_READ, &store))) {
                    PROPVARIANT name{};
                    PropVariantInit(&name);
                    if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &name)) &&
                        name.vt == VT_LPWSTR && name.pwszVal &&
                        std::wcsstr(name.pwszVal, needle.c_str())) {
                        device = candidate;
                        candidate = nullptr;
                        std::printf("device: %ls\n", name.pwszVal);
                    }
                    PropVariantClear(&name);
                    store->Release();
                }
                if (candidate) candidate->Release();
            }
            collection->Release();
        }
    }
    if (!device && !renderMode) {
        hr = enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, &device);
    }
    if (!device) {
        printError("GetDefaultAudioEndpoint", hr);
        return 1;
    }

    IAudioClient* client = nullptr;
    hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                          reinterpret_cast<void**>(&client));
    if (FAILED(hr)) {
        printError("Activate(IAudioClient)", hr);
        return 1;
    }

    WAVEFORMATEX* format = nullptr;
    hr = client->GetMixFormat(&format);
    if (FAILED(hr)) {
        printError("GetMixFormat", hr);
        return 1;
    }
    std::printf("mix format: %u Hz, %u ch, %u bits, tag %u\n", format->nSamplesPerSec,
                format->nChannels, format->wBitsPerSample, format->wFormatTag);

    // No AUDCLNT_STREAMOPTIONS_RAW: the sAPO chain stays in the graph.
    hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                            AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 2000000, 0, format,
                            nullptr);
    if (FAILED(hr)) {
        printError("Initialize", hr);
        return 1;
    }

    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    client->SetEventHandle(event);

    UINT32 bufferFrames = 0;
    client->GetBufferSize(&bufferFrames);
    std::printf("buffer: %u frames (%.1f ms)\n", bufferFrames,
                1000.0 * bufferFrames / format->nSamplesPerSec);

    IAudioCaptureClient* capture = nullptr;
    hr = client->GetService(IID_PPV_ARGS(&capture));
    if (FAILED(hr)) {
        printError("GetService(IAudioCaptureClient)", hr);
        return 1;
    }

    hr = client->Start();
    if (FAILED(hr)) {
        printError("Start", hr);
        return 1;
    }

    const ULONGLONG end = GetTickCount64() + ULONGLONG(seconds * 1000.0);
    double peakRms = 0.0;
    while (GetTickCount64() < end) {
        if (WaitForSingleObject(event, 1000) != WAIT_OBJECT_0) continue;

        BYTE* data = nullptr;
        UINT32 frames = 0;
        DWORD flags = 0;
        if (FAILED(capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) break;
        if (frames && data) {
            const auto* samples = reinterpret_cast<const float*>(data);
            double sum = 0.0;
            const std::size_t count = std::size_t(frames) * format->nChannels;
            for (std::size_t i = 0; i < count; ++i) sum += double(samples[i]) * double(samples[i]);
            const double rms = std::sqrt(sum / double(count));
            if (rms > peakRms) peakRms = rms;
        }
        capture->ReleaseBuffer(frames);

        static ULONGLONG lastPrint = 0;
        const ULONGLONG now = GetTickCount64();
        if (now - lastPrint >= 400) {
            lastPrint = now;
            const double db = peakRms > 1e-7 ? 20.0 * std::log10(peakRms) : -140.0;
            std::printf("peak rms %.6f (%6.1f dBFS)\n", peakRms, db);
            peakRms = 0.0;
        }
    }

    client->Stop();
    capture->Release();
    client->Release();
    device->Release();
    enumerator->Release();
    CoTaskMemFree(format);
    CloseHandle(event);
    CoUninitialize();
    return 0;
}
