#include "watcher_display.h"
#include "watcher_audio.h"

#include <algorithm>
#include <cstddef>
#include <cstring>

#include "arrow_icon.h"
#include "driver/ledc.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "network_display.h"
#include "relay_icon.h"
#include "wifi_signal_icon.h"

namespace {

constexpr char kTag[] = "WatcherDisplay";
constexpr int kBandRows = 8;
constexpr int kClockHz = 40 * 1000 * 1000;
constexpr int kBacklightPin = 8;
constexpr int kBacklightDuty = 512;
constexpr int kBatteryY = 29;
constexpr int kBatteryX = 183;
constexpr int kBatteryWidth = 42;
constexpr int kBatteryHeight = 16;
constexpr int kTitleIconGap = 12;
constexpr int kRelayIconSize = 29;
constexpr int kWifiIconScale = 2;
constexpr int kWifiIconHeight = kWifiIconScale * nationwide::kWifiIconHeight;
constexpr uint8_t kWriteCommand = 0x02;
constexpr uint8_t kWritePixels = 0x32;
constexpr uint8_t kColumnAddress = 0x2a;
constexpr uint8_t kRowAddress = 0x2b;
constexpr uint8_t kMemoryWrite = 0x2c;

struct PanelInitCommand {
    uint8_t command;
    uint8_t parameters[4];
    uint8_t size;
    uint8_t delay_ms;
};

struct PixelRun {
    uint16_t count;
    uint16_t pixel;
};

#include "spd2010_init.inc"
#include "watcher_ui_assets.inc"

constexpr int kRelayIconX = kHomeTitleX - kHomeTitleHalfWidth - kTitleIconGap - kRelayIconSize;
constexpr int kWifiIconX = kHomeTitleX + kHomeTitleHalfWidth + kTitleIconGap;
constexpr const PixelRun* kFrames[] = {kSearching, kIdle, kSending, kReceiving};
constexpr size_t kBandBytes = kDisplaySize * kBandRows * sizeof(uint16_t);
static_assert(kDisplaySize % 4 == 0);
static_assert(kDigitY + kDigitHeight <= kDisplaySize);
static_assert(kRadioX + 2 * kDigitWidth <= kDisplaySize);

constexpr uint64_t SpiAddress(uint8_t opcode, uint8_t command) {
    return (static_cast<uint64_t>(opcode) << 24) | (static_cast<uint64_t>(command) << 8);
}

void PutNumber(uint16_t* pixels, int x, int row, uint8_t value) {
    const unsigned left = value == 0 ? 10 : value / 10;
    const unsigned right = value == 0 ? 10 : value % 10;
    const int offset = row * kDigitWidth;
    std::copy_n(kDigits[left] + offset, kDigitWidth, pixels + x);
    std::copy_n(kDigits[right] + offset, kDigitWidth, pixels + x + kDigitWidth);
}

constexpr uint16_t Color565(uint8_t red, uint8_t green, uint8_t blue) {
    const uint16_t value = ((red & 0xf8) << 8) | ((green & 0xfc) << 3) | (blue >> 3);
    return static_cast<uint16_t>((value << 8) | (value >> 8));
}

void PutBattery(uint16_t* pixels, int row, int percent, ChargeState charge) {
    constexpr auto kRed = Color565(255, 115, 105);
    constexpr auto kOrange = Color565(255, 166, 70);
    constexpr auto kGreen = Color565(114, 228, 150);
    constexpr auto kUnknown = Color565(158, 173, 192);
    auto color = kUnknown;
    if (charge == ChargeState::Charging) {
        color = kRed;
    } else if (charge == ChargeState::Full) {
        color = kGreen;
    } else if (percent >= 0) {
        color = percent <= 10 ? kRed : percent <= 30 ? kOrange : kGreen;
    }
    uint16_t* battery = pixels + kBatteryX;
    if (row < 2 || row >= kBatteryHeight - 2) {
        std::fill_n(battery, kBatteryWidth, color);
    } else {
        std::fill_n(battery, 2, color);
        std::fill_n(battery + kBatteryWidth - 2, 2, color);
        if (percent > 0 && row >= 4 && row < kBatteryHeight - 4) {
            constexpr int kFillWidth = kBatteryWidth - 8;
            const int width = std::max(1, kFillWidth * std::min(percent, 100) / 100);
            std::fill_n(battery + 4, width, color);
        }
    }
    if (row >= 5 && row < kBatteryHeight - 5) {
        std::fill_n(battery + kBatteryWidth, 4, color);
    }
    constexpr uint8_t kBolt[] = {
        0b00001100, 0b00011100, 0b00111000, 0b01110000, 0b11111110,
        0b00111100, 0b00111000, 0b01110000, 0b01100000, 0b10000000,
    };
    constexpr int kBoltTop = 3;
    if (charge == ChargeState::Charging && row >= kBoltTop && row < kBoltTop + 10) {
        auto* bolt = battery + (kBatteryWidth - 8) / 2;
        const uint8_t bits = kBolt[row - kBoltTop];
        for (int x = 0; x < 8; ++x) {
            if (bits & (0x80 >> x)) {
                bolt[x] = Color565(255, 255, 255);
            }
        }
    }
}

void PutWifiSignal(uint16_t* pixels, int row, uint8_t signal) {
    for (int x = 0; x < nationwide::kWifiIconWidth; ++x) {
        const auto level = nationwide::WifiIconPixel(x, row / kWifiIconScale);
        if (level != 0) {
            const auto color = level <= signal ? Color565(128, 185, 255) : Color565(44, 61, 83);
            std::fill_n(pixels + kWifiIconX + x * kWifiIconScale, kWifiIconScale, color);
        }
    }
}

void PutRelayStatus(uint16_t* pixels, int row) {
    const uint32_t bits = nationwide::kRelayIconRows[row * nationwide::kRelayIconHeight / kRelayIconSize];
    for (int x = 0; x < kRelayIconSize; ++x) {
        if (bits & (uint32_t{1} << (x * nationwide::kRelayIconWidth / kRelayIconSize))) {
            pixels[kRelayIconX + x] = Color565(26, 250, 41);
        }
    }
}

struct MenuLabel {
    int width;
    int height;
    const uint8_t* bits;
};

#include "watcher_audio_menu_labels.inc"

constexpr int kMenuX = 65;
constexpr int kMenuY = 67;
constexpr int kMenuWidth = 282;
constexpr int kMenuHeight = 278;
constexpr int kMenuCenter = kMenuX + kMenuWidth / 2;
constexpr uint16_t kMenuText = Color565(237, 244, 250);
constexpr uint16_t kMenuMuted = Color565(158, 173, 192);
constexpr uint16_t kMenuAccent = Color565(114, 228, 191);

void PutMenuLabel(uint16_t* pixels, int row, int x, int y, const MenuLabel& label, uint16_t color) {
    if (row < y || row >= y + label.height) {
        return;
    }
    const uint8_t* mask = label.bits + (row - y) * ((label.width + 7) / 8);
    for (int i = 0; i < label.width; ++i) {
        if ((mask[i / 8] >> (7 - i % 8)) & 1) {
            pixels[x + i] = color;
        }
    }
}

void PutRoundedRow(uint16_t* pixels, int row, int x, int y, int width, int height,
                   int radius, uint16_t color) {
    if (row < y || row >= y + height) {
        return;
    }
    const int distance = std::min(row - y, y + height - 1 - row);
    int inset = 0;
    if (distance < radius) {
        const int dy = radius - distance - 1;
        while ((radius - inset - 1) * (radius - inset - 1) + dy * dy >= radius * radius) {
            ++inset;
        }
    }
    std::fill_n(pixels + x + inset, width - 2 * inset, color);
}

void PutMenuValue(uint16_t* pixels, int row, int right, int y, uint8_t value,
                  const MenuLabel* unit, uint16_t color) {
    constexpr const MenuLabel* digits[] = {&kAudioDigit0, &kAudioDigit1, &kAudioDigit2, &kAudioDigit3,
                                            &kAudioDigit4, &kAudioDigit5, &kAudioDigit6, &kAudioDigit7,
                                            &kAudioDigit8, &kAudioDigit9};
    int x = right;
    if (unit != nullptr) {
        x -= unit->width;
        PutMenuLabel(pixels, row, x, y + 3, *unit, color);
        x -= 4;
    }
    do {
        const auto& digit = *digits[value % 10];
        x -= digit.width;
        PutMenuLabel(pixels, row, x, y, digit, color);
        value /= 10;
    } while (value != 0);
}

constexpr int kMenuRowX = kMenuX + 15;
constexpr int kMenuRowWidth = kMenuWidth - 30;
constexpr int kMenuRowHeight = 36;
constexpr int kNetworkMenuFirstRow = kMenuY + 42;
constexpr int kNetworkMenuRowStride = 41;
constexpr int kMenuTextX = kMenuRowX + 15;
constexpr int kMenuValueRight = kMenuRowX + kMenuRowWidth - 15;

uint16_t PutMenuCard(uint16_t* pixels, int row, int y, bool selected, bool editing) {
    const auto highlight = editing ? Color565(248, 194, 114) : kMenuAccent;
    PutRoundedRow(pixels, row, kMenuRowX, y, kMenuRowWidth, kMenuRowHeight, 10,
                  selected ? highlight : Color565(54, 76, 97));
    PutRoundedRow(pixels, row, kMenuRowX + 1, y + 1, kMenuRowWidth - 2, kMenuRowHeight - 2, 9,
                  selected ? Color565(30, 56, 69) : Color565(25, 41, 57));
    if (selected && row >= y + 8 && row < y + kMenuRowHeight - 8) {
        std::fill_n(pixels + kMenuRowX + 3, 3, highlight);
    }
    return selected ? highlight : kMenuText;
}

void PutSettingsRow(uint16_t* pixels, int row, int y, SettingsItem item, const MenuLabel& caption,
                    uint8_t value, const MenuLabel* unit, int max, const SettingsMenu& menu) {
    if (row < y || row >= y + kMenuRowHeight) return;
    const bool selected = menu.item == item;
    const auto color = PutMenuCard(pixels, row, y, selected, menu.Editing());
    const int label_y = y + (max == 0 ? 10 : 6);
    PutMenuLabel(pixels, row, kMenuTextX, label_y, caption, color);
    if (item == SettingsItem::Radio && value == kAutoRadio) {
        PutMenuLabel(pixels, row, kMenuValueRight - kAutoLabel.width, label_y, kAutoLabel, color);
    } else {
        PutMenuValue(pixels, row, kMenuValueRight, label_y, value, unit, color);
    }
    if (max != 0 && row >= y + 28 && row < y + 31) {
        constexpr int kTrackWidth = kMenuRowWidth - 30;
        std::fill_n(pixels + kMenuTextX, kTrackWidth, Color565(50, 71, 90));
        std::fill_n(pixels + kMenuTextX, kTrackWidth * value / max, selected ? color : kMenuMuted);
    }
}

void BlendPixel(uint16_t* pixels, int x, uint16_t color, unsigned alpha) {
    pixels[x] = alpha == 15 ? color : __builtin_bswap16(
        nationwide::Blend565(__builtin_bswap16(color), __builtin_bswap16(pixels[x]), alpha));
}

void PutNetworkTextLeft(uint16_t* pixels, int row, int x, int right, int y,
                        const char32_t* text, uint16_t color) {
    nationwide::DrawNetworkTextRow(text, x, row - y, [&](int column, unsigned alpha) {
        BlendPixel(pixels, column, color, alpha);
    }, right);
}

void PutNetworkText(uint16_t* pixels, int row, int x, int y, const char32_t* text, uint16_t color) {
    const int width = std::min(nationwide::NetworkTextWidth(text), kMenuWidth - 30);
    PutNetworkTextLeft(pixels, row, x - width / 2, x - width / 2 + width, y, text, color);
}

void PutMenuText(uint16_t* pixels, int row, int x, int y, const char32_t* text, uint16_t color) {
    const auto* mask = nationwide::FindMenuCaption(kMenuCaptions, text);
    if (mask && mask->width <= kMenuWidth - 30) {
        PutMenuLabel(pixels, row, x - mask->width / 2, y + (16 - mask->height) / 2, *mask, color);
    } else {
        PutNetworkText(pixels, row, x, y - nationwide::kNetworkCjkTop, text, color);
    }
}

void PutActionRow(uint16_t* pixels, int row, int y, const char32_t* label, const char32_t* value,
                  bool selected, bool editing = false,
                  const char* address = nullptr, int address_offset = 0) {
    if (row < y || row >= y + kMenuRowHeight) return;
    const auto color = PutMenuCard(pixels, row, y, selected, editing);
    constexpr int kTextTop = (kMenuRowHeight - nationwide::kNetworkTextHeight) / 2;
    const bool arrow = std::u32string_view(value) == nationwide::kMenuArrow;
    const auto& arrow_mask = nationwide::kWatcherArrow;
    const auto* caption = nationwide::FindMenuCaption(kMenuCaptions, label);
    const auto* value_caption = nationwide::FindMenuCaption(kMenuCaptions, value);
    const int label_width = caption ? caption->width : nationwide::NetworkTextWidth(label);
    const int value_width = address ? nationwide::NetworkTextWidth(address) : arrow ? arrow_mask.width
        : value_caption ? value_caption->width : nationwide::NetworkTextWidth(value);
    const int available = nationwide::ActionValueWidth(kMenuValueRight - kMenuTextX, label_width);
    const int width = std::min(available, value_width);
    const int split = kMenuValueRight - width;
    const int label_right = width ? split - nationwide::kActionGap : kMenuValueRight;
    if (caption && kMenuTextX + caption->width <= label_right) {
        PutMenuLabel(pixels, row, kMenuTextX, y + 10, *caption, color);
    } else {
        PutNetworkTextLeft(pixels, row, kMenuTextX, label_right, y + kTextTop, label, color);
    }
    if (address) {
        nationwide::DrawAddressRow(address, split, kMenuValueRight, row - y - kTextTop, address_offset,
            [&](int column, unsigned alpha) { BlendPixel(pixels, column, color, alpha); });
    } else if (arrow) {
        const int arrow_row = row - y - (kMenuRowHeight - arrow_mask.height) / 2;
        if (arrow_row >= 0 && arrow_row < arrow_mask.height) {
            nationwide::DrawCoverageRow(arrow_mask.data, arrow_mask.width, split, arrow_row,
                                        [&](int column, unsigned alpha) { BlendPixel(pixels, column, color, alpha); });
        }
    } else if (value_caption && width == value_width) {
        PutMenuLabel(pixels, row, split, y + 10, *value_caption, color);
    } else {
        PutNetworkTextLeft(pixels, row, split, kMenuValueRight, y + kTextTop, value, color);
    }
}

bool PutMenuPanel(uint16_t* pixels, int row) {
    for (int x = 0; x < kDisplaySize; ++x) {
        const uint16_t rgb = (pixels[x] << 8) | (pixels[x] >> 8);
        const uint16_t dimmed = (rgb & 0xf7de) >> 1;
        pixels[x] = (dimmed << 8) | (dimmed >> 8);
    }
    if (row < kMenuY || row >= kMenuY + kMenuHeight) return false;
    PutRoundedRow(pixels, row, kMenuX, kMenuY, kMenuWidth, kMenuHeight, 24, Color565(58, 83, 108));
    PutRoundedRow(pixels, row, kMenuX + 1, kMenuY + 1, kMenuWidth - 2, kMenuHeight - 2,
                  23, Color565(14, 28, 44));
    return true;
}

void PutSettingsMenu(uint16_t* pixels, int row, const DisplayState& state) {
    const auto& menu = state.settings;
    if (!PutMenuPanel(pixels, row)) return;
    PutMenuLabel(pixels, row, kMenuCenter - kSettingsTitle.width / 2, kMenuY + 13,
                 kSettingsTitle, kMenuText);
    if (menu.phase == SettingsPhase::Confirm) {
        const bool reset = menu.item == SettingsItem::Factory;
        PutMenuText(pixels, row, kMenuCenter, kMenuY + 74,
                       reset ? U"恢复出厂设置" : U"远程对讲已恢复", kMenuText);
        if (reset) {
            PutMenuText(pixels, row, kMenuCenter, kMenuY + 104, U"将清除 Wi-Fi 和本机设置", kMenuMuted);
        }
        PutMenuText(pixels, row, kMenuCenter - 56, kMenuY + 166,
                       reset ? U"取消" : U"留在近距", menu.confirmed ? kMenuMuted : kMenuAccent);
        PutMenuText(pixels, row, kMenuCenter + 56, kMenuY + 166,
                       reset ? U"确认" : U"切换", menu.confirmed ? kMenuAccent : kMenuMuted);
        if (menu.save_failed) {
            PutMenuLabel(pixels, row, kMenuCenter - kSaveFailedHint.width / 2,
                         kMenuY + 253, kSaveFailedHint, Color565(255, 141, 121));
        }
        return;
    }
    constexpr const MenuLabel* captions[] = {&kSpeakerLabel, &kMicrophoneLabel, &kRadioLabel, &kWalkieLabel};
    constexpr const MenuLabel* units[] = {&kPercentUnit, &kDecibelUnit, nullptr, nullptr};
    constexpr int maxima[] = {kSpeakerMax, kMicrophoneMax, 0, 0};
    const uint8_t values[] = {menu.levels.speaker, menu.levels.microphone, menu.channels.rf, menu.channels.walkie};
    const int first = nationwide::SettingsFirstRow(menu.item);
    int y = kMenuY + 42;
    for (int index = first; index < first + 5 && index <= static_cast<int>(SettingsItem::Return); ++index, y += 41) {
        const auto item = static_cast<SettingsItem>(index);
        if (item < SettingsItem::Network) {
            PutSettingsRow(pixels, row, y, item, *captions[index], values[index], units[index], maxima[index], menu);
        } else {
            const bool mode_row = item == SettingsItem::TalkMode;
            const auto* value = mode_row ? nationwide::TalkModeLabel(menu, state.online_selected)
                                         : nationwide::kMenuArrow;
            PutActionRow(pixels, row, y, nationwide::NetworkSettingLabel(item), value,
                         menu.item == item, mode_row && menu.EditingTalkMode());
        }
    }
    if (menu.EditingTalkMode() && !menu.save_failed) {
        PutMenuText(pixels, row, kMenuCenter, kMenuY + 253, U"滚动调整 · 按下确认", kMenuMuted);
        return;
    }
    if (menu.EditingTalkMode() && menu.remote_mode) {
        PutMenuText(pixels, row, kMenuCenter, kMenuY + 253, U"远距不可用，请检查配置", Color565(255, 141, 121));
        return;
    }
    const auto* connection_hint = nationwide::TalkModeConnectionHint(
        state.online_selected, state.relay_connected, state.talk_status);
    if (!menu.Editing() && !menu.save_failed && connection_hint) {
        PutMenuText(pixels, row, kMenuCenter, kMenuY + 253, connection_hint,
                    state.online_selected ? kMenuMuted : Color565(255, 141, 121));
        return;
    }
    const auto& hint = menu.save_failed ? kSaveFailedHint :
                       menu.Editing() ? kEditHint :
                       menu.item == SettingsItem::Return ? kReturnHint : kSelectHint;
    const auto hint_color = menu.save_failed ? Color565(255, 141, 121) : kMenuMuted;
    PutMenuLabel(pixels, row, kMenuCenter - hint.width / 2, kMenuY + 253, hint, hint_color);
}

void PutNetworkMenu(uint16_t* pixels, int row, const nationwide::NetworkMenuView& menu) {
    if (!PutMenuPanel(pixels, row)) return;
    const auto status = menu.error ? Color565(255, 141, 121) : kMenuText;
    PutMenuText(pixels, row, kMenuCenter, kMenuY + 14, menu.title, status);
    for (int i = 0; i < menu.count; ++i) {
        const auto& option = menu.rows[i];
        PutActionRow(pixels, row, kNetworkMenuFirstRow + i * kNetworkMenuRowStride,
                     option.label, option.value, option.selected, false,
                     i == menu.address_row ? menu.address : nullptr, menu.address_offset);
    }
    PutMenuText(pixels, row, kMenuCenter, kMenuY + 253, menu.hint,
                menu.error ? status : kMenuMuted);
}

}  // namespace

