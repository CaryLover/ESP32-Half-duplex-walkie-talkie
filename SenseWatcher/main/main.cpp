#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>

#include "driver/gpio.h"
#include "esp_event.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_now.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_system.h"
#include "sdkconfig.h"

#include "nationwide_link.h"
#include "passport_packet.h"
#include "watcher_audio.h"
#include "watcher_display.h"
#include "watcher_wheel.h"

namespace {

constexpr char kTag[] = "WatcherWalkie";
constexpr int kRfChannel = CONFIG_WALKIE_RF_CHANNEL;
#ifdef CONFIG_WALKIE_AUTO_RF_CHANNEL
constexpr bool kAutoRfChannel = true;
#else
constexpr bool kAutoRfChannel = false;
#endif
constexpr uint8_t kLogicalChannel = CONFIG_WALKIE_LOGICAL_CHANNEL;
constexpr RadioSettings kEmergencyChannels{1, 1};
constexpr RadioSettings kDefaultChannels{
    kAutoRfChannel ? kAutoRadio : static_cast<uint8_t>(kRfChannel), kLogicalChannel
};
constexpr uint8_t kBroadcast[ESP_NOW_ETH_ALEN] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
constexpr int kQueueLength = 12;
constexpr int kTransmitQueueLength = 5;
constexpr unsigned kPrebufferFrames = 4;
constexpr uint8_t kMaxConcealedFrames = 3;
constexpr int kFadeSamples = walkie::kSampleRate / 500;
constexpr int kDebounceSamples = 3;
constexpr TickType_t kButtonPoll = pdMS_TO_TICKS(10);
constexpr TickType_t kFrameTime = pdMS_TO_TICKS(20);
constexpr int kPttToneSamples = 2 * walkie::kFrameSamples;
constexpr int kPttToneFade = walkie::kSampleRate / 250;
constexpr TickType_t kPttToneDrain = (WatcherAudio::kDmaBufferCount + 1) * kFrameTime;
constexpr TickType_t kChannelSettle = pdMS_TO_TICKS(10);
constexpr TickType_t kChannelProbe = pdMS_TO_TICKS(120);
constexpr TickType_t kChannelDwell = pdMS_TO_TICKS(320);
constexpr uint32_t kMinimumScanFrames = 3;
constexpr uint32_t kScanChannelMask = 0x0f;
constexpr uint32_t kScanCountStep = kScanChannelMask + 1;
constexpr TickType_t kMaxTransmitAge = pdMS_TO_TICKS(100);
constexpr TickType_t kReceiveStatsWindow = pdMS_TO_TICKS(160);
constexpr TickType_t kLocalQuietTime = pdMS_TO_TICKS(500);
constexpr TickType_t kDisplayRefresh = pdMS_TO_TICKS(75);
constexpr TickType_t kReceiveIndicatorHold = pdMS_TO_TICKS(350);
constexpr TickType_t kScreenIdle = pdMS_TO_TICKS(30000);
constexpr TickType_t kTalkHold = pdMS_TO_TICKS(350);
constexpr TickType_t kDoubleTapWindow = pdMS_TO_TICKS(450);
constexpr TickType_t kPowerGestureWindow = pdMS_TO_TICKS(1500);
constexpr TickType_t kPowerOffHold = pdMS_TO_TICKS(3000);
constexpr TickType_t kBatteryInterval = pdMS_TO_TICKS(5000);
constexpr TickType_t kChargeLedRefresh = pdMS_TO_TICKS(1000);

struct PendingAudio {
    walkie::Packet packet;
    TickType_t captured_at;
    uint32_t ptt_state;
    uint32_t sequence;
};

struct ReceivedAudio {
    walkie::Packet packet;
    uint32_t revision;
    uint32_t sequence;
    bool remote_sequence;
};

enum class ButtonAction {
    Idle, PendingTalk, Talking, ReleasedTalk, PowerHold, DoubleTapOrPower, PowerRequested, MenuClick,
};

WatcherAudio audio;
constexpr gpio_num_t kWheelA = GPIO_NUM_41;
constexpr gpio_num_t kWheelB = GPIO_NUM_42;
constexpr char kAudioNamespace[] = "watcher_audio";
constexpr char kAudioKey[] = "levels";
constexpr char kChannelsKey[] = "channels";
WatcherWheelDecoder wheel_decoder;
portMUX_TYPE wheel_mux = portMUX_INITIALIZER_UNLOCKED;
int wheel_detents = 0;
std::atomic<uint32_t> settings_view{SettingsMenu{}.Pack()};
nationwide::NetworkMenu network_menu;
QueueHandle_t receive_queue;
QueueHandle_t transmit_queue;
SemaphoreHandle_t transmit_ready;
// The low bit is the button state. Each edge invalidates pending audio from the previous press.
std::atomic<uint32_t> ptt_state{0};
std::atomic<nationwide::Route> press_route{nationwide::Route::Local};
std::atomic<uint32_t> voice_ready_state{0};
std::atomic<uint32_t> scan_window{0};
std::atomic<uint8_t> walkie_channel{kLogicalChannel};
std::atomic<uint32_t> radio_revision{0};
std::atomic<uint32_t> tx_frames{0};
std::atomic<uint32_t> rx_frames{0};
std::atomic<TickType_t> last_played_at{0};
std::atomic<uint32_t> last_played_revision{0};
std::atomic<uint8_t> active_rf_channel{0};
std::atomic<TickType_t> last_local_activity{0};
std::atomic<bool> screen_awake{true};
std::atomic<ChargeState> charge_state{ChargeState::Off};
std::atomic<uint32_t> tx_errors{0};
std::atomic<uint32_t> tx_queue_drops{0};
std::atomic<uint32_t> tx_stale{0};
std::atomic<uint32_t> tx_mac_fail{0};
std::atomic<TickType_t> tx_started_at{0};
std::atomic<TickType_t> tx_max_callback_ticks{0};
std::atomic<uint32_t> rx_air_frames{0};
std::atomic<uint32_t> rx_air_gaps{0};
std::atomic<uint32_t> rx_gaps{0};
std::atomic<uint32_t> rx_concealed{0};
std::atomic<uint32_t> rx_late{0};
std::atomic<uint32_t> rx_overflows{0};
std::atomic<int> rx_rssi{0};
std::atomic<int> mic_peak{0};

uint8_t WheelPhase() {
    return (gpio_get_level(kWheelA) << 1) | gpio_get_level(kWheelB);
}

void OnWheelEdge(void*) {
    portENTER_CRITICAL_ISR(&wheel_mux);
    wheel_detents = std::clamp(wheel_detents + wheel_decoder.Edge(WheelPhase()), -100, 100);
    portEXIT_CRITICAL_ISR(&wheel_mux);
}

esp_err_t StartWheel() {
    gpio_config_t config{};
    config.pin_bit_mask = (1ULL << kWheelA) | (1ULL << kWheelB);
    config.mode = GPIO_MODE_INPUT;
    config.pull_up_en = GPIO_PULLUP_ENABLE;
    config.intr_type = GPIO_INTR_ANYEDGE;
    ESP_RETURN_ON_ERROR(gpio_config(&config), kTag, "configure wheel GPIO");
    wheel_decoder = WatcherWheelDecoder(WheelPhase());
    const esp_err_t service = gpio_install_isr_service(0);
    if (service != ESP_OK && service != ESP_ERR_INVALID_STATE) {
        return service;
    }
    ESP_RETURN_ON_ERROR(gpio_isr_handler_add(kWheelA, OnWheelEdge, nullptr), kTag, "watch wheel A");
    const esp_err_t result = gpio_isr_handler_add(kWheelB, OnWheelEdge, nullptr);
    if (result != ESP_OK) {
        gpio_isr_handler_remove(kWheelA);
    }
    return result;
}

int TakeWheelDetents() {
    portENTER_CRITICAL(&wheel_mux);
    const int detents = wheel_detents;
    wheel_detents = 0;
    portEXIT_CRITICAL(&wheel_mux);
    return detents;
}

esp_err_t LoadSetting(const char* key, uint16_t& stored) {
    nvs_handle_t handle;
    const auto open = nvs_open(kAudioNamespace, NVS_READONLY, &handle);
    if (open != ESP_OK) {
        return open;
    }
    const auto result = nvs_get_u16(handle, key, &stored);
    nvs_close(handle);
    return result;
}

AudioLevels LoadAudioLevels() {
    uint16_t stored = 0;
    const auto result = LoadSetting(kAudioKey, stored);
    if (result != ESP_OK) {
        if (result != ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGW(kTag, "Load audio settings: %s", esp_err_to_name(result));
        }
        return {};
    }
    const auto levels = AudioLevels::Unpack(stored);
    if (!levels.Valid()) {
        ESP_LOGW(kTag, "Invalid stored audio settings");
        return {};
    }
    return levels;
}

RadioSettings LoadRadioSettings() {
    uint16_t stored = 0;
    const auto result = LoadSetting(kChannelsKey, stored);
    if (result == ESP_OK) {
        const auto channels = RadioSettings::Unpack(stored);
        if (stored <= 0x7f && channels.Valid()) {
            return channels;
        }
        ESP_LOGW(kTag, "Invalid stored radio settings");
    } else if (result != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(kTag, "Could not load saved radio settings: %s", esp_err_to_name(result));
    }
    return kDefaultChannels;
}

esp_err_t SaveSetting(const char* key, uint16_t value) {
    nvs_handle_t handle;
    ESP_RETURN_ON_ERROR(nvs_open(kAudioNamespace, NVS_READWRITE, &handle), kTag, "open watcher settings");
    esp_err_t result = nvs_set_u16(handle, key, value);
    if (result == ESP_OK) {
        result = nvs_commit(handle);
    }
    nvs_close(handle);
    return result;
}

AudioLevels ApplyAudioLevels(AudioLevels next, AudioLevels previous) {
    if (next.speaker != previous.speaker &&
        audio.SetSpeakerVolume(next.speaker) != ESP_CODEC_DEV_OK) {
        next.speaker = previous.speaker;
        ESP_LOGW(kTag, "Could not adjust speaker volume");
    }
    if (next.microphone != previous.microphone &&
        audio.SetMicrophoneGain(next.microphone) != ESP_CODEC_DEV_OK) {
        next.microphone = previous.microphone;
        ESP_LOGW(kTag, "Could not adjust microphone gain");
    }
    return next;
}

bool IsTalking() {
    return (ptt_state.load() & 1u) != 0;
}

bool HasAudioRoute() {
    const auto route = nationwide::CurrentRoute();
    return route == nationwide::Route::Online ||
           (route == nationwide::Route::Local && active_rf_channel.load() != 0);
}

bool CanSendAudio(uint32_t state) {
    if ((state & 1u) == 0 || state != ptt_state.load()) {
        return false;
    }
    if (press_route.load() == nationwide::Route::Online) {
        return nationwide::HasGrant(state);
    }
    return nationwide::CurrentRoute() == nationwide::Route::Local && active_rf_channel.load() != 0;
}

void ResetReceiveAudio() {
    ++radio_revision;
}

bool SetTalking(bool pressed) {
    const uint32_t previous = ptt_state.load();
    if (((previous & 1u) != 0) == pressed) {
        return false;
    }
    const uint32_t next = previous + 1;
    if (pressed) {
        const auto route = nationwide::CurrentRoute();
        if (route != nationwide::Route::Online &&
            (route != nationwide::Route::Local || active_rf_channel.load() == 0)) {
            return false;
        }
        press_route.store(route);
        ResetReceiveAudio();
    }
    ptt_state.store(next);
    nationwide::SetPress(pressed && press_route.load() == nationwide::Route::Online ? next : 0);
    if (!pressed) {
        xQueueReset(transmit_queue);
    }
    ESP_LOGI(kTag, "%s", pressed ? "PTT down" : "PTT up");
    return true;
}

void OnNationwideReceive(const walkie::Packet& packet, uint32_t sequence, bool remote_sequence) {
    const uint32_t revision = radio_revision.load();
    if (IsTalking()) {
        return;
    }
    const ReceivedAudio frame{packet, revision, sequence, remote_sequence};
    ++rx_air_frames;
    if (xQueueSend(receive_queue, &frame, 0) != pdTRUE) {
        ++rx_overflows;
    }
}

void OnReceive(const esp_now_recv_info_t* info, const uint8_t* data, int len) {
    const uint32_t revision = radio_revision.load();
    if (nationwide::CurrentRoute() != nationwide::Route::Local || data == nullptr ||
        len != static_cast<int>(sizeof(walkie::Packet)) || IsTalking()) {
        return;
    }
    if (data[0] == walkie::kMagic && data[1] == walkie::kVersion &&
        data[2] == walkie_channel.load()) {
        const uint8_t channel = active_rf_channel.load();
        const uint8_t received_on = info != nullptr && info->rx_ctrl != nullptr
                                        ? info->rx_ctrl->channel : 0;
        if (channel == 0) {
            uint32_t window = scan_window.load();
            while (received_on != 0 && received_on == (window & kScanChannelMask) &&
                   revision == radio_revision.load()) {
                if (scan_window.compare_exchange_weak(window, window + kScanCountStep)) {
                    last_local_activity.store(xTaskGetTickCount());
                    break;
                }
            }
            return;
        }
        if (received_on != channel || revision != radio_revision.load()) {
            return;
        }
        last_local_activity.store(xTaskGetTickCount());
        if (info != nullptr && info->rx_ctrl != nullptr) {
            rx_rssi.store(info->rx_ctrl->rssi);
            // Measure sequence gaps before audio buffering and concealment.
            if (info->src_addr != nullptr) {
                static uint8_t last_source[ESP_NOW_ETH_ALEN]{};
                static uint8_t last_seq = 0;
                static TickType_t last_at = 0;
                static uint32_t last_revision = 0;
                static bool have_last = false;
                const TickType_t now = xTaskGetTickCount();
                const uint8_t seq = data[3];
                const uint8_t delta = seq - last_seq;
                if (have_last && last_revision == revision && now - last_at <= kReceiveStatsWindow &&
                    std::memcmp(last_source, info->src_addr, sizeof(last_source)) == 0 &&
                    delta > 1 && delta < 128) {
                    rx_air_gaps += delta - 1;
                }
                std::memcpy(last_source, info->src_addr, sizeof(last_source));
                last_seq = seq;
                last_at = now;
                last_revision = revision;
                have_last = true;
            }
        }
        ReceivedAudio frame{};
        std::memcpy(&frame.packet, data, sizeof(frame.packet));
        frame.revision = revision;
        ++rx_air_frames;
        if (xQueueSend(receive_queue, &frame, 0) != pdTRUE) {
            ++rx_overflows;
        }
    }
}

void OnTransmit(const esp_now_send_info_t*, esp_now_send_status_t status) {
    if (status != ESP_NOW_SEND_SUCCESS) {
        ++tx_mac_fail;
    }
    const TickType_t elapsed = xTaskGetTickCount() - tx_started_at.load();
    if (elapsed > tx_max_callback_ticks.load()) {
        tx_max_callback_ticks.store(elapsed);
    }
    xSemaphoreGive(transmit_ready);
}

void StartRadio(uint8_t channel) {
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    wifi_init_config_t config = WIFI_INIT_CONFIG_DEFAULT();
    config.nvs_enable = false;
    config.sta_disconnected_pm = false;
    ESP_ERROR_CHECK(esp_wifi_init(&config));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    nationwide::Initialize({ResetReceiveAudio, OnNationwideReceive});
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    ESP_ERROR_CHECK(esp_wifi_set_country_code("CN", false));
    ESP_ERROR_CHECK(esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE));
    ESP_ERROR_CHECK(esp_now_init());
    esp_now_peer_info_t peer{};
    std::memcpy(peer.peer_addr, kBroadcast, sizeof(kBroadcast));
    peer.ifidx = WIFI_IF_STA;
    ESP_ERROR_CHECK(esp_now_add_peer(&peer));
    ESP_ERROR_CHECK(esp_now_register_send_cb(OnTransmit));
    ESP_ERROR_CHECK(esp_now_register_recv_cb(OnReceive));
}

