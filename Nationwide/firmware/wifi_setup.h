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
    Idle, Starting, AccessPoint, Testing, Retry, CheckingRelay, RemoteReady, WifiOnly, Failed,
};

struct SetupView {
    SetupStatus status = SetupStatus::Idle;
    uint32_t hotspot = 0;
    uint32_t password = 0;

    bool operator==(const SetupView& other) const {
        return status == other.status && hotspot == other.hotspot && password == other.password;
    }
};

struct WifiProfile {
    char ssid[33]{};
    char password[65]{};

    bool Configured() const { return ssid[0] != '\0'; }
};

WifiProfile LoadWifiProfile();
esp_err_t ConfigureStation(const WifiProfile& profile);
esp_err_t RequestFactoryReset(const char* settings_namespace, uint16_t default_channels);
esp_err_t ResumeFactoryReset(const char* settings_namespace, uint16_t default_channels);

class WifiSetup {
public:
    bool Begin(TickType_t now);
    void Poll(TickType_t now, bool has_ip, bool disconnected);
    void End();
    bool Active() const { return running_; }
    const WifiProfile& SavedProfile() const { return candidate_; }
    SetupView View() const { return {status_.load(), hotspot_.load(), password_.load()}; }
    void Show(SetupStatus status) { status_.store(status); }

private:
    bool StartPortal(SetupStatus status);
    void StopServer();
    static esp_err_t ServePage(httpd_req_t* request);
    static esp_err_t AcceptProfile(httpd_req_t* request);

    std::atomic<SetupStatus> status_{SetupStatus::Idle};
    std::atomic<uint32_t> hotspot_{0};
    std::atomic<uint32_t> password_{0};
    std::atomic<bool> accepting_{false};
    esp_netif_t* ap_ = nullptr;
    httpd_handle_t server_ = nullptr;
    QueueHandle_t pending_ = nullptr;
    WifiProfile candidate_{};
    TickType_t started_at_ = 0;
    TickType_t testing_at_ = 0;
    bool testing_ = false;
    bool running_ = false;
};

}  // namespace nationwide
