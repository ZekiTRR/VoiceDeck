// Bring-up check for VoicedeckAPO.dll: load the DLL without registering it,
// call DllGetClassObject and create one APO instance. This validates the COM
// plumbing and the WDK base class before any endpoint registration is touched.
#include <windows.h>
#include <objbase.h>

#include <cstdio>

namespace {

constexpr wchar_t kApoClsid[] = L"{28A46BDF-3981-4E38-A381-D525866304B0}";

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) {
        wprintf(L"usage: apo_smoke <path to VoicedeckAPO.dll>\n");
        return 2;
    }

    const HRESULT comInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(comInit)) {
        wprintf(L"CoInitializeEx failed: 0x%08X\n", unsigned(comInit));
        return 3;
    }

    HMODULE module = LoadLibraryW(argv[1]);
    if (!module) {
        wprintf(L"LoadLibrary failed: %lu\n", GetLastError());
        CoUninitialize();
        return 4;
    }

    using GetClassObjectFn = HRESULT(STDAPICALLTYPE*)(REFCLSID, REFIID, void**);
    auto getClassObject = reinterpret_cast<GetClassObjectFn>(
        reinterpret_cast<void*>(GetProcAddress(module, "DllGetClassObject")));
    if (!getClassObject) {
        wprintf(L"DllGetClassObject not exported\n");
        FreeLibrary(module);
        CoUninitialize();
        return 5;
    }

    CLSID clsid{};
    HRESULT hr = CLSIDFromString(kApoClsid, &clsid);
    if (FAILED(hr)) {
        wprintf(L"CLSIDFromString failed: 0x%08X\n", unsigned(hr));
        FreeLibrary(module);
        CoUninitialize();
        return 6;
    }

    IClassFactory* factory = nullptr;
    hr = getClassObject(clsid, IID_IClassFactory, reinterpret_cast<void**>(&factory));
    if (FAILED(hr) || !factory) {
        wprintf(L"DllGetClassObject failed: 0x%08X\n", unsigned(hr));
        FreeLibrary(module);
        CoUninitialize();
        return 7;
    }

    IUnknown* instance = nullptr;
    hr = factory->CreateInstance(nullptr, IID_IUnknown, reinterpret_cast<void**>(&instance));
    factory->Release();
    if (FAILED(hr) || !instance) {
        wprintf(L"CreateInstance failed: 0x%08X\n", unsigned(hr));
        FreeLibrary(module);
        CoUninitialize();
        return 8;
    }

    instance->Release();
    FreeLibrary(module);
    CoUninitialize();
    wprintf(L"OK: APO COM object created\n");
    return 0;
}
