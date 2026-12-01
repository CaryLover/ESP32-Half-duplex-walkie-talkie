#include "wifi_setup.h"

#include <cstdio>
#include <cstring>

#include "esp_random.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "nvs.h"
#include "sdkconfig.h"

namespace nationwide {
namespace {

constexpr char kNamespace[] = "walkie_network";
constexpr char kProfile[] = "wifi";
constexpr char kPendingReset[] = "reset";
constexpr TickType_t kSetupTimeout = pdMS_TO_TICKS(180000);
constexpr TickType_t kConnectTimeout = pdMS_TO_TICKS(16000);
constexpr char kPage[] =
    "<!doctype html><html lang=zh-CN><meta charset=utf-8>"
    "<meta name=viewport content=\"width=device-width,initial-scale=1\">"
    "<title>对讲机配网</title><style>body{font:1rem system-ui;max-width:26rem;margin:3rem auto;"
    "padding:0 1rem}label,input,button{display:block;margin:.7rem 0;padding:.45rem}</style>"
    "<h1>对讲机配网</h1><p>请输入 2.4 GHz Wi-Fi 或手机热点。提交后请查看对讲机屏幕。</p>"
    "<form action=/wifi method=post><label>Wi-Fi 名称<input name=ssid required maxlength=32></label>"
    "<label>密码<input name=pwd type=password maxlength=64 autocomplete=off></label>"
    "<button type=submit>连接</button></form></html>";

esp_err_t SaveProfile(const WifiProfile& profile) {
    nvs_handle_t handle;
    auto result = nvs_open(kNamespace, NVS_READWRITE, &handle);
    if (result == ESP_OK) {
        result = nvs_set_blob(handle, kProfile, &profile, sizeof(profile));
        if (result == ESP_OK) {
            result = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    return result;
}

int Hex(char value) {
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'A' && value <= 'F') return value - 'A' + 10;
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    return -1;
}

bool Decode(const char* first, const char* last, char* output, size_t size) {
    size_t length = 0;
    while (first != last) {
        char value = *first++;
        if (value == '+') {
            value = ' ';
        } else if (value == '%') {
            if (last - first < 2 || Hex(first[0]) < 0 || Hex(first[1]) < 0) return false;
            value = static_cast<char>(16 * Hex(first[0]) + Hex(first[1]));
            first += 2;
        }
        if (value == '\0' || length == size - 1) return false;
        output[length++] = value;
    }
    output[length] = '\0';
    return true;
}

bool Parse(char* body, WifiProfile& profile) {
    if (std::strncmp(body, "ssid=", 5) != 0) return false;
    const auto* end_ssid = std::strchr(body + 5, '&');
    if (end_ssid == nullptr || std::strncmp(end_ssid, "&pwd=", 5) != 0) return false;
    const auto* password = end_ssid + 5;
    return Decode(body + 5, end_ssid, profile.ssid, sizeof(profile.ssid)) && profile.Configured() &&
           Decode(password, password + std::strlen(password), profile.password, sizeof(profile.password));
}

}  // namespace

WifiProfile LoadWifiProfile() {
    WifiProfile profile{};
    nvs_handle_t handle;
    auto result = nvs_open(kNamespace, NVS_READONLY, &handle);
    if (result == ESP_OK) {
        size_t size = sizeof(profile);
        result = nvs_get_blob(handle, kProfile, &profile, &size);
        nvs_close(handle);
        if (result == ESP_OK) {
            profile.ssid[sizeof(profile.ssid) - 1] = '\0';
            profile.password[sizeof(profile.password) - 1] = '\0';
            return size == sizeof(profile) ? profile : WifiProfile{};
        }
    }
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        constexpr char ssid[] = CONFIG_WALKIE_NATIONAL_WIFI_SSID;
        constexpr char password[] = CONFIG_WALKIE_NATIONAL_WIFI_PASSWORD;
        if (sizeof(ssid) <= sizeof(profile.ssid) && sizeof(password) <= sizeof(profile.password)) {
            std::snprintf(profile.ssid, sizeof(profile.ssid), "%s", ssid);
            std::snprintf(profile.password, sizeof(profile.password), "%s", password);
            return profile;
        }
    }
    return {};
}

esp_err_t ConfigureStation(const WifiProfile& profile) {
    wifi_config_t config{};
    std::memcpy(config.sta.ssid, profile.ssid, std::strlen(profile.ssid));
    std::memcpy(config.sta.password, profile.password, std::strlen(profile.password));
    config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    return esp_wifi_set_config(WIFI_IF_STA, &config);
}

esp_err_t ResumeFactoryReset(const char* settings_namespace, uint16_t default_channels) {
    nvs_handle_t network;
    auto result = nvs_open(kNamespace, NVS_READONLY, &network);
    if (result == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (result != ESP_OK) return result;
    uint8_t pending = 0;
    result = nvs_get_u8(network, kPendingReset, &pending);
    nvs_close(network);
    if (result == ESP_ERR_NVS_NOT_FOUND || (result == ESP_OK && pending == 0)) return ESP_OK;
    if (result != ESP_OK) return result;

    nvs_handle_t settings;
    result = nvs_open(settings_namespace, NVS_READWRITE, &settings);
    if (result != ESP_OK) return result;
    result = nvs_erase_all(settings);
    if (result == ESP_OK) result = nvs_set_u16(settings, "channels", default_channels);
    if (result == ESP_OK) result = nvs_commit(settings);
    nvs_close(settings);
    if (result != ESP_OK) return result;

    // A saved empty profile suppresses credentials embedded by earlier builds.
    result = SaveProfile({});
    if (result != ESP_OK) return result;
    result = nvs_open(kNamespace, NVS_READWRITE, &network);
    if (result != ESP_OK) return result;
    result = nvs_erase_key(network, kPendingReset);
    if (result == ESP_OK) result = nvs_commit(network);
    nvs_close(network);
    return result;
}

esp_err_t RequestFactoryReset(const char* settings_namespace, uint16_t default_channels) {
    nvs_handle_t network;
    auto result = nvs_open(kNamespace, NVS_READWRITE, &network);
    if (result != ESP_OK) return result;
    result = nvs_set_u8(network, kPendingReset, 1);
    if (result == ESP_OK) result = nvs_commit(network);
    nvs_close(network);
    return result == ESP_OK ? ResumeFactoryReset(settings_namespace, default_channels) : result;
}

bool WifiSetup::Begin(TickType_t now) {
    if (pending_ == nullptr) pending_ = xQueueCreate(1, sizeof(WifiProfile));
    if (ap_ == nullptr) ap_ = esp_netif_create_default_wifi_ap();
    started_at_ = now;
    hotspot_.store(esp_random() % 1000000);
    password_.store(10000000 + esp_random() % 90000000);
    candidate_ = {};
    if (pending_ != nullptr) xQueueReset(pending_);
    running_ = ap_ != nullptr && pending_ != nullptr && StartPortal(SetupStatus::AccessPoint);
    return running_;
}

bool WifiSetup::StartPortal(SetupStatus status) {
    wifi_config_t config{};
    config.ap.ssid_len = std::snprintf(reinterpret_cast<char*>(config.ap.ssid), sizeof(config.ap.ssid),
                                      "TALKER-%06lu", static_cast<unsigned long>(hotspot_.load()));
    std::snprintf(reinterpret_cast<char*>(config.ap.password), sizeof(config.ap.password), "%08lu",
                  static_cast<unsigned long>(password_.load()));
    config.ap.authmode = WIFI_AUTH_WPA2_PSK;
    config.ap.channel = 1;
    config.ap.max_connection = 1;
    if (esp_wifi_set_mode(WIFI_MODE_APSTA) != ESP_OK ||
        esp_wifi_set_config(WIFI_IF_AP, &config) != ESP_OK) return false;
    httpd_config_t http = HTTPD_DEFAULT_CONFIG();
    http.max_open_sockets = 2;
    http.lru_purge_enable = true;
    http.recv_wait_timeout = 2;
    http.send_wait_timeout = 2;
    if (httpd_start(&server_, &http) != ESP_OK) return false;
    httpd_uri_t page{};
    page.uri = "/";
    page.method = HTTP_GET;
    page.handler = ServePage;
    httpd_uri_t submit{};
    submit.uri = "/wifi";
    submit.method = HTTP_POST;
    submit.handler = AcceptProfile;
    submit.user_ctx = this;
    if (httpd_register_uri_handler(server_, &page) != ESP_OK ||
        httpd_register_uri_handler(server_, &submit) != ESP_OK) {
        StopServer();
        return false;
    }
    accepting_.store(true);
    Show(status);
    return true;
}

void WifiSetup::StopServer() {
    accepting_.store(false);
    if (server_ != nullptr) {
        httpd_stop(server_);
        server_ = nullptr;
    }
}

esp_err_t WifiSetup::ServePage(httpd_req_t* request) {
    httpd_resp_set_type(request, "text/html; charset=utf-8");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_send(request, kPage, HTTPD_RESP_USE_STRLEN);
}

esp_err_t WifiSetup::AcceptProfile(httpd_req_t* request) {
    auto& setup = *static_cast<WifiSetup*>(request->user_ctx);
    char body[304]{};
    if (request->content_len == 0 || request->content_len >= sizeof(body)) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Invalid form length");
    }
    size_t offset = 0;
    while (offset < request->content_len) {
        const int count = httpd_req_recv(request, body + offset, request->content_len - offset);
        if (count <= 0) return ESP_FAIL;
        offset += count;
    }
    WifiProfile profile{};
    if (std::strlen(body) != request->content_len || !Parse(body, profile)) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Invalid Wi-Fi name or password");
    }
    if (!setup.accepting_.exchange(false)) {
        httpd_resp_set_status(request, "503 Service Unavailable");
        return httpd_resp_sendstr(request, "Already connecting");
    }
    httpd_resp_set_type(request, "text/plain; charset=utf-8");
    auto result = httpd_resp_send(request, "已收到。请查看对讲机屏幕。", HTTPD_RESP_USE_STRLEN);
    if (result == ESP_OK) {
        xQueueOverwrite(setup.pending_, &profile);
    } else {
        setup.accepting_.store(true);
    }
    return result;
}