esp_err_t SetRfChannel(uint8_t channel) {
    if (xSemaphoreTake(transmit_ready, kMaxTransmitAge) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    const auto result = esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE);
    xSemaphoreGive(transmit_ready);
    return result;
}

class RfScan {
public:
    void Restart() {
        active_rf_channel.store(0);
        Stop();
        ResetReceiveAudio();
        phase_ = Phase::Probe;
        detected_ = 0;
        candidate_ = kRfChannel;
        best_ = 0;
        best_count_ = 0;
        ESP_LOGI(kTag, "Searching Wi-Fi RF for walkie CH %u. Hold OK on the AI Passport.",
                 static_cast<unsigned>(walkie_channel.load()));
        Tune();
    }

    void Stop() {
        phase_ = Phase::Idle;
        scan_window.store(0);
    }

    void Poll(TickType_t now) {
        if (phase_ == Phase::Idle || now - started_ < interval_) {
            return;
        }
        if (phase_ == Phase::Lock) {
            active_rf_channel.store(best_);
            Stop();
            ESP_LOGI(kTag, "RF scan selected CH %u with %lu frames",
                     static_cast<unsigned>(best_), static_cast<unsigned long>(best_count_));
            ESP_LOGI(kTag, "Ready: Wi-Fi RF %u, walkie CH %u",
                     static_cast<unsigned>(best_), static_cast<unsigned>(walkie_channel.load()));
            return;
        }
        if (scan_window.load() == 0) {
            if (!tuned_) {
                Tune();
                return;
            }
            scan_window.store(candidate_);
            started_ = now;
            interval_ = phase_ == Phase::Probe ? kChannelProbe : kChannelDwell;
            return;
        }

        const uint32_t count = scan_window.exchange(0) / kScanCountStep;
        if (phase_ == Phase::Probe) {
            if (count != 0) {
                detected_ = candidate_;
                phase_ = Phase::Survey;
                candidate_ = 1;
            } else {
                candidate_ = candidate_ % kMaxRfChannel + 1;
            }
            Tune();
            return;
        }

        if (count != 0) {
            ESP_LOGI(kTag, "RF scan CH %u: %lu frames in 320 ms",
                     static_cast<unsigned>(candidate_), static_cast<unsigned long>(count));
        }
        if (count > best_count_ || (count == best_count_ && candidate_ == detected_)) {
            best_ = candidate_;
            best_count_ = count;
        }
        if (candidate_ < kMaxRfChannel) {
            ++candidate_;
            Tune();
            return;
        }
        if (best_count_ >= kMinimumScanFrames && SetRfChannel(best_) == ESP_OK) {
            phase_ = Phase::Lock;
            started_ = xTaskGetTickCount();
            interval_ = kChannelSettle;
        } else {
            Restart();
        }
    }

private:
    enum class Phase { Idle, Probe, Survey, Lock };

