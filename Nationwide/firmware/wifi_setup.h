#pragma once

#include <atomic>
#include <cstdint>

#include "esp_err.h"
#include "esp_http_server.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

namespace nationwide {

enum class SetupStatus : uint8_t {
    Idle, Starting, AccessPoint, Retry, Testing, Saved, Failed,
};

inline constexpr char kSetupHotspotPassword[] = "88888888";

struct WifiProfile {
    char ssid[33]{};
    char password[65]{};
    uint8_t wpa2 = 0;

    bool Configured() const { return ssid[0] != '\0'; }
};

esp_err_t ConfigureStation(const WifiProfile& profile);
esp_err_t RequestFactoryReset(const char* settings_namespace, uint16_t default_channels);
esp_err_t ResumeFactoryReset(const char* settings_namespace, uint16_t default_channels);

struct RemoteProfile {
    char host[254] = "mqtt.liqihr.com";
    char username[33]{};
    char password[129]{};
    uint16_t registration_port = 1883;
    uint16_t voice_port = 40100;
    char dns[16] = "114.114.114.114";

    bool ValidAddress() const;
    bool Valid() const;
};

struct NetworkProfiles {
    WifiProfile wifi{};
    RemoteProfile remote{};
    bool remote_saved = false;
};

NetworkProfiles LoadNetworkProfiles();

class WifiSetup {
public:
    bool Begin(TickType_t now);
    void Poll(TickType_t now, bool has_ip, bool disconnected);
    void End();
    bool Active() const { return running_; }
    SetupStatus Status() const { return status_.load(); }
    void Show(SetupStatus status) { status_.store(status); }
    uint32_t HotspotSuffix() const { return hotspot_.load(); }

private:
    bool StartPortal(SetupStatus status);
    void StopServer();
    void Save(TickType_t now);
    static esp_err_t ServePage(httpd_req_t* request);
    static esp_err_t AcceptProfiles(httpd_req_t* request);

    std::atomic<SetupStatus> status_{SetupStatus::Idle};
    std::atomic<uint32_t> hotspot_{0};
    std::atomic<bool> accepting_{false};
    esp_netif_t* ap_ = nullptr;
    httpd_handle_t server_ = nullptr;
    QueueHandle_t pending_ = nullptr;
    NetworkProfiles current_{};
    NetworkProfiles candidate_{};
    char token_[33]{};
    TickType_t started_at_ = 0;
    TickType_t testing_at_ = 0;
    bool running_ = false;
};

}  // namespace nationwide
