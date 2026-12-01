#include "passport_display.h"

#include <algorithm>

#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "freertos/task.h"
#include "passport_board.h"
#include "network_display.h"
#include "wifi_signal_icon.h"

namespace {

constexpr char kTag[] = "passport_display";
constexpr int kWidth = 240;
constexpr int kHeight = 320;
constexpr int kBandRows = 8;
constexpr size_t kBandBytes = kWidth * kBandRows * sizeof(uint16_t);
constexpr auto kBacklightMode = LEDC_LOW_SPEED_MODE;
constexpr auto kBacklightChannel = LEDC_CHANNEL_0;
constexpr auto kBacklightTimer = LEDC_TIMER_0;
constexpr uint32_t kBacklightDuty = 230;

constexpr uint16_t Color(uint32_t rgb) {
    return ((rgb >> 8) & 0xf800) | ((rgb >> 5) & 0x07e0) | ((rgb >> 3) & 0x001f);
}

constexpr auto kBackground = Color(0x0d1725);
constexpr auto kCard = Color(0x172538);
constexpr auto kRule = Color(0x2c3d53);
constexpr auto kText = Color(0xedf4fa);
constexpr auto kMuted = Color(0x9eadc0);
constexpr auto kAmber = Color(0xf8c272);
constexpr auto kGreen = Color(0x72e4bf);
constexpr auto kRed = Color(0xff8d79);
constexpr auto kBlue = Color(0x80b9ff);
constexpr auto kBatteryGreen = Color(0x72e496);
constexpr auto kBatteryOrange = Color(0xffa646);
constexpr auto kBatteryRed = Color(0xff7369);

struct Mask {
    int width;
    int height;
    const uint8_t* data;
};

#include "passport_display_masks.inc"

constexpr const Mask* kDigits[] = {
    &kDigit0, &kDigit1, &kDigit2, &kDigit3, &kDigit4,
    &kDigit5, &kDigit6, &kDigit7, &kDigit8, &kDigit9,
};

struct ModeStyle {
    const Mask& label;
    const Mask& hint;
    uint16_t color;
    int bars[5];
};

constexpr ModeStyle kModeStyles[] = {
    {kSearching, kSearchHint, kAmber, {5, 10, 16, 22, 28}},
    {kIdle, kIdleHint, kGreen, {5, 5, 16, 5, 5}},
    {kSending, kSendHint, kRed, {10, 21, 32, 26, 14}},
    {kReceiving, kReceiveHint, kBlue, {14, 26, 32, 21, 10}},
};

constexpr uint16_t Blend565(uint16_t foreground, uint16_t background, unsigned alpha) {
    const unsigned inverse = 15 - alpha;
    const unsigned red = ((foreground >> 11) * alpha + (background >> 11) * inverse + 7) / 15;
    const unsigned green = (((foreground >> 5) & 63) * alpha +
                            ((background >> 5) & 63) * inverse + 7) / 15;
    const unsigned blue = ((foreground & 31) * alpha + (background & 31) * inverse + 7) / 15;
    return (red << 11) | (green << 5) | blue;
}

struct Band {
    uint16_t* pixels;
    int top;

    void Rect(int x, int y, int width, int height, uint16_t color) const {
        const int left = std::max(0, x);
        const int right = std::min(kWidth, x + width);
        if (left >= right) {
            return;
        }
        const uint16_t wire_color = __builtin_bswap16(color);
        for (int row = std::max(top, y); row < std::min(top + kBandRows, y + height); ++row) {
            std::fill_n(pixels + (row - top) * kWidth + left, right - left, wire_color);
        }
    }

    void Text(const Mask& mask, int x, int y, uint16_t color, uint16_t background) const {
        for (int row = std::max(y, top); row < std::min(top + kBandRows, y + mask.height); ++row) {
            const auto offset = (row - y) * mask.width;
            for (int col = std::max(0, x); col < std::min(kWidth, x + mask.width); ++col) {
                const int index = offset + col - x;
                const uint8_t pair = mask.data[index / 2];
                const unsigned alpha = index % 2 == 0 ? pair >> 4 : pair & 15;
                if (alpha != 0) {
                    pixels[(row - top) * kWidth + col] =
                        __builtin_bswap16(Blend565(color, background, alpha));
                }
            }
        }
    }

