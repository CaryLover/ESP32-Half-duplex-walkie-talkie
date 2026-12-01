#pragma once

#include <cstdint>

#include "esp_err.h"
#include "esp_lcd_types.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "watcher_audio_menu.h"
#include "wifi_setup.h"

enum class ChargeState : uint8_t;
namespace nationwide {
enum class PeerStatus : uint8_t;
enum class TalkStatus : uint8_t;
}
enum class DisplayMode : uint8_t { Searching, Idle, Sending, Receiving };

struct DisplayState {
    DisplayMode mode;
    uint8_t logical_channel;
    uint8_t radio_channel;
    int battery_percent;
    SettingsMenu settings;
    ChargeState charge;
    uint8_t wifi_signal;
    bool relay_connected;
    bool wifi_configured;
    nationwide::SetupView setup;
    nationwide::PeerStatus peer;
    nationwide::TalkStatus talk_status;

    bool operator==(const DisplayState& other) const {
        return mode == other.mode && logical_channel == other.logical_channel &&
               radio_channel == other.radio_channel && battery_percent == other.battery_percent &&
               settings.Pack() == other.settings.Pack() && charge == other.charge &&
               wifi_signal == other.wifi_signal && relay_connected == other.relay_connected &&
               wifi_configured == other.wifi_configured && setup == other.setup &&
               peer == other.peer && talk_status == other.talk_status;
    }
};

class PassportDisplay {
public:
    PassportDisplay() = default;
    PassportDisplay(const PassportDisplay&) = delete;
    PassportDisplay& operator=(const PassportDisplay&) = delete;
    ~PassportDisplay();

    esp_err_t Start();
    esp_err_t StartBacklight();
    esp_err_t SetBacklight(bool enabled);
    esp_err_t Draw(const DisplayState& state);

private:
    esp_lcd_panel_io_handle_t io_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;
    SemaphoreHandle_t transfer_done_ = nullptr;
    uint16_t* pixels_ = nullptr;
    bool bus_ready_ = false;
    bool backlight_ready_ = false;
};
