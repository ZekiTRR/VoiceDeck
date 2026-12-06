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
constexpr wchar_t kFriendlyName[] = L"VoiceDeck sAPO";
constexpr wchar_t kThreadingModel[] = L"Both";

HRESULT setRegString(HKEY key, LPCWSTR name, LPCWSTR value) {
    return HRESULT_FROM_WIN32(RegSetValueExW(
        key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value),
        DWORD((wcslen(value) + 1) * sizeof(wchar_t))));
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
    }
    return TRUE;
}

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (rclsid != CLSID_VoicedeckApo) return CLASS_E_CLASSNOTAVAILABLE;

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
    return hr;
}

STDAPI DllUnregisterServer() {
    const LONG error = RegDeleteTreeW(HKEY_CLASSES_ROOT, kClsidKey);
    return (error == ERROR_SUCCESS || error == ERROR_FILE_NOT_FOUND)
               ? S_OK
               : HRESULT_FROM_WIN32(error);
}
