#include "passport_board.h"

#include <algorithm>
#include <limits>

#include <driver/i2s_std.h>
#include <esp_adc/adc_cali_scheme.h>
#include <esp_codec_dev_defaults.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "passport_packet.h"
#include "watcher_audio_menu.h"

namespace {

constexpr auto kKeyChannel = ADC_CHANNEL_0;  // GPIO0
constexpr auto kKeyAttenuation = ADC_ATTEN_DB_12;
constexpr int kKeySamples = 4;
constexpr int kUpMaxMv = 150;
constexpr int kDownMaxMv = 447;
constexpr int kOkMaxMv = 1900;
constexpr int kI2cSpeedHz = 100000;
constexpr int kAnalogMicGainStep = 6;
constexpr int kMicBoostQ12 = 5786;  // +3 dB = 1.4125 × 4096

esp_codec_dev_handle_t OpenAudioCodec(i2c_master_bus_handle_t bus) {
    i2s_chan_handle_t tx = nullptr;
    i2s_chan_handle_t rx = nullptr;
    i2s_chan_config_t channels = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    channels.dma_desc_num = PassportBoard::kDmaBufferCount;
    channels.dma_frame_num = walkie::kFrameSamples;
    channels.auto_clear_after_cb = true;
    ESP_ERROR_CHECK(i2s_new_channel(&channels, &tx, &rx));

    const i2s_std_config_t i2s_config = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(walkie::kSampleRate),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                       I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = GPIO_NUM_6,
            .bclk = GPIO_NUM_5,
            .ws = GPIO_NUM_3,
            .dout = GPIO_NUM_2,
            .din = GPIO_NUM_4,
            .invert_flags = {},
        },
    };
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx, &i2s_config));
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(rx, &i2s_config));
    ESP_ERROR_CHECK(i2s_channel_enable(tx));
    ESP_ERROR_CHECK(i2s_channel_enable(rx));

    audio_codec_i2c_cfg_t control_config = {};
    control_config.port = I2C_NUM_0;
    control_config.addr = ES8311_CODEC_DEFAULT_ADDR;
    control_config.bus_handle = bus;
    control_config.clock_speed_hz = kI2cSpeedHz;
    const auto* control = audio_codec_new_i2c_ctrl(&control_config);
    ESP_ERROR_CHECK(control != nullptr ? ESP_OK : ESP_ERR_NO_MEM);

    // Hold the ES8311 digital blocks in reset before normal codec initialization.
    uint8_t reset = 0x1f;
    ESP_ERROR_CHECK(control->write_reg(control, 0x00, 1, &reset, 1));
    vTaskDelay(pdMS_TO_TICKS(5) + 1);

    es8311_codec_cfg_t codec_config = {};
    codec_config.ctrl_if = control;
    codec_config.codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH;
    codec_config.pa_pin = GPIO_NUM_NC;  // Passport's amplifier is hardwired on.
    codec_config.use_mclk = true;
    codec_config.hw_gain.pa_voltage = 5.0f;
    codec_config.hw_gain.codec_dac_voltage = 3.3f;
    codec_config.no_dac_ref = true;
    const auto* codec = es8311_codec_new(&codec_config);
    ESP_ERROR_CHECK(codec != nullptr ? ESP_OK : ESP_FAIL);

    audio_codec_i2s_cfg_t data_config = {};
    data_config.port = I2S_NUM_0;
    data_config.rx_handle = rx;
    data_config.tx_handle = tx;
    const auto* data = audio_codec_new_i2s_data(&data_config);
    ESP_ERROR_CHECK(data != nullptr ? ESP_OK : ESP_ERR_NO_MEM);

    esp_codec_dev_cfg_t device_config = {
        .dev_type = ESP_CODEC_DEV_TYPE_IN_OUT,
        .codec_if = codec,
        .data_if = data,
    };
    auto device = esp_codec_dev_new(&device_config);
    ESP_ERROR_CHECK(device != nullptr ? ESP_OK : ESP_ERR_NO_MEM);

    esp_codec_dev_sample_info_t format = {};
    format.bits_per_sample = 16;
    format.channel = 1;
    format.sample_rate = walkie::kSampleRate;
    ESP_ERROR_CHECK(esp_codec_dev_open(device, &format));
    return device;
}

}  // namespace

