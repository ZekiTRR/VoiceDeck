#include "core/platform/ApoInstaller.hpp"

#include "core/platform/ApoSelfTest.hpp"
#include "core/platform/Elevation.hpp"
#include "core/settings/Settings.hpp"
#include "ipc/SharedRing.hpp"
#include "ipc/SharedSession.hpp"

#include "nlohmann/json.hpp"

#include <windows.h>
#include <mmdeviceapi.h>             // defines DEFINE_PROPERTYKEY
#include <functiondiscoverykeys_devpkey.h>
#include <objbase.h>
#include <sddl.h>

#include <algorithm>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

namespace vd::apo {
namespace {

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// Registry constants (see docs/apo/PLAN.md)
// ---------------------------------------------------------------------------

constexpr wchar_t kCaptureKeyBase[] =
    L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\MMDevices\\Audio\\Capture\\";
constexpr wchar_t kAudioKey[] =
    L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Audio";
constexpr wchar_t kDisableProtectedAudioDG[] = L"DisableProtectedAudioDG";

// PKEY_AudioEndpoint_Disable_SysFx: 1 disables every sAPO on the endpoint.
// Windows sets it to 1 by itself after 10 APO failures, so install resets it
// and uninstall restores the original value.
constexpr wchar_t kDisableSysFxValue[] = L"{1da5d803-d492-4edd-8c23-e0c0ffee7f0e},5";

// Capture endpoints are processed with stream effects: the Windows Audio
// Engine instantiates SFX for every capture stream (this is the slot Equalizer
// APO uses for microphones). MFX is render-side in practice, so SFX is the
// primary slot; MFX is written as a fallback for unusual drivers.
constexpr wchar_t kSfxValue[] = L"{d04e05a6-594b-4fb6-a80d-01af5eed7d1d},5";
constexpr wchar_t kSfxProcessingModesValue[] =
    L"{d3993a3f-99c2-4402-b5ec-a92a0367664b},5";
// PKEY_ItemNameDisplay: the name the Windows audio settings show for the
// effect chain. Equalizer APO writes it; some Windows 11 builds expect it.
constexpr wchar_t kFxTitleValue[] = L"{b725f130-47ef-101a-a5f1-02608c9eebac},10";
constexpr wchar_t kFxTitle[] = L"VoiceDeck sAPO";

constexpr wchar_t kMfxValue[] = L"{d04e05a6-594b-4fb6-a80d-01af5eed7d1d},6";

// PKEY_MFX_ProcessingModes_Supported_For_Streaming. Without it the engine
// treats the MFX as discovery-only and never instantiates it for streaming.
constexpr wchar_t kMfxProcessingModesValue[] =
    L"{d3993a3f-99c2-4402-b5ec-a92a0367664b},6";
constexpr wchar_t kModeDefault[] = L"{C18E2F7E-933D-4965-B7D1-1EEF228D2AF3}";
constexpr wchar_t kModeCommunications[] = L"{98951333-B9CD-48B1-A0A3-FF40682D73F7}";

constexpr wchar_t kOurClsid[] = L"{28A46BDF-3981-4E38-A381-D525866304B0}";
constexpr wchar_t kClsidKey[] = L"CLSID\\{28A46BDF-3981-4E38-A381-D525866304B0}";
constexpr wchar_t kApoMetadataKey[] =
    L"AudioEngine\\AudioProcessingObjects\\{28A46BDF-3981-4E38-A381-D525866304B0}";

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring out(std::size_t(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), out.data(), len);
    return out;
}

std::string narrow(const std::wstring& s) {
    if (s.empty()) return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()),
                                       nullptr, 0, nullptr, nullptr);
    std::string out(std::size_t(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), out.data(), len,
                        nullptr, nullptr);
    return out;
}

bool iequals(const std::wstring& a, const std::wstring& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::towlower(a[i]) != std::towlower(b[i])) return false;
    }
    return true;
}

fs::path exeDir() {
    wchar_t path[MAX_PATH]{};
    if (!GetModuleFileNameW(nullptr, path, MAX_PATH)) return fs::current_path();
    return fs::path(path).parent_path();
}

fs::path apoDataDir() {
    return Settings::appDataDir() / "apo";
}

fs::path manifestPath(const std::wstring& captureGuid) {
    return apoDataDir() / (L"backup-" + captureGuid + L".json");
}

fs::path audioBackupPath() {
    return apoDataDir() / "audio-backup.json";
}

