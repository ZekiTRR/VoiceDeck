#include "ipc/ApoClient.hpp"

#include <atomic>

namespace vd::ipc {

bool ApoClient::attach(std::wstring& error) {
    if (!session_.valid()) {
        error = L"sAPO session is not open";
        return false;
    }
    if (!session_.readFormat(format_)) {
        error = L"sAPO format is being rewritten; retry";
        return false;
    }

    raw_.emplace(session_.control().rawMic, session_.audioBase());
    voice_.emplace(session_.control().processedVoice, session_.audioBase());
    soundboard_.emplace(session_.control().soundboard, session_.audioBase());
    return true;
}

void ApoClient::detach() {
    if (session_.valid()) {
        session_.control().workerWaiting.store(0, std::memory_order_seq_cst);
    }
    raw_.reset();
    voice_.reset();
    soundboard_.reset();
}

bool ApoClient::waitForData(DWORD timeoutMs) {
    if (!raw_) return false;

    ControlBlock& control = session_.control();
    control.workerWaiting.store(1, std::memory_order_seq_cst);
    // Full fence: this is the classic Dekker store/load pattern.
    std::atomic_thread_fence(std::memory_order_seq_cst);

    if (raw_->available() > 0) {
        control.workerWaiting.store(0, std::memory_order_seq_cst);
        return true;
    }

    const DWORD result = WaitForSingleObject(session_.dataEvent(), timeoutMs);
    control.workerWaiting.store(0, std::memory_order_seq_cst);
    return result == WAIT_OBJECT_0 || raw_->available() > 0;
}

std::size_t ApoClient::readRaw(float* dst, std::size_t count) {
    return raw_ ? raw_->read(dst, count) : 0;
}

std::size_t ApoClient::writeVoice(const float* src, std::size_t count) {
    return voice_ ? voice_->write(src, count) : 0;
}

std::size_t ApoClient::writeSoundboard(const float* src, std::size_t count) {
    return soundboard_ ? soundboard_->write(src, count) : 0;
}

std::size_t ApoClient::rawAvailable() const {
    return raw_ ? raw_->available() : 0;
}

std::size_t ApoClient::voicePending() const {
    return voice_ ? voice_->pending() : 0;
}

std::size_t ApoClient::voiceSpace() const {
    return voice_ ? voice_->space() : 0;
}

std::size_t ApoClient::soundboardPending() const {
    return soundboard_ ? soundboard_->pending() : 0;
}

std::size_t ApoClient::soundboardSpace() const {
    return soundboard_ ? soundboard_->space() : 0;
}

void ApoClient::heartbeat() {
    session_.control().workerHeartbeat.fetch_add(1, std::memory_order_relaxed);
}

void ApoClient::markRunning() {
    session_.control().workerState.store(uint32_t(State::Running),
                                         std::memory_order_release);
}

void ApoClient::setVoiceWet(bool wet) {
    session_.control().voiceWetTarget.store(wet ? 1u : 0u, std::memory_order_release);
}

} // namespace vd::ipc
