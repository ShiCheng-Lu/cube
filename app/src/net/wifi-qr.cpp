#include "net/wifi-qr.hpp"

#include <cctype>

std::optional<WifiQr> parseWifiQr(const std::string& text) {
    // The prefix in any case
    const std::string prefix = "WIFI:";
    if (text.size() < prefix.size()) return std::nullopt;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (std::toupper(static_cast<unsigned char>(text[i])) != prefix[i]) return std::nullopt;
    }

    WifiQr result;
    std::string type;
    size_t i = prefix.size();
    while (i < text.size()) {
        // A field: its key up to ':', its value up to an unescaped ';'
        size_t colon = text.find(':', i);
        if (colon == std::string::npos) break;
        std::string key = text.substr(i, colon - i);
        std::string value;
        i = colon + 1;
        while (i < text.size() && text[i] != ';') {
            if (text[i] == '\\' && i + 1 < text.size()) ++i;
            value += text[i++];
        }
        ++i;   // past the ';'
        for (char& c : key) c = char(std::toupper(static_cast<unsigned char>(c)));
        if (key == "S") {
            result.ssid = value;
        } else if (key == "P") {
            result.password = value;
        } else if (key == "T") {
            type = value;
        } else if (key == "H") {
            result.hidden = value == "true" || value == "TRUE" || value == "True";
        }
    }
    if (result.ssid.empty()) return std::nullopt;
    for (char& c : type) c = char(std::toupper(static_cast<unsigned char>(c)));
    if (type == "NOPASS") result.password.clear();
    return result;
}
