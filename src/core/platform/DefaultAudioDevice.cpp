#include "core/platform/DefaultAudioDevice.hpp"

#include <windows.h>
#include <mmsystem.h>    // WAVEFORMATEX
#include <mmdeviceapi.h> // must precede the PKEY header (DEFINE_PROPERTYKEY)
#include <functiondiscoverykeys_devpkey.h>
#include <objbase.h>

#include <cstring>
#include <vector>

namespace vd::audio {
namespace {

// IPolicyConfig is not in any public header; the vtable layout below matches
// Windows 7 .. Windows 11 and is what Equalizer APO / soundboard tools use.
// Only SetDefaultEndpoint is called.
struct IPolicyConfig : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, WAVEFORMATEX*,
                                                      WAVEFORMATEX*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, PINT64,
                                                          PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, const PROPERTYKEY&,
                                                       PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, const PROPERTYKEY&,
                                                       PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR, ERole) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
};

constexpr CLSID kPolicyConfigClient = {
    0x870af99c, 0x171d, 0x4f9e, {0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9}};
constexpr IID kPolicyConfigIid = {
    0xf8679f50, 0x850a, 0x41cf, {0x9c, 0x72, 0x43, 0x0f, 0x29, 0x02, 0x90, 0xc8}};

class ComScope {
public:
    ComScope() : hr_(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {}
    ~ComScope() {
        if (hr_ == S_OK || hr_ == S_FALSE) CoUninitialize();
    }
    ComScope(const ComScope&) = delete;
    ComScope& operator=(const ComScope&) = delete;

private:
    HRESULT hr_;
};

IPolicyConfig* policyConfig() {
    IPolicyConfig* config = nullptr;
    if (FAILED(CoCreateInstance(kPolicyConfigClient, nullptr, CLSCTX_ALL, kPolicyConfigIid,
                                reinterpret_cast<void**>(&config)))) {
        return nullptr;
    }
    return config;
}

bool setDefault(IPolicyConfig* config, const std::wstring& id, ERole role) {
    return config && SUCCEEDED(config->SetDefaultEndpoint(id.c_str(), role));
}

std::string toUtf8(const std::wstring& text) {
    if (text.empty()) return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()),
                                       nullptr, 0, nullptr, nullptr);
    std::string out(std::size_t(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), out.data(), len,
                        nullptr, nullptr);
    return out;
}

std::wstring toUtf16(const std::string& text) {
    if (text.empty()) return {};
    const int len = MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()),
                                       nullptr, 0);
    std::wstring out(std::size_t(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), out.data(), len);
    return out;
}

std::string defaultId(IMMDeviceEnumerator* enumerator, ERole role) {
    IMMDevice* device = nullptr;
    if (FAILED(enumerator->GetDefaultAudioEndpoint(eCapture, role, &device))) return {};
    LPWSTR id = nullptr;
    std::string result;
    if (SUCCEEDED(device->GetId(&id)) && id) {
        result = toUtf8(id);
        CoTaskMemFree(id);
    }
    device->Release();
    return result;
}

} // namespace

std::string captureEndpointIdByName(const std::string& friendlyName) {
    if (friendlyName.empty()) return {};
    ComScope com;

    IMMDeviceEnumerator* enumerator = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(&enumerator)))) {
        return {};
    }

    const std::wstring wanted = toUtf16(friendlyName);
    std::string result;

    IMMDeviceCollection* collection = nullptr;
    if (SUCCEEDED(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &collection))) {
        UINT count = 0;
        collection->GetCount(&count);
        for (UINT i = 0; i < count && result.empty(); ++i) {
            IMMDevice* device = nullptr;
            if (FAILED(collection->Item(i, &device))) continue;

            IPropertyStore* store = nullptr;
            if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &store))) {
                PROPVARIANT name{};
                PropVariantInit(&name);
                if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &name)) &&
                    name.vt == VT_LPWSTR && name.pwszVal && wanted == name.pwszVal) {
                    LPWSTR id = nullptr;
                    if (SUCCEEDED(device->GetId(&id)) && id) {
                        result = toUtf8(id);
                        CoTaskMemFree(id);
                    }
                }
                PropVariantClear(&name);
                store->Release();
            }
            device->Release();
        }
        collection->Release();
    }
    enumerator->Release();
    return result;
}

DefaultEndpoints currentDefaults() {
    DefaultEndpoints defaults;
    ComScope com;

    IMMDeviceEnumerator* enumerator = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(&enumerator)))) {
        return defaults;
    }
    defaults.capture = defaultId(enumerator, eConsole);
    defaults.communications = defaultId(enumerator, eCommunications);
    defaults.valid = !defaults.capture.empty();
    enumerator->Release();
    return defaults;
}

bool setDefaultCapture(const std::string& captureEndpointId) {
    if (captureEndpointId.empty()) return false;
    ComScope com;

    IPolicyConfig* config = policyConfig();
    if (!config) return false;

    const std::wstring id = toUtf16(captureEndpointId);
    const bool ok = setDefault(config, id, eConsole) &&
                    setDefault(config, id, eMultimedia) &&
                    setDefault(config, id, eCommunications);
    config->Release();
    return ok;
}

bool restoreDefaults(const DefaultEndpoints& saved) {
    if (!saved.valid) return false;
    ComScope com;

    IPolicyConfig* config = policyConfig();
    if (!config) return false;

    bool ok = setDefault(config, toUtf16(saved.capture), eConsole);
    ok = setDefault(config, toUtf16(saved.capture), eMultimedia) && ok;
    if (!saved.communications.empty()) {
        ok = setDefault(config, toUtf16(saved.communications), eCommunications) && ok;
    }
    config->Release();
    return ok;
}

} // namespace vd::audio