    void Center(const Mask& mask, int x, int y, uint16_t color, uint16_t background) const {
        Text(mask, x - mask.width / 2, y - mask.height / 2, color, background);
    }

    static int NumberWidth(int value) {
        return kDigit0.width * (value < 10 ? 1 : value < 100 ? 2 : 3);
    }

    static constexpr int kChannelWidth = 2 * kDigit0.width;

    void Channel(uint8_t channel, int x, int y, uint16_t color, uint16_t background) const {
        Text(*kDigits[channel / 10], x, y, color, background);
        Text(*kDigits[channel % 10], x + kDigit0.width, y, color, background);
    }

    void Number(int value, int x, int y, uint16_t color, uint16_t background) const {
        int place = value < 10 ? 1 : value < 100 ? 10 : 100;
        while (place != 0) {
            Text(*kDigits[value / place], x, y, color, background);
            x += kDigit0.width;
            value %= place;
            place /= 10;
        }
    }
};

void DrawBattery(const Band& band, const DisplayState& state) {
    auto color = kMuted;
    if (state.charge == ChargeState::Charging) {
        color = kBatteryRed;
    } else if (state.charge == ChargeState::Full) {
        color = kBatteryGreen;
    } else if (state.battery_percent >= 0) {
        color = state.battery_percent <= 10 ? kBatteryRed :
                state.battery_percent <= 30 ? kBatteryOrange : kBatteryGreen;
    }
    band.Rect(199, 18, 26, 14, color);
    band.Rect(200, 19, 24, 12, kBackground);
    band.Rect(225, 22, 3, 6, color);
    if (state.battery_percent > 0) {
        const int percent = std::min(state.battery_percent, 100);
        band.Rect(201, 20, std::max(1, percent * 22 / 100), 10, color);
    }
    if (state.charge == ChargeState::Charging) {
        constexpr uint8_t kBolt[] = {
            0b00001100, 0b00011100, 0b00111000, 0b01110000, 0b11111110,
            0b00111100, 0b00111000, 0b01110000, 0b01100000, 0b10000000,
        };
        for (int row = 0; row < 10; ++row) {
            for (int x = 0; x < 8; ++x) {
                if (kBolt[row] & (0x80 >> x)) {
                    band.Rect(208 + x, 20 + row, 1, 1, Color(0xffffff));
                }
            }
        }
    }
}

void NetworkText(const Band& band, const char32_t* text, int center, int top, uint16_t color);

void DrawHome(const Band& band, const DisplayState& state) {
    const auto& style = kModeStyles[static_cast<unsigned>(state.mode)];
    band.Rect(12, 62, 216, 144, kCard);
    band.Rect(12, 62, 216, 2, style.color);
    for (int i = 0; i < 5; ++i) {
        band.Rect(99 + i * 9, 104 - style.bars[i] / 2, 5, style.bars[i], style.color);
    }
    band.Center(style.label, 120, 149, style.color, kCard);
    const auto* notice = nationwide::ConnectionNotice(state.talk_status, state.peer);
    if (notice != nullptr && state.mode != DisplayMode::Sending && state.mode != DisplayMode::Receiving) {
        NetworkText(band, notice, 120, 175, state.talk_status == nationwide::TalkStatus::Idle ? kMuted : kAmber);
    } else {
        band.Center(style.hint, 120, 182, kMuted, kCard);
    }

    const auto tile = [&](int x, const Mask& label, uint8_t channel) {
        band.Rect(x, 224, 103, 72, kCard);
        band.Center(label, x + 51, 244, kMuted, kCard);
        if (channel != 0) {
            band.Channel(channel, x + 51 - Band::kChannelWidth / 2, 261, kText, kCard);
        } else {
            band.Center(kDash, x + 51, 270, kText, kCard);
        }
    };
    tile(12, kWalkie, state.logical_channel);
    tile(125, kRadio, state.radio_channel);
}

struct SettingRow {
    SettingsItem item;
    const Mask& label;
    int value;
    const Mask* unit = nullptr;
};

void NetworkText(const Band& band, const char32_t* text, int center, int top, uint16_t color) {
    const int start = center - nationwide::NetworkTextWidth(text) / 2;
    for (int row = std::max(top, band.top);
         row < std::min(top + nationwide::kNetworkTextHeight, band.top + kBandRows); ++row) {
        nationwide::DrawNetworkTextRow(text, start, row - top, [&](int x) {
            band.Rect(x, row, 1, 1, color);
        });
    }
}

void DrawNetworkOption(const Band& band, const SettingsMenu& menu, SettingsItem item, int y) {
    const bool selected = menu.item == item;
    band.Rect(12, y, 216, 30, kCard);
    if (selected) band.Rect(12, y, 3, 30, kGreen);
    NetworkText(band, nationwide::NetworkSettingLabel(item), 120, y + 7, selected ? kGreen : kText);
}

void DrawSettings(const Band& band, const SettingsMenu& menu) {
    if (menu.phase == SettingsPhase::Confirm) {
        const bool reset = menu.item == SettingsItem::Factory;
        band.Rect(12, 85, 216, 140, kCard);
        NetworkText(band, reset ? U"恢复出厂设置" : U"远程对讲已恢复", 120, 104, kText);
        if (reset) NetworkText(band, U"将清除 Wi-Fi 和本机设置", 120, 132, kMuted);
        NetworkText(band, reset ? U"取消" : U"留在近距", 65, 184, menu.confirmed ? kMuted : kGreen);
        NetworkText(band, reset ? U"确认" : U"切换", 175, 184, menu.confirmed ? kAmber : kMuted);
        if (menu.save_failed) band.Center(kSaveError, 120, 259, kRed, kBackground);
        return;
    }
    if (menu.item >= SettingsItem::Network) {
        int y = 60;
        for (int item = static_cast<int>(SettingsItem::Network);
             item <= static_cast<int>(SettingsItem::Return); ++item, y += 34) {
            DrawNetworkOption(band, menu, static_cast<SettingsItem>(item), y);
        }
        band.Center(menu.save_failed ? kSaveError : kSelect, 120, 282,
                    menu.save_failed ? kRed : kMuted, kBackground);
        return;
    }
    const SettingRow rows[] = {
        {SettingsItem::Speaker, kSpeaker, menu.levels.speaker, &kPercent},
        {SettingsItem::Microphone, kMicrophone, menu.levels.microphone, &kDecibels},
        {SettingsItem::Radio, kRadio, menu.channels.rf},
        {SettingsItem::Walkie, kWalkie, menu.channels.walkie},
    };
    int y = 62;
    for (const auto& row : rows) {
        const bool selected = row.item == menu.item;
        const auto highlight = menu.Editing() ? kAmber : kGreen;
        const auto title_color = selected ? highlight : kText;
        band.Rect(12, y, 216, 35, kCard);
        if (selected) {
            band.Rect(12, y, 3, 35, highlight);
        }
        band.Text(row.label, 24, y + (35 - row.label.height) / 2, title_color, kCard);
        if (row.item == SettingsItem::Return) {
            band.Rect(203, y + 16, 10, 2, title_color);
            for (int step = 0; step < 4; ++step) {
                band.Rect(203 + step, y + 16 - step, 2, 2, title_color);
                band.Rect(203 + step, y + 16 + step, 2, 2, title_color);
            }
        } else if (row.item == SettingsItem::Radio && row.value == kAutoRadio) {
            band.Text(kAuto, 213 - kAuto.width, y + (35 - kAuto.height) / 2, title_color, kCard);
        } else if (row.item == SettingsItem::Radio || row.item == SettingsItem::Walkie) {
            band.Channel(row.value, 213 - Band::kChannelWidth, y + 8, title_color, kCard);
        } else {
            const int value_end = 213 - (row.unit ? row.unit->width : 0);
            band.Number(row.value, value_end - Band::NumberWidth(row.value), y + 8,
                        title_color, kCard);
            if (row.unit) {
                band.Text(*row.unit, value_end, y + 8, title_color, kCard);
            }
        }
        y += 41;
    }
    DrawNetworkOption(band, menu, SettingsItem::Network, y);
    if (menu.save_failed) {
        band.Center(kSaveError, 120, 282, kRed, kBackground);
    } else {
        band.Center(menu.Editing() ? kEdit : kSelect, 120, 282, kMuted, kBackground);
    }
}

void DrawBand(const Band& band, const DisplayState& state) {
    band.Rect(0, band.top, kWidth, kBandRows, kBackground);
    const bool settings_open = state.settings.Open();
    const auto& title = settings_open ? kSettings : kTitle;
    band.Text(title, 12, 25 - title.height / 2, kText, kBackground);
    DrawBattery(band, state);
    if (state.relay_connected) {
        for (int y = 0; y < nationwide::kRelayIconHeight; ++y) {
            for (int x = 0; x < nationwide::kRelayIconWidth; ++x) {
                if (nationwide::kRelayIconRows[y] & (uint32_t{1} << x)) {
                    band.Rect(137 + x, 19 + y, 1, 1, kGreen);
                }
            }
        }
    }
    if (state.wifi_signal != 0) {
        for (int y = 0; y < nationwide::kWifiIconHeight; ++y) {
            for (int x = 0; x < nationwide::kWifiIconWidth; ++x) {
                const auto level = nationwide::WifiIconPixel(x, y);
                if (level != 0) {
                    band.Rect(175 + x, 18 + y, 1, 1, level <= state.wifi_signal ? kBlue : kRule);
                }
            }
        }
    }
    band.Rect(12, 50, 216, 1, kRule);
    if (state.setup.status != nationwide::SetupStatus::Idle) {
        band.Rect(12, 68, 216, 218, kCard);
        nationwide::DrawSetupLines(state.setup, [&](int line, const char32_t* value) {
            NetworkText(band, value, 120, 85 + 34 * line, line == 0 ? kGreen : kText);
        });
    } else if (settings_open) {
        DrawSettings(band, state.settings);
    } else {
        DrawHome(band, state);
        if (!state.relay_connected && state.mode != DisplayMode::Searching) {
            NetworkText(band, state.wifi_configured ? U"近距" : U"近距 · 未配网", 120, 299, kMuted);
        }
    }
}

bool OnColorTransferDone(esp_lcd_panel_io_handle_t, esp_lcd_panel_io_event_data_t*, void* arg) {
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(static_cast<SemaphoreHandle_t>(arg), &woken);
    return woken == pdTRUE;
}

esp_err_t InitPanel(esp_lcd_panel_io_handle_t io, esp_lcd_panel_handle_t panel) {
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(panel), kTag, "reset panel");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(panel), kTag, "initialize panel");

    // The Passport ST7789P3 module requires its own power, porch and gamma values.
    constexpr struct {
        uint8_t command;
        uint8_t data[14];
        uint8_t size;
    } kPanelCommands[] = {
        {0xB2, {0x05, 0x05, 0x00, 0x33, 0x33}, 5},
        {0xB7, {0x35}, 1},
        {0xBB, {0x21}, 1},
        {0xC0, {0x2C}, 1},
        {0xC2, {0x01}, 1},
        {0xC3, {0x0B}, 1},
        {0xC4, {0x20}, 1},
        {0xC6, {0x0F}, 1},
        {0xD0, {0xA7, 0xA1}, 2},
        {0xD0, {0xA4, 0xA1}, 2},
        {0xD6, {0xA1}, 1},
        {0xE0, {0xD0, 0x04, 0x08, 0x0A, 0x09, 0x05, 0x2D, 0x43,
                0x49, 0x09, 0x16, 0x15, 0x26, 0x2B}, 14},
        {0xE1, {0xD0, 0x03, 0x09, 0x0A, 0x0A, 0x06, 0x2E, 0x44,
                0x40, 0x3A, 0x15, 0x15, 0x26, 0x2A}, 14},
    };
    for (const auto& cmd : kPanelCommands) {
        ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(io, cmd.command, cmd.data, cmd.size),
                            kTag, "set ST7789P3 register");
    }
    vTaskDelay(std::max<TickType_t>(1, pdMS_TO_TICKS(10)));
    ESP_RETURN_ON_ERROR(esp_lcd_panel_invert_color(panel, true), kTag, "invert panel colors");
    return esp_lcd_panel_disp_on_off(panel, true);
}

}  // namespace

