#pragma once

#include <cstdint>

namespace nationwide {

constexpr int kRelayIconWidth = 21;
constexpr int kRelayIconHeight = 21;
constexpr uint32_t kRelayIconRows[] = {
    0x000000, 0x000000, 0x07fffc, 0x07fffc, 0x07fffc,
    0x077ffc, 0x073ffc, 0x079cfc, 0x07d87c, 0x07e73c,
    0x07ff9c, 0x07fffc, 0x07fffc, 0x07fffc, 0x03fff8,
    0x000400, 0x001f80, 0x07fffc, 0x003f80, 0x000000,
    0x000000,
};

}  // namespace nationwide
