#pragma once

#include <cstddef>
#include <cstdint>

namespace walkie {

constexpr uint8_t kMagic = 0x57;
constexpr uint8_t kVersion = 1;
constexpr int kSampleRate = 16000;
constexpr int kFrameSamples = 320;
constexpr int kAdpcmBytes = kFrameSamples / 2;

struct __attribute__((packed)) Packet {
    uint8_t magic;
    uint8_t version;
    uint8_t channel;
    uint8_t seq;
    int16_t predictor;
    uint8_t step_index;
    uint8_t payload[kAdpcmBytes];
};

static_assert(sizeof(Packet) == 167);
static_assert(offsetof(Packet, payload) == 7);

struct AdpcmState {
    int32_t predictor = 0;
    int32_t step_index = 0;
};

void EncodeFrame(const int16_t* pcm, Packet& packet, AdpcmState& state);
void DecodeFrame(const Packet& packet, int16_t* pcm);

}  // namespace walkie