    void Tune() {
        tuned_ = SetRfChannel(candidate_) == ESP_OK;
        started_ = xTaskGetTickCount();
        interval_ = tuned_ ? kChannelSettle : kChannelDwell;
    }

    Phase phase_ = Phase::Idle;
    TickType_t started_ = 0;
    TickType_t interval_ = 0;
    uint8_t candidate_ = kRfChannel;
    uint8_t detected_ = 0;
    uint8_t best_ = 0;
    uint32_t best_count_ = 0;
    bool tuned_ = false;
};

void SetWalkieChannel(uint8_t channel);

void PollRadio(TickType_t now, RfScan& scan, bool idle, bool wants_talk) {
    const auto route = nationwide::CurrentRoute();
    if (route == nationwide::Route::Probing && wants_talk) {
        nationwide::CancelProbe();
    }
    if (route == nationwide::Route::Restoring) {
        wifi_ap_record_t ap{};
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            return;
        }
        const bool emergency = nationwide::RestoreEmergency();
        const uint8_t restore = emergency ? kEmergencyChannels.rf : active_rf_channel.load();
        if (SetRfChannel(restore == 0 ? kEmergencyChannels.rf : restore) == ESP_OK) {
            vTaskDelay(kChannelSettle);
            if (emergency) {
                scan.Stop();
                SetWalkieChannel(kEmergencyChannels.walkie);
            }
            active_rf_channel.store(restore);
            nationwide::LocalRestored();
            if (restore == 0) {
                scan.Restart();
            }
        }
        return;
    }
    if (route != nationwide::Route::Local) {
        return;
    }
    scan.Poll(now);
    if (!idle) {
        last_local_activity.store(now);
        return;
    }
    const auto last_activity = last_local_activity.load();
    if (xTaskGetTickCount() - last_activity >= kLocalQuietTime && nationwide::ProbeDue(now) &&
        xSemaphoreTake(transmit_ready, 0) == pdTRUE) {
        scan.Stop();
        nationwide::BeginProbe();
        xSemaphoreGive(transmit_ready);
    }
}