void PassportBoard::Start() {
    i2c_master_bus_config_t bus_config = {};
    bus_config.i2c_port = I2C_NUM_0;
    bus_config.sda_io_num = GPIO_NUM_10;
    bus_config.scl_io_num = GPIO_NUM_7;
    bus_config.clk_source = I2C_CLK_SRC_DEFAULT;
    bus_config.glitch_ignore_cnt = 7;
    bus_config.flags.enable_internal_pullup = true;
    i2c_master_bus_handle_t bus = nullptr;
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_config, &bus));

    codec_ = OpenAudioCodec(bus);
    constexpr AudioLevels defaults{};
    ESP_ERROR_CHECK(SetSpeakerVolume(defaults.speaker));
    ESP_ERROR_CHECK(SetMicrophoneGain(defaults.microphone));

    battery_.emplace(bus);
    if (!battery_->Initialize()) {
        battery_.reset();
    }

    adc_oneshot_unit_init_cfg_t adc_config = {};
    adc_config.unit_id = ADC_UNIT_1;
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&adc_config, &adc_));
    const adc_oneshot_chan_cfg_t key_config = {
        .atten = kKeyAttenuation,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    ESP_ERROR_CHECK(adc_oneshot_config_channel(adc_, kKeyChannel, &key_config));
    const adc_cali_curve_fitting_config_t calibration = {
        .unit_id = ADC_UNIT_1,
        .chan = kKeyChannel,
        .atten = kKeyAttenuation,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    ESP_ERROR_CHECK(adc_cali_create_scheme_curve_fitting(&calibration, &adc_calibration_));
}

esp_err_t PassportBoard::ReadKey(PassportKey& key) {
    int total = 0;
    for (int n = 0; n < kKeySamples; ++n) {
        int raw = 0;
        const auto status = adc_oneshot_read(adc_, kKeyChannel, &raw);
        if (status != ESP_OK) {
            return status;
        }
        total += raw;
    }
    int millivolts = 0;
    const auto status = adc_cali_raw_to_voltage(adc_calibration_, total / kKeySamples, &millivolts);
    if (status != ESP_OK) {
        return status;
    }
    if (millivolts < kUpMaxMv) {
        key = PassportKey::Up;
    } else if (millivolts < kDownMaxMv) {
        key = PassportKey::Down;
    } else if (millivolts < kOkMaxMv) {
        key = PassportKey::Ok;
    } else {
        key = PassportKey::None;
    }
    return ESP_OK;
}

BatteryStatus PassportBoard::ReadBattery() {
    return {battery_ ? battery_->GetBatteryLevel() : -1, ChargeState::Unknown};
}

int PassportBoard::SetSpeakerVolume(uint8_t volume) {
    return esp_codec_dev_set_out_vol(codec_, volume);
}

int PassportBoard::SetMicrophoneGain(uint8_t gain) {
    // The ES8311 driver takes 6 dB steps, so apply the intermediate 3 dB in PCM.
    const auto result = esp_codec_dev_set_in_gain(codec_, gain - gain % kAnalogMicGainStep);
    if (result == ESP_CODEC_DEV_OK) {
        boost_microphone_.store(gain % kAnalogMicGainStep != 0, std::memory_order_relaxed);
    }
    return result;
}

int PassportBoard::Read(int16_t* samples, int count) {
    const auto result = esp_codec_dev_read(codec_, samples, count * sizeof(*samples));
    if (result == ESP_CODEC_DEV_OK && boost_microphone_.load(std::memory_order_relaxed)) {
        constexpr int kMin = std::numeric_limits<int16_t>::min();
        constexpr int kMax = std::numeric_limits<int16_t>::max();
        for (int n = 0; n < count; ++n) {
            const int amplified = samples[n] * kMicBoostQ12 / 4096;
            samples[n] = static_cast<int16_t>(std::clamp(amplified, kMin, kMax));
        }
    }
    return result;
}

int PassportBoard::Write(int16_t* samples, int count) {
    return esp_codec_dev_write(codec_, samples, count * sizeof(*samples));
}
