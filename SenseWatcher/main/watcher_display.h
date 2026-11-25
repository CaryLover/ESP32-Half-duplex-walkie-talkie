#pragma once

#include <cstdint>

#include "driver/spi_master.h"
#include "esp_err.h"
#include "watcher_audio_menu.h"

enum class ChargeState : uint8_t;

enum class DisplayMode : uint8_t {
    Searching,
    Idle,
    Sending,
    Receiving,
};

struct DisplayState {
    DisplayMode mode;
    uint8_t logical_channel;
    uint8_t radio_channel;
    int battery_percent;
    SettingsMenu settings;
    ChargeState charge;

    bool operator==(const DisplayState& other) const {
        return mode == other.mode && logical_channel == other.logical_channel &&
               radio_channel == other.radio_channel && battery_percent == other.battery_percent &&
               settings.Pack() == other.settings.Pack() && charge == other.charge;
    }
};

class WatcherDisplay {
public:
    ~WatcherDisplay();

    esp_err_t Start();
    esp_err_t Draw(const DisplayState& state);
    esp_err_t StartBacklight();
    esp_err_t SetBacklight(bool enabled);

private:
    esp_err_t Command(uint8_t command, const uint8_t* data = nullptr, unsigned size = 0);
    esp_err_t WriteBand(int y, int rows);

    spi_device_handle_t spi_ = nullptr;
    uint16_t* pixels_ = nullptr;
    bool bus_ready_ = false;
    bool backlight_ready_ = false;
};
