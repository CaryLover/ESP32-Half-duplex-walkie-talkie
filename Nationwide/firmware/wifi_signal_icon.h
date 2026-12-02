#pragma once

#include <cstdint>

namespace nationwide {

constexpr int kWifiIconWidth = 17;
constexpr int kWifiIconHeight = 13;
// A pixel's value is the minimum signal level that lights it.
constexpr uint8_t WifiIconPixel(int x, int y) {
    const int dx = x - kWifiIconWidth / 2;
    const int dy = kWifiIconHeight - 1 - y;
    if (dx < -dy || dx > dy) return 0;
    const int distance = dx * dx + dy * dy;
    if (distance <= 2) return 1;
    if (distance >= 9 && distance <= 20) return 2;
    if (distance >= 36 && distance <= 56) return 3;
    if (distance >= 81 && distance <= 121) return 4;
    return 0;
}

constexpr uint8_t WifiSignalLevel(int rssi) {
    if (rssi >= -55) return 4;
    if (rssi >= -67) return 3;
    if (rssi >= -78) return 2;
    return 1;
}

}  // namespace nationwide