void SetWalkieChannel(uint8_t channel) {
    walkie_channel.store(channel);
    ResetReceiveAudio();
}

esp_err_t ApplyRadioSettings(RadioSettings next, RadioSettings previous, bool rescan,
                             RfScan& scan) {
    const bool changed = next.Pack() != previous.Pack();
    if (nationwide::CurrentRoute() != nationwide::Route::Local) {
        return changed ? SaveSetting(kChannelsKey, next.Pack()) : ESP_OK;
    }

    const uint8_t old_rf = active_rf_channel.load();
    const bool retune_manually = next.rf != kAutoRadio && next.rf != old_rf;
    if (!changed && !rescan && !retune_manually && walkie_channel.load() == next.walkie) {
        return ESP_OK;
    }

    if (retune_manually) {
        active_rf_channel.store(0);
        const auto result = SetRfChannel(next.rf);
        if (result != ESP_OK) {
            active_rf_channel.store(old_rf);
            return result;
        }
        vTaskDelay(kChannelSettle);
    }

    if (changed) {
        const auto result = SaveSetting(kChannelsKey, next.Pack());
        if (result != ESP_OK) {
            if (retune_manually) {
                if (old_rf == 0) {
                    scan.Restart();
                } else {
                    const auto restore = SetRfChannel(old_rf);
                    if (restore == ESP_OK) {
                        vTaskDelay(kChannelSettle);
                        active_rf_channel.store(old_rf);
                    } else {
                        ESP_LOGE(kTag, "Could not restore RF CH %u: %s",
                                 static_cast<unsigned>(old_rf), esp_err_to_name(restore));
                        scan.Restart();
                    }
                }
            }
            return result;
        }
    }

    SetWalkieChannel(next.walkie);
    if (next.rf == kAutoRadio && (rescan || old_rf == 0)) {
        scan.Restart();
    } else if (next.rf != kAutoRadio) {
        scan.Stop();
        active_rf_channel.store(next.rf);
    }
    return ESP_OK;
}

