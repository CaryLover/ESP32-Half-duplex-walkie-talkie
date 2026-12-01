#pragma once

#include "network_glyphs.h"
#include "nationwide_link.h"
#include "watcher_audio_menu.h"
#include "wifi_setup.h"

namespace nationwide {

constexpr int kNetworkTextHeight = 16;

inline int NetworkGlyphWidth(char32_t value) {
    return value == U' ' ? 5 : value < 128 ? 9 : 16;
}

inline int NetworkTextWidth(const char32_t* text) {
    int width = 0;
    for (; *text; ++text) width += NetworkGlyphWidth(*text);
    return width;
}

template <typename PutPixel>
void DrawNetworkTextRow(const char32_t* text, int x, int row, PutPixel pixel) {
    if (row < 0 || row >= kNetworkTextHeight) return;
    for (; *text; ++text) {
        for (const auto& glyph : kNetworkGlyphs) {
            if (glyph.code != *text) continue;
            const auto bits = glyph.rows[row];
            for (int column = 0; column < NetworkGlyphWidth(*text); ++column) {
                if (bits & (uint16_t{1} << column)) pixel(x + column);
            }
            break;
        }
        x += NetworkGlyphWidth(*text);
    }
}

inline const char32_t* NetworkSettingLabel(SettingsItem item) {
    switch (item) {
    case SettingsItem::Network: return U"手机配网";
    case SettingsItem::Local: return U"切换近距";
    case SettingsItem::Preset: return U"调用近距偏好";
    case SettingsItem::Remote: return U"切换远程";
    case SettingsItem::Factory: return U"恢复出厂设置";
    case SettingsItem::Return: return U"返回";
    default: return U"";
    }
}

inline const char32_t* SetupTitle(SetupStatus status) {
    switch (status) {
    case SetupStatus::Starting: return U"正在开启配网";
    case SetupStatus::AccessPoint: return U"连接手机到以下热点";
    case SetupStatus::Testing: return U"正在连接 Wi-Fi";
    case SetupStatus::Retry: return U"Wi-Fi 连接失败，请重试";
    case SetupStatus::CheckingRelay: return U"Wi-Fi 已连接，检查中继";
    case SetupStatus::RemoteReady: return U"远程就绪";
    case SetupStatus::WifiOnly: return U"Wi-Fi 已保存，远程不可用";
    case SetupStatus::Failed: return U"配网失败或超时";
    default: return U"";
    }
}

inline bool ShowHotspot(SetupStatus status) {
    return status == SetupStatus::AccessPoint || status == SetupStatus::Retry;
}

inline const char32_t* ConnectionNotice(TalkStatus talk, PeerStatus peer) {
    switch (talk) {
    case TalkStatus::Busy: return U"对讲忙";
    case TalkStatus::PeerUnavailable: return U"对方未就绪";
    case TalkStatus::Timeout: return U"申请超时";
    case TalkStatus::Interrupted: return U"通话中断";
    case TalkStatus::RelayUnavailable: return U"远程不可用";
    case TalkStatus::Idle: break;
    }
    if (peer == PeerStatus::Ready) return U"对方在线";
    if (peer == PeerStatus::Unavailable) return U"对方未就绪";
    return nullptr;
}

inline void NetworkDigits(char32_t* text, unsigned digits, uint32_t number) {
    while (digits > 0) {
        text[--digits] = U'0' + number % 10;
        number /= 10;
    }
}

template <typename DrawLine>
void DrawSetupLines(SetupView view, DrawLine line) {
    line(0, SetupTitle(view.status));
    if (ShowHotspot(view.status)) {
        char32_t hotspot[] = U"TALKER-000000";
        char32_t password[] = U"密码 00000000";
        NetworkDigits(hotspot + 7, 6, view.hotspot);
        NetworkDigits(password + 3, 8, view.password);
        line(1, hotspot);
        line(2, password);
        line(3, U"使用浏览器打开");
        line(4, U"192.168.4.1");
    }
    const bool active = view.status <= SetupStatus::CheckingRelay;
    line(5, active ? U"按键取消" : U"按键返回");
}

}  // namespace nationwide
