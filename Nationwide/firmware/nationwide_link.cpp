#include "nationwide_link.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <type_traits>
#include <unistd.h>

#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_wifi.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/dns.h"
#include "lwip/sockets.h"
#include "lwip/tcpip.h"
#include "mqtt_client.h"
#include "sdkconfig.h"
#include "wifi_signal_icon.h"

namespace nationwide {
namespace {

constexpr char kTag[] = "Nationwide";
constexpr char kDeviceId[] = CONFIG_WALKIE_NATIONAL_DEVICE_ID;
constexpr char kMqttPassword[] = CONFIG_WALKIE_NATIONAL_MQTT_PASSWORD;
constexpr char kMqttHost[] = CONFIG_WALKIE_NATIONAL_MQTT_HOST;
constexpr char kUdpHost[] = CONFIG_WALKIE_NATIONAL_UDP_HOST;

constexpr TickType_t kPoll = pdMS_TO_TICKS(10);
constexpr TickType_t kProbeTimeout = pdMS_TO_TICKS(10000);
constexpr TickType_t kMqttInterval = pdMS_TO_TICKS(2000);
constexpr TickType_t kMqttExpiry = pdMS_TO_TICKS(6000);
constexpr TickType_t kUdpInterval = pdMS_TO_TICKS(1000);
constexpr TickType_t kWifiSignalInterval = pdMS_TO_TICKS(1000);
constexpr TickType_t kUdpExpiry = pdMS_TO_TICKS(4000);
constexpr TickType_t kGrantTimeout = pdMS_TO_TICKS(1800);
constexpr TickType_t kDisconnectRetry = pdMS_TO_TICKS(250);
constexpr TickType_t kFirstBackoff = pdMS_TO_TICKS(5000);
constexpr TickType_t kMaxBackoff = pdMS_TO_TICKS(60000);
constexpr TickType_t kRecoveryInterval = pdMS_TO_TICKS(60000);
constexpr TickType_t kVersionTimeout = pdMS_TO_TICKS(2800);
constexpr TickType_t kReorderWait = pdMS_TO_TICKS(40);
constexpr TickType_t kTailWait = pdMS_TO_TICKS(180);
constexpr TickType_t kStatusDuration = pdMS_TO_TICKS(2200);

constexpr uint8_t kLegacyVersion = 1;
constexpr uint8_t kCurrentVersion = 2;
constexpr uint8_t kRoomChannel = 1;
constexpr size_t kNonceSize = 8;
constexpr size_t kTokenSize = 16;
constexpr size_t kControlPrefix = 3 + kNonceSize;
constexpr size_t kUdpHeader = 4 + kTokenSize;
constexpr size_t kLegacyVoiceSize = kUdpHeader + 4 + sizeof(walkie::Packet);
constexpr size_t kVoiceSize = kUdpHeader + 8 + sizeof(walkie::Packet);
constexpr size_t kReorderSlots = 8;
constexpr uint32_t kNoFrame = UINT32_MAX;

enum class Control : uint8_t { Hello = 1, Welcome, Request, Release, Grant, Busy, Offline, Unready, Start, End };
enum class Media : uint8_t { Hello = 1, Ack, Voice };

struct ControlMessage {
    size_t size;
    uint8_t bytes[kControlPrefix + kTokenSize + 1];
};

struct IncomingFrame {
    walkie::Packet packet{};
    uint32_t sequence = 0;
    bool present = false;
};

uint32_t ReadId(const uint8_t* bytes) {
    return static_cast<uint32_t>(bytes[0]) << 24 | static_cast<uint32_t>(bytes[1]) << 16 |
           static_cast<uint32_t>(bytes[2]) << 8 | bytes[3];
}

void WriteId(uint8_t* bytes, uint32_t id) {
    for (int i = 3; i >= 0; --i) {
        bytes[i] = static_cast<uint8_t>(id);
        id >>= 8;
    }
}

bool ValidDeviceId() {
    constexpr size_t size = sizeof(kDeviceId) - 1;
    if (size == 0 || size > 32) {
        return false;
    }
    for (size_t i = 0; i < size; ++i) {
        const char c = kDeviceId[i];
        if (!(('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z') ||
              ('0' <= c && c <= '9') || c == '_' || c == '-')) {
            return false;
        }
    }
    return true;
}

// Run hostname resolution on the lwIP thread. The link task can still honor
// the probe deadline or an incoming local PTT while DNS is unanswered.
struct Lookup {
    enum class State { Idle, Pending, Done, Failed };
    const char* host;
    std::atomic<State> state{State::Idle};
    uint32_t address = 0;

    void Start() {
        if (state.exchange(State::Pending) != State::Pending &&
            tcpip_try_callback(Begin, this) != ERR_OK) {
            state.store(State::Failed);
        }
    }

    static void Begin(void* arg) {
        auto& lookup = *static_cast<Lookup*>(arg);
        ip_addr_t result{};
        const err_t status = dns_gethostbyname_addrtype(lookup.host, &result, Complete, arg,
                                                         LWIP_DNS_ADDRTYPE_IPV4);
        if (status != ERR_INPROGRESS) {
            Complete(lookup.host, status == ERR_OK ? &result : nullptr, arg);
        }
    }

