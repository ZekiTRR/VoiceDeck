#include "apo/ApoDiagnostics.hpp"
#include "apo/ApoGuids.h"
#include "apo/VoicedeckApo.hpp"

#include <windows.h>
#include <objbase.h>

#include <atomic>
#include <new>
#include <string>

namespace {

HINSTANCE g_module = nullptr;

// String form of CLSID_VoicedeckApo (ApoGuids.h).
constexpr wchar_t kClsidKey[] = L"CLSID\\{28A46BDF-3981-4E38-A381-D525866304B0}";
// The audio engine additionally requires APO metadata here; a CLSID that only
// exists under HKCR\CLSID is never incorporated into the audio graph.
constexpr wchar_t kApoMetadataKey[] =
    L"AudioEngine\\AudioProcessingObjects\\{28A46BDF-3981-4E38-A381-D525866304B0}";
constexpr wchar_t kFriendlyName[] = L"VoiceDeck sAPO";
constexpr wchar_t kThreadingModel[] = L"Both";
// IID_IAudioProcessingObject; the engine checks that the APO exposes it.
constexpr wchar_t kApoInterface0[] = L"{FD7F2B29-24D0-4B5C-B177-592C39F9CA10}";
// Must match the flags this class reports from CRegAPOProperties in
// VoicedeckApo.cpp: the audio engine rejects the APO when the object and the
// registry metadata disagree. APO_FLAG_DEFAULT = SAMPLESPERFRAME(0x2) |
// FRAMESPERSECOND(0x4) | BITSPERSAMPLE(0x8), exactly as SYSVAD registers it.
constexpr DWORD kApoFlags = 0x2 | 0x4 | 0x8;

HRESULT setRegString(HKEY key, LPCWSTR name, LPCWSTR value) {
    return HRESULT_FROM_WIN32(RegSetValueExW(
        key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value),
        DWORD((wcslen(value) + 1) * sizeof(wchar_t))));
}

HRESULT setRegDword(HKEY key, LPCWSTR name, DWORD value) {
    return HRESULT_FROM_WIN32(RegSetValueExW(
        key, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof(value)));
}

HRESULT createKey(HKEY root, LPCWSTR path, HKEY& key) {
    const LONG error = RegCreateKeyExW(root, path, 0, nullptr, REG_OPTION_NON_VOLATILE,
                                       KEY_WRITE, nullptr, &key, nullptr);
    return error == ERROR_SUCCESS ? S_OK : HRESULT_FROM_WIN32(error);
}

// Metadata the audio engine uses to validate and enumerate the APO.
HRESULT registerApoMetadata() {
    HKEY key = nullptr;
    HRESULT hr = createKey(HKEY_CLASSES_ROOT, kApoMetadataKey, key);
    if (FAILED(hr)) return hr;

    hr = setRegString(key, L"FriendlyName", kFriendlyName);
    if (SUCCEEDED(hr)) hr = setRegString(key, L"Copyright", L"Copyright (c) VoiceDeck");
    if (SUCCEEDED(hr)) hr = setRegDword(key, L"MajorVersion", 1);
    if (SUCCEEDED(hr)) hr = setRegDword(key, L"MinorVersion", 0);
    if (SUCCEEDED(hr)) hr = setRegDword(key, L"Flags", kApoFlags);
    if (SUCCEEDED(hr)) hr = setRegDword(key, L"MinInputConnections", 1);
    if (SUCCEEDED(hr)) hr = setRegDword(key, L"MaxInputConnections", 1);
    if (SUCCEEDED(hr)) hr = setRegDword(key, L"MinOutputConnections", 1);
    if (SUCCEEDED(hr)) hr = setRegDword(key, L"MaxOutputConnections", 1);
    if (SUCCEEDED(hr)) hr = setRegDword(key, L"MaxInstances", 0xFFFFFFFF);
    if (SUCCEEDED(hr)) hr = setRegDword(key, L"NumAPOInterfaces", 1);
    if (SUCCEEDED(hr)) hr = setRegString(key, L"APOInterface0", kApoInterface0);

    RegCloseKey(key);
    return hr;
}

