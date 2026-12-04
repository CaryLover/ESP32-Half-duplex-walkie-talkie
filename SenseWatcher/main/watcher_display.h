#pragma once

#include <cstdint>

#include "driver/spi_master.h"
#include "esp_err.h"
#include "watcher_audio_menu.h"
#include "network_menu.h"

enum class ChargeState : uint8_t;
namespace nationwide {
enum class PeerStatus : uint8_t;
enum class TalkStatus : uint8_t;
}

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
    uint8_t wifi_signal;
    bool wifi_connected;
    bool relay_connected;
    bool online_selected;
    bool wifi_configured;
    nationwide::NetworkMenuView network;
    nationwide::PeerStatus peer;
    nationwide::TalkStatus talk_status;

    bool SameBody(const DisplayState& other) const {
        return mode == other.mode && logical_channel == other.logical_channel &&
               radio_channel == other.radio_channel && settings.Pack() == other.settings.Pack() &&
               relay_connected == other.relay_connected && online_selected == other.online_selected &&
               wifi_configured == other.wifi_configured && network.revision == other.network.revision &&
               peer == other.peer && talk_status == other.talk_status;
    }

    bool SameIndicators(const DisplayState& other) const {
        return battery_percent == other.battery_percent && charge == other.charge &&
               wifi_connected == other.wifi_connected && wifi_signal == other.wifi_signal;
    }

    bool operator==(const DisplayState& other) const {
        return SameBody(other) && SameIndicators(other) && network.address_offset == other.network.address_offset;
    }
};

class WatcherDisplay {
public:
    ~WatcherDisplay();

    esp_err_t Start();
    esp_err_t Draw(const DisplayState& state, const DisplayState* previous);
    static void AnimateAddress(nationwide::NetworkMenuView& menu, TickType_t now);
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