void ClickSettingsMenu(SettingsMenu& menu, AudioLevels& saved_levels, RadioSettings& saved_channels,
                       RfScan& scan) {
    if (menu.phase == SettingsPhase::Confirm) {
        if (menu.item == SettingsItem::Factory && menu.confirmed) {
            SetTalking(false);
            nationwide::RequestLocal();
            const auto reset = nationwide::RequestFactoryReset(kAudioNamespace, kEmergencyChannels.Pack());
            if (reset == ESP_OK) esp_restart();
            menu.save_failed = true;
            return;
        }
        if (menu.item == SettingsItem::TalkMode) {
            if (menu.confirmed) {
                menu.save_failed = !nationwide::RequestOnline();
                if (menu.save_failed) return;
            }
            nationwide::DismissRecovery();
            menu.phase = SettingsPhase::Closed;
        } else {
            menu.phase = SettingsPhase::Select;
        }
        return;
    }
    if (!menu.Editing()) {
        menu.save_failed = false;
        switch (menu.item) {
        case SettingsItem::Network:
            menu.save_failed = !network_menu.OpenWifi();
            if (!menu.save_failed) scan.Stop();
            return;
        case SettingsItem::RemoteConfig:
            network_menu.OpenRemote();
            return;
        case SettingsItem::TalkMode:
            menu.remote_mode = nationwide::OnlineSelected();
            menu.phase = SettingsPhase::Edit;
            return;
        case SettingsItem::Factory:
            menu.confirmed = false;
            menu.phase = SettingsPhase::Confirm;
            return;
        case SettingsItem::Return:
            menu.phase = SettingsPhase::Closed;
            return;
        default:
            menu.phase = SettingsPhase::Edit;
            return;
        }
    }

    if (menu.item == SettingsItem::TalkMode) {
        menu.save_failed = false;
        if (menu.remote_mode) {
            menu.save_failed = !nationwide::RequestOnline();
        } else {
            nationwide::RequestLocal();
            if (nationwide::CurrentRoute() == nationwide::Route::Local) {
                menu.save_failed = ApplyRadioSettings(kEmergencyChannels, kEmergencyChannels,
                                                      false, scan) != ESP_OK;
            }
        }
        if (!menu.save_failed) menu.phase = SettingsPhase::Select;
        return;
    }

    esp_err_t result = ESP_OK;
    if (menu.item == SettingsItem::Radio || menu.item == SettingsItem::Walkie) {
        const bool rescan = menu.item == SettingsItem::Radio && menu.channels.rf == kAutoRadio;
        result = ApplyRadioSettings(menu.channels, saved_channels, rescan, scan);
        if (result == ESP_OK) {
            saved_channels = menu.channels;
        }
    } else if (menu.levels.Pack() != saved_levels.Pack()) {
        result = SaveSetting(kAudioKey, menu.levels.Pack());
        if (result == ESP_OK) {
            saved_levels = menu.levels;
        }
    }

    menu.save_failed = result != ESP_OK;
    if (menu.save_failed) {
        ESP_LOGW(kTag, "Save settings: %s", esp_err_to_name(result));
        return;
    }
    menu.phase = SettingsPhase::Select;
}

void CaptureAudio(void*) {
    int16_t pcm[walkie::kFrameSamples];
    walkie::AdpcmState state;
    PendingAudio pending{};
    uint8_t seq = 0;
    uint32_t remote_sequence = 0;
    uint32_t sequence_press = 0;
    int burst_peak = 0;

    while (true) {
        const uint32_t capture_state = voice_ready_state.load();
        const bool enabled = CanSendAudio(capture_state);
        if (audio.Read(pcm, walkie::kFrameSamples) != ESP_CODEC_DEV_OK) {
            pending.ptt_state = 0;
            ESP_LOGW(kTag, "Microphone read failed");
            vTaskDelay(kFrameTime);
            continue;
        }

        const bool talking = enabled && CanSendAudio(capture_state);
        // Hold back one frame so a wheel click near release stays out of the transmit queue.
        if (talking && pending.ptt_state == capture_state) {
            if (xQueueSend(transmit_queue, &pending, 0) != pdTRUE) {
                ++tx_queue_drops;
            }
        } else {
            burst_peak = 0;
        }
        if (talking) {
            for (const auto sample : pcm) {
                burst_peak = std::max(burst_peak, std::abs(static_cast<int>(sample)));
            }
            mic_peak.store(burst_peak);
        }

        // Match FoloToy: keep the encoder and sequence running between transmissions.
        pending.captured_at = xTaskGetTickCount();
        pending.ptt_state = talking ? capture_state : 0;
        if (talking) {
            if (sequence_press != capture_state) {
                sequence_press = capture_state;
                remote_sequence = 0;
            }
            pending.sequence = remote_sequence++;
        }
        auto& packet = pending.packet;
        packet.magic = walkie::kMagic;
        packet.version = walkie::kVersion;
        packet.channel = walkie_channel.load();
        packet.seq = seq++;
        walkie::EncodeFrame(pcm, packet, state);
    }
}

void TransmitAudio(void*) {
    PendingAudio frame{};
    while (true) {
        if (xQueueReceive(transmit_queue, &frame, portMAX_DELAY) != pdTRUE ||
            !CanSendAudio(frame.ptt_state)) {
            continue;
        }
        const TickType_t age = xTaskGetTickCount() - frame.captured_at;
        if (age >= kMaxTransmitAge) {
            ++tx_stale;
            continue;
        }
        if (press_route.load() == nationwide::Route::Online) {
            if (nationwide::SendVoice(frame.ptt_state, frame.sequence, frame.packet)) {
                ++tx_frames;
            } else {
                ++tx_errors;
            }
            continue;
        }
        if (xSemaphoreTake(transmit_ready, kMaxTransmitAge - age) != pdTRUE) {
            ++tx_stale;
            continue;
        }
        if (!CanSendAudio(frame.ptt_state) || press_route.load() != nationwide::Route::Local) {
            xSemaphoreGive(transmit_ready);
            continue;
        }
        if (xTaskGetTickCount() - frame.captured_at >= kMaxTransmitAge) {
            ++tx_stale;
            xSemaphoreGive(transmit_ready);
            continue;
        }
        tx_started_at.store(xTaskGetTickCount());
        if (esp_now_send(kBroadcast, reinterpret_cast<const uint8_t*>(&frame.packet),
                         sizeof(frame.packet)) == ESP_OK) {
            ++tx_frames;
        } else {
            ++tx_errors;
            xSemaphoreGive(transmit_ready);
        }
    }
}

void FadeFrom(int16_t* pcm, int16_t previous_sample) {
    for (int i = 0; i < kFadeSamples; ++i) {
        const int new_weight = i + 1;
        const int old_weight = kFadeSamples - new_weight;
        pcm[i] = (previous_sample * old_weight + pcm[i] * new_weight) / kFadeSamples;
    }
}

class PttTone {
public:
    void Mix(int16_t* pcm, uint32_t state, bool can_send) {
        if (state != state_) {
            const bool pressed = (state & 1u) != 0;
            if (pressed && !can_send) {
                return;
            }
            const bool was_pressed = (state_ & 1u) != 0;
            state_ = state;
            offset_ = pressed || was_pressed ? 0 : kPttToneSamples;
            submitted_ = false;
        }
        constexpr int kPhaseCount = 32;
        static constexpr int16_t kSine[kPhaseCount] = {
            0, 599, 1176, 1707, 2172, 2554, 2836, 3011,
            3072, 3011, 2836, 2554, 2172, 1707, 1176, 599,
            0, -599, -1176, -1707, -2172, -2554, -2836, -3011,
            -3072, -3011, -2836, -2554, -2172, -1707, -1176, -599,
        };
        const int phase_step = (state_ & 1u) != 0 ? 3 : 2;
        for (int i = 0; i < walkie::kFrameSamples && offset_ < kPttToneSamples; ++i, ++offset_) {
            const int gain = std::min({offset_, kPttToneSamples - 1 - offset_, kPttToneFade});
            const int tone = kSine[(offset_ * phase_step) % kPhaseCount] * gain / kPttToneFade;
            pcm[i] = std::clamp(static_cast<int>(pcm[i]) + tone, -32768, 32767);
        }
    }

