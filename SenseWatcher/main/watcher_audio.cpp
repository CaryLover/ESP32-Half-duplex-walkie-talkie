#include "watcher_audio.h"

#include <algorithm>
#include <array>

#include "passport_packet.h"
#include "watcher_audio_menu.h"

#include "driver/i2s_std.h"
#include "driver/rmt_tx.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_check.h"
#include "esp_codec_dev_defaults.h"
#include "esp_log.h"

namespace {

constexpr char kTag[] = "WatcherAudio";
constexpr uint8_t kExpanderAddress = 0x21;
constexpr uint8_t kInputRegister = 0x00;
constexpr uint8_t kOutputRegister = 0x02;
constexpr uint8_t kDirectionRegister = 0x06;
constexpr uint16_t kInputMask = 0x20ff;
constexpr uint16_t kDisplayPower = 1 << 9;
constexpr uint16_t kSystemPower = 1 << 10;
constexpr uint16_t kSpeakerPower = 1 << 12;
constexpr uint16_t kBatteryAdcPower = 1 << 15;
constexpr uint16_t kActiveOutputs = kSystemPower | kSpeakerPower | kDisplayPower | kBatteryAdcPower;
constexpr uint8_t kChargingMask = 1 << 0;
constexpr uint8_t kStandbyMask = 1 << 1;
constexpr uint8_t kButtonMask = 1 << 3;
constexpr uint8_t kUsbPowerMask = 1 << 2;
constexpr adc_channel_t kBatteryChannel = ADC_CHANNEL_2;
constexpr adc_atten_t kBatteryAttenuation = ADC_ATTEN_DB_2_5;
constexpr int kI2cTimeoutMs = 20;
constexpr uint8_t kChargeRed = 0x60 / 2;
constexpr uint8_t kChargeGreen = 0x50 / 2;

constexpr ChargeState ChargeFromInputs(uint8_t input) {
    if ((input & kUsbPowerMask) != 0) {
        return ChargeState::Off;
    }
    // The charge controller's active-low standby output confirms a full battery.
    return (input & kStandbyMask) == 0 ? ChargeState::Full : ChargeState::Charging;
}

// The single WS2812 on GPIO40 uses GRB. Each RMT tick is 100 ns.
constexpr auto ChargeIndicatorSymbols(uint32_t grb) {
    std::array<rmt_symbol_word_t, 25> symbols{};
    for (int i = 0; i < 24; ++i) {
        const bool one = (grb & (1u << (23 - i))) != 0;
        symbols[i].level0 = 1;
        symbols[i].duration0 = one ? 9 : 3;
        symbols[i].duration1 = one ? 3 : 9;
    }
    symbols.back().duration0 = 1500;
    symbols.back().duration1 = 1500;
    return symbols;
}

void RequireHandle(const void* handle) {
    ESP_ERROR_CHECK(handle != nullptr ? ESP_OK : ESP_FAIL);
}

}  // namespace

esp_err_t WatcherAudio::WriteExpander(uint8_t reg, uint16_t value) {
    const uint8_t data[] = {
        reg, static_cast<uint8_t>(value), static_cast<uint8_t>(value >> 8),
    };
    return i2c_master_transmit(expander_, data, sizeof(data), kI2cTimeoutMs);
}

esp_err_t WatcherAudio::StartBatteryAdc() {
    adc_oneshot_unit_init_cfg_t unit{};
    unit.unit_id = ADC_UNIT_1;
    ESP_RETURN_ON_ERROR(adc_oneshot_new_unit(&unit, &battery_adc_), kTag, "open battery ADC");

    adc_oneshot_chan_cfg_t channel{};
    channel.atten = kBatteryAttenuation;
    channel.bitwidth = ADC_BITWIDTH_DEFAULT;
    ESP_RETURN_ON_ERROR(adc_oneshot_config_channel(battery_adc_, kBatteryChannel, &channel),
                        kTag, "configure battery ADC");

    adc_cali_curve_fitting_config_t calibration{};
    calibration.unit_id = ADC_UNIT_1;
    calibration.chan = kBatteryChannel;
    calibration.atten = channel.atten;
    calibration.bitwidth = channel.bitwidth;
    return adc_cali_create_scheme_curve_fitting(&calibration, &battery_calibration_);
}

esp_err_t WatcherAudio::StartChargeIndicator() {
    rmt_tx_channel_config_t config{};
    config.gpio_num = GPIO_NUM_40;
    config.clk_src = RMT_CLK_SRC_DEFAULT;
    config.resolution_hz = 10000000;
    // Fit all 25 LED symbols plus the stop marker in the first RMT half-buffer.
    config.mem_block_symbols = 96;
    config.trans_queue_depth = 1;
    ESP_RETURN_ON_ERROR(rmt_new_tx_channel(&config, &led_channel_), kTag, "open charge LED");

    rmt_copy_encoder_config_t encoder_config{};
    esp_err_t result = rmt_new_copy_encoder(&encoder_config, &led_encoder_);
    if (result == ESP_OK) {
        result = rmt_enable(led_channel_);
    }
    if (result != ESP_OK) {
        if (led_encoder_ != nullptr) {
            rmt_del_encoder(led_encoder_);
            led_encoder_ = nullptr;
        }
        rmt_del_channel(led_channel_);
        led_channel_ = nullptr;
    }
    return result;
}