std::vector<fs::path> listManifests() {
    std::vector<fs::path> out;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(apoDataDir(), ec)) {
        const std::wstring name = entry.path().filename().wstring();
        if (name.rfind(L"backup-", 0) == 0 && entry.path().extension() == L".json") {
            out.push_back(entry.path());
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

// ---------------------------------------------------------------------------
// COM: capture endpoint discovery
// ---------------------------------------------------------------------------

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

struct Endpoint {
    bool found = false;
    std::wstring id;
    std::wstring name;
    std::wstring guid; // registry key name: {endpoint-guid}
    std::vector<std::wstring> available;
};

std::wstring guidFromEndpointId(const std::wstring& id) {
    const std::size_t pos = id.rfind(L'{');
    return pos == std::wstring::npos ? std::wstring() : id.substr(pos);
}

bool readDeviceName(IMMDevice* device, std::wstring& name) {
    IPropertyStore* store = nullptr;
    if (FAILED(device->OpenPropertyStore(STGM_READ, &store))) return false;

    PROPVARIANT pv{};
    bool ok = false;
    if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &pv))) {
        if (pv.vt == VT_LPWSTR && pv.pwszVal) {
            name = pv.pwszVal;
            ok = true;
        }
        CoTaskMemFree(pv.pwszVal);
    }
    store->Release();
    return ok;
}

void describeDevice(IMMDevice* device, Endpoint& endpoint) {
    std::wstring name;
    if (readDeviceName(device, name)) endpoint.name = name;

    LPWSTR id = nullptr;
    if (SUCCEEDED(device->GetId(&id)) && id) {
        endpoint.id = id;
        endpoint.guid = guidFromEndpointId(id);
        CoTaskMemFree(id);
    }
}

// Every active capture endpoint, with the user's chosen device first. The APO
// is installed on all of them so switching microphones keeps working without
// another elevated install.
std::vector<Endpoint> collectEndpoints(const std::string& captureDevice) {
    std::vector<Endpoint> result;
    ComScope com;

    IMMDeviceEnumerator* enumerator = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(&enumerator)))) {
        return result;
    }

    const std::wstring wanted = widen(captureDevice);
    IMMDeviceCollection* collection = nullptr;
    if (SUCCEEDED(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &collection))) {
        UINT count = 0;
        collection->GetCount(&count);
        for (UINT i = 0; i < count; ++i) {
            IMMDevice* device = nullptr;
            if (FAILED(collection->Item(i, &device))) continue;
            Endpoint candidate;
            describeDevice(device, candidate);
            device->Release();
            if (candidate.guid.empty()) continue;
            if (!wanted.empty() && iequals(candidate.name, wanted)) result.insert(result.begin(), candidate);
            else result.push_back(std::move(candidate));
        }
        collection->Release();
    }
    enumerator->Release();
    return result;
}

Endpoint findEndpoint(const std::string& captureDevice) {
    Endpoint result;
    ComScope com;

    IMMDeviceEnumerator* enumerator = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(&enumerator)))) {
        return result;
    }

    const std::wstring wanted = widen(captureDevice);

    if (wanted.empty()) {
        IMMDevice* device = nullptr;
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, &device))) {
            describeDevice(device, result);
            result.found = !result.guid.empty();
            device->Release();
        }
        enumerator->Release();
        return result;
    }

    IMMDeviceCollection* collection = nullptr;
    if (SUCCEEDED(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &collection))) {
        UINT count = 0;
        collection->GetCount(&count);
        for (UINT i = 0; i < count; ++i) {
            IMMDevice* device = nullptr;
            if (FAILED(collection->Item(i, &device))) continue;

            Endpoint candidate;
            describeDevice(device, candidate);
            if (!candidate.name.empty()) result.available.push_back(candidate.name);

            if (!result.found && iequals(candidate.name, wanted)) {
                result.found = true;
                result.id = candidate.id;
                result.name = candidate.name;
                result.guid = candidate.guid;
            }
            device->Release();
        }
        collection->Release();
    }
    enumerator->Release();
    return result;
}

// ---------------------------------------------------------------------------
// Registry values
// ---------------------------------------------------------------------------

struct RegValue {
    bool present = false;
    DWORD type = 0;
    std::wstring stringValue;
    DWORD dwordValue = 0;
    std::vector<BYTE> raw; // full payload for types we do not decode (REG_MULTI_SZ)
};

std::wstring fxKey(const std::wstring& captureGuid) {
    return std::wstring(kCaptureKeyBase) + captureGuid + L"\\FxProperties";
}

// Enables the endpoint's audio enhancements: the engine skips every sAPO when
// this property (in FxProperties) is non-zero. Equalizer APO deletes it.
constexpr wchar_t kDisableSysFxName[] = L"{1da5d803-d492-4edd-8c23-e0c0ffee7f0e},5";

