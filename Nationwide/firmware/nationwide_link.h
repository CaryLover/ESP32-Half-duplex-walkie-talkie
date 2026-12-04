#pragma once

#include <cstdint>

#include "freertos/FreeRTOS.h"
#include "passport_packet.h"
#include "wifi_setup.h"

namespace nationwide {

enum class Route : uint8_t { Local, Probing, Online, Restoring, Provisioning };
enum class TalkStatus : uint8_t { Idle, Busy, PeerUnavailable, Timeout, Interrupted, RelayUnavailable };
enum class PeerStatus : uint8_t { Unknown, Ready, Unavailable };

struct AudioCallbacks {
    void (*invalidate)();
    void (*receive)(const walkie::Packet&, uint32_t sequence, bool remote_sequence);
};

// Initialize after esp_wifi_init and before esp_wifi_start. The button task owns
// local RF tuning and starts probes only after the last ESP-NOW send completes.
void Initialize(AudioCallbacks audio);
Route CurrentRoute();
bool ProbeDue(TickType_t now);
void BeginProbe();
void CancelProbe();
void LocalRestored();
uint8_t AccessPointChannel();
bool WifiConnected();
uint8_t WifiSignal();
bool RelayConnected();
bool OnlineSelected();
PeerStatus RemotePeerStatus();
TalkStatus LastTalkStatus();
bool WifiConfigured();
bool RestoreEmergency();
bool RecoveryAvailable();
void DismissRecovery();
void RequestLocal();
bool RequestOnline();
bool StartWifiSetup();
void CloseWifiSetup();
SetupStatus WifiSetupStatus();
uint32_t SetupHotspotSuffix();

void SetPress(uint32_t press);
bool HasGrant(uint32_t press);
bool SendVoice(uint32_t press, uint32_t sequence, const walkie::Packet& packet);

}  // namespace nationwide
