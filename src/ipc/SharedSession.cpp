#include "ipc/SharedSession.hpp"

#include "ipc/SharedRing.hpp"

#include <sddl.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <new>

namespace vd::ipc {
namespace {

// audiodg.exe runs as LOCAL SERVICE (S-1-5-19); the interactive user needs
// access too. Administrators and SYSTEM keep full control.
//
// The user ACE is an explicit mask, not GRGW: GENERIC_READ/WRITE of an event
// object do not include SYNCHRONIZE (needed to wait on the data event), while
// 0x100007 is SYNCHRONIZE | EVENT_QUERY/MODIFY_STATE | FILE_MAP_READ/WRITE,
// which covers the event and the section.
constexpr wchar_t kSessionDacl[] =
    L"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;LS)(A;;0x100007;;;IU)";

// One injection session per audiodg process. The claim is intentionally never
// released: APO instances are created and destroyed with device graphs, but the
// process-wide ownership must survive them, otherwise a re-created instance
// could never re-attach to the still-mapped section.
std::mutex g_ownerLock;
HANDLE g_ownerMutex = nullptr;
int g_ownerState = 0; // 0 = unclaimed, 1 = owned, 2 = another owner exists

bool claimOwner(const wchar_t* name, SECURITY_ATTRIBUTES* sa) {
    std::lock_guard<std::mutex> lock(g_ownerLock);
    if (g_ownerState == 0) {
        g_ownerMutex = CreateMutexW(sa, FALSE, name);
        if (g_ownerMutex) {
            const DWORD ownership = WaitForSingleObject(g_ownerMutex, 0);
            g_ownerState =
                (ownership == WAIT_OBJECT_0 || ownership == WAIT_ABANDONED) ? 1 : 2;
            if (g_ownerState == 2) {
                CloseHandle(g_ownerMutex);
                g_ownerMutex = nullptr;
            }
        }
    }
    return g_ownerState == 1;
}

std::size_t align64(std::size_t value) {
    return (value + 63) & ~std::size_t(63);
}

struct Layout {
    std::size_t rawOffset = 0;
    std::size_t voiceOffset = 0;
    std::size_t soundboardOffset = 0;
    std::size_t total = 0;
};

Layout computeLayout(const SessionConfig& config) {
    Layout layout;
    std::size_t offset = align64(sizeof(ControlBlock));
    layout.rawOffset = offset;
    offset = align64(offset + std::size_t(config.rawCapacity) * sizeof(float));
    layout.voiceOffset = offset;
    offset = align64(offset + std::size_t(config.voiceCapacity) * sizeof(float));
    layout.soundboardOffset = offset;
    offset = align64(offset + std::size_t(config.soundboardCapacity) * sizeof(float));
    layout.total = offset;
    return layout;
}

struct Security {
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    SECURITY_ATTRIBUTES attributes{};

    Security() {
        attributes.nLength = sizeof(attributes);
        attributes.bInheritHandle = FALSE;
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
                kSessionDacl, SDDL_REVISION_1, &descriptor, nullptr)) {
            attributes.lpSecurityDescriptor = descriptor;
        }
    }
    ~Security() {
        if (descriptor) LocalFree(descriptor);
    }
    SECURITY_ATTRIBUTES* get() { return descriptor ? &attributes : nullptr; }
};

bool validFormat(const FormatDesc& format) {
    return format.sampleRate >= 8000 && format.sampleRate <= 384000 &&
           format.channels >= 1 && format.channels <= kMaxChannels;
}

// Seqlock: epoch is odd while the format is being rewritten. The plain copy of
// tx is the standard seqlock compromise; the epoch re-check detects a torn read.
bool readFormatSeqlock(const ControlBlock& control, FormatDesc& format) {
    for (int attempt = 0; attempt < 4; ++attempt) {
        const uint32_t before = control.epoch.load(std::memory_order_acquire);
        if (before & 1u) continue;
        std::memcpy(&format, &control.tx, sizeof(format));
        std::atomic_thread_fence(std::memory_order_acquire);
        if (control.epoch.load(std::memory_order_acquire) == before) return true;
    }
    return false;
}

void writeFormat(ControlBlock& control, const FormatDesc& format) {
    control.epoch.fetch_add(1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    std::memcpy(&control.tx, &format, sizeof(format));
    control.epoch.fetch_add(1, std::memory_order_release);
}

bool validateControl(const ControlBlock& control, std::size_t mappingSize,
                     FormatDesc& format) {
    if (control.magic.load(std::memory_order_acquire) != kMagic) return false;
    if (control.version != kVersion || control.controlSize != sizeof(ControlBlock)) {
        return false;
    }
    if (!readFormatSeqlock(control, format) || !validFormat(format)) return false;

    const RingControl* rings[] = {&control.rawMic, &control.processedVoice,
                                  &control.soundboard};
    for (const RingControl* ring : rings) {
        // A ring must never overlap the control block itself.
        if (ring->dataOffset < sizeof(ControlBlock)) return false;
        if (!validateRing(*ring, mappingSize)) return false;
    }
    return true;
}

std::size_t viewSize(void* view) {
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(view, &info, sizeof(info))) return 0;
    return info.RegionSize;
}

} // namespace

SharedSession::~SharedSession() {
    close();
}