esp_err_t WatcherAudio::SetChargeIndicator(ChargeState charge) {
    if (led_channel_ == nullptr) {
        return ESP_OK;
    }
    static constexpr auto off = ChargeIndicatorSymbols(0x000000);
    static constexpr auto charging = ChargeIndicatorSymbols(kChargeRed << 8);
    static constexpr auto full = ChargeIndicatorSymbols(kChargeGreen << 16);
    const auto& symbols = charge == ChargeState::Charging ? charging :
                          charge == ChargeState::Full ? full : off;
    rmt_transmit_config_t config{};
    config.flags.queue_nonblocking = true;
    ESP_RETURN_ON_ERROR(rmt_transmit(led_channel_, led_encoder_, symbols.data(), sizeof(symbols),
                                    &config), kTag, "update charge LED");
    const auto result = rmt_tx_wait_all_done(led_channel_, 10);
    ESP_RETURN_ON_ERROR(result, kTag, "wait for charge LED");
    return ESP_OK;
}

void WatcherAudio::Start() {
    i2c_master_bus_config_t bus_config{};
    bus_config.i2c_port = I2C_NUM_0;
    bus_config.sda_io_num = GPIO_NUM_47;
    bus_config.scl_io_num = GPIO_NUM_48;
    bus_config.clk_source = I2C_CLK_SRC_DEFAULT;
    bus_config.glitch_ignore_cnt = 7;
    bus_config.flags.enable_internal_pullup = true;
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_config, &bus_));

    i2c_device_config_t expander_config{};
    expander_config.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    expander_config.device_address = kExpanderAddress;
    expander_config.scl_speed_hz = 100000;
    ESP_ERROR_CHECK(i2c_master_bus_add_device(bus_, &expander_config, &expander_));
    ESP_ERROR_CHECK(WriteExpander(kOutputRegister, kSystemPower));
    ESP_ERROR_CHECK(WriteExpander(kDirectionRegister, kInputMask));

    i2s_chan_handle_t tx = nullptr;
    i2s_chan_handle_t rx = nullptr;
    i2s_chan_config_t channels = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    channels.dma_desc_num = WatcherAudio::kDmaBufferCount;
    channels.dma_frame_num = walkie::kFrameSamples;
    channels.auto_clear_after_cb = true;
    ESP_ERROR_CHECK(i2s_new_channel(&channels, &tx, &rx));

    i2s_std_config_t audio{};
    audio.clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(walkie::kSampleRate);
    audio.slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                        I2S_SLOT_MODE_MONO);
    audio.slot_cfg.slot_mask = I2S_STD_SLOT_BOTH;
    audio.gpio_cfg.mclk = GPIO_NUM_10;
    audio.gpio_cfg.bclk = GPIO_NUM_11;
    audio.gpio_cfg.ws = GPIO_NUM_12;
    audio.gpio_cfg.dout = GPIO_NUM_16;
    audio.gpio_cfg.din = GPIO_NUM_15;
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx, &audio));
    audio.slot_cfg.slot_mask = I2S_STD_SLOT_RIGHT;
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(rx, &audio));
    ESP_ERROR_CHECK(i2s_channel_enable(tx));
    ESP_ERROR_CHECK(i2s_channel_enable(rx));

    audio_codec_i2s_cfg_t data_config{};
    data_config.port = I2S_NUM_0;
    data_config.rx_handle = rx;
    data_config.tx_handle = tx;
    const auto* data = audio_codec_new_i2s_data(&data_config);
    RequireHandle(data);
    const auto* gpio = audio_codec_new_gpio();
    RequireHandle(gpio);

    audio_codec_i2c_cfg_t control{};
    control.port = I2C_NUM_0;
    control.addr = ES8311_CODEC_DEFAULT_ADDR;
    control.bus_handle = bus_;

    es8311_codec_cfg_t speaker{};
    speaker.ctrl_if = audio_codec_new_i2c_ctrl(&control);
    RequireHandle(speaker.ctrl_if);
    speaker.gpio_if = gpio;
    speaker.codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC;
    speaker.pa_pin = GPIO_NUM_NC;
    speaker.use_mclk = true;
    speaker.hw_gain.pa_voltage = 5.0f;
    speaker.hw_gain.codec_dac_voltage = 3.3f;

    esp_codec_dev_cfg_t output_config{};
    output_config.dev_type = ESP_CODEC_DEV_TYPE_OUT;
    output_config.codec_if = es8311_codec_new(&speaker);
    RequireHandle(output_config.codec_if);
    output_config.data_if = data;
    output_ = esp_codec_dev_new(&output_config);
    RequireHandle(output_);

    control.addr = 0x14 << 1;
    es7243e_codec_cfg_t microphone{};
    microphone.ctrl_if = audio_codec_new_i2c_ctrl(&control);
    RequireHandle(microphone.ctrl_if);

    esp_codec_dev_cfg_t input_config{};
    input_config.dev_type = ESP_CODEC_DEV_TYPE_IN;
    input_config.codec_if = es7243e_codec_new(&microphone);
    RequireHandle(input_config.codec_if);
    input_config.data_if = data;
    input_ = esp_codec_dev_new(&input_config);
    RequireHandle(input_);

    esp_codec_dev_sample_info_t format{};
    format.bits_per_sample = 16;
    format.sample_rate = walkie::kSampleRate;
    format.channel = 1;
    ESP_ERROR_CHECK(esp_codec_dev_open(output_, &format));
    ESP_ERROR_CHECK(SetSpeakerVolume(AudioLevels{}.speaker));
    format.channel = 2;
    format.channel_mask = ESP_CODEC_DEV_MAKE_CHANNEL_MASK(1);
    ESP_ERROR_CHECK(esp_codec_dev_open(input_, &format));
    ESP_ERROR_CHECK(SetMicrophoneGain(AudioLevels{}.microphone));
    ESP_ERROR_CHECK(WriteExpander(kOutputRegister, kActiveOutputs));
    const auto battery_error = StartBatteryAdc();
    if (battery_error != ESP_OK) {
        ESP_LOGW(kTag, "Battery ADC unavailable: %s", esp_err_to_name(battery_error));
        if (battery_adc_ != nullptr) {
            adc_oneshot_del_unit(battery_adc_);
            battery_adc_ = nullptr;
        }
    }
    const auto led_error = StartChargeIndicator();
    if (led_error != ESP_OK) {
        ESP_LOGW(kTag, "Charge LED unavailable: %s", esp_err_to_name(led_error));
    }
}

