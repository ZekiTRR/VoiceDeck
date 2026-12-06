#pragma once

#include "ipc/VoicedeckIpc.h"

#include <windows.h>

#include <cstddef>
#include <string>

namespace vd::ipc {

struct SessionConfig {
    uint32_t sampleRate = 48000;
    uint16_t channels = 2;
    uint32_t channelMask = 0;
    // Capacities are in float samples and must be powers of two.
    uint32_t rawCapacity = 1u << 15;
    uint32_t voiceCapacity = 1u << 16;
    uint32_t soundboardCapacity = 1u << 15;
};

// Production names live in the Global namespace (audiodg runs in session 0).
// Tests may pass Local names; the DACL is applied either way.
struct SessionNames {
    const wchar_t* control = kControlName;
    const wchar_t* event = kDataEventName;
    const wchar_t* owner = kOwnerMutexName;
};

// Sample rate/channels within bounds and every capacity a power of two.
bool validSessionConfig(const SessionConfig& config) noexcept;

// Owns the shared section and the worker wake-up event. The APO is the creator
// (audiodg runs as LOCAL SERVICE and can create Global objects); Voicedeck.exe
// is the opener.
class SharedSession {
public:
    SharedSession() = default;
    ~SharedSession();

    SharedSession(const SharedSession&) = delete;
    SharedSession& operator=(const SharedSession&) = delete;

    // APO side. Creates the section/event with a DACL granting LOCAL SERVICE
    // and the interactive user, or re-attaches to an existing one. Returns
    // false when another APO instance already owns the session.
    bool create(const SessionConfig& config, const SessionNames& names,
                std::wstring& error);

    // Voicedeck side. Opens what the APO created and validates it.
    bool open(const SessionNames& names, std::wstring& error);

    void close();

    bool valid() const { return control_ != nullptr; }
    bool isCreator() const { return creator_; }
    std::size_t mappingSize() const { return mappingSize_; }
    HANDLE dataEvent() const { return event_; }
    float* audioBase() const { return static_cast<float*>(view_); }

    ControlBlock& control() { return *control_; }
    const ControlBlock& control() const { return *control_; }

    // Seqlock-protected read of the current format.
    bool readFormat(FormatDesc& format) const;

private:
    void initialize(const SessionConfig& config, std::size_t rawOffset,
                    std::size_t voiceOffset, std::size_t soundboardOffset,
                    const FormatDesc& format);

    HANDLE mapping_ = nullptr;
    HANDLE event_ = nullptr;
    HANDLE ownerMutex_ = nullptr; // intentionally kept for the process lifetime
    void* view_ = nullptr;
    ControlBlock* control_ = nullptr;
    std::size_t mappingSize_ = 0;
    bool creator_ = false;
};

} // namespace vd::ipc