// Every FxProperties value this installer may touch, in backup order.
const wchar_t* const kFxSlots[] = {
    L"{d04e05a6-594b-4fb6-a80d-01af5eed7d1d},5",  // SFX CLSID
    L"{d3993a3f-99c2-4402-b5ec-a92a0367664b},5",  // SFX processing modes
    L"{d04e05a6-594b-4fb6-a80d-01af5eed7d1d},6",  // MFX CLSID
    L"{d3993a3f-99c2-4402-b5ec-a92a0367664b},6",  // MFX processing modes
    L"{b725f130-47ef-101a-a5f1-02608c9eebac},10", // effect display name
    kDisableSysFxName,                            // enable enhancements
};

std::wstring endpointPropertiesKey(const std::wstring& captureGuid) {
    return std::wstring(kCaptureKeyBase) + captureGuid + L"\\Properties";
}

RegValue readValue(HKEY root, const std::wstring& subkey, const std::wstring& name) {
    RegValue value;
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, subkey.c_str(), 0, KEY_READ, &key) != ERROR_SUCCESS) {
        return value;
    }

    DWORD type = 0;
    DWORD bytes = 0;
    if (RegQueryValueExW(key, name.c_str(), nullptr, &type, nullptr, &bytes) ==
        ERROR_SUCCESS) {
        std::vector<BYTE> data(bytes);
        if (RegQueryValueExW(key, name.c_str(), nullptr, &type, data.data(), &bytes) ==
            ERROR_SUCCESS) {
            value.present = true;
            value.type = type;
            value.raw = data;
            if (type == REG_SZ && bytes >= sizeof(wchar_t)) {
                const auto* text = reinterpret_cast<const wchar_t*>(data.data());
                std::size_t length = bytes / sizeof(wchar_t);
                if (length && text[length - 1] == L'\0') --length;
                value.stringValue.assign(text, length);
            } else if (type == REG_DWORD && bytes == sizeof(DWORD)) {
                value.dwordValue = *reinterpret_cast<const DWORD*>(data.data());
            }
        }
    }
    RegCloseKey(key);
    return value;
}

bool deleteValue(HKEY root, const std::wstring& subkey, const std::wstring& name) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, subkey.c_str(), 0, KEY_SET_VALUE, &key) != ERROR_SUCCESS) {
        return false;
    }
    const LONG error = RegDeleteValueW(key, name.c_str());
    RegCloseKey(key);
    return error == ERROR_SUCCESS || error == ERROR_FILE_NOT_FOUND;
}

bool restoreValue(HKEY root, const std::wstring& subkey, const std::wstring& name,
                  const RegValue& value) {
    if (!value.present) return deleteValue(root, subkey, name);

    HKEY key = nullptr;
    if (RegCreateKeyExW(root, subkey.c_str(), 0, nullptr, REG_OPTION_NON_VOLATILE,
                       KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return false;
    }

    LONG error = ERROR_INVALID_DATA;
    if (value.type == REG_SZ) {
        const DWORD bytes = DWORD((value.stringValue.size() + 1) * sizeof(wchar_t));
        error = RegSetValueExW(key, name.c_str(), 0, REG_SZ,
                               reinterpret_cast<const BYTE*>(value.stringValue.c_str()),
                               bytes);
    } else if (value.type == REG_DWORD) {
        error = RegSetValueExW(key, name.c_str(), 0, REG_DWORD,
                               reinterpret_cast<const BYTE*>(&value.dwordValue),
                               sizeof(DWORD));
    } else if (!value.raw.empty()) {
        error = RegSetValueExW(key, name.c_str(), 0, value.type, value.raw.data(),
                               DWORD(value.raw.size()));
    }
    RegCloseKey(key);
    return error == ERROR_SUCCESS;
}

bool writeString(HKEY root, const std::wstring& subkey, const std::wstring& name,
                 const std::wstring& text) {
    RegValue value;
    value.present = true;
    value.type = REG_SZ;
    value.stringValue = text;
    return restoreValue(root, subkey, name, value);
}

bool writeDword(HKEY root, const std::wstring& subkey, const std::wstring& name,
                DWORD data) {
    RegValue value;
    value.present = true;
    value.type = REG_DWORD;
    value.dwordValue = data;
    return restoreValue(root, subkey, name, value);
}

bool writeMultiString(HKEY root, const std::wstring& subkey, const std::wstring& name,
                      const std::vector<std::wstring>& strings) {
    std::vector<wchar_t> payload;
    for (const std::wstring& text : strings) {
        payload.insert(payload.end(), text.begin(), text.end());
        payload.push_back(L'\0');
    }
    payload.push_back(L'\0');

    RegValue value;
    value.present = true;
    value.type = REG_MULTI_SZ;
    value.raw.resize(payload.size() * sizeof(wchar_t));
    std::memcpy(value.raw.data(), payload.data(), value.raw.size());
    return restoreValue(root, subkey, name, value);
}

// ---------------------------------------------------------------------------
// JSON persistence
// ---------------------------------------------------------------------------

std::string hexEncode(const std::vector<BYTE>& data) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out(data.size() * 2, '0');
    for (std::size_t i = 0; i < data.size(); ++i) {
        out[i * 2] = digits[data[i] >> 4];
        out[i * 2 + 1] = digits[data[i] & 0x0F];
    }
    return out;
}

