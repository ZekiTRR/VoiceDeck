#include "core/platform/ApoSelfTest.hpp"

#include "ipc/SharedSession.hpp"

#include <windows.h>
#include <mmdeviceapi.h> // must precede the PKEY headers (DEFINE_PROPERTYKEY)
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>
#include <objbase.h>

#include <cstring>

namespace vd::apo {
namespace {

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring out(std::size_t(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), out.data(), len);
    return out;
}

std::string hexError(HRESULT hr) {
    char text[32]{};
    std::snprintf(text, sizeof(text), "0x%08lX", static_cast<unsigned long>(hr));
    return text;
}

IMMDevice* findCaptureDevice(IMMDeviceEnumerator* enumerator, const std::wstring& name) {
    IMMDeviceCollection* collection = nullptr;
    if (FAILED(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &collection))) {
        return nullptr;
    }

    IMMDevice* match = nullptr;
    UINT count = 0;
    collection->GetCount(&count);
    for (UINT i = 0; i < count && !match; ++i) {
        IMMDevice* candidate = nullptr;
        if (FAILED(collection->Item(i, &candidate))) continue;

        bool hit = name.empty();
        if (!hit) {
            IPropertyStore* store = nullptr;
            if (SUCCEEDED(candidate->OpenPropertyStore(STGM_READ, &store))) {
                PROPVARIANT value{};
                PropVariantInit(&value);
                if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &value)) &&
                    value.vt == VT_LPWSTR && value.pwszVal) {
                    hit = name == value.pwszVal;
                }
                PropVariantClear(&value);
                store->Release();
            }
        }

        if (hit) match = candidate;
        else candidate->Release();
    }
    collection->Release();
    return match;
}

} // namespace

CaptureCheck checkCaptureWithApo(const std::string& deviceName, unsigned seconds) {
    CaptureCheck check;

    HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool uninit = (com == S_OK || com == S_FALSE);

    IMMDeviceEnumerator* enumerator = nullptr;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                  IID_PPV_ARGS(&enumerator));
    if (FAILED(hr)) {
        check.detail = "MMDeviceEnumerator: " + hexError(hr);
    } else {
        const std::wstring wanted = widen(deviceName);
        IMMDevice* device = findCaptureDevice(enumerator, wanted);
        if (!device && !wanted.empty()) {
            enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, &device);
        }

        if (!device) {
            check.detail = "capture endpoint not found";
        } else {
            IAudioClient* client = nullptr;
            hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                  reinterpret_cast<void**>(&client));
            if (FAILED(hr)) {
                check.detail = "Activate(IAudioClient): " + hexError(hr);
            } else {
                WAVEFORMATEX* format = nullptr;
                hr = client->GetMixFormat(&format);
                if (FAILED(hr)) {
                    check.detail = "GetMixFormat: " + hexError(hr);
                } else {
                    hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                            AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 2000000, 0,
                                            format, nullptr);
                    if (FAILED(hr)) {
                        // This is exactly the failure that makes the whole
                        // endpoint unusable after a bad APO registration.
                        check.detail = "Initialize: " + hexError(hr);
                    } else {
                        check.captureOpened = true;
                    }
                    CoTaskMemFree(format);
                }
                client->Release();
            }
            device->Release();
        }
        enumerator->Release();
    }

    if (!check.captureOpened) {
        if (uninit) CoUninitialize();
        return check;
    }

    // Capture briefly while reading the APO counters from the shared session.
    IMMDeviceEnumerator* enumerator2 = nullptr;
    IMMDevice* device2 = nullptr;
    IAudioClient* client2 = nullptr;
    IAudioCaptureClient* capture = nullptr;
    HANDLE event = nullptr;
    WAVEFORMATEX* format2 = nullptr;

    hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                          IID_PPV_ARGS(&enumerator2));
    if (SUCCEEDED(hr)) {
        const std::wstring wanted = widen(deviceName);
        device2 = findCaptureDevice(enumerator2, wanted);
        if (!device2 && !wanted.empty()) {
            enumerator2->GetDefaultAudioEndpoint(eCapture, eConsole, &device2);
        }
    }

    if (device2 &&
        SUCCEEDED(device2->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                    reinterpret_cast<void**>(&client2))) &&
        SUCCEEDED(client2->GetMixFormat(&format2)) &&
        SUCCEEDED(client2->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                      AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 2000000, 0,
                                      format2, nullptr))) {
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (event && SUCCEEDED(client2->SetEventHandle(event)) &&
            SUCCEEDED(client2->GetService(IID_PPV_ARGS(&capture))) &&
            SUCCEEDED(client2->Start())) {
            const ULONGLONG end = GetTickCount64() + ULONGLONG(seconds) * 1000;
            while (GetTickCount64() < end) {
                if (WaitForSingleObject(event, 500) != WAIT_OBJECT_0) continue;
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                if (FAILED(capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) {
                    break;
                }
                check.frames += frames;
                capture->ReleaseBuffer(frames);
            }
            client2->Stop();
        }
        if (capture) capture->Release();
        if (client2) client2->Release();
        if (event) CloseHandle(event);
        CoTaskMemFree(format2);
    }
    if (device2) device2->Release();
    if (enumerator2) enumerator2->Release();

    // The session exists only while the APO is locked into a capture graph.
    vd::ipc::SharedSession session;
    std::wstring error;
    if (session.open(vd::ipc::SessionNames{}, error)) {
        check.apoFrames = unsigned(session.control().apoFrames.load());
        check.apoProcessedAudio = check.apoFrames > 0;
    }

    if (check.detail.empty()) check.detail = "capture ok";
    if (uninit) CoUninitialize();
    return check;
}

} // namespace vd::apo