    void AfterWrite(TickType_t now) {
        if ((state_ & 1u) == 0 || offset_ != kPttToneSamples) {
            return;
        }
        // A write can return before the tone leaves DMA. Also allow the microphone one frame.
        if (!submitted_) {
            submitted_ = true;
            submitted_at_ = now;
        } else if (now - submitted_at_ >= kPttToneDrain) {
            voice_ready_state.store(state_);
        }
    }

private:
    uint32_t state_ = 0;
    int offset_ = kPttToneSamples;
    bool submitted_ = false;
    TickType_t submitted_at_ = 0;
};

void PlayAudio(void*) {
    int16_t pcm[walkie::kFrameSamples]{};
    ReceivedAudio frame{};
    bool buffering = true;
    bool previous_audio = false;
    unsigned prefill_age = 0;
    uint8_t conceal_count = 0;
    uint32_t next_seq = 0;
    int16_t previous_sample = 0;
    uint32_t playback_revision = radio_revision.load();
    PttTone tone;

    while (true) {
        const uint32_t revision = radio_revision.load();
        if (playback_revision != revision) {
            playback_revision = revision;
            buffering = true;
            prefill_age = 0;
            conceal_count = 0;
        }
        while (xQueuePeek(receive_queue, &frame, 0) == pdTRUE &&
               frame.revision != radio_revision.load()) {
            xQueueReceive(receive_queue, &frame, 0);
        }
        bool audible = false;
        bool fade = false;
        auto queued = uxQueueMessagesWaiting(receive_queue);
        if (IsTalking() || !HasAudioRoute()) {
            if (queued != 0) {
                xQueueReset(receive_queue);
            }
            queued = 0;
            buffering = true;
        }

        if (queued == 0) {
            prefill_age = 0;
        }
        if (!buffering || (queued != 0 && (queued >= kPrebufferFrames ||
                                          ++prefill_age >= kPrebufferFrames))) {
            const bool available = xQueuePeek(receive_queue, &frame, 0) == pdTRUE &&
                                   frame.revision == revision;
            const auto& packet = frame.packet;
            const uint32_t sequence = frame.remote_sequence ? frame.sequence : packet.seq;
            const uint32_t delta = available && !buffering ? sequence - next_seq : 0;
            const uint32_t gap = frame.remote_sequence ? delta : static_cast<uint8_t>(delta);
            const bool late = frame.remote_sequence ? gap >= 0x80000000u
                                                    : gap >= 256 - kMaxConcealedFrames;
            if (available && late) {
                xQueueReceive(receive_queue, &frame, 0);
                ++rx_late;
                continue;
            }

            const bool short_gap = gap != 0 && gap <= kMaxConcealedFrames;
            if (available && (!short_gap || conceal_count == kMaxConcealedFrames)) {
                if (xQueueReceive(receive_queue, &frame, 0) != pdTRUE || frame.revision != revision ||
                    radio_revision.load() != revision) {
                    continue;
                }
                walkie::DecodeFrame(packet, pcm);
                next_seq = sequence + 1;
                fade = conceal_count != 0 || gap != 0;
                conceal_count = 0;
                buffering = false;
                audible = true;
                last_played_at.store(xTaskGetTickCount());
                last_played_revision.store(revision);
                ++rx_frames;
            } else if (!buffering && conceal_count < kMaxConcealedFrames) {
                ++conceal_count;
                ++next_seq;
                ++rx_concealed;
                if (short_gap) {
                    ++rx_gaps;
                }
            } else {
                buffering = true;
                prefill_age = 0;
            }
        }

        if (radio_revision.load() != revision || !HasAudioRoute() || IsTalking()) {
            audible = false;
        }
        if (!audible) {
            std::memset(pcm, 0, sizeof(pcm));
        }
        if (audible != previous_audio || fade) {
            FadeFrom(pcm, previous_sample);
        }
        previous_audio = audible;
        previous_sample = pcm[walkie::kFrameSamples - 1];

        const uint32_t press = ptt_state.load();
        tone.Mix(pcm, press, CanSendAudio(press));
        if (audio.Write(pcm, walkie::kFrameSamples) != ESP_CODEC_DEV_OK) {
            ESP_LOGW(kTag, "Speaker write failed");
            vTaskDelay(kFrameTime);
        }
        tone.AfterWrite(xTaskGetTickCount());
    }
}

bool IsReceiving(TickType_t now) {
    return rx_frames.load() != 0 && last_played_revision.load() == radio_revision.load() &&
           now - last_played_at.load() < kReceiveIndicatorHold;
}

void ReadDisplayState(DisplayState& state, int battery_percent, TickType_t now) {
    const auto route = nationwide::CurrentRoute();
    const auto local_channel = active_rf_channel.load();
    const bool transitioning = route == nationwide::Route::Probing || route == nationwide::Route::Restoring;
    const bool local_display = route == nationwide::Route::Local || transitioning;
    const bool wifi_connected = nationwide::WifiConnected();
    const bool relay_connected = wifi_connected && nationwide::RelayConnected();
    network_menu.ReadView(state.network);
    state.radio_channel = relay_connected ? nationwide::AccessPointChannel()
                                          : local_display ? local_channel : 0;
    state.mode = !relay_connected && (!local_display || local_channel == 0) ? DisplayMode::Searching
               : CanSendAudio(ptt_state.load()) ? DisplayMode::Sending
               : IsReceiving(now) ? DisplayMode::Receiving : DisplayMode::Idle;
    state.relay_connected = relay_connected;
    state.online_selected = nationwide::OnlineSelected();
    state.wifi_connected = wifi_connected;
    state.wifi_signal = wifi_connected ? nationwide::WifiSignal() : 0;
    state.logical_channel = walkie_channel.load();
    state.battery_percent = battery_percent;
    state.settings = SettingsMenu::Unpack(settings_view.load());
    state.charge = charge_state.load();
    state.wifi_configured = nationwide::WifiConfigured();
    state.peer = nationwide::RemotePeerStatus();
    state.talk_status = nationwide::LastTalkStatus();
    WatcherDisplay::AnimateAddress(state.network, now);
}

