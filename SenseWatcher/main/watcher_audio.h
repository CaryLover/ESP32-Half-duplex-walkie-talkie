#pragma once

#include <cstdint>
#include "driver/i2c_master.h"
#include "driver/rmt_types.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_codec_dev.h"

enum class ChargeState : uint8_t { Off, Charging, Full };

class WatcherAudio {
public:
    static constexpr int kDmaBufferCount = 4;

    void Start();
    esp_err_t ReadControls(bool& pressed, ChargeState& charge);
    esp_err_t SetChargeIndicator(ChargeState charge);
    int BatteryPercent();
    esp_err_t PowerOff(void (*before_power_off)());
    int SetSpeakerVolume(uint8_t volume);
    int SetMicrophoneGain(uint8_t gain);
    int Read(int16_t* samples, int count);
    int Write(int16_t* samples, int count);

private:
    esp_err_t WriteExpander(uint8_t reg, uint16_t value);
    esp_err_t ReadInputs(uint8_t& input);
    esp_err_t StartBatteryAdc();
    esp_err_t StartChargeIndicator();

    i2c_master_bus_handle_t bus_ = nullptr;
    i2c_master_dev_handle_t expander_ = nullptr;
    uint8_t last_charge_inputs_ = 0xff;
    rmt_channel_handle_t led_channel_ = nullptr;
    rmt_encoder_handle_t led_encoder_ = nullptr;
    adc_oneshot_unit_handle_t battery_adc_ = nullptr;
    adc_cali_handle_t battery_calibration_ = nullptr;
    esp_codec_dev_handle_t input_ = nullptr;
    esp_codec_dev_handle_t output_ = nullptr;
};