std::vector<BYTE> hexDecode(const std::string& text) {
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::vector<BYTE> out;
    if (text.size() & 1) return out;
    out.reserve(text.size() / 2);
    for (std::size_t i = 0; i + 1 < text.size(); i += 2) {
        const int high = nibble(text[i]);
        const int low = nibble(text[i + 1]);
        if (high < 0 || low < 0) return {};
        out.push_back(BYTE(high << 4 | low));
    }
    return out;
}

nlohmann::json toJson(const RegValue& value) {
    nlohmann::json j;
    j["present"] = value.present;
    if (value.present) {
        j["type"] = value.type;
        if (value.type == REG_SZ) j["string"] = narrow(value.stringValue);
        else if (value.type == REG_DWORD) j["dword"] = value.dwordValue;
        else j["raw"] = hexEncode(value.raw);
    }
    return j;
}

RegValue fromJson(const nlohmann::json& j) {
    RegValue value;
    value.present = j.value("present", false);
    if (value.present) {
        value.type = j.value("type", 0u);
        if (value.type == REG_SZ) value.stringValue = widen(j.value("string", ""));
        else if (value.type == REG_DWORD) value.dwordValue = j.value("dword", 0u);
        if (j.contains("raw")) value.raw = hexDecode(j.value("raw", ""));
    }
    return value;
}

bool readJson(const fs::path& file, nlohmann::json& out) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return false;
    try {
        in >> out;
    } catch (...) {
        return false;
    }
    return true;
}

bool writeJson(const fs::path& file, const nlohmann::json& j) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);

    const fs::path temporary = file.wstring() + L".tmp";
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out << j.dump(2);
        if (!out.good()) return false;
    }
    fs::remove(file, ec);
    fs::rename(temporary, file, ec);
    return !ec;
}

// ---------------------------------------------------------------------------
// COM registration and audio service
// ---------------------------------------------------------------------------

HRESULT callDllServer(const fs::path& dll, const char* exportName) {
    HMODULE module = LoadLibraryW(dll.c_str());
    if (!module) return HRESULT_FROM_WIN32(GetLastError());

    using ServerFn = HRESULT(STDAPICALLTYPE*)();
    auto fn = reinterpret_cast<ServerFn>(
        reinterpret_cast<void*>(GetProcAddress(module, exportName)));
    const HRESULT hr = fn ? fn() : HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    FreeLibrary(module);
    return hr;
}

// The APO runs as LOCAL SERVICE and must be able to write its diagnostic log.
// C:\ProgramData grants the interactive user read access, so the app and the
// user can inspect the same file.
void ensureLogDirectory() {
    constexpr wchar_t kDir[] = L"C:\\ProgramData\\VoiceDeck";
    CreateDirectoryW(kDir, nullptr);

    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:(A;;FA;;;SY)(A;;FA;;;BA)(A;;FA;;;LS)(A;;0x1200a9;;;IU)",
            SDDL_REVISION_1, &descriptor, nullptr)) {
        return;
    }
    SetFileSecurityW(kDir, DACL_SECURITY_INFORMATION, descriptor);
    LocalFree(descriptor);
}