esp_err_t WatcherAudio::ReadInputs(uint8_t& input) {
    const uint8_t reg = kInputRegister;
    return i2c_master_transmit_receive(expander_, &reg, sizeof(reg), &input, sizeof(input),
                                       kI2cTimeoutMs);
}

esp_err_t WatcherAudio::ReadControls(bool& pressed, ChargeState& charge) {
    uint8_t input = 0;
    ESP_RETURN_ON_ERROR(ReadInputs(input), kTag, "read controls");
    pressed = (input & kButtonMask) == 0;
    charge = ChargeFromInputs(input);
    const uint8_t charge_inputs = input & (kChargingMask | kStandbyMask | kUsbPowerMask);
    if (charge_inputs != last_charge_inputs_) {
        last_charge_inputs_ = charge_inputs;
        ESP_LOGI(kTag, "Charge status: usb=%u chrg_pin=%u standby_pin=%u led=%s",
                 (input & kUsbPowerMask) == 0 ? 1u : 0u,
                 (input & kChargingMask) != 0 ? 1u : 0u,
                 (input & kStandbyMask) != 0 ? 1u : 0u,
                 charge == ChargeState::Full ? "green" :
                 charge == ChargeState::Charging ? "red" : "off");
    }
    return ESP_OK;
}

int WatcherAudio::BatteryPercent() {
    if (battery_calibration_ == nullptr) {
        return -1;
    }
    constexpr int kSamples = 10;
    int total_mv = 0;
    for (int sample = 0; sample < kSamples; ++sample) {
        int raw = 0;
        int millivolts = 0;
        if (adc_oneshot_read(battery_adc_, kBatteryChannel, &raw) != ESP_OK ||
            adc_cali_raw_to_voltage(battery_calibration_, raw, &millivolts) != ESP_OK) {
            return -1;
        }
        total_mv += millivolts;
    }
    // The board divides VBAT with 62 and 20 kilohm resistors.
    const int vbat_mv = total_mv * 82 / (kSamples * 20);
    if (vbat_mv < 2500 || vbat_mv > 4500) {
        return -1;
    }
    const int percent = (-vbat_mv * vbat_mv + 9016 * vbat_mv - 19189000) / 10000;
    return std::clamp(percent, 0, 100);
}

esp_err_t WatcherAudio::PowerOff(void (*before_power_off)()) {
    uint8_t input = 0;
    ESP_RETURN_ON_ERROR(ReadInputs(input), kTag, "read USB power state");
    if ((input & kUsbPowerMask) == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    before_power_off();
    // Seeed's shutdown sequence releases the system power latch.
    return WriteExpander(kOutputRegister, kActiveOutputs & ~kSystemPower);
}

int WatcherAudio::Read(int16_t* samples, int count) {
    return esp_codec_dev_read(input_, samples, count * sizeof(*samples));
}

int WatcherAudio::SetSpeakerVolume(uint8_t volume) {
    return esp_codec_dev_set_out_vol(output_, volume);
}

int WatcherAudio::SetMicrophoneGain(uint8_t gain) {
    return esp_codec_dev_set_in_gain(input_, gain);
}

int WatcherAudio::Write(int16_t* samples, int count) {
    return esp_codec_dev_write(output_, samples, count * sizeof(*samples));
}