bool SharedSession::create(const SessionConfig& config, const SessionNames& names,
                           std::wstring& error) {
    close();

    if (!validSessionConfig(config)) {
        error = L"invalid sAPO session configuration";
        return false;
    }

    Security security;
    SECURITY_ATTRIBUTES* sa = security.get();

    if (!claimOwner(names.owner, sa)) {
        error = L"another sAPO instance already owns the injection session";
        return false;
    }

    const Layout layout = computeLayout(config);
    mapping_ = CreateFileMappingW(INVALID_HANDLE_VALUE, sa, PAGE_READWRITE, 0,
                                  DWORD(layout.total), names.control);
    if (!mapping_) {
        error = L"CreateFileMapping failed";
        return false;
    }
    const bool existing = GetLastError() == ERROR_ALREADY_EXISTS;

    event_ = CreateEventW(sa, FALSE, FALSE, names.event);
    if (!event_) {
        error = L"CreateEvent failed";
        return false;
    }

    view_ = MapViewOfFile(mapping_, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (!view_) {
        error = L"MapViewOfFile failed";
        return false;
    }
    control_ = static_cast<ControlBlock*>(view_);
    mappingSize_ = viewSize(view_);
    if (!mappingSize_) mappingSize_ = layout.total;

    FormatDesc format;
    format.sampleRate = config.sampleRate;
    format.channels = config.channels;
    format.channelMask = config.channelMask;

    if (existing && validateControl(*control_, mappingSize_, format)) {
        // Re-attach: capacities and ring positions belong to the live worker.
        const std::size_t minimum =
            std::size_t(config.channels) * kMaxQuantumFrames;
        if (control_->rawMic.capacitySamples < minimum ||
            control_->processedVoice.capacitySamples < minimum ||
            control_->soundboard.capacitySamples < minimum) {
            error = L"existing sAPO session is too small for this format";
            return false;
        }
        format.sampleRate = config.sampleRate;
        format.channels = config.channels;
        format.channelMask = config.channelMask;
        writeFormat(*control_, format);
        control_->apoState.store(uint32_t(State::Attached), std::memory_order_release);
    } else {
        initialize(config, layout.rawOffset, layout.voiceOffset,
                   layout.soundboardOffset, format);
    }

    creator_ = true;
    return true;
}

void SharedSession::initialize(const SessionConfig& config, std::size_t rawOffset,
                               std::size_t voiceOffset,
                               std::size_t soundboardOffset,
                               const FormatDesc& format) {
    std::memset(view_, 0, mappingSize_);
    new (view_) ControlBlock{};

    control_->version = kVersion;
    control_->controlSize = uint16_t(sizeof(ControlBlock));
    control_->tx = format;

    control_->rawMic.capacitySamples = config.rawCapacity;
    control_->rawMic.dataOffset = uint32_t(rawOffset);
    control_->processedVoice.capacitySamples = config.voiceCapacity;
    control_->processedVoice.dataOffset = uint32_t(voiceOffset);
    control_->soundboard.capacitySamples = config.soundboardCapacity;
    control_->soundboard.dataOffset = uint32_t(soundboardOffset);

    std::atomic_thread_fence(std::memory_order_release);
    control_->magic.store(kMagic, std::memory_order_release);
    control_->apoState.store(uint32_t(State::Attached), std::memory_order_release);
}

bool SharedSession::open(const SessionNames& names, std::wstring& error) {
    close();

    mapping_ = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, names.control);
    if (!mapping_) {
        error = L"sAPO session is not available";
        return false;
    }

    event_ = OpenEventW(SYNCHRONIZE, FALSE, names.event);
    if (!event_) {
        error = L"sAPO data event is not available (error " +
                std::to_wstring(GetLastError()) + L")";
        close();
        return false;
    }

    view_ = MapViewOfFile(mapping_, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0);
    if (!view_) {
        error = L"MapViewOfFile failed";
        close();
        return false;
    }

    control_ = static_cast<ControlBlock*>(view_);
    mappingSize_ = viewSize(view_);

    FormatDesc format;
    if (!validateControl(*control_, mappingSize_, format)) {
        error = L"invalid sAPO control block";
        close();
        return false;
    }

    creator_ = false;
    return true;
}

void SharedSession::close() {
    control_ = nullptr;
    if (view_) {
        UnmapViewOfFile(view_);
        view_ = nullptr;
    }
    if (event_) {
        CloseHandle(event_);
        event_ = nullptr;
    }
    if (mapping_) {
        CloseHandle(mapping_);
        mapping_ = nullptr;
    }
    // The process-wide owner mutex is deliberately kept: mutex ownership is
    // thread-bound and releasing it from another thread is not allowed.
    mappingSize_ = 0;
}

bool SharedSession::readFormat(FormatDesc& format) const {
    return control_ && readFormatSeqlock(*control_, format);
}

bool validSessionConfig(const SessionConfig& config) noexcept {
    return config.sampleRate >= 8000 && config.sampleRate <= 384000 &&
           config.channels >= 1 && config.channels <= kMaxChannels &&
           config.rawCapacity && !(config.rawCapacity & (config.rawCapacity - 1)) &&
           config.voiceCapacity && !(config.voiceCapacity & (config.voiceCapacity - 1)) &&
           config.soundboardCapacity &&
           !(config.soundboardCapacity & (config.soundboardCapacity - 1));
}

} // namespace vd::ipc
