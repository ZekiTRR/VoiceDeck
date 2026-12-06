#pragma once

#include <string>
#include <vector>

namespace vd::apo {

enum class Status {
    NotInstalled,
    Installed,
    NeedsRepair,
};

struct Info {
    Status status = Status::NotInstalled;
    bool endpointFound = false;
    std::wstring endpointId;
    std::wstring endpointName;
    std::wstring registeredClsid;
    std::wstring dllPath;
    bool dllPresent = false;
    bool protectedAudioDisabled = false;
    bool enhancementsEnabled = true; // PKEY_AudioEndpoint_Disable_SysFx != 1
    bool processingModesConfigured = false; // PKEY_MFX_ProcessingModes...
    // HKCR\AudioEngine\AudioProcessingObjects\{CLSID}; without it the audio
    // engine never loads the APO, even with a perfect FxProperties entry.
    bool metadataRegistered = false;
    bool hasBackup = false;
    bool hasAudioBackup = false;
    std::vector<std::wstring> availableEndpoints;
};

// Read-only. `captureDevice` is the exact miniaudio/MMDevice friendly name
// from Settings::captureDevice ("" = default capture endpoint).
Info query(const std::string& captureDevice);

// Administrator-only. Register the APO in the MFX slot of one capture
// endpoint, back up every touched registry value and disable protected audio.
// Returns 0 on success; `message` is UTF-8 in every case.
// `dllPath` may point at a newer build while the previous DLL is still mapped
// by audiodg; empty means "VoicedeckAPO.dll next to the exe".
// `allEndpoints` also registers every other capture endpoint (one install for
// all microphones); by default only the selected one is touched.
int install(const std::string& captureDevice, const std::string& dllPath,
            bool allEndpoints, bool restartService, std::string& message);

// Administrator-only. Restore every backed-up endpoint value, restore
// DisableProtectedAudioDG and remove the COM registration.
int uninstall(bool restartService, std::string& message);

// Entry point for: voicedeck --apo <status|install|repair|uninstall>.
int runCliCommand(int argc, char** argv);

} // namespace vd::apo
