#pragma once

#include <atomic>
#include <cstdint>
#include <optional>

#include <driver/i2c_master.h>
#include <esp_adc/adc_cali.h>
#include <esp_adc/adc_oneshot.h>
#include <esp_codec_dev.h>
#include <esp_err.h>

#include "cw2017_battery_monitor.h"

enum class ChargeState : uint8_t { Off, Charging, Full, Unknown };
enum class PassportKey : uint8_t { None, Up, Down, Ok };

struct BatteryStatus {
    int percent = -1;
    ChargeState charge = ChargeState::Unknown;
};

class PassportBoard {
public:
    static constexpr int kDmaBufferCount = 4;

    void Start();
    esp_err_t ReadKey(PassportKey& key);
    BatteryStatus ReadBattery();
    int SetSpeakerVolume(uint8_t volume);
    int SetMicrophoneGain(uint8_t gain);
    int Read(int16_t* samples, int count);
    int Write(int16_t* samples, int count);

private:
    esp_codec_dev_handle_t codec_ = nullptr;
    adc_oneshot_unit_handle_t adc_ = nullptr;
    adc_cali_handle_t adc_calibration_ = nullptr;
    std::optional<Cw2017BatteryMonitor> battery_;
    std::atomic<bool> boost_microphone_{false};
};