    static void Complete(const char*, const ip_addr_t* result, void* arg) {
        auto& lookup = *static_cast<Lookup*>(arg);
        if (result == nullptr || !IP_IS_V4(result)) {
            lookup.state.store(State::Failed);
            return;
        }
        lookup.address = ip4_addr_get_u32(ip_2_ip4(result));
        lookup.state.store(State::Done);
    }
};

class Link {
public:
    void Initialize(AudioCallbacks audio) {
        audio_ = audio;
        mqtt_messages_ = xQueueCreate(8, sizeof(ControlMessage));
        socket_lock_ = xSemaphoreCreateMutex();
        if (!mqtt_messages_ || !socket_lock_) {
            ESP_LOGW(kTag, "Route ESP-NOW (nationwide initialization ran out of memory)");
            return;
        }

        profile_ = LoadWifiProfile();
        wifi_configured_.store(profile_.Configured());
        remote_configured_ = ValidDeviceId() && kMqttHost[0] != '\0' && kUdpHost[0] != '\0';
        if (esp_netif_create_default_wifi_sta() == nullptr ||
            esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, OnWifi, this) != ESP_OK ||
            esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, OnWifi, this) != ESP_OK) {
            ESP_LOGW(kTag, "Route ESP-NOW (could not register Wi-Fi events)");
            return;
        }

        std::snprintf(up_topic_, sizeof(up_topic_), "talker/v1/%.32s/up", kDeviceId);
        std::snprintf(down_topic_, sizeof(down_topic_), "talker/v1/%.32s/down", kDeviceId);
        retry_at_.store(xTaskGetTickCount() + pdMS_TO_TICKS(500));
        enabled_ = xTaskCreate(RunTask, "walkie_wan", 4096, this, 5, nullptr) == pdPASS;
        ESP_LOGI(kTag, "Route ESP-NOW (%s)", enabled_ ? "phone setup available"
                                                       : "could not start nationwide task");
    }

    Route CurrentRoute() const { return route_.load(); }

    bool ProbeDue(TickType_t now) const {
        return enabled_ && remote_configured_ && WifiConfigured() &&
               !setup_requested_.load() && CurrentRoute() == Route::Local &&
               (join_now_.load() ||
                static_cast<std::make_signed_t<TickType_t>>(now - retry_at_.load()) >= 0);
    }

    void BeginProbe() {
        cancel_probe_.store(false);
        SetRoute(Route::Probing);
    }

    void CancelProbe() { cancel_probe_.store(true); }

    void LocalRestored() {
        audio_.invalidate();
        route_.store(Route::Local);
        ESP_LOGI(kTag, "Route ESP-NOW");
    }

    uint8_t AccessPointChannel() const { return ap_channel_.load(); }
    uint8_t WifiSignal() const { return has_ip_.load() ? wifi_signal_.load() : 0; }
    bool RelayConnected() const {
        return CurrentRoute() == Route::Online && has_ip_.load() &&
               !wifi_failed_.load() && !mqtt_failed_.load();
    }
    PeerStatus RemotePeerStatus() const {
        if (!RelayConnected() || wire_version_ == kLegacyVersion) return PeerStatus::Unknown;
        return peer_ready_.load() ? PeerStatus::Ready : PeerStatus::Unavailable;
    }
    TalkStatus LastTalkStatus() const {
        return xTaskGetTickCount() - talk_status_at_.load() < kStatusDuration
            ? talk_status_.load() : TalkStatus::Idle;
    }
    bool RestoreEmergency() const { return restore_emergency_.load(); }
    bool WifiConfigured() const { return wifi_configured_.load(); }
    bool RecoveryAvailable() const { return recovery_available_.load(); }
    void DismissRecovery() { recovery_available_.store(false); }
    void RequestLocal() {
        join_requested_.store(false);
        join_now_.store(false);
        recovery_offered_.store(true);
        DismissRecovery();
        local_requested_.store(true);
    }
    bool RequestOnline() {
        if (!enabled_ || !remote_configured_ || !WifiConfigured()) return false;
        if (CurrentRoute() == Route::Online) return true;
        DismissRecovery();
        join_requested_.store(true);
        join_now_.store(true);
        return true;
    }
    bool StartWifiSetup() {
        if (!enabled_ || setup_.View().status != SetupStatus::Idle) return false;
        setup_cancelled_.store(false);
        setup_.Show(SetupStatus::Starting);
        setup_requested_.store(true);
        return true;
    }
    void CloseWifiSetup() {
        const auto status = setup_.View().status;
        if (status >= SetupStatus::CheckingRelay) {
            setup_.Show(SetupStatus::Idle);
        } else if (status != SetupStatus::Idle) {
            setup_cancelled_.store(true);
        }
    }
    SetupView WifiSetupView() const { return setup_.View(); }

    void SetPress(uint32_t press) {
        if (press != 0) talk_status_.store(TalkStatus::Idle);
        requested_press_.store(press);
    }

    bool HasGrant(uint32_t press) const {
        return press != 0 && CurrentRoute() == Route::Online &&
               !wifi_failed_.load() && !mqtt_failed_.load() &&
               requested_press_.load() == press && granted_press_.load() == press;
    }

