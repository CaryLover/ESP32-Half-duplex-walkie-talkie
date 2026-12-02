#pragma once

#include <algorithm>
#include <cstdint>

constexpr uint8_t kSpeakerMax = 100;
constexpr uint8_t kSpeakerStep = 5;
constexpr uint8_t kMicrophoneMax = 30;
constexpr uint8_t kMicrophoneStep = 3;

struct AudioLevels {
    uint8_t speaker = 55;
    uint8_t microphone = 27;

    constexpr bool Valid() const {
        return speaker <= kSpeakerMax && speaker % kSpeakerStep == 0 &&
               microphone <= kMicrophoneMax && microphone % kMicrophoneStep == 0;
    }

    constexpr uint16_t Pack() const {
        return speaker | (static_cast<uint16_t>(microphone) << 8);
    }

    static constexpr AudioLevels Unpack(uint16_t packed) {
        return {static_cast<uint8_t>(packed), static_cast<uint8_t>(packed >> 8)};
    }
};

constexpr uint8_t kMaxRfChannel = 13;
constexpr uint8_t kMaxWalkieChannel = 6;
constexpr uint8_t kAutoRadio = 0;

struct RadioSettings {
    uint8_t rf = kAutoRadio;
    uint8_t walkie = 1;

    constexpr bool Valid() const {
        return rf <= kMaxRfChannel && walkie >= 1 && walkie <= kMaxWalkieChannel;
    }
    constexpr uint16_t Pack() const {
        return rf | (static_cast<uint16_t>(walkie) << 4);
    }
    static constexpr RadioSettings Unpack(uint16_t packed) {
        return {static_cast<uint8_t>(packed & 0xf), static_cast<uint8_t>(packed >> 4)};
    }
};

enum class SettingsPhase : uint8_t { Closed, Select, Edit, Confirm };
enum class SettingsItem : uint8_t { Speaker, Microphone, Radio, Walkie, Network, RemoteConfig, TalkMode, Factory, Return };

struct SettingsMenu {
    AudioLevels levels{};
    RadioSettings channels{};
    SettingsPhase phase = SettingsPhase::Closed;
    SettingsItem item = SettingsItem::Speaker;
    bool save_failed = false;
    bool confirmed = false;
    bool remote_mode = false;

    constexpr bool Open() const { return phase != SettingsPhase::Closed; }
    constexpr bool Editing() const { return phase == SettingsPhase::Edit; }
    constexpr bool EditingTalkMode() const { return Editing() && item == SettingsItem::TalkMode; }
    constexpr uint32_t Pack() const {
        return levels.Pack() | (static_cast<uint32_t>(channels.Pack()) << 16) |
               (static_cast<uint32_t>(item) << 23) | (static_cast<uint32_t>(phase) << 27) |
               (static_cast<uint32_t>(save_failed) << 29) | (static_cast<uint32_t>(confirmed) << 30) |
               (static_cast<uint32_t>(remote_mode) << 31);
    }
    static constexpr SettingsMenu Unpack(uint32_t packed) {
        return {AudioLevels::Unpack(static_cast<uint16_t>(packed)),
                RadioSettings::Unpack((packed >> 16) & 0x7f),
                static_cast<SettingsPhase>((packed >> 27) & 3),
                static_cast<SettingsItem>((packed >> 23) & 15),
                ((packed >> 29) & 1) != 0, ((packed >> 30) & 1) != 0, ((packed >> 31) & 1) != 0};
    }
    void Turn(int detents) {
        if (detents == 0 || !Open()) {
            return;
        }
        if (phase == SettingsPhase::Select) {
            item = static_cast<SettingsItem>(std::clamp(static_cast<int>(item) + detents, 0,
                                                       static_cast<int>(SettingsItem::Return)));
            return;
        }
        if (phase == SettingsPhase::Confirm) {
            confirmed = detents > 0;
            return;
        }
        switch (item) {
        case SettingsItem::Speaker:
            levels.speaker = std::clamp(levels.speaker + detents * kSpeakerStep, 0,
                                       static_cast<int>(kSpeakerMax));
            break;
        case SettingsItem::Microphone:
            levels.microphone = std::clamp(levels.microphone + detents * kMicrophoneStep, 0,
                                           static_cast<int>(kMicrophoneMax));
            break;
        case SettingsItem::Radio:
            channels.rf = std::clamp(channels.rf + detents, 0, static_cast<int>(kMaxRfChannel));
            break;
        case SettingsItem::Walkie:
            channels.walkie = std::clamp(channels.walkie + detents, 1,
                                         static_cast<int>(kMaxWalkieChannel));
            break;
        case SettingsItem::TalkMode:
            remote_mode = detents > 0;
            break;
        case SettingsItem::Network:
        case SettingsItem::RemoteConfig:
        case SettingsItem::Factory:
        case SettingsItem::Return:
            break;
        }
    }
};