class ApoClassFactory final : public IClassFactory {
public:
    ApoClassFactory() = default;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IClassFactory)) {
            *ppv = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return refs_.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG refs = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (!refs) delete this;
        return refs;
    }

    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* outer, REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (outer) return CLASS_E_NOAGGREGATION;

        HRESULT hr = S_OK;
        auto* apo = new (std::nothrow) VoicedeckApo(&hr);
        if (!apo) return E_OUTOFMEMORY;
        if (SUCCEEDED(hr)) hr = apo->QueryInterface(riid, ppv);
        apo->Release();
        return hr;
    }

    HRESULT STDMETHODCALLTYPE LockServer(BOOL) override { return S_OK; }

private:
    std::atomic<ULONG> refs_{1};
};

} // namespace

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = instance;
        DisableThreadLibraryCalls(instance);
        // Only a non-real-time one-off: proves whether audiodg loaded the DLL
        // at all, which is the first thing to check when injection is silent.
        vd::apo::diag::logLine(L"DllMain attach (module %p)", static_cast<void*>(instance));
    }
    return TRUE;
}

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (rclsid != CLSID_VoicedeckApo) {
        vd::apo::diag::logLine(L"DllGetClassObject: foreign CLSID requested");
        return CLASS_E_CLASSNOTAVAILABLE;
    }
    vd::apo::diag::logLine(L"DllGetClassObject: creating class factory");

    auto* factory = new (std::nothrow) ApoClassFactory();
    if (!factory) return E_OUTOFMEMORY;
    const HRESULT hr = factory->QueryInterface(riid, ppv);
    factory->Release();
    return hr;
}

STDAPI DllCanUnloadNow() {
    // audiodg keeps the DLL loaded for the lifetime of the audio graph.
    return S_FALSE;
}

STDAPI DllRegisterServer() {
    wchar_t modulePath[MAX_PATH]{};
    if (!GetModuleFileNameW(g_module, modulePath, MAX_PATH))
        return HRESULT_FROM_WIN32(GetLastError());

    HKEY clsidKey = nullptr;
    LONG error = RegCreateKeyExW(HKEY_CLASSES_ROOT, kClsidKey, 0, nullptr,
                                 REG_OPTION_NON_VOLATILE, KEY_WRITE, nullptr,
                                 &clsidKey, nullptr);
    if (error != ERROR_SUCCESS) return HRESULT_FROM_WIN32(error);
    HRESULT hr = setRegString(clsidKey, nullptr, kFriendlyName);
    RegCloseKey(clsidKey);
    if (FAILED(hr)) return hr;

    const std::wstring inprocKey = std::wstring(kClsidKey) + L"\\InprocServer32";
    HKEY inprocKeyHandle = nullptr;
    error = RegCreateKeyExW(HKEY_CLASSES_ROOT, inprocKey.c_str(), 0, nullptr,
                            REG_OPTION_NON_VOLATILE, KEY_WRITE, nullptr,
                            &inprocKeyHandle, nullptr);
    if (error != ERROR_SUCCESS) return HRESULT_FROM_WIN32(error);

    hr = setRegString(inprocKeyHandle, nullptr, modulePath);
    if (SUCCEEDED(hr)) hr = setRegString(inprocKeyHandle, L"ThreadingModel", kThreadingModel);
    RegCloseKey(inprocKeyHandle);
    if (FAILED(hr)) return hr;

    hr = registerApoMetadata();
    vd::apo::diag::logLine(L"DllRegisterServer: metadata 0x%08X", UINT32(hr));
    return hr;
}

STDAPI DllUnregisterServer() {
    const LONG metadata = RegDeleteTreeW(HKEY_CLASSES_ROOT, kApoMetadataKey);
    const LONG clsid = RegDeleteTreeW(HKEY_CLASSES_ROOT, kClsidKey);
    const bool ok = (metadata == ERROR_SUCCESS || metadata == ERROR_FILE_NOT_FOUND) &&
                    (clsid == ERROR_SUCCESS || clsid == ERROR_FILE_NOT_FOUND);
    return ok ? S_OK : HRESULT_FROM_WIN32(clsid != ERROR_SUCCESS ? clsid : metadata);
}