    bool SendVoice(uint32_t press, uint32_t sequence, const walkie::Packet& packet) {
        if (!HasGrant(press) || xSemaphoreTake(socket_lock_, 0) != pdTRUE) {
            return false;
        }
        bool sent = false;
        if (HasGrant(press)) {
            uint8_t datagram[kVoiceSize];
            MediaHeader(datagram, Media::Voice);
            const bool legacy = wire_version_ == kLegacyVersion;
            const size_t offset = kUdpHeader + (legacy ? 4 : 8);
            WriteId(datagram + kUdpHeader, legacy ? press : outgoing_talk_);
            if (!legacy) WriteId(datagram + kUdpHeader + 4, sequence);
            std::memcpy(datagram + offset, &packet, sizeof(packet));
            if (legacy) datagram[offset + offsetof(walkie::Packet, channel)] = kRoomChannel;
            const size_t size = offset + sizeof(packet);
            sent = send(socket_, datagram, size, MSG_DONTWAIT) == static_cast<ssize_t>(size);
            if (sent) last_sent_frame_ = sequence;
        }
        xSemaphoreGive(socket_lock_);
        return sent;
    }

private:
    enum class Phase { Idle, Joining, Resolving, Session };

    static void OnWifi(void* arg, esp_event_base_t base, int32_t id, void*) {
        auto& link = *static_cast<Link*>(arg);
        if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
            link.has_ip_.store(true);
        } else if ((base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) ||
                   (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP)) {
            link.wifi_failed_.store(true);
            link.has_ip_.store(false);
            link.wifi_signal_.store(0);
        }
    }

    static void OnMqtt(void* arg, esp_event_base_t, int32_t id, void* data) {
        auto& link = *static_cast<Link*>(arg);
        const auto* event = static_cast<const esp_mqtt_event_t*>(data);
        switch (id) {
        case MQTT_EVENT_CONNECTED:
            link.subscription_id_ = esp_mqtt_client_subscribe(event->client, link.down_topic_, 1);
            if (link.subscription_id_ < 0) {
                link.mqtt_failed_.store(true);
            }
            break;
        case MQTT_EVENT_SUBSCRIBED:
            if (event->msg_id == link.subscription_id_) {
                link.subscribed_.store(true);
            }
            break;
        case MQTT_EVENT_DATA:
            if (!event->retain && event->current_data_offset == 0 && event->data != nullptr &&
                event->topic != nullptr && event->data_len == event->total_data_len &&
                event->data_len >= static_cast<int>(kControlPrefix) &&
                event->data_len <= static_cast<int>(sizeof(ControlMessage::bytes)) &&
                event->topic_len == static_cast<int>(std::strlen(link.down_topic_)) &&
                std::memcmp(event->topic, link.down_topic_, event->topic_len) == 0) {
                ControlMessage message{};
                message.size = event->data_len;
                std::memcpy(message.bytes, event->data, message.size);
                xQueueSend(link.mqtt_messages_, &message, 0);
            }
            break;
        case MQTT_EVENT_ERROR:
        case MQTT_EVENT_DISCONNECTED:
            link.mqtt_failed_.store(true);
            break;
        default:
            break;
        }
    }

    static void RunTask(void* arg) {
        auto& link = *static_cast<Link*>(arg);
        while (true) {
            const auto now = xTaskGetTickCount();
            link.UpdateWifiSignal(now);
            link.PollRoute(now);
            vTaskDelay(kPoll);
        }
    }

    void PollRoute(TickType_t now) {
        const auto route = CurrentRoute();
        const bool setup_requested = setup_requested_.load();
        const bool local_requested = local_requested_.exchange(false);
        if (route == Route::Provisioning) {
            PollSetup(now);
        } else if ((setup_requested || local_requested) &&
                   (route == Route::Online || route == Route::Probing)) {
            resume_after_setup_ = setup_requested && route == Route::Online;
            Drop(setup_requested ? "Wi-Fi setup" : "Local mode requested", local_requested);
        } else if (route == Route::Local && setup_requested) {
            setup_requested_.store(false);
            SetRoute(Route::Provisioning);
            if (setup_cancelled_.load() || !setup_.Begin(now)) {
                FinishSetup();
            }
        } else if (phase_ != Phase::Idle) {
            Poll();
        } else if (route == Route::Probing) {
            StartProbe();
        } else if (route == Route::Restoring && now - disconnected_at_ >= kDisconnectRetry) {
            DisconnectWifi();
        }
    }

    void PollSetup(TickType_t now) {
        if (!setup_cancelled_.load()) {
            const auto status = setup_.View().status;
            if (status == SetupStatus::AccessPoint || status == SetupStatus::Retry) {
                has_ip_.store(false);
                wifi_failed_.store(false);
            }
            setup_.Poll(now, has_ip_.load(), wifi_failed_.load());
            if (setup_.Active()) return;
        }
        FinishSetup();
    }

    void FinishSetup() {
        const bool saved = setup_.View().status == SetupStatus::CheckingRelay;
        const bool cancelled = setup_cancelled_.exchange(false);
        if (saved) {
            profile_ = setup_.SavedProfile();
            wifi_configured_.store(true);
        }
        setup_.End();
        DisconnectWifi();
        restore_emergency_.store(false);
        retry_at_.store(xTaskGetTickCount() + kRecoveryInterval);
        SetRoute(Route::Restoring);
        if (cancelled) {
            setup_.Show(SetupStatus::Idle);
        } else if (!saved) {
            setup_.Show(SetupStatus::Failed);
        }
        if ((saved || resume_after_setup_) && !RequestOnline() && saved && !cancelled) {
            setup_.Show(SetupStatus::WifiOnly);
        }
        resume_after_setup_ = false;
        LogHeap("Wi-Fi setup finished");
    }

    void SetRoute(Route next) {
        route_.store(next);
        audio_.invalidate();
    }

    void UpdateWifiSignal(TickType_t now) {
        if (!has_ip_.load() || (wifi_signal_.load() != 0 &&
                               now - wifi_signal_at_ < kWifiSignalInterval)) {
            return;
        }
        wifi_ap_record_t access_point{};
        wifi_signal_at_ = now;
        if (esp_wifi_sta_get_ap_info(&access_point) == ESP_OK && has_ip_.load()) {
            wifi_signal_.store(WifiSignalLevel(access_point.rssi));
        } else {
            wifi_signal_.store(0);
        }
    }

    void StartProbe() {
        ESP_LOGI(kTag, "Probing nationwide via 2.4 GHz Wi-Fi");
        has_ip_.store(false);
        wifi_failed_.store(false);
        join_now_.store(false);
        phase_ = Phase::Joining;
        probe_at_ = xTaskGetTickCount();
        if (ConfigureStation(profile_) != ESP_OK || esp_wifi_connect() != ESP_OK) {
            Drop("Wi-Fi connection could not start");
        }
    }

    void Poll() {
        const TickType_t now = xTaskGetTickCount();
        if (CurrentRoute() == Route::Probing) {
            if (cancel_probe_.load()) {
                Drop("local PTT during probe");
                return;
            }
            if (now - probe_at_ >= kProbeTimeout) {
                Drop(phase_ == Phase::Joining ? "Wi-Fi or DHCP timeout" : "MQTT/UDP probe timeout");
                return;
            }
        }
        if (wifi_failed_.load()) {
            Drop("Wi-Fi lost");
            return;
        }

        switch (phase_) {
        case Phase::Joining:
            if (has_ip_.load()) {
                mqtt_address_.Start();
                udp_address_.Start();
                phase_ = Phase::Resolving;
            }
            break;
        case Phase::Resolving:
            if (mqtt_address_.state.load() == Lookup::State::Failed ||
                udp_address_.state.load() == Lookup::State::Failed) {
                Drop("MQTT or UDP hostname resolution failed");
            } else if (mqtt_address_.state.load() == Lookup::State::Done &&
                       udp_address_.state.load() == Lookup::State::Done) {
                if (!OpenUdp() || !StartMqtt()) {
                    Drop("could not start MQTT or UDP");
                    return;
                }
                phase_ = Phase::Session;
                wire_version_.store(kCurrentVersion);
                ResetSession(now);
            }
            break;
        case Phase::Session:
            PollSession(now);
            break;
        case Phase::Idle:
            break;
        }
    }

    bool OpenUdp() {
        socket_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (socket_ < 0) {
            return false;
        }
        sockaddr_in local{};
        local.sin_family = AF_INET;
        sockaddr_in remote{};
        remote.sin_family = AF_INET;
        remote.sin_addr.s_addr = udp_address_.address;
        remote.sin_port = htons(CONFIG_WALKIE_NATIONAL_UDP_PORT);
        return bind(socket_, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) == 0 &&
               connect(socket_, reinterpret_cast<const sockaddr*>(&remote), sizeof(remote)) == 0;
    }

    bool StartMqtt() {
        char address[INET_ADDRSTRLEN];
        if (inet_ntop(AF_INET, &mqtt_address_.address, address, sizeof(address)) == nullptr) {
            return false;
        }
        esp_mqtt_client_config_t config{};
        config.broker.address.hostname = address;
        config.broker.address.transport = MQTT_TRANSPORT_OVER_TCP;
        config.broker.address.port = CONFIG_WALKIE_NATIONAL_MQTT_PORT;
        config.credentials.client_id = kDeviceId;
        config.credentials.username = kDeviceId;
        config.credentials.authentication.password = kMqttPassword;
        config.session.protocol_ver = MQTT_PROTOCOL_V_3_1_1;
        config.session.keepalive = 10;
        config.network.timeout_ms = 1200;
        config.network.disable_auto_reconnect = true;
        config.outbox.limit = 2048;
        subscribed_.store(false);
        mqtt_failed_.store(false);
        xQueueReset(mqtt_messages_);
        mqtt_ = esp_mqtt_client_init(&config);
        return mqtt_ != nullptr &&
               esp_mqtt_client_register_event(mqtt_, MQTT_EVENT_ANY, OnMqtt, this) == ESP_OK &&
               esp_mqtt_client_start(mqtt_) == ESP_OK;
    }

    void ResetSession(TickType_t now) {
        esp_fill_random(nonce_.data(), nonce_.size());
        have_token_ = false;
        have_udp_ = false;
        have_remote_talk_ = false;
        frames_ = {};
        udp_probe_ = 0;
        udp_challenge_ = 0;
        udp_echo_ = 0;
        peer_ready_.store(false);
        press_ = 0;
        waiting_grant_ = false;
        granted_press_.store(0);
        last_mqtt_hello_ = now - kMqttInterval;
        version_at_ = now;
    }

    bool Publish(Control kind, uint32_t press = 0) {
        const auto version = wire_version_.load();
        uint8_t bytes[kControlPrefix + 8]{version, static_cast<uint8_t>(kind), kRoomChannel};
        std::memcpy(bytes + 3, nonce_.data(), nonce_.size());
        const auto* payload = reinterpret_cast<const char*>(bytes);
        if (kind == Control::Hello) {
            bytes[kControlPrefix] = CurrentRoute() == Route::Online;
            const size_t size = kControlPrefix + (version == kCurrentVersion ? 1 : 0);
            return esp_mqtt_client_enqueue(mqtt_, up_topic_, payload, size,
                                           0, false, true) >= 0;
        }
        size_t size = kControlPrefix;
        if (kind != Control::Offline) {
            WriteId(bytes + size, press);
            size += 4;
            if (kind == Control::Release && version == kCurrentVersion) {
                xSemaphoreTake(socket_lock_, portMAX_DELAY);
                WriteId(bytes + size, last_sent_frame_);
                xSemaphoreGive(socket_lock_);
                size += 4;
            }
        }
        return esp_mqtt_client_publish(mqtt_, up_topic_, payload, size, 1, false) >= 0;
    }

    void PollSession(TickType_t now) {
        if (mqtt_failed_.load()) {
            Drop("MQTT disconnected or rejected");
            return;
        }
        if (!have_token_ && wire_version_ == kCurrentVersion && now - version_at_ >= kVersionTimeout) {
            wire_version_.store(kLegacyVersion);
            ResetSession(now);
        }
        if (subscribed_.load() && now - last_mqtt_hello_ >= kMqttInterval) {
            last_mqtt_hello_ = now;
            if (!Publish(Control::Hello)) {
                Drop("cannot queue MQTT heartbeat");
                return;
            }
        }
        if (!ReadControl(now)) {
            Drop("relay replaced the session token");
            return;
        }
        if (have_token_ && now - last_udp_hello_ >= kUdpInterval) {
            last_udp_hello_ = now;
            uint8_t hello[kUdpHeader + 8];
            MediaHeader(hello, Media::Hello);
            size_t size = kUdpHeader;
            if (wire_version_ == kCurrentVersion) {
                if (++udp_probe_ == 0) ++udp_probe_;
                udp_echo_ = udp_challenge_;
                WriteId(hello + size, udp_probe_);
                WriteId(hello + size + 4, udp_echo_);
                size += 8;
            }
            send(socket_, hello, size, MSG_DONTWAIT);
        }
        ReadMedia(now);
        DrainVoice(now);

        if (CurrentRoute() == Route::Online) {
            if (now - last_welcome_ >= kMqttExpiry || now - last_udp_ack_ >= kUdpExpiry) {
                Drop(now - last_welcome_ >= kMqttExpiry ? "MQTT heartbeat expired"
                                                       : "UDP heartbeat expired");
            } else if (!UpdatePress(now)) {
                Drop("cannot queue MQTT floor control");
            }
        } else if (have_token_ && have_udp_ && now - last_welcome_ < kMqttExpiry &&
                   now - last_udp_ack_ < kUdpExpiry) {
            if (!join_requested_.exchange(false)) {
                if (!recovery_offered_.exchange(true)) recovery_available_.store(true);
                Drop("Nationwide recovery probe succeeded", false, true);
                return;
            }
            uint8_t primary = 0;
            wifi_second_chan_t secondary;
            esp_wifi_get_channel(&primary, &secondary);
            ap_channel_.store(primary);
            backoff_ = kFirstBackoff;
            recovery_offered_.store(false);
            if (setup_.View().status == SetupStatus::CheckingRelay) setup_.Show(SetupStatus::RemoteReady);
            initial_join_ = false;
            SetRoute(Route::Online);
            if (!Publish(Control::Hello)) {
                Drop("cannot report remote readiness");
                return;
            }
            ESP_LOGI(kTag, "Route nationwide MQTT/UDP (walkie CH %u, AP RF %u)",
                     static_cast<unsigned>(kRoomChannel), static_cast<unsigned>(primary));
            LogHeap("Nationwide joined");
        }
    }

    bool ReadControl(TickType_t now) {
        ControlMessage message{};
        for (unsigned i = 0; i < 8 && xQueueReceive(mqtt_messages_, &message, 0) == pdTRUE; ++i) {
            const auto* bytes = message.bytes;
            const bool current = wire_version_ == kCurrentVersion;
            if (bytes[0] != wire_version_ || bytes[2] != kRoomChannel ||
                std::memcmp(bytes + 3, nonce_.data(), nonce_.size()) != 0) {
                continue;
            }
            const auto kind = static_cast<Control>(bytes[1]);
            const auto* body = bytes + kControlPrefix;
            const size_t body_size = message.size - kControlPrefix;
            if (kind == Control::Welcome && body_size == kTokenSize + (current ? 1 : 0)) {
                if (!have_token_) {
                    xSemaphoreTake(socket_lock_, portMAX_DELAY);
                    std::memcpy(token_.data(), bytes + kControlPrefix, token_.size());
                    xSemaphoreGive(socket_lock_);
                    last_udp_hello_ = now - kUdpInterval;
                    have_token_ = true;
                } else if (std::memcmp(token_.data(), bytes + kControlPrefix, token_.size()) != 0) {
                    return false;
                }
                last_welcome_ = now;
                peer_ready_.store(current && body[kTokenSize] != 0);
            } else if (current && CurrentRoute() == Route::Online && kind == Control::Start && body_size == 4) {
                SelectTalk(ReadId(body));
            } else if (current && CurrentRoute() == Route::Online && kind == Control::End && body_size == 8) {
                if (SelectTalk(ReadId(body)) && !talk_ended_) {
                    talk_ended_ = true;
                    last_remote_frame_ = ReadId(body + 4);
                    ended_at_ = now;
                }
            } else if ((kind == Control::Grant || kind == Control::Busy || kind == Control::Unready) &&
                       body_size == (current && kind == Control::Grant ? 8u : 4u) && waiting_grant_ &&
                       now - press_at_ < kGrantTimeout && CurrentRoute() == Route::Online &&
                       ReadId(body) == press_ && requested_press_.load() == press_) {
                waiting_grant_ = false;
                if (kind == Control::Grant) {
                    xSemaphoreTake(socket_lock_, portMAX_DELAY);
                    outgoing_talk_ = current ? ReadId(body + 4) : 0;
                    last_sent_frame_ = kNoFrame;
                    granted_press_.store(press_);
                    xSemaphoreGive(socket_lock_);
                    ESP_LOGI(kTag, "Nationwide PTT granted (%lu)", static_cast<unsigned long>(press_));
                } else {
                    SetTalkStatus(kind == Control::Unready ? TalkStatus::PeerUnavailable : TalkStatus::Busy, now);
                    ESP_LOGI(kTag, "Nationwide PTT refused (%lu)", static_cast<unsigned long>(press_));
                }
            }
        }
        return true;
    }

    void MediaHeader(uint8_t* data, Media kind) const {
        data[0] = 0x54;
        data[1] = 0x4b;
        data[2] = wire_version_.load();
        data[3] = static_cast<uint8_t>(kind);
        std::memcpy(data + 4, token_.data(), token_.size());
    }

    void ReadMedia(TickType_t now) {
        uint8_t data[kVoiceSize + 1];
        for (unsigned i = 0; i < 12; ++i) {
            const ssize_t size = recv(socket_, data, sizeof(data), MSG_DONTWAIT);
            if (size < 0) {
                return;
            }
            if (size < static_cast<ssize_t>(kUdpHeader) || !have_token_ || data[0] != 0x54 ||
                data[1] != 0x4b || data[2] != wire_version_ ||
                std::memcmp(data + 4, token_.data(), token_.size()) != 0) {
                continue;
            }
            const auto kind = static_cast<Media>(data[3]);
            const bool legacy = wire_version_ == kLegacyVersion;
            if (kind == Media::Ack && size == static_cast<ssize_t>(kUdpHeader + (legacy ? 0 : 8))) {
                if (legacy || (udp_probe_ != 0 && ReadId(data + kUdpHeader) == udp_probe_)) {
                    if (!legacy) udp_challenge_ = ReadId(data + kUdpHeader + 4);
                    if (legacy || (udp_challenge_ != 0 && udp_echo_ != 0)) {
                        have_udp_ = true;
                        last_udp_ack_ = now;
                    }
                }
            } else if (kind == Media::Voice && size == static_cast<ssize_t>(legacy ? kLegacyVoiceSize : kVoiceSize) &&
                       CurrentRoute() == Route::Online &&
                       now - last_welcome_ < kMqttExpiry && now - last_udp_ack_ < kUdpExpiry) {
                ReceiveVoice(data, legacy, now);
            }
        }
    }

    bool SelectTalk(uint32_t talk) {
        if (have_remote_talk_ && talk == remote_talk_) return true;
        if (have_remote_talk_ && talk - remote_talk_ >= 0x80000000u) return false;
        remote_talk_ = talk;
        have_remote_talk_ = true;
        next_remote_frame_ = 0;
        talk_ended_ = false;
        frames_ = {};
        gap_waiting_ = false;
        audio_.invalidate();
        return true;
    }

    void ReceiveVoice(const uint8_t* data, bool legacy, TickType_t now) {
        walkie::Packet packet{};
        std::memcpy(&packet, data + kUdpHeader + (legacy ? 4 : 8), sizeof(packet));
        if (packet.magic != walkie::kMagic || packet.version != walkie::kVersion ||
            (legacy && packet.channel != kRoomChannel) || packet.step_index > 88 ||
            !SelectTalk(ReadId(data + kUdpHeader))) {
            return;
        }
        if (legacy) {
            audio_.receive(packet, packet.seq, false);
            return;
        }
        const uint32_t sequence = ReadId(data + kUdpHeader + 4);
        if (sequence < next_remote_frame_ || sequence == kNoFrame ||
            (talk_ended_ && (last_remote_frame_ == kNoFrame || sequence > last_remote_frame_ ||
                            now - ended_at_ >= kTailWait))) {
            return;
        }
        if (sequence - next_remote_frame_ >= frames_.size()) {
            frames_ = {};
            next_remote_frame_ = sequence;
        }
        auto& frame = frames_[sequence % frames_.size()];
        if (!frame.present) frame = {packet, sequence, true};
        DrainVoice(now);
    }

    void DrainVoice(TickType_t now) {
        if (!have_remote_talk_ || wire_version_ == kLegacyVersion) return;
        if (talk_ended_ && now - ended_at_ >= kTailWait) {
            frames_ = {};
            return;
        }
        for (size_t i = 0; i < frames_.size(); ++i) {
            auto& frame = frames_[next_remote_frame_ % frames_.size()];
            if (frame.present && frame.sequence == next_remote_frame_) {
                audio_.receive(frame.packet, frame.sequence, true);
                frame.present = false;
                ++next_remote_frame_;
                gap_waiting_ = false;
                continue;
            }
            const auto pending = std::any_of(frames_.begin(), frames_.end(),
                                             [](const auto& entry) { return entry.present; });
            if (!pending) break;
            if (!gap_waiting_) {
                gap_at_ = now;
                gap_waiting_ = true;
            }
            if (now - gap_at_ < kReorderWait) break;
            ++next_remote_frame_;
        }
    }

    void SetTalkStatus(TalkStatus status, TickType_t now) {
        talk_status_at_.store(now);
        talk_status_.store(status);
    }

    static void LogHeap(const char* stage) {
        constexpr uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
        ESP_LOGI(kTag, "%s: free internal heap=%u, minimum=%u", stage,
                 static_cast<unsigned>(heap_caps_get_free_size(caps)),
                 static_cast<unsigned>(heap_caps_get_minimum_free_size(caps)));
    }

    bool UpdatePress(TickType_t now) {
        const uint32_t requested = requested_press_.load();
        if (press_ != requested) {
            granted_press_.store(0);
            if (press_ != 0 && !Publish(Control::Release, press_)) {
                return false;
            }
            press_ = requested;
            xSemaphoreTake(socket_lock_, portMAX_DELAY);
            last_sent_frame_ = kNoFrame;
            xSemaphoreGive(socket_lock_);
            waiting_grant_ = press_ != 0;
            press_at_ = now;
            if (waiting_grant_ && !Publish(Control::Request, press_)) {
                return false;
            }
        } else if (waiting_grant_ && now - press_at_ >= kGrantTimeout) {
            waiting_grant_ = false;
            SetTalkStatus(TalkStatus::Timeout, now);
            ESP_LOGW(kTag, "Nationwide PTT grant timed out (%lu)", static_cast<unsigned long>(press_));
        }
        return true;
    }

    void Drop(const char* reason, bool force_emergency = false, bool discovered = false) {
        const bool online = CurrentRoute() == Route::Online;
        const bool joining = join_requested_.exchange(false);
        const bool cancelled = cancel_probe_.load();
        const bool setup_requested = setup_requested_.load();
        restore_emergency_.store(force_emergency || (!setup_requested && (online ||
                                 (joining && !cancelled && initial_join_))));
        initial_join_ = false;
        join_now_.store(false);
        if (!discovered && !cancelled && !setup_requested && !force_emergency) {
            recovery_offered_.store(false);
            DismissRecovery();
        }
        if (setup_.View().status == SetupStatus::CheckingRelay) setup_.Show(SetupStatus::WifiOnly);
        if (online && press_ != 0) {
            SetTalkStatus(TalkStatus::Interrupted, xTaskGetTickCount());
        } else if (joining && !online && !cancelled && !setup_requested) {
            SetTalkStatus(TalkStatus::RelayUnavailable, xTaskGetTickCount());
        }
        granted_press_.store(0);
        have_remote_talk_ = false;
        SetRoute(Route::Probing);
        if (has_ip_.load() && subscribed_.load() && !mqtt_failed_.load() && mqtt_ != nullptr) {
            if (wire_version_ == kCurrentVersion) Publish(Control::Offline);
            else if (press_ != 0) Publish(Control::Release, press_);
        }
        DisconnectWifi();
        const TickType_t delay = discovered || force_emergency ? kRecoveryInterval : backoff_;
        retry_at_.store(xTaskGetTickCount() + delay);
        ESP_LOGW(kTag, "%s. Restoring ESP-NOW; next idle probe in %lu ms", reason,
                 static_cast<unsigned long>(pdTICKS_TO_MS(delay)));
        backoff_ = std::min(backoff_ * 2, kMaxBackoff);
        route_.store(Route::Restoring);
        xSemaphoreTake(socket_lock_, portMAX_DELAY);
        if (socket_ >= 0) {
            close(socket_);
            socket_ = -1;
        }
        xSemaphoreGive(socket_lock_);
        if (mqtt_ != nullptr) {
            esp_mqtt_client_destroy(mqtt_);
            mqtt_ = nullptr;
        }
        press_ = 0;
        phase_ = Phase::Idle;
    }

    void DisconnectWifi() {
        disconnected_at_ = xTaskGetTickCount();
        has_ip_.store(false);
        wifi_signal_.store(0);
        esp_wifi_disconnect();
    }

    std::atomic<Route> route_{Route::Local};
    std::atomic<bool> cancel_probe_{false};
    std::atomic<bool> has_ip_{false};
    std::atomic<bool> wifi_failed_{false};
    std::atomic<bool> mqtt_failed_{false};
    std::atomic<bool> subscribed_{false};
    std::atomic<uint8_t> wire_version_{kCurrentVersion};
    std::atomic<uint8_t> ap_channel_{0};
    std::atomic<uint8_t> wifi_signal_{0};
    std::atomic<uint32_t> requested_press_{0};
    std::atomic<uint32_t> granted_press_{0};
    std::atomic<TickType_t> retry_at_{0};
    std::atomic<bool> wifi_configured_{false};
    std::atomic<bool> restore_emergency_{true};
    std::atomic<bool> join_requested_{true};
    std::atomic<bool> join_now_{false};
    std::atomic<bool> local_requested_{false};
    std::atomic<bool> recovery_available_{false};
    std::atomic<bool> recovery_offered_{false};
    std::atomic<bool> setup_requested_{false};
    std::atomic<bool> setup_cancelled_{false};
    std::atomic<bool> peer_ready_{false};
    std::atomic<TalkStatus> talk_status_{TalkStatus::Idle};
    std::atomic<TickType_t> talk_status_at_{0};
    AudioCallbacks audio_{};
    WifiProfile profile_{};
    WifiSetup setup_{};
    QueueHandle_t mqtt_messages_ = nullptr;
    SemaphoreHandle_t socket_lock_ = nullptr;
    bool enabled_ = false;
    bool remote_configured_ = false;
    bool initial_join_ = true;
    bool resume_after_setup_ = false;
    Phase phase_ = Phase::Idle;
    Lookup mqtt_address_{kMqttHost};
    Lookup udp_address_{kUdpHost};
    esp_mqtt_client_handle_t mqtt_ = nullptr;
    int socket_ = -1;
    int subscription_id_ = -1;
    char up_topic_[48]{};
    char down_topic_[48]{};
    std::array<uint8_t, kNonceSize> nonce_{};
    std::array<uint8_t, kTokenSize> token_{};
    bool have_token_ = false;
    bool have_udp_ = false;
    bool have_remote_talk_ = false;
    bool waiting_grant_ = false;
    bool talk_ended_ = false;
    bool gap_waiting_ = false;
    std::array<IncomingFrame, kReorderSlots> frames_{};
    uint32_t next_remote_frame_ = 0;
    uint32_t last_remote_frame_ = kNoFrame;
    uint32_t remote_talk_ = 0;
    uint32_t press_ = 0;
    uint32_t outgoing_talk_ = 0;
    uint32_t last_sent_frame_ = kNoFrame;
    uint32_t udp_probe_ = 0;
    uint32_t udp_challenge_ = 0;
    uint32_t udp_echo_ = 0;
    TickType_t press_at_ = 0;
    TickType_t probe_at_ = 0;
    TickType_t version_at_ = 0;
    TickType_t gap_at_ = 0;
    TickType_t ended_at_ = 0;
    TickType_t disconnected_at_ = 0;
    TickType_t last_mqtt_hello_ = 0;
    TickType_t last_welcome_ = 0;
    TickType_t last_udp_hello_ = 0;
    TickType_t last_udp_ack_ = 0;
    TickType_t wifi_signal_at_ = 0;
    TickType_t backoff_ = kFirstBackoff;
};