PassportDisplay::~PassportDisplay() {
    if (backlight_ready_) {
        ledc_stop(kBacklightMode, kBacklightChannel, 0);
    }
    if (panel_) {
        esp_lcd_panel_del(panel_);
    }
    if (io_) {
        esp_lcd_panel_io_del(io_);
    }
    if (bus_ready_) {
        spi_bus_free(SPI2_HOST);
    }
    if (transfer_done_) {
        vSemaphoreDelete(transfer_done_);
    }
    heap_caps_free(pixels_);
}

esp_err_t PassportDisplay::Start() {
    pixels_ = static_cast<uint16_t*>(heap_caps_malloc(kBandBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
    transfer_done_ = xSemaphoreCreateBinary();
    if (!pixels_ || !transfer_done_) {
        return ESP_ERR_NO_MEM;
    }
    spi_bus_config_t bus = {};
    bus.sclk_io_num = GPIO_NUM_8;
    bus.mosi_io_num = GPIO_NUM_9;
    bus.miso_io_num = GPIO_NUM_NC;
    bus.quadwp_io_num = GPIO_NUM_NC;
    bus.quadhd_io_num = GPIO_NUM_NC;
    bus.data4_io_num = GPIO_NUM_NC;
    bus.data5_io_num = GPIO_NUM_NC;
    bus.data6_io_num = GPIO_NUM_NC;
    bus.data7_io_num = GPIO_NUM_NC;
    bus.max_transfer_sz = kBandBytes;
    ESP_RETURN_ON_ERROR(spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO), kTag, "start LCD SPI");
    bus_ready_ = true;

    esp_lcd_panel_io_spi_config_t io_config = {};
    io_config.cs_gpio_num = GPIO_NUM_1;
    io_config.dc_gpio_num = GPIO_NUM_20;
    io_config.pclk_hz = 40'000'000;
    io_config.trans_queue_depth = 1;
    io_config.lcd_cmd_bits = 8;
    io_config.lcd_param_bits = 8;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi(SPI2_HOST, &io_config, &io_), kTag, "attach LCD SPI");

    esp_lcd_panel_io_callbacks_t callbacks = {};
    callbacks.on_color_trans_done = OnColorTransferDone;
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_register_event_callbacks(io_, &callbacks, transfer_done_),
                        kTag, "register LCD transfer callback");

    esp_lcd_panel_dev_config_t config = {};
    config.reset_gpio_num = GPIO_NUM_NC;
    config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
    config.bits_per_pixel = 16;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_st7789(io_, &config, &panel_), kTag, "attach ST7789P3");
    return InitPanel(io_, panel_);
}

