#pragma once

#include <string>

namespace vd::apo {

struct CaptureCheck {
    bool captureOpened = false;   // a normal shared-mode client could start
    bool apoProcessedAudio = false; // the APO actually processed frames
    unsigned frames = 0;
    unsigned apoFrames = 0;
    std::string detail;
};

// Opens `deviceName` (exact friendly name) the way Discord/OBS do, captures for
// `seconds` and reports whether the sAPO took part. Used by the installer to
// roll back instead of leaving the microphone broken or silent.
CaptureCheck checkCaptureWithApo(const std::string& deviceName, unsigned seconds);

} // namespace vd::apo