esp_err_t RunDisplay() {
    WatcherDisplay display;
    vTaskDelay(pdMS_TO_TICKS(50));
    ESP_RETURN_ON_ERROR(display.Start(), kTag, "start screen");
    ESP_RETURN_ON_ERROR(display.StartBacklight(), kTag, "start screen backlight");
    // The network menu snapshot includes the entire relay address.
    static DisplayState state{};
    static DisplayState next{};
    bool lit = false;
    int battery_percent = -1;
    TickType_t last_battery_sample = xTaskGetTickCount() - kBatteryInterval;
    while (true) {
        const auto now = xTaskGetTickCount();
        if (screen_awake.load()) {
            if (now - last_battery_sample >= kBatteryInterval) {
                battery_percent = audio.BatteryPercent();
                last_battery_sample = now;
            }
            ReadDisplayState(next, battery_percent, now);
            if (!lit || !(next == state)) {
                ESP_RETURN_ON_ERROR(display.Draw(next, lit ? &state : nullptr), kTag, "update screen");
                state = next;
            }
            if (!lit) {
                ESP_RETURN_ON_ERROR(display.SetBacklight(true), kTag, "light screen");
                lit = true;
                ESP_LOGI(kTag, "Display awake: battery=%d%%", battery_percent);
            }
        } else if (lit) {
            ESP_RETURN_ON_ERROR(display.SetBacklight(false), kTag, "blank screen");
            lit = false;
        }
        vTaskDelay(kDisplayRefresh);
    }
}

void DisplayTask(void*) {
    const esp_err_t result = RunDisplay();
    if (result != ESP_OK) {
        ESP_LOGW(kTag, "Display unavailable: %s", esp_err_to_name(result));
    }
    vTaskDelete(nullptr);
}

void PollButton(void*) {
    auto menu = SettingsMenu::Unpack(settings_view.load());
    auto saved_levels = menu.levels;
    auto saved_channels = menu.channels;
    RfScan scan;
    bool released_after_boot = false;
    bool candidate = true;
    bool short_press = false;
    ButtonAction action = ButtonAction::Idle;
    TickType_t last_activity = xTaskGetTickCount();
    TickType_t candidate_since = last_activity;
    TickType_t press_started = 0;
    TickType_t short_released_at = 0;
    int samples = 0;
    TickType_t last_indicator_refresh = last_activity - kChargeLedRefresh;
    unsigned log_interval = 0;
    while (true) {
        const auto now = xTaskGetTickCount();
        network_menu.Poll();
        const int detents = TakeWheelDetents();
        if (network_menu.Open() && detents != 0) {
            network_menu.Turn(detents);
            last_activity = now;
            screen_awake.store(true);
        } else if (menu.Open() && detents != 0) {
            const auto previous = menu.levels;
            menu.Turn(detents);
            menu.levels = ApplyAudioLevels(menu.levels, previous);
            menu.save_failed = false;
            last_activity = now;
            screen_awake.store(true);
        }
        bool pressed = false;
        ChargeState charge = ChargeState::Off;
        const bool controls_ok = audio.ReadControls(pressed, charge) == ESP_OK;
        if (!controls_ok) {
            SetTalking(false);
            action = ButtonAction::Idle;
            short_press = false;
            released_after_boot = false;
            samples = 0;
        } else {
            if (pressed != candidate) {
                candidate = pressed;
                candidate_since = now;
                samples = 0;
            }
            if (!pressed && action == ButtonAction::Talking) {
                SetTalking(false);
                action = ButtonAction::ReleasedTalk;
            }
            if (samples < kDebounceSamples && ++samples == kDebounceSamples) {
                last_activity = now;
                if (!candidate) {
                    const auto held = candidate_since - press_started;
                    if (action == ButtonAction::DoubleTapOrPower && held < kTalkHold) {
                        menu.phase = SettingsPhase::Select;
                        menu.item = SettingsItem::Speaker;
                    } else if (action == ButtonAction::MenuClick) {
                        if (network_menu.Open()) {
                            if (held < kTalkHold) network_menu.Click();
                            else network_menu.Back();
                        } else if (held < kTalkHold) {
                            ClickSettingsMenu(menu, saved_levels, saved_channels, scan);
                        }
                    }
                    short_press = action == ButtonAction::PendingTalk && held < kTalkHold;
                    short_released_at = candidate_since;
                    action = ButtonAction::Idle;
                    released_after_boot = true;
                } else if (released_after_boot) {
                    screen_awake.store(true);
                    press_started = candidate_since;
                    if (menu.Open() || network_menu.Open()) {
                        action = ButtonAction::MenuClick;
                    } else if (short_press && press_started - short_released_at <= kDoubleTapWindow) {
                        action = ButtonAction::DoubleTapOrPower;
                    } else if (short_press && press_started - short_released_at <= kPowerGestureWindow) {
                        action = ButtonAction::PowerHold;
                        ESP_LOGI(kTag, "Power gesture: hold for 3 seconds");
                    } else {
                        action = ButtonAction::PendingTalk;
                    }
                    short_press = false;
                }
            }
        }
        const bool button_held = candidate && samples == kDebounceSamples;
        if (button_held && action == ButtonAction::PendingTalk &&
            now - press_started >= kTalkHold && SetTalking(true)) {
            action = ButtonAction::Talking;
        }
        if (button_held && (action == ButtonAction::PowerHold || action == ButtonAction::DoubleTapOrPower) &&
            now - press_started >= kPowerOffHold) {
            action = ButtonAction::PowerRequested;
            ESP_LOGI(kTag, "Battery power-off requested");
            const auto result = audio.PowerOff([] {
                SetTalking(false);
                nationwide::RequestLocal();
                vTaskDelay(pdMS_TO_TICKS(180));
            });
            if (result == ESP_OK) {
                screen_awake.store(false);
            } else if (result == ESP_ERR_INVALID_STATE) {
                ESP_LOGI(kTag, "Disconnect USB power before shutting down");
            } else {
                ESP_LOGW(kTag, "Power-off failed: %s", esp_err_to_name(result));
            }
        }
        if (controls_ok) {
            const auto previous_charge = charge_state.exchange(charge);
            if (charge != previous_charge || now - last_indicator_refresh >= kChargeLedRefresh) {
                last_indicator_refresh = now;
                audio.SetChargeIndicator(charge);
            }
        }
        if (network_menu.Open() || nationwide::LastTalkStatus() != nationwide::TalkStatus::Idle) {
            screen_awake.store(true);
            last_activity = now;
        } else if (!menu.Open() && !button_held && action == ButtonAction::Idle &&
                   nationwide::CurrentRoute() == nationwide::Route::Local &&
                   nationwide::RecoveryAvailable() && !IsReceiving(now)) {
            nationwide::DismissRecovery();
            menu.phase = SettingsPhase::Confirm;
            menu.item = SettingsItem::TalkMode;
            menu.confirmed = false;
            menu.save_failed = false;
            last_activity = now;
            screen_awake.store(true);
        } else if (button_held || (!menu.Open() && screen_awake.load() && IsReceiving(now))) {
            last_activity = now;
        } else if (now - last_activity >= kScreenIdle) {
            if (menu.Open()) {
                menu = {ApplyAudioLevels(saved_levels, menu.levels), saved_channels};
            }
            screen_awake.store(false);
        }
        settings_view.store(menu.Pack());
        PollRadio(xTaskGetTickCount(), scan,
                  released_after_boot && !candidate &&
                  !network_menu.Open() && (!menu.Open() || nationwide::OnlineSelected()) && !IsReceiving(now),
                  candidate && !menu.Open());
        if (++log_interval == 500) {
            log_interval = 0;
            ESP_LOGI(kTag, "TX=%lu RX=%lu TX_ERR=%lu TX_QFULL=%lu TX_STALE=%lu TX_MAC_FAIL=%lu "
                          "TX_CB_MAX_MS=%lu RX_AIR=%lu RX_AIR_GAP=%lu RX_GAP=%lu "
                          "RX_PLC=%lu RX_LATE=%lu RX_OVERFLOW=%lu RSSI=%d MIC_PEAK=%d",
                     static_cast<unsigned long>(tx_frames.load()),
                     static_cast<unsigned long>(rx_frames.load()),
                     static_cast<unsigned long>(tx_errors.load()),
                     static_cast<unsigned long>(tx_queue_drops.load()),
                     static_cast<unsigned long>(tx_stale.load()),
                     static_cast<unsigned long>(tx_mac_fail.load()),
                     static_cast<unsigned long>(pdTICKS_TO_MS(tx_max_callback_ticks.load())),
                     static_cast<unsigned long>(rx_air_frames.load()),
                     static_cast<unsigned long>(rx_air_gaps.load()),
                     static_cast<unsigned long>(rx_gaps.load()),
                     static_cast<unsigned long>(rx_concealed.load()),
                     static_cast<unsigned long>(rx_late.load()),
                     static_cast<unsigned long>(rx_overflows.load()),
                     rx_rssi.load(),
                     mic_peak.load());
        }
        vTaskDelay(kButtonPoll);
    }
}

}  // namespace

