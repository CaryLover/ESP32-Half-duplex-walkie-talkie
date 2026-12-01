#pragma once

#include <cstdint>

namespace nationwide {

constexpr int kWifiIconWidth = 17;
constexpr int kWifiIconHeight = 13;
constexpr int kRelayIconWidth = 28;
constexpr uint32_t kRelayIconRows[] = {
    0x018300c0, 0x0dbb00c0, 0x05f980c0, 0x07f99ffe,
    0x019e98c6, 0x07fbd8c6, 0x019918c6, 0x03db9ffe,
    0x0ff998c6, 0x05b800c0, 0x019f00c0, 0x0ff8c0c0,
};
constexpr int kRelayIconHeight = sizeof(kRelayIconRows) / sizeof(kRelayIconRows[0]);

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