void WatcherDisplay::AnimateAddress(nationwide::NetworkMenuView& menu, TickType_t now) {
    nationwide::UpdateAddressScroll(menu, now, kMenuValueRight - kMenuTextX, kMenuCaptions);
}

WatcherDisplay::~WatcherDisplay() {
    if (backlight_ready_) {
        ledc_stop(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 0);
    }
    if (spi_ != nullptr) {
        spi_bus_remove_device(spi_);
    }
    if (bus_ready_) {
        spi_bus_free(SPI3_HOST);
    }
    heap_caps_free(pixels_);
}

esp_err_t WatcherDisplay::Start() {
    pixels_ = static_cast<uint16_t*>(heap_caps_malloc(kBandBytes, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    ESP_RETURN_ON_FALSE(pixels_ != nullptr, ESP_ERR_NO_MEM, kTag, "allocate LCD DMA buffer");

    spi_bus_config_t bus{};
    bus.sclk_io_num = 7;
    bus.data0_io_num = 9;
    bus.data1_io_num = 1;
    bus.data2_io_num = 14;
    bus.data3_io_num = 13;
    bus.data4_io_num = -1;
    bus.data5_io_num = -1;
    bus.data6_io_num = -1;
    bus.data7_io_num = -1;
    bus.max_transfer_sz = kBandBytes;
    bus.flags = SPICOMMON_BUSFLAG_QUAD;
    ESP_RETURN_ON_ERROR(spi_bus_initialize(SPI3_HOST, &bus, SPI_DMA_CH_AUTO), kTag, "initialize LCD bus");
    bus_ready_ = true;

    spi_device_interface_config_t device{};
    device.address_bits = 32;
    device.mode = 3;
    device.clock_speed_hz = kClockHz;
    device.spics_io_num = 45;
    device.queue_size = 1;
    device.flags = SPI_DEVICE_HALFDUPLEX;
    ESP_RETURN_ON_ERROR(spi_bus_add_device(SPI3_HOST, &device, &spi_), kTag, "attach LCD");

    ESP_RETURN_ON_ERROR(Command(0x01), kTag, "reset LCD");
    vTaskDelay(pdMS_TO_TICKS(20));
    const uint8_t user_page[] = {0x20, 0x10, 0x00};
    const uint8_t orientation = 0x00;
    const uint8_t rgb565 = 0x55;
    ESP_RETURN_ON_ERROR(Command(0xff, user_page, sizeof(user_page)), kTag, "select LCD registers");
    ESP_RETURN_ON_ERROR(Command(0x36, &orientation, 1), kTag, "set LCD orientation");
    ESP_RETURN_ON_ERROR(Command(0x3a, &rgb565, 1), kTag, "set LCD pixel format");
    for (const auto& command : kPanelInit) {
        ESP_RETURN_ON_ERROR(Command(command.command, command.parameters, command.size), kTag, "init LCD");
        if (command.delay_ms != 0) {
            vTaskDelay(pdMS_TO_TICKS(command.delay_ms));
        }
    }
    ESP_RETURN_ON_ERROR(Command(0x36, &orientation, 1), kTag, "apply LCD orientation");
    ESP_RETURN_ON_ERROR(Command(0x29), kTag, "turn on LCD");
    return ESP_OK;
}

esp_err_t WatcherDisplay::StartBacklight() {
    ledc_timer_config_t timer{};
    timer.speed_mode = LEDC_LOW_SPEED_MODE;
    timer.duty_resolution = LEDC_TIMER_10_BIT;
    timer.timer_num = LEDC_TIMER_0;
    timer.freq_hz = 5000;
    timer.clk_cfg = LEDC_AUTO_CLK;
    ESP_RETURN_ON_ERROR(ledc_timer_config(&timer), kTag, "configure backlight timer");

    ledc_channel_config_t channel{};
    channel.gpio_num = kBacklightPin;
    channel.speed_mode = LEDC_LOW_SPEED_MODE;
    channel.channel = LEDC_CHANNEL_0;
    channel.timer_sel = LEDC_TIMER_0;
    channel.duty = 0;
    ESP_RETURN_ON_ERROR(ledc_channel_config(&channel), kTag, "enable backlight");
    backlight_ready_ = true;
    return ESP_OK;
}

esp_err_t WatcherDisplay::SetBacklight(bool enabled) {
    const uint32_t duty = enabled ? kBacklightDuty : 0;
    ESP_RETURN_ON_ERROR(ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty),
                        kTag, "set backlight duty");
    return ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

esp_err_t WatcherDisplay::Command(uint8_t command, const uint8_t* data, unsigned size) {
    spi_transaction_t transaction{};
    transaction.addr = SpiAddress(kWriteCommand, command);
    if (size != 0) {
        transaction.flags = SPI_TRANS_USE_TXDATA;
        transaction.length = size * 8;
        std::memcpy(transaction.tx_data, data, size);
    }
    return spi_device_polling_transmit(spi_, &transaction);
}

esp_err_t WatcherDisplay::WriteBand(int y, int rows) {
    const int end_y = y + rows - 1;
    const uint8_t window[] = {
        static_cast<uint8_t>(y >> 8), static_cast<uint8_t>(y),
        static_cast<uint8_t>(end_y >> 8), static_cast<uint8_t>(end_y),
    };
    ESP_RETURN_ON_ERROR(Command(kRowAddress, window, sizeof(window)), kTag, "set LCD row window");

    spi_transaction_t transaction{};
    transaction.flags = SPI_TRANS_MODE_QIO;
    transaction.addr = SpiAddress(kWritePixels, kMemoryWrite);
    transaction.length = kDisplaySize * rows * sizeof(uint16_t) * 8;
    transaction.tx_buffer = pixels_;
    return spi_device_transmit(spi_, &transaction);
}

esp_err_t WatcherDisplay::Draw(const DisplayState& state, const DisplayState* previous) {
    constexpr int kLastColumn = kDisplaySize - 1;
    const uint8_t columns[] = {0, 0, kLastColumn >> 8, kLastColumn & 0xff};
    ESP_RETURN_ON_ERROR(Command(kColumnAddress, columns, sizeof(columns)), kTag, "set LCD column window");

    const bool redraw_all = !previous || !state.SameBody(*previous);
    const bool redraw_indicators = previous && !state.SameIndicators(*previous);
    const bool redraw_address = previous && state.network.address_row >= 0 &&
                                state.network.address_offset != previous->network.address_offset;
    const int address_y = kNetworkMenuFirstRow + state.network.address_row * kNetworkMenuRowStride;
    const bool menu_open = state.network.title != nullptr || state.settings.Open();
    const int icon_center_y = menu_open ? kBatteryY + kBatteryHeight / 2 : kHomeTitleY;
    const int relay_y = icon_center_y - kRelayIconSize / 2;
    const int wifi_y = icon_center_y - kWifiIconHeight / 2;
    const int indicators_begin = std::min({kBatteryY, wifi_y, relay_y});
    const int indicators_end = std::max({kBatteryY + kBatteryHeight, wifi_y + kWifiIconHeight,
                                         relay_y + kRelayIconSize});
    const int last_row = redraw_all ? kDisplaySize : std::max(redraw_indicators ? indicators_end : 0,
                                                            redraw_address ? address_y + kMenuRowHeight : 0);
    auto* run = kFrames[static_cast<unsigned>(state.mode)];
    unsigned remaining = run->count;
    for (int y = 0; y < last_row; y += kBandRows) {
        const int rows = std::min(kBandRows, kDisplaySize - y);
        const bool redraw_band = redraw_all ||
            (redraw_indicators && y + rows > indicators_begin && y < indicators_end) ||
            (redraw_address && y + rows > address_y && y < address_y + kMenuRowHeight);
        const unsigned size = kDisplaySize * rows;
        for (unsigned offset = 0; offset < size;) {
            if (remaining == 0) {
                remaining = (++run)->count;
            }
            const unsigned count = std::min(remaining, size - offset);
            if (redraw_band) std::fill_n(pixels_ + offset, count, run->pixel);
            remaining -= count;
            offset += count;
        }
        if (!redraw_band) continue;
        for (int row = std::max(y, kDigitY); row < std::min(y + rows, kDigitY + kDigitHeight); ++row) {
            auto* line = pixels_ + (row - y) * kDisplaySize;
            PutNumber(line, kChannelX, row - kDigitY, state.logical_channel);
            PutNumber(line, kRadioX, row - kDigitY, state.radio_channel);
        }
        for (int row = std::max(y, kBatteryY); row < std::min(y + rows, kBatteryY + kBatteryHeight); ++row) {
            PutBattery(pixels_ + (row - y) * kDisplaySize, row - kBatteryY, state.battery_percent,
                       state.charge);
        }
        if (state.wifi_connected) {
            for (int row = std::max(y, wifi_y); row < std::min(y + rows, wifi_y + kWifiIconHeight); ++row) {
                PutWifiSignal(pixels_ + (row - y) * kDisplaySize, row - wifi_y, state.wifi_signal);
            }
        }
        if (state.relay_connected) {
            for (int row = std::max(y, relay_y); row < std::min(y + rows, relay_y + kRelayIconSize); ++row) {
                PutRelayStatus(pixels_ + (row - y) * kDisplaySize, row - relay_y);
            }
        }
        if (state.network.title != nullptr) {
            for (int row = y; row < y + rows; ++row) {
                PutNetworkMenu(pixels_ + (row - y) * kDisplaySize, row, state.network);
            }
        } else if (state.settings.Open()) {
            for (int row = y; row < y + rows; ++row) {
                PutSettingsMenu(pixels_ + (row - y) * kDisplaySize, row, state);
            }
        } else if (state.mode != DisplayMode::Sending && state.mode != DisplayMode::Receiving) {
            const auto* notice = FindHomeNoticeMask(nationwide::ConnectionNotice(state.talk_status, state.peer));
            const bool near_idle = state.mode == DisplayMode::Idle && !state.relay_connected;
            const auto& range = state.relay_connected ? kHomeFar : kHomeNear;
            const auto range_color = state.relay_connected ? kHomeIdleColor : Color565(255, 115, 105);
            const auto notice_color = state.talk_status == nationwide::TalkStatus::Idle
                ? kMenuMuted : Color565(248, 194, 114);
            for (int row = y; row < y + rows; ++row) {
                auto* line = pixels_ + (row - y) * kDisplaySize;
                if (state.mode == DisplayMode::Idle) {
                    PutMenuLabel(line, row, kHomeRangeX, kHomeIdleY - range.height / 2, range, range_color);
                }
                if (notice) {
                    if (row >= kHomeHintClearTop && row < kHomeHintClearBottom) {
                        std::fill_n(line + kHomeHintClearX, kHomeHintClearWidth, kHomeBackground);
                    }
                    PutMenuLabel(line, row, kHomeHintX - notice->width / 2,
                                 kHomeHintY - notice->height / 2, *notice, notice_color);
                } else if (near_idle && !state.wifi_configured) {
                    PutMenuLabel(line, row, (kDisplaySize - kHomeNoWifi.width) / 2,
                                 kHomeWifiHintY - kHomeNoWifi.height / 2, kHomeNoWifi, kMenuMuted);
                }
            }
        }
        ESP_RETURN_ON_ERROR(WriteBand(y, rows), kTag, "write LCD pixels");
    }
    return ESP_OK;
}