Link link;

}  // namespace

void Initialize(AudioCallbacks audio) { link.Initialize(audio); }
Route CurrentRoute() { return link.CurrentRoute(); }
bool ProbeDue(TickType_t now) { return link.ProbeDue(now); }
void BeginProbe() { link.BeginProbe(); }
void CancelProbe() { link.CancelProbe(); }
void LocalRestored() { link.LocalRestored(); }
uint8_t AccessPointChannel() { return link.AccessPointChannel(); }
uint8_t WifiSignal() { return link.WifiSignal(); }
bool RelayConnected() { return link.RelayConnected(); }
PeerStatus RemotePeerStatus() { return link.RemotePeerStatus(); }
TalkStatus LastTalkStatus() { return link.LastTalkStatus(); }
bool WifiConfigured() { return link.WifiConfigured(); }
bool RestoreEmergency() { return link.RestoreEmergency(); }
bool RecoveryAvailable() { return link.RecoveryAvailable(); }
void DismissRecovery() { link.DismissRecovery(); }
void RequestLocal() { link.RequestLocal(); }
bool RequestOnline() { return link.RequestOnline(); }
bool StartWifiSetup() { return link.StartWifiSetup(); }
void CloseWifiSetup() { link.CloseWifiSetup(); }
SetupView WifiSetupView() { return link.WifiSetupView(); }
void SetPress(uint32_t press) { link.SetPress(press); }
bool HasGrant(uint32_t press) { return link.HasGrant(press); }
bool SendVoice(uint32_t press, uint32_t sequence, const walkie::Packet& packet) {
    return link.SendVoice(press, sequence, packet);
}

}  // namespace nationwide