extern "C" void app_main() {
    audio.Start();
    receive_queue = xQueueCreate(kQueueLength, sizeof(ReceivedAudio));
    ESP_ERROR_CHECK(receive_queue != nullptr ? ESP_OK : ESP_ERR_NO_MEM);
    transmit_queue = xQueueCreate(kTransmitQueueLength, sizeof(PendingAudio));
    ESP_ERROR_CHECK(transmit_queue != nullptr ? ESP_OK : ESP_ERR_NO_MEM);
    transmit_ready = xSemaphoreCreateBinary();
    ESP_ERROR_CHECK(transmit_ready != nullptr ? ESP_OK : ESP_ERR_NO_MEM);
    xSemaphoreGive(transmit_ready);
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(nationwide::ResumeFactoryReset(kAudioNamespace, kEmergencyChannels.Pack()));
    const SettingsMenu menu{ApplyAudioLevels(LoadAudioLevels(), AudioLevels{}), LoadRadioSettings()};
    settings_view.store(menu.Pack());
    walkie_channel.store(kEmergencyChannels.walkie);
    StartRadio(kEmergencyChannels.rf);
    active_rf_channel.store(kEmergencyChannels.rf);
    ESP_LOGI(kTag, "Settings: audio, RF and walkie channels, RF=%u walkie CH=%u",
             static_cast<unsigned>(menu.channels.rf), static_cast<unsigned>(menu.channels.walkie));
    const auto wheel_status = StartWheel();
    if (wheel_status != ESP_OK) {
        ESP_LOGW(kTag, "Wheel unavailable: %s", esp_err_to_name(wheel_status));
    }
    if (xTaskCreate(DisplayTask, "walkie_display", 4096, nullptr, 2, nullptr) != pdPASS) {
        ESP_LOGW(kTag, "Could not start display task");
    }
    ESP_ERROR_CHECK(xTaskCreate(PlayAudio, "walkie_rx", 5120, nullptr, 6, nullptr) ==
                            pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(xTaskCreate(PollButton, "walkie_button", 3072, nullptr, 4, nullptr) ==
                            pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(xTaskCreate(CaptureAudio, "walkie_capture", 4096, nullptr, 6, nullptr) ==
                            pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(xTaskCreate(TransmitAudio, "walkie_tx", 4096, nullptr, 6, nullptr) ==
                            pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_LOGI(kTag, "Ready: Wi-Fi RF %u, walkie CH %u",
             static_cast<unsigned>(kEmergencyChannels.rf), static_cast<unsigned>(kEmergencyChannels.walkie));
    ESP_LOGI(kTag, "ESP-NOW TX mode: broadcast; station power save disabled");
    ESP_LOGI(kTag, "PTT tones: local speaker feedback");
}
