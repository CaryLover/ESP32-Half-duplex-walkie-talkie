#include "wifi_setup.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include <string_view>

#include "esp_random.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "nvs.h"
#include "sdkconfig.h"

namespace nationwide {
namespace {

constexpr char kNamespace[] = "walkie_network";
constexpr char kWifiKey[] = "wifi";
constexpr char kRemoteKey[] = "remote";
constexpr char kProfilesKey[] = "profiles_v1";
constexpr char kPendingReset[] = "reset";
constexpr TickType_t kSetupTimeout = pdMS_TO_TICKS(180000);
constexpr TickType_t kConnectTimeout = pdMS_TO_TICKS(16000);

template <size_t Size>
void CopyDefault(char (&target)[Size], const char* value) {
    if (std::strlen(value) < Size) std::strcpy(target, value);
}

esp_err_t SaveBlob(const char* key, const void* data, size_t size) {
    nvs_handle_t handle;
    auto result = nvs_open(kNamespace, NVS_READWRITE, &handle);
    if (result == ESP_OK) {
        result = nvs_set_blob(handle, key, data, size);
        if (result == ESP_OK) result = nvs_commit(handle);
        nvs_close(handle);
    }
    return result;
}

esp_err_t ReadBlob(const char* key, void* data, size_t& size) {
    nvs_handle_t handle;
    auto result = nvs_open(kNamespace, NVS_READONLY, &handle);
    if (result == ESP_OK) {
        result = nvs_get_blob(handle, key, data, &size);
        nvs_close(handle);
    }
    return result;
}

esp_err_t SaveProfiles(const NetworkProfiles& profiles) {
    return SaveBlob(kProfilesKey, &profiles, sizeof(profiles));
}

bool Alphanumeric(char c) {
    return ('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z') || ('0' <= c && c <= '9');
}

bool ValidHostname(const char* host) {
    unsigned length = 0;
    char previous = '\0';
    for (const char* cursor = host; *cursor; ++cursor) {
        const char c = *cursor;
        if (c == '.') {
            if (length == 0 || previous == '-') return false;
            length = 0;
        } else if ((!Alphanumeric(c) && (c != '-' || length == 0)) || ++length > 63) {
            return false;
        }
        previous = c;
    }
    return previous != '\0' && previous != '-';
}

bool ValidWpa2Password(const char* password) {
    const auto length = std::strlen(password);
    if (length == 64) {
        return std::all_of(password, password + length, [](char value) {
            return ('0' <= value && value <= '9') || ('a' <= value && value <= 'f') ||
                   ('A' <= value && value <= 'F');
        });
    }
    return length >= 8 && length <= 63 &&
           std::all_of(password, password + length, [](char value) { return ' ' <= value && value <= '~'; });
}

WifiProfile LoadLegacyWifi() {
    WifiProfile profile{};
    size_t size = sizeof(profile);
    const auto result = ReadBlob(kWifiKey, &profile, size);
    if (result == ESP_OK && (size == sizeof(profile) || size == offsetof(WifiProfile, wpa2))) {
        profile.ssid[sizeof(profile.ssid) - 1] = '\0';
        profile.password[sizeof(profile.password) - 1] = '\0';
        return profile;
    }
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        CopyDefault(profile.ssid, CONFIG_WALKIE_NATIONAL_WIFI_SSID);
        CopyDefault(profile.password, CONFIG_WALKIE_NATIONAL_WIFI_PASSWORD);
        return profile;
    }
    return {};
}

bool ValidDnsAddress(const char* address) {
    std::string_view remaining(address);
    uint32_t ipv4 = 0;
    for (int i = 0; i < 4; ++i) {
        const auto dot = remaining.find('.');
        if ((dot == std::string_view::npos) != (i == 3)) return false;
        const auto octet = remaining.substr(0, dot);
        if (octet.empty() || octet.size() > 3 || (octet.size() > 1 && octet.front() == '0')) return false;
        unsigned value = 0;
        const auto* end = octet.data() + octet.size();
        const auto result = std::from_chars(octet.data(), end, value);
        if (result.ec != std::errc{} || result.ptr != end || value > 255) return false;
        ipv4 = (ipv4 << 8) | value;
        if (i != 3) remaining.remove_prefix(dot + 1);
    }
    return ipv4 != 0 && ipv4 != UINT32_MAX;
}

bool ValidUsername(const char* username) {
    return *username && std::strcmp(username, "_relay") != 0 &&
           std::all_of(username, username + std::strlen(username), [](char c) {
               return Alphanumeric(c) || c == '-' || c == '_';
           });
}

RemoteProfile LoadLegacyRemote(bool& saved) {
    RemoteProfile profile{};
    size_t size = sizeof(profile);
    const auto result = ReadBlob(kRemoteKey, &profile, size);
    const bool found = result == ESP_OK && (size == sizeof(profile) || size == offsetof(RemoteProfile, dns));
    saved = found;
    if (found) {
        profile.host[sizeof(profile.host) - 1] = '\0';
        profile.username[sizeof(profile.username) - 1] = '\0';
        profile.password[sizeof(profile.password) - 1] = '\0';
        profile.dns[sizeof(profile.dns) - 1] = '\0';
        return profile;
    }
    profile = {};
    if (CONFIG_WALKIE_NATIONAL_MQTT_HOST[0]) CopyDefault(profile.host, CONFIG_WALKIE_NATIONAL_MQTT_HOST);
    CopyDefault(profile.username, CONFIG_WALKIE_NATIONAL_DEVICE_ID);
    CopyDefault(profile.password, CONFIG_WALKIE_NATIONAL_MQTT_PASSWORD);
    profile.registration_port = CONFIG_WALKIE_NATIONAL_MQTT_PORT;
    profile.voice_port = CONFIG_WALKIE_NATIONAL_UDP_PORT;
    return profile;
}

}  // namespace

