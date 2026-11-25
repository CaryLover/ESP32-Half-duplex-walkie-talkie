#pragma once

#include <cstdint>

class WatcherWheelDecoder {
public:
    explicit constexpr WatcherWheelDecoder(uint8_t phase = 3) : phase_(phase) {}

    constexpr int Edge(uint8_t phase) {
        constexpr int8_t kTransitions[16] = {
             0, -1,  1,  0,
             1,  0,  0, -1,
            -1,  0,  0,  1,
             0,  1, -1,  0,
        };
        const uint8_t changed = phase_ ^ phase;
        const int direction = kTransitions[(phase_ << 2) | phase];
        phase_ = phase;
        if (changed == 3) {
            edges_ = 0;
            return 0;
        }
        edges_ += direction;
        if (phase == 0 || phase == 3) {
            const int detent = edges_ / 2;
            edges_ = 0;
            return detent;
        }
        return 0;
    }

private:
    uint8_t phase_;
    int8_t edges_ = 0;
};