void WifiSetup::Poll(TickType_t now, bool has_ip, bool disconnected) {
    if (now - started_at_ >= kSetupTimeout) {
        running_ = false;
        Show(SetupStatus::Failed);
        return;
    }
    if (!testing_) {
        if (xQueueReceive(pending_, &candidate_, 0) != pdTRUE) return;
        StopServer();
        testing_at_ = now;
        testing_ = ConfigureStation(candidate_) == ESP_OK && esp_wifi_connect() == ESP_OK;
        if (testing_) {
            Show(SetupStatus::Testing);
            return;
        }
    } else {
        if (has_ip) {
            if (SaveProfile(candidate_) == ESP_OK) {
                Show(SetupStatus::CheckingRelay);
            } else {
                Show(SetupStatus::Failed);
            }
            running_ = false;
            return;
        }
        if (!disconnected && now - testing_at_ < kConnectTimeout) return;
    }
    testing_ = false;
    candidate_ = {};
    esp_wifi_disconnect();
    esp_wifi_set_mode(WIFI_MODE_STA);
    if (!StartPortal(SetupStatus::Retry)) {
        running_ = false;
        Show(SetupStatus::Failed);
    }
}

void WifiSetup::End() {
    StopServer();
    esp_wifi_disconnect();
    esp_wifi_set_mode(WIFI_MODE_STA);
    if (pending_ != nullptr) xQueueReset(pending_);
    running_ = false;
    testing_ = false;
}

}  // namespace nationwide