bool RemoteProfile::ValidAddress() const {
    return ValidHostname(host) && ValidDnsAddress(dns) && registration_port != 0 && voice_port != 0;
}

bool RemoteProfile::Valid() const {
    return ValidAddress() && ValidUsername(username);
}

NetworkProfiles LoadNetworkProfiles() {
    NetworkProfiles profiles{};
    size_t size = sizeof(profiles);
    if (ReadBlob(kProfilesKey, &profiles, size) == ESP_OK && size == sizeof(profiles)) return profiles;
    profiles.wifi = LoadLegacyWifi();
    profiles.remote = LoadLegacyRemote(profiles.remote_saved);
    return profiles;
}

esp_err_t ConfigureStation(const WifiProfile& profile) {
    wifi_config_t config{};
    std::memcpy(config.sta.ssid, profile.ssid, std::strlen(profile.ssid));
    std::memcpy(config.sta.password, profile.password, std::strlen(profile.password));
    config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    if (profile.wpa2) config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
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
    auto profiles = LoadNetworkProfiles();
    profiles.wifi = {};
    result = SaveProfiles(profiles);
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

namespace {

constexpr size_t kMaxFormSize = 2048;
constexpr char kFormHead[] = R"html(<!doctype html>
<html lang="zh-CN"><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>全国对讲设置</title>
<style>
:root{font:16px system-ui,sans-serif;color:#173029;background:#f3f6f4}
body{max-width:34rem;margin:auto;padding:1.5rem}
h1{font-size:1.75rem}h2{font-size:1.2rem;margin:0 0 .8rem}
section{background:#fff;border:1px solid #d7e2dc;border-radius:12px;padding:1rem;margin-bottom:1rem}
label{display:block;margin-bottom:.8rem}
input{display:block;width:100%;box-sizing:border-box;padding:.6rem;margin-top:.25rem;font:inherit;
border:1px solid #9bada4;border-radius:6px;color:inherit}
p{line-height:1.55;font-size:.9rem;color:#40564c}
button{border:0;border-radius:8px;padding:.75rem 1rem;background:#146048;color:#fff;font:inherit;width:100%}
</style>
<h1>全国对讲设置</h1>
<form action="/configure" method="post" autocomplete="off">
<section><h2>WIFI 设置</h2>
<p>填写家用 2.4 GHz Wi-Fi 或手机热点。名称不变时，密码留空会保留已保存的密码。</p>
)html";
constexpr char kRemoteHead[] = R"html(</section><section><h2>远程对讲</h2>
<p>使用这台设备的 MQTT 用户名。用户名不变时，密码留空会保留已保存的密码。只设置 Wi-Fi 时，可以暂不填写 MQTT 用户名和密码。</p>
)html";

esp_err_t Send(httpd_req_t* request, const char* chunk) {
    return httpd_resp_sendstr_chunk(request, chunk);
}

esp_err_t Input(httpd_req_t* request, const char* name, const char* label, const char* value,
                unsigned limit, const char* type = "text", const char* extra = "") {
    char escaped[6 * sizeof(RemoteProfile::host)]{};
    char* next = escaped;
    for (const char* cursor = value; *cursor; ++cursor) {
        const char* replacement = nullptr;
        switch (*cursor) {
        case '&': replacement = "&amp;"; break;
        case '"': replacement = "&quot;"; break;
        case '<': replacement = "&lt;"; break;
        case '>': replacement = "&gt;"; break;
        default: *next++ = *cursor; continue;
        }
        const auto length = std::strlen(replacement);
        std::memcpy(next, replacement, length);
        next += length;
    }
    char input[6 * sizeof(RemoteProfile::host) + 192];
    const int length = std::snprintf(input, sizeof(input),
        "<label>%s<input name=\"%s\" type=\"%s\" maxlength=\"%u\" value=\"%s\" %s></label>",
        label, name, type, limit, escaped, extra);
    if (length <= 0 || length >= static_cast<int>(sizeof(input))) return ESP_FAIL;
    return Send(request, input);
}

int Hex(char value) {
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    if (value >= 'A' && value <= 'F') return value - 'A' + 10;
    return -1;
}

bool Decode(std::string_view encoded, char* destination, size_t size) {
    size_t written = 0;
    while (!encoded.empty()) {
        char value = encoded.front();
        encoded.remove_prefix(1);
        if (value == '+') {
            value = ' ';
        } else if (value == '%') {
            if (encoded.size() < 2 || Hex(encoded[0]) < 0 || Hex(encoded[1]) < 0) return false;
            value = static_cast<char>(16 * Hex(encoded[0]) + Hex(encoded[1]));
            encoded.remove_prefix(2);
        }
        if (value == '\0' || value == '\r' || value == '\n' || written >= size - 1) return false;
        destination[written++] = value;
    }
    destination[written] = '\0';
    return true;
}

bool ParsePort(const char* text, uint16_t& port) {
    const char* end = text + std::strlen(text);
    unsigned value = 0;
    const auto result = std::from_chars(text, end, value);
    if (result.ec != std::errc{} || result.ptr != end || value == 0 || value > UINT16_MAX) return false;
    port = static_cast<uint16_t>(value);
    return true;
}

bool SameWifi(const WifiProfile& a, const WifiProfile& b) {
    return std::strcmp(a.ssid, b.ssid) == 0 && std::strcmp(a.password, b.password) == 0;
}

bool SameRemote(const RemoteProfile& a, const RemoteProfile& b) {
    return std::strcmp(a.host, b.host) == 0 && std::strcmp(a.dns, b.dns) == 0 &&
           std::strcmp(a.username, b.username) == 0 && std::strcmp(a.password, b.password) == 0 &&
           a.registration_port == b.registration_port && a.voice_port == b.voice_port;
}

enum class FormResult { Ok, Invalid, TokenMismatch };

FormResult ParseProfiles(std::string_view body, const char* token, const NetworkProfiles& current,
                         NetworkProfiles& next) {
    char csrf[33]{}, registration[6]{}, voice[6]{};
    struct Field {
        std::string_view key;
        char* output;
        size_t size;
        bool seen = false;
    };
    Field fields[] = {
        {"token", csrf, sizeof(csrf)},
        {"ssid", next.wifi.ssid, sizeof(next.wifi.ssid)},
        {"wifi_password", next.wifi.password, sizeof(next.wifi.password)},
        {"host", next.remote.host, sizeof(next.remote.host)},
        {"dns", next.remote.dns, sizeof(next.remote.dns)},
        {"registration_port", registration, sizeof(registration)},
        {"voice_port", voice, sizeof(voice)},
        {"username", next.remote.username, sizeof(next.remote.username)},
        {"mqtt_password", next.remote.password, sizeof(next.remote.password)},
    };
    while (!body.empty()) {
        const auto separator = body.find('&');
        const auto pair = body.substr(0, separator);
        const auto equals = pair.find('=');
        if (equals == std::string_view::npos) return FormResult::Invalid;
        const auto key = pair.substr(0, equals);
        auto* field = std::find_if(std::begin(fields), std::end(fields),
                                   [&](const Field& item) { return item.key == key; });
        if (field == std::end(fields) || field->seen ||
            !Decode(pair.substr(equals + 1), field->output, field->size)) return FormResult::Invalid;
        field->seen = true;
        if (separator == std::string_view::npos) break;
        body.remove_prefix(separator + 1);
    }
    if (std::strcmp(csrf, token) != 0) return FormResult::TokenMismatch;
    if (std::any_of(std::begin(fields), std::end(fields), [](const Field& field) { return !field.seen; }) ||
        !ParsePort(registration, next.remote.registration_port) || !ParsePort(voice, next.remote.voice_port) ||
        !next.remote.ValidAddress()) return FormResult::Invalid;

    if (std::strcmp(next.wifi.ssid, current.wifi.ssid) == 0 && next.wifi.password[0] == '\0') {
        std::strcpy(next.wifi.password, current.wifi.password);
    }
    if (!next.wifi.Configured()) {
        if (next.wifi.password[0]) return FormResult::Invalid;
        next.wifi = current.wifi;
    }
    if (SameWifi(next.wifi, current.wifi)) {
        next.wifi.wpa2 = current.wifi.wpa2;
    } else if (next.wifi.password[0]) {
        if (!ValidWpa2Password(next.wifi.password)) return FormResult::Invalid;
        next.wifi.wpa2 = 1;
    }

    if (std::strcmp(next.remote.username, current.remote.username) == 0 && next.remote.password[0] == '\0') {
        std::strcpy(next.remote.password, current.remote.password);
    }
    if (next.remote.username[0] && !ValidUsername(next.remote.username)) return FormResult::Invalid;
    const bool remote_changed = !SameRemote(next.remote, current.remote);
    if (remote_changed && (next.remote.username[0] == '\0') != (next.remote.password[0] == '\0')) {
        return FormResult::Invalid;
    }
    next.remote_saved = current.remote_saved || remote_changed;
    return FormResult::Ok;
}

void PortalHeaders(httpd_req_t* request, const char* type) {
    httpd_resp_set_type(request, type);
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    httpd_resp_set_hdr(request, "Content-Security-Policy",
                      "default-src 'none'; style-src 'unsafe-inline'; form-action 'self'; frame-ancestors 'none'");
    httpd_resp_set_hdr(request, "X-Content-Type-Options", "nosniff");
}

}  // namespace

bool WifiSetup::Begin(TickType_t now) {
    if (pending_ == nullptr) pending_ = xQueueCreate(1, sizeof(NetworkProfiles));
    if (ap_ == nullptr) ap_ = esp_netif_create_default_wifi_ap();
    if (pending_ == nullptr || ap_ == nullptr) return false;
    xQueueReset(pending_);
    current_ = LoadNetworkProfiles();
    hotspot_.store(esp_random() % 1000000);
    started_at_ = now;
    running_ = StartPortal(SetupStatus::AccessPoint);
    return running_;
}

bool WifiSetup::StartPortal(SetupStatus status) {
    wifi_config_t config{};
    config.ap.ssid_len = std::snprintf(reinterpret_cast<char*>(config.ap.ssid), sizeof(config.ap.ssid),
                                      "TALKER-%06lu", static_cast<unsigned long>(HotspotSuffix()));
    std::memcpy(config.ap.password, kSetupHotspotPassword, sizeof(kSetupHotspotPassword));
    config.ap.authmode = WIFI_AUTH_WPA2_PSK;
    config.ap.channel = 1;
    config.ap.max_connection = 1;
    if (esp_wifi_set_mode(WIFI_MODE_APSTA) != ESP_OK || esp_wifi_set_config(WIFI_IF_AP, &config) != ESP_OK) {
        return false;
    }

    for (size_t i = 0; i < sizeof(token_) - 1; i += 8) {
        std::snprintf(token_ + i, 9, "%08lx", static_cast<unsigned long>(esp_random()));
    }
    httpd_config_t http = HTTPD_DEFAULT_CONFIG();
    http.max_open_sockets = 2;
    http.lru_purge_enable = true;
    http.recv_wait_timeout = 2;
    http.send_wait_timeout = 2;
    http.stack_size = 8192;
    if (httpd_start(&server_, &http) != ESP_OK) return false;
    httpd_uri_t page{};
    page.uri = "/";
    page.method = HTTP_GET;
    page.handler = ServePage;
    page.user_ctx = this;
    httpd_uri_t submit{};
    submit.uri = "/configure";
    submit.method = HTTP_POST;
    submit.handler = AcceptProfiles;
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
    auto& setup = *static_cast<WifiSetup*>(request->user_ctx);
    const auto& profiles = setup.current_;
    char registration[6], voice[6], token[80];
    std::snprintf(registration, sizeof(registration), "%u", static_cast<unsigned>(profiles.remote.registration_port));
    std::snprintf(voice, sizeof(voice), "%u", static_cast<unsigned>(profiles.remote.voice_port));
    std::snprintf(token, sizeof(token), "<input type=\"hidden\" name=\"token\" value=\"%s\">", setup.token_);

    PortalHeaders(request, "text/html; charset=utf-8");
    if (Send(request, kFormHead) != ESP_OK || Send(request, token) != ESP_OK ||
        Input(request, "ssid", "Wi-Fi 名称", profiles.wifi.ssid, 32) != ESP_OK ||
        Input(request, "wifi_password", "Wi-Fi 密码", "", 64, "password") != ESP_OK ||
        Send(request, kRemoteHead) != ESP_OK ||
        Input(request, "host", "中继地址", profiles.remote.host, 253, "text", "required") != ESP_OK ||
        Input(request, "dns", "DNS", profiles.remote.dns, 15, "text", "inputmode=\"decimal\" required") != ESP_OK ||
        Input(request, "registration_port", "注册端口", registration, 5, "text",
              "inputmode=\"numeric\" required") != ESP_OK ||
        Input(request, "voice_port", "语音端口", voice, 5, "text", "inputmode=\"numeric\" required") != ESP_OK ||
        Input(request, "username", "MQTT 用户名", profiles.remote.username, 32) != ESP_OK ||
        Input(request, "mqtt_password", "MQTT 密码", "", 128, "password") != ESP_OK ||
        Send(request, "</section><button type=\"submit\">保存设置</button></form></html>") != ESP_OK) {
        return ESP_FAIL;
    }
    return httpd_resp_send_chunk(request, nullptr, 0);
}

esp_err_t WifiSetup::AcceptProfiles(httpd_req_t* request) {
    auto& setup = *static_cast<WifiSetup*>(request->user_ctx);
    const auto length = request->content_len;
    PortalHeaders(request, "text/plain; charset=utf-8");
    if (length == 0 || length > kMaxFormSize) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Invalid form length");
    }
    std::unique_ptr<char[]> body(new (std::nothrow) char[length]);
    if (!body) return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
    for (size_t offset = 0; offset < length;) {
        const int received = httpd_req_recv(request, body.get() + offset, length - offset);
        if (received <= 0) return ESP_FAIL;
        offset += received;
    }
    NetworkProfiles profiles{};
    switch (ParseProfiles({body.get(), length}, setup.token_, setup.current_, profiles)) {
    case FormResult::TokenMismatch:
        httpd_resp_set_status(request, "403 Forbidden");
        return httpd_resp_sendstr(request, "请重新打开设置页面后再提交。");
    case FormResult::Invalid:
        httpd_resp_set_status(request, "400 Bad Request");
        return httpd_resp_sendstr(request, "请返回检查 Wi-Fi 名称和密码、中继地址、DNS、端口及 MQTT 账号。");
    default:
        break;
    }
    if (!setup.accepting_.exchange(false)) {
        httpd_resp_set_status(request, "503 Service Unavailable");
        return httpd_resp_sendstr(request, "设备正在处理上一份设置，请查看设备屏幕。");
    }
    const auto result = httpd_resp_sendstr(request, "已收到设置。热点将关闭，请在设备屏幕查看结果。"
                                                  "如果 Wi-Fi 连接失败，请重新连接同名热点后重试。");
    if (result == ESP_OK) {
        xQueueOverwrite(setup.pending_, &profiles);
    } else {
        setup.accepting_.store(true);
    }
    return result;
}

void WifiSetup::Save(TickType_t now) {
    if (SaveProfiles(candidate_) == ESP_OK) {
        Show(SetupStatus::Saved);
        testing_at_ = now;
    } else {
        Show(SetupStatus::Failed);
        running_ = false;
    }
}

void WifiSetup::Poll(TickType_t now, bool has_ip, bool disconnected) {
    const auto status = Status();
    if (status == SetupStatus::Saved) {
        if (now - testing_at_ >= pdMS_TO_TICKS(1200)) esp_restart();
        return;
    }
    if (now - started_at_ >= kSetupTimeout) {
        running_ = false;
        Show(SetupStatus::Failed);
        return;
    }
    if (status == SetupStatus::Testing) {
        if (has_ip) {
            Save(now);
            return;
        }
        if (!disconnected && now - testing_at_ < kConnectTimeout) return;
    } else {
        if (xQueueReceive(pending_, &candidate_, 0) != pdTRUE) return;
        StopServer();
        if (esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK) {
            Show(SetupStatus::Failed);
            running_ = false;
            return;
        }
        if (SameWifi(candidate_.wifi, current_.wifi) || !candidate_.wifi.Configured()) {
            Save(now);
            return;
        }
        testing_at_ = now;
        if (ConfigureStation(candidate_.wifi) == ESP_OK && esp_wifi_connect() == ESP_OK) {
            Show(SetupStatus::Testing);
            return;
        }
    }

    esp_wifi_disconnect();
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
    current_ = {};
    candidate_ = {};
    running_ = false;
}

}  // namespace nationwide