bool runHidden(const std::wstring& commandLine, DWORD& exitCode) {
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION process{};

    std::wstring mutableCommand = commandLine;
    if (!CreateProcessW(nullptr, mutableCommand.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) {
        return false;
    }
    WaitForSingleObject(process.hProcess, INFINITE);
    GetExitCodeProcess(process.hProcess, &exitCode);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}

void restartAudioService() {
    DWORD exitCode = 0;
    runHidden(L"net.exe stop Audiosrv /y", exitCode);
    runHidden(L"net.exe start Audiosrv", exitCode);
}

// ---------------------------------------------------------------------------
// CLI output
// ---------------------------------------------------------------------------

const wchar_t* statusText(Status status) {
    switch (status) {
    case Status::Installed: return L"INSTALLED";
    case Status::NeedsRepair: return L"NEEDS REPAIR";
    default: return L"NOT INSTALLED";
    }
}

void printInfo(const Info& info) {
    std::printf("Capture endpoint : %s\n",
                info.endpointFound ? narrow(info.endpointName).c_str() : "<not found>");
    if (!info.endpointFound) {
        for (const auto& name : info.availableEndpoints) {
            std::printf("  available      : %s\n", narrow(name).c_str());
        }
    }
    if (info.endpointFound) {
        std::printf("Endpoint id      : %s\n", narrow(info.endpointId).c_str());
    }
    std::printf("APO CLSID value  : %s\n",
                info.registeredClsid.empty() ? "<not set>"
                                             : narrow(info.registeredClsid).c_str());
    std::printf("APO DLL          : %s [%s]\n",
                info.dllPath.empty() ? "<not registered>" : narrow(info.dllPath).c_str(),
                info.dllPresent ? "present" : "missing");
    std::printf("Protected audio  : %s\n",
                info.protectedAudioDisabled ? "disabled (sAPO mode)" : "enabled");
    std::printf("Enhancements     : %s\n",
                info.enhancementsEnabled ? "enabled" : "disabled (Disable_SysFx=1)");
    std::printf("FX modes         : %s\n",
                info.processingModesConfigured ? "configured" : "not configured");
    std::printf("APO metadata     : %s\n",
                info.metadataRegistered ? "registered"
                                        : "MISSING (engine will ignore the APO)");
    std::printf("Backup           : %s / %s\n",
                info.hasBackup ? "endpoint saved" : "endpoint none",
                info.hasAudioBackup ? "audio saved" : "audio none");
    std::printf("Status           : %s\n", narrow(statusText(info.status)).c_str());
}

// Live counters from the shared session. This distinguishes "the engine never
// processes audio through the APO" from "the APO runs but the worker is not
// attached", which is what dominates the debugging of silent injection.
int printStats() {
    vd::ipc::SharedSession session;
    std::wstring error;
    if (!session.open(vd::ipc::SessionNames{}, error)) {
        std::printf("sAPO session: not found (%s)\n",
                    narrow(error).c_str());
        std::printf("the APO is not processing audio right now: something must "
                    "capture the microphone\n");
        return 1;
    }

    vd::ipc::ControlBlock& control = session.control();
    vd::ipc::FormatDesc format{};
    session.readFormat(format);

    vd::ipc::RingConsumer voice(control.processedVoice, session.audioBase());
    vd::ipc::RingConsumer sfx(control.soundboard, session.audioBase());
    vd::ipc::RingConsumer raw(control.rawMic, session.audioBase());

    std::printf("format           : %u Hz, %u ch\n", format.sampleRate, format.channels);
    std::printf("apo state        : %u\n", control.apoState.load());
    std::printf("apo frames       : %llu\n",
                static_cast<unsigned long long>(control.apoFrames.load()));
    std::printf("apo heartbeat    : %u\n", control.apoHeartbeat.load());
    std::printf("owner id / tick  : %u / %u\n", control.apoOwnerId.load(),
                control.apoOwnerTick.load());
    std::printf("worker state     : %u (frames %llu, heartbeat %u)\n",
                control.workerState.load(),
                static_cast<unsigned long long>(control.workerFrames.load()),
                control.workerHeartbeat.load());
    std::printf("voice wet target : %u\n", control.voiceWetTarget.load());
    std::printf("ring fill        : raw %zu, voice %zu, sfx %zu samples\n",
                raw.available(), voice.available(), sfx.available());
    std::printf("underruns        : voice %llu, sfx %llu, raw %llu\n",
                static_cast<unsigned long long>(control.underrunVoice.load()),
                static_cast<unsigned long long>(control.underrunSfx.load()),
                static_cast<unsigned long long>(control.underrunRaw.load()));
    return 0;
}

int usage() {
    std::printf("usage:\n"
                "  voicedeck --apo status [device]\n"
                "  voicedeck --apo stats\n"
                "  voicedeck --apo selftest [device]\n"
                "  voicedeck --apo install [device] [--dll path] [--all] [--no-restart]\n"
                "  voicedeck --apo repair [device] [--no-restart]\n"
                "  voicedeck --apo uninstall [--no-restart]\n");
    return 2;
}

} // namespace

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

