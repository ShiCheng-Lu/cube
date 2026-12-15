#pragma once

#include <optional>
#include <string>

/// a network as a Wi-Fi QR code gives it (what phones show to share one)
struct WifiQr {
    std::string ssid;
    std::string password;   // empty for an open network
    bool hidden = false;    // doesn't announce its name
};

/// reads a Wi-Fi QR code's text, e.g. WIFI:T:WPA;S:Home;P:secret;;
/// (fields in any order; '\' escapes ; , : " and \ inside them). None if it
/// isn't one, or has no network name.
std::optional<WifiQr> parseWifiQr(const std::string& text);
