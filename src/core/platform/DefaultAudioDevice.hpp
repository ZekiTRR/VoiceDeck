#pragma once

#include <string>

namespace vd::audio {

// Default capture/playback endpoint management through the undocumented (but
// stable since Vista) IPolicyConfig COM interface. This is how soundboard
// products make the virtual cable appear as "the microphone" without asking
// the user to reconfigure Discord/OBS/games by hand.
//
// Every call is best effort: on failure the caller keeps the previous state.

struct DefaultEndpoints {
    std::string capture;    // endpoint id ("{0.0.1...}.{guid}")
    std::string communications;
    bool valid = false;
};

// Endpoint id of the friendly-name match ("" = system default).
std::string captureEndpointIdByName(const std::string& friendlyName);

DefaultEndpoints currentDefaults();

// Points the console and communications roles at `captureEndpointId`.
bool setDefaultCapture(const std::string& captureEndpointId);

// Restores a snapshot taken with currentDefaults().
bool restoreDefaults(const DefaultEndpoints& saved);

} // namespace vd::audio