Info query(const std::string& captureDevice) {
    Info info;
    const Endpoint endpoint = findEndpoint(captureDevice);

    info.endpointFound = endpoint.found;
    info.endpointId = endpoint.id;
    info.endpointName = endpoint.name;
    info.availableEndpoints = endpoint.available;

    bool slotRegistered = false;
    if (endpoint.found) {
        const std::wstring fx = fxKey(endpoint.guid);
        const RegValue sfx = readValue(HKEY_LOCAL_MACHINE, fx, kSfxValue);
        const RegValue mfx = readValue(HKEY_LOCAL_MACHINE, fx, kMfxValue);
        const RegValue* active = nullptr;
        if (sfx.present && sfx.type == REG_SZ && iequals(sfx.stringValue, kOurClsid))
            active = &sfx;
        else if (mfx.present && mfx.type == REG_SZ && iequals(mfx.stringValue, kOurClsid))
            active = &mfx;
        if (active) info.registeredClsid = active->stringValue;
        slotRegistered = active != nullptr;
        info.hasBackup = fs::exists(manifestPath(endpoint.guid));
    }

    const RegValue inproc =
        readValue(HKEY_CLASSES_ROOT, std::wstring(kClsidKey) + L"\\InprocServer32", L"");
    info.dllPath = inproc.stringValue;
    info.dllPresent = !info.dllPath.empty() && fs::exists(info.dllPath);
    info.metadataRegistered =
        readValue(HKEY_CLASSES_ROOT, kApoMetadataKey, L"Flags").present;

    info.protectedAudioDisabled =
        readValue(HKEY_LOCAL_MACHINE, kAudioKey, kDisableProtectedAudioDG).dwordValue == 1;
    info.hasAudioBackup = fs::exists(audioBackupPath());
    if (endpoint.found) {
        const RegValue sysFx = readValue(HKEY_LOCAL_MACHINE,
                                         endpointPropertiesKey(endpoint.guid),
                                         kDisableSysFxValue);
        const RegValue sfxDisabled =
            readValue(HKEY_LOCAL_MACHINE, fxKey(endpoint.guid), kDisableSysFxName);
        info.enhancementsEnabled = !(sysFx.present && sysFx.type == REG_DWORD &&
                                     sysFx.dwordValue == 1) &&
                                   !(sfxDisabled.present && sfxDisabled.type == REG_DWORD &&
                                     sfxDisabled.dwordValue != 0);
        const RegValue sfxModes =
            readValue(HKEY_LOCAL_MACHINE, fxKey(endpoint.guid), kSfxProcessingModesValue);
        const RegValue mfxModes =
            readValue(HKEY_LOCAL_MACHINE, fxKey(endpoint.guid), kMfxProcessingModesValue);
        info.processingModesConfigured =
            (sfxModes.present && sfxModes.type == REG_MULTI_SZ) ||
            (mfxModes.present && mfxModes.type == REG_MULTI_SZ);
    }

    // Fully usable only when the APO is registered, the DLL exists, the MFX
    // processing modes are published, enhancements are on and audiodg is
    // allowed to load unsigned APOs.
    if (slotRegistered && info.dllPresent) {
        info.status = (info.processingModesConfigured && info.enhancementsEnabled &&
                       info.protectedAudioDisabled && info.metadataRegistered)
                          ? Status::Installed
                          : Status::NeedsRepair;
    } else if (slotRegistered || info.hasBackup || info.hasAudioBackup) {
        info.status = Status::NeedsRepair;
    } else {
        info.status = Status::NotInstalled;
    }
    return info;
}

