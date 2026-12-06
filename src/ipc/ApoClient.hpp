#pragma once

#include "ipc/SharedRing.hpp"
#include "ipc/SharedSession.hpp"

#include <optional>

namespace vd::ipc {

// Worker side of the sAPO bridge (Voicedeck.exe). Thin, allocation-free views
// over the rings plus the lost-wakeup-safe wait protocol.
class ApoClient {
public:
    explicit ApoClient(SharedSession& session) : session_(session) {}

    bool attach(std::wstring& error);
    void detach();

    bool attached() const { return raw_.has_value(); }

    // Sets workerWaiting, re-checks the raw ring and only then blocks on the
    // data event. The APO signals the event only while workerWaiting is set.
    bool waitForData(DWORD timeoutMs);

    std::size_t readRaw(float* dst, std::size_t count);
    std::size_t writeVoice(const float* src, std::size_t count);
    std::size_t writeSoundboard(const float* src, std::size_t count);
    std::size_t rawAvailable() const;
    std::size_t voicePending() const;
    std::size_t voiceSpace() const;
    std::size_t soundboardPending() const;
    std::size_t soundboardSpace() const;

    void heartbeat();
    void markRunning();
    void setVoiceWet(bool wet);

    ControlBlock& control() { return session_.control(); }
    const FormatDesc& format() const { return format_; }

private:
    SharedSession& session_;
    std::optional<RingConsumer> raw_;
    std::optional<RingProducer> voice_;
    std::optional<RingProducer> soundboard_;
    FormatDesc format_;
};

} // namespace vd::ipc
