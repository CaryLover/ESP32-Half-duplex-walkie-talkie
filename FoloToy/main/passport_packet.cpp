#include "passport_packet.h"

// IMA ADPCM extracted from AI Passport Cyber Firmware v1.0.0 (MIT).
namespace walkie {
namespace {

constexpr int8_t kIndexTable[8] = {-1, -1, -1, -1, 2, 4, 6, 8};
constexpr int32_t kStepTable[89] = {
    7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,
    23,    25,    28,    31,    34,    37,    41,    45,    50,    55,    60,    66,
    73,    80,    88,    97,    107,   118,   130,   143,   157,   173,   190,   209,
    230,   253,   279,   307,   337,   371,   408,   449,   494,   544,   598,   658,
    724,   796,   876,   963,   1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
    2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,  5894,  6484,
    7132,  7845,  8630,  9493,  10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350,
    22385, 24623, 27086, 29794, 32767};

inline int32_t Clamp16(int32_t value) {
    if (value > 32767) {
        return 32767;
    }
    if (value < -32768) {
        return -32768;
    }
    return value;
}

uint8_t EncodeSample(AdpcmState& state, int16_t sample) {
    const int32_t step = kStepTable[state.step_index];
    int32_t diff = static_cast<int32_t>(sample) - state.predictor;
    uint8_t code = 0;
    if (diff < 0) {
        code = 8;
        diff = -diff;
    }
    int32_t temp = step;
    if (diff >= temp) {
        code |= 4;
        diff -= temp;
    }
    temp >>= 1;
    if (diff >= temp) {
        code |= 2;
        diff -= temp;
    }
    temp >>= 1;
    if (diff >= temp) {
        code |= 1;
    }

    int32_t delta = step >> 3;
    if (code & 4) {
        delta += step;
    }
    if (code & 2) {
        delta += step >> 1;
    }
    if (code & 1) {
        delta += step >> 2;
    }
    if (code & 8) {
        state.predictor -= delta;
    } else {
        state.predictor += delta;
    }
    state.predictor = Clamp16(state.predictor);

    state.step_index += kIndexTable[code & 7];
    if (state.step_index < 0) {
        state.step_index = 0;
    } else if (state.step_index > 88) {
        state.step_index = 88;
    }
    return code;
}

int16_t DecodeSample(AdpcmState& state, uint8_t code) {
    const int32_t step = kStepTable[state.step_index];
    int32_t delta = step >> 3;
    if (code & 4) {
        delta += step;
    }
    if (code & 2) {
        delta += step >> 1;
    }
    if (code & 1) {
        delta += step >> 2;
    }
    if (code & 8) {
        state.predictor -= delta;
    } else {
        state.predictor += delta;
    }
    state.predictor = Clamp16(state.predictor);

    state.step_index += kIndexTable[code & 7];
    if (state.step_index < 0) {
        state.step_index = 0;
    } else if (state.step_index > 88) {
        state.step_index = 88;
    }
    return static_cast<int16_t>(state.predictor);
}

}  // namespace

void EncodeFrame(const int16_t* pcm, Packet& packet, AdpcmState& state) {
    packet.predictor = static_cast<int16_t>(state.predictor);
    packet.step_index = static_cast<uint8_t>(state.step_index);
    for (int i = 0; i < kAdpcmBytes; i++) {
        const uint8_t low = EncodeSample(state, pcm[i * 2]);
        const uint8_t high = EncodeSample(state, pcm[i * 2 + 1]);
        packet.payload[i] = static_cast<uint8_t>(low | (high << 4));
    }
}

void DecodeFrame(const Packet& packet, int16_t* pcm) {
    AdpcmState state;
    state.predictor = packet.predictor;
    state.step_index = packet.step_index;
    if (state.step_index > 88) {
        state.step_index = 88;
    }
    for (int i = 0; i < kAdpcmBytes; i++) {
        pcm[i * 2] = DecodeSample(state, packet.payload[i] & 0x0F);
        pcm[i * 2 + 1] = DecodeSample(state, static_cast<uint8_t>(packet.payload[i] >> 4));
    }
}

}  // namespace walkie