int install(const std::string& captureDevice, const std::string& dllPath,
            bool allEndpoints, bool restartService, std::string& message) {
    if (!isElevated()) {
        message = "administrator rights are required (run from an elevated console)";
        return 5;
    }

    // The named device may be unplugged; register every endpoint that exists
    // instead of failing, so the install still leaves the machine working.
    Endpoint probe = findEndpoint(captureDevice);
    if (!probe.found) {
        const auto all = collectEndpoints({});
        if (all.empty()) {
            message = "no active capture endpoint found";
            for (const auto& name : probe.available) message += "\n  available: " + narrow(name);
            return 2;
        }
        probe = all.front();
        message = "requested capture endpoint not found; registering all active ones";
    }

    fs::path dll = dllPath.empty() ? exeDir() / L"VoicedeckAPO.dll"
                                   : fs::path(widen(dllPath));
    std::error_code pathEc;
    dll = fs::absolute(dll, pathEc);
    if (!fs::exists(dll)) {
        message = "VoicedeckAPO.dll not found: " + narrow(dll.wstring());
        return 3;
    }

    ensureLogDirectory();

    // COM registration once for the machine (CLSID + the AudioEngine metadata
    // the audio engine requires before it will load the APO at all).
    const HRESULT com = callDllServer(dll, "DllRegisterServer");
    if (FAILED(com)) {
        message = "DllRegisterServer failed (HRESULT " + std::to_string(uint32_t(com)) + ")";
        return 6;
    }

    if (!fs::exists(audioBackupPath())) {
        nlohmann::json backup;
        backup["value"] = toJson(readValue(HKEY_LOCAL_MACHINE, kAudioKey,
                                           kDisableProtectedAudioDG));
        if (!writeJson(audioBackupPath(), backup)) {
            message = "failed to write the protected-audio backup";
            return 4;
        }
    }
    if (!writeDword(HKEY_LOCAL_MACHINE, kAudioKey, kDisableProtectedAudioDG, 1)) {
        message = "failed to disable protected audio";
        return 6;
    }

    // Default: only the selected microphone, so a misbehaving APO cannot take
    // down every capture endpoint at once. --all opts into the "install once
    // for all microphones" behaviour.
    std::vector<Endpoint> targets = collectEndpoints(captureDevice);
    if (!allEndpoints && !targets.empty()) targets.resize(1);
    std::string installed;
    for (const Endpoint& target : targets) {
        const fs::path manifestFile = manifestPath(target.guid);
        nlohmann::json manifest;
        if (fs::exists(manifestFile)) {
            if (!readJson(manifestFile, manifest)) {
                message = "existing sAPO backup is unreadable - uninstall or restore it manually";
                return 4;
            }
            if (manifest.value("version", 1) < 3) {
                // Older manifests stored individual keys only; keep them so
                // uninstall stays able to restore v1/v2 backups.
                manifest["version"] = 3;
                if (!manifest.contains("values")) manifest["values"] = nlohmann::json::object();
                if (!writeJson(manifestFile, manifest)) {
                    message = "failed to update the registry backup";
                    return 4;
                }
            }
        } else {
            manifest["version"] = 3;
            manifest["endpointId"] = narrow(target.id);
            manifest["endpointName"] = narrow(target.name);
            manifest["captureGuid"] = narrow(target.guid);
            manifest["values"] = nlohmann::json::object();
            for (const wchar_t* slot : kFxSlots) {
                manifest["values"][narrow(slot)] =
                    toJson(readValue(HKEY_LOCAL_MACHINE, fxKey(target.guid), slot));
            }
            manifest["endpointProperties"] = nlohmann::json::object();
            manifest["endpointProperties"][narrow(kDisableSysFxValue)] = toJson(
                readValue(HKEY_LOCAL_MACHINE, endpointPropertiesKey(target.guid),
                          kDisableSysFxValue));
            if (!writeJson(manifestFile, manifest)) {
                message = "failed to write the registry backup";
                return 4;
            }
        }

        const std::wstring fx = fxKey(target.guid);
        if (!writeString(HKEY_LOCAL_MACHINE, fx, kSfxValue, kOurClsid) ||
            !writeMultiString(HKEY_LOCAL_MACHINE, fx, kSfxProcessingModesValue,
                              {kModeDefault, kModeCommunications})) {
            message = "failed to register the SFX stream effect";
            return 6;
        }
        // MFX is render-side in practice; writing it as well keeps unusual
        // drivers working. Injection ownership prevents double mixing.
        writeString(HKEY_LOCAL_MACHINE, fx, kMfxValue, kOurClsid);
        writeMultiString(HKEY_LOCAL_MACHINE, fx, kMfxProcessingModesValue,
                         {kModeDefault, kModeCommunications});

        writeString(HKEY_LOCAL_MACHINE, fx, kFxTitleValue, kFxTitle);

        // Force-enable enhancements: the engine skips every sAPO while this
        // is non-zero, and Windows sets it after repeated APO failures.
        deleteValue(HKEY_LOCAL_MACHINE, fx, kDisableSysFxName);
        writeDword(HKEY_LOCAL_MACHINE, endpointPropertiesKey(target.guid),
                   kDisableSysFxValue, 0);

        if (!installed.empty()) installed += ", ";
        installed += narrow(target.name);
    }

    if (restartService) restartAudioService();

    // Self-test: capture for a couple of seconds and require both a working
    // capture stream and real APO processing. Anything less rolls the whole
    // install back, so the microphone can never be left broken or silent.
    const std::string probeName = targets.empty() ? captureDevice : narrow(targets.front().name);
    const CaptureCheck check = checkCaptureWithApo(probeName, 2);
    bool healthy = check.captureOpened && check.apoProcessedAudio;
    if (!healthy) {
        std::string rollback;
        uninstall(false, rollback);
        if (restartService) restartAudioService();
        message = "sAPO self-test failed: " + check.detail +
                  "\ncapture opened: " + (check.captureOpened ? "yes" : "no") +
                  ", APO frames: " + std::to_string(check.apoFrames) +
                  "\nthe previous registry values were restored, audio is unchanged";
        return 7;
    }

    const std::string summary = "sAPO registered for " + std::to_string(targets.size()) +
                                " capture endpoint(s): " + installed +
                                "\nself-test: " + std::to_string(check.frames) +
                                " captured frames, " +
                                std::to_string(check.apoFrames) + " processed by the APO";
    message = message.empty() ? summary : message + "\n" + summary;
    if (targets.size() > 1) {
        message += "\nmicrophone switching now works without another install";
    }
    message += "\nnote: protected (DRM) audio is disabled while sAPO is installed";
    return 0;
}