esp_err_t PassportDisplay::StartBacklight() {
    ledc_timer_config_t timer = {};
    timer.speed_mode = kBacklightMode;
    timer.duty_resolution = LEDC_TIMER_8_BIT;
    timer.timer_num = kBacklightTimer;
    timer.freq_hz = 5'000;
    timer.clk_cfg = LEDC_AUTO_CLK;
    ESP_RETURN_ON_ERROR(ledc_timer_config(&timer), kTag, "start backlight timer");

    ledc_channel_config_t channel = {};
    channel.gpio_num = GPIO_NUM_21;
    channel.speed_mode = kBacklightMode;
    channel.channel = kBacklightChannel;
    channel.timer_sel = kBacklightTimer;
    ESP_RETURN_ON_ERROR(ledc_channel_config(&channel), kTag, "start backlight PWM");
    backlight_ready_ = true;
    return ESP_OK;
}

esp_err_t PassportDisplay::SetBacklight(bool enabled) {
    if (!backlight_ready_) {
        return ESP_ERR_INVALID_STATE;
    }
    ESP_RETURN_ON_ERROR(ledc_set_duty(kBacklightMode, kBacklightChannel,
                                     enabled ? kBacklightDuty : 0), kTag, "set backlight PWM");
    return ledc_update_duty(kBacklightMode, kBacklightChannel);
}

esp_err_t PassportDisplay::Draw(const DisplayState& state) {
    if (!panel_) {
        return ESP_ERR_INVALID_STATE;
    }
    static_assert(kHeight % kBandRows == 0);
    for (int y = 0; y < kHeight; y += kBandRows) {
        DrawBand({pixels_, y}, state);
        ESP_RETURN_ON_ERROR(esp_lcd_panel_draw_bitmap(panel_, 0, y, kWidth, y + kBandRows, pixels_),
                            kTag, "submit LCD band");
        // The DMA queue still owns pixels_ until the final color transaction completes.
        xSemaphoreTake(transfer_done_, portMAX_DELAY);
    }
    return ESP_OK;
}