int uninstall(bool restartService, std::string& message) {
    if (!isElevated()) {
        message = "administrator rights are required (run from an elevated console)";
        return 5;
    }

    const std::vector<fs::path> manifests = listManifests();
    int restored = 0;
    for (const fs::path& manifestFile : manifests) {
        nlohmann::json manifest;
        if (!readJson(manifestFile, manifest)) continue;

        const std::wstring captureGuid = widen(manifest.value("captureGuid", ""));
        if (captureGuid.empty()) continue;

        bool ok = true;
        if (manifest.contains("values")) {
            // v3: every slot we may have written.
            for (const auto& [name, value] : manifest.at("values").items()) {
                ok = restoreValue(HKEY_LOCAL_MACHINE, fxKey(captureGuid), widen(name),
                                  fromJson(value)) && ok;
            }
            if (manifest.contains("endpointProperties")) {
                for (const auto& [name, value] :
                     manifest.at("endpointProperties").items()) {
                    ok = restoreValue(HKEY_LOCAL_MACHINE,
                                      endpointPropertiesKey(captureGuid), widen(name),
                                      fromJson(value)) && ok;
                }
            }
        } else {
            // v1/v2 backups stored the MFX values individually.
            if (manifest.contains("mfx")) {
                ok = restoreValue(HKEY_LOCAL_MACHINE, fxKey(captureGuid), kMfxValue,
                                  fromJson(manifest.at("mfx"))) && ok;
            }
            if (manifest.contains("mfxModes")) {
                ok = restoreValue(HKEY_LOCAL_MACHINE, fxKey(captureGuid),
                                  kMfxProcessingModesValue,
                                  fromJson(manifest.at("mfxModes"))) && ok;
            }
            if (manifest.contains("disableSysFx")) {
                ok = restoreValue(HKEY_LOCAL_MACHINE,
                                  endpointPropertiesKey(captureGuid), kDisableSysFxValue,
                                  fromJson(manifest.at("disableSysFx"))) && ok;
            }
        }

        if (ok) {
            ++restored;
            std::error_code ec;
            fs::remove(manifestFile, ec);
        }
    }

    if (listManifests().empty() && fs::exists(audioBackupPath())) {
        nlohmann::json backup;
        if (readJson(audioBackupPath(), backup)) {
            restoreValue(HKEY_LOCAL_MACHINE, kAudioKey, kDisableProtectedAudioDG,
                         fromJson(backup.at("value")));
            std::error_code ec;
            fs::remove(audioBackupPath(), ec);
        }
    }

    const LONG comError = RegDeleteTreeW(HKEY_CLASSES_ROOT, kClsidKey);
    const bool comRemoved = comError == ERROR_SUCCESS || comError == ERROR_FILE_NOT_FOUND;

    if (restartService) restartAudioService();

    if (!restored && !comRemoved) {
        message = "nothing to uninstall";
        return 1;
    }
    message = "sAPO removed (" + std::to_string(restored) + " endpoint backup(s) restored)";
    return 0;
}

int runCliCommand(int argc, char** argv) {
    if (argc < 1) return usage();

    const std::string command = argv[0];
    bool restart = true;
    bool allEndpoints = false;
    std::string device;
    std::string dllPath;
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        if (argument == "--no-restart") {
            restart = false;
        } else if (argument == "--elevated") {
            continue; // appended by Elevation::relaunchElevated
        } else if (argument == "--dll" && i + 1 < argc) {
            dllPath = argv[++i];
        } else if (argument == "--all") {
            allEndpoints = true;
        } else if (device.empty()) {
            device = argument;
        } else {
            return usage();
        }
    }

    if (device.empty()) {
        Settings settings;
        settings.load(Settings::appDataDir() / "settings.json");
        device = settings.captureDevice;
    }

    if (command == "status") {
        printInfo(query(device));
        return 0;
    }
    if (command == "stats") return printStats();
    if (command == "selftest") {
        const CaptureCheck check = checkCaptureWithApo(device, 3);
        std::printf("capture opened   : %s\n", check.captureOpened ? "yes" : "no");
        std::printf("captured frames  : %u\n", check.frames);
        std::printf("APO frames       : %u\n", check.apoFrames);
        std::printf("result           : %s\n",
                    (check.captureOpened && check.apoProcessedAudio)
                        ? "OK (APO processes capture audio)"
                        : "FAILED - use the virtual cable or uninstall the APO");
        if (!check.detail.empty()) std::printf("detail           : %s\n", check.detail.c_str());
        return (check.captureOpened && check.apoProcessedAudio) ? 0 : 1;
    }

    std::string message;
    int code = 0;
    if (command == "install" || command == "repair") {
        code = install(device, dllPath, allEndpoints, restart, message);
    } else if (command == "uninstall") {
        code = uninstall(restart, message);
    } else {
        return usage();
    }

    std::printf("%s\n", message.c_str());
    return code;
}

} // namespace vd::apo
