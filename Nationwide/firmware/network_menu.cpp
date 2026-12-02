#include "network_menu.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string_view>

#include "freertos/task.h"
#include "nationwide_link.h"

namespace nationwide {
namespace {

constexpr const char32_t* kRemoteLabels[] = {
    U"手机配置", U"中继地址", U"DNS", U"注册端口", U"语音端口", U"用户名", U"密码", U"返回",
};
constexpr int kRemoteBack = std::size(kRemoteLabels) - 1;

template <size_t Size>
void Text(char32_t (&target)[Size], const char32_t* text) {
    const auto length = std::min(Size - 1, std::u32string_view(text).size());
    std::copy_n(text, length, target);
    target[length] = U'\0';
}

template <size_t Size>
void AsciiText(char32_t (&target)[Size], const char* text) {
    const auto length = std::min(Size - 1, std::strlen(text));
    for (size_t i = 0; i < length; ++i) {
        const auto character = static_cast<unsigned char>(text[i]);
        target[i] = character < 0x80 ? character : U'?';
    }
    target[length] = U'\0';
}

template <size_t Size>
void Number(char32_t (&target)[Size], unsigned number) {
    char value[12];
    std::snprintf(value, sizeof(value), "%u", number);
    AsciiText(target, value);
}

}  // namespace

void NetworkMenu::OpenRemote() {
    remote_ = LoadNetworkProfiles().remote;
    screen_ = Screen::Remote;
    selected_ = 0;
    portal_failed_ = false;
    Refresh();
}

bool NetworkMenu::OpenWifi() {
    if (!StartWifiSetup()) return false;
    screen_ = Screen::Wifi;
    status_ = SetupStatus::Starting;
    Refresh();
    return true;
}

void NetworkMenu::Poll() {
    if (screen_ != Screen::Wifi) return;
    const auto status = WifiSetupStatus();
    if (status == status_) return;
    status_ = status;
    if (status_ == SetupStatus::Idle) screen_ = Screen::Closed;
    Refresh();
}

void NetworkMenu::Close() {
    if (screen_ == Screen::Wifi) {
        if (status_ == SetupStatus::Saved) return;
        CloseWifiSetup();
    }
    screen_ = Screen::Closed;
    remote_ = {};
    Refresh();
}

void NetworkMenu::Back() {
    Close();
}

void NetworkMenu::Turn(int detents) {
    if (screen_ != Screen::Remote || detents == 0) return;
    selected_ = std::clamp(selected_ + detents, 0, kRemoteBack);
    portal_failed_ = false;
    Refresh();
}

void NetworkMenu::Click() {
    if (screen_ == Screen::Wifi || (screen_ == Screen::Remote && selected_ == kRemoteBack)) {
        Close();
    } else if (screen_ == Screen::Remote) {
        // The on-device list shows the saved values. Changes go through the phone.
        if (!OpenWifi()) {
            portal_failed_ = true;
            Refresh();
        }
    }
}

void NetworkMenu::PortalView(NetworkMenuView& view) const {
    view.title = U"WIFI设置";
    view.hint = U"短按取消";
    switch (status_) {
    case SetupStatus::Starting:
        view.title = U"正在开启热点";
        break;
    case SetupStatus::AccessPoint:
    case SetupStatus::Retry: {
        char ssid[15];
        std::snprintf(ssid, sizeof(ssid), "TALKER-%06lu", static_cast<unsigned long>(SetupHotspotSuffix()));
        view.count = 3;
        view.rows[0].label = U"热点";
        AsciiText(view.rows[0].value, ssid);
        view.rows[1].label = U"热点密码";
        AsciiText(view.rows[1].value, kSetupHotspotPassword);
        view.rows[2].label = U"浏览器打开";
        AsciiText(view.rows[2].value, "192.168.4.1");
        if (status_ == SetupStatus::Retry) {
            view.title = U"连接失败，请重试";
            view.error = true;
        }
        break;
    }
    case SetupStatus::Testing:
        view.title = U"正在连接 Wi-Fi";
        break;
    case SetupStatus::Saved:
        view.title = U"已保存";
        view.hint = U"设备即将重启";
        break;
    case SetupStatus::Failed:
        view.title = U"配网失败或超时";
        view.hint = U"短按返回";
        view.error = true;
        break;
    default:
        break;
    }
}

void NetworkMenu::RemoteView(NetworkMenuView& view) const {
    view.title = U"远程对讲";
    view.hint = portal_failed_ ? U"暂时无法开启热点" : U"短按打开手机配置";
    view.error = portal_failed_;
    const int first = std::max(0, selected_ - kNetworkMenuRows + 1);
    for (int i = first; i <= kRemoteBack && view.count < kNetworkMenuRows; ++i) {
        auto& row = view.rows[view.count++];
        row.label = kRemoteLabels[i];
        row.selected = i == selected_;
        switch (i) {
        case 1:
            if (remote_.host[0]) {
                view.address_row = view.count - 1;
                std::strcpy(view.address, remote_.host);
            }
            break;
        case 2: AsciiText(row.value, remote_.dns); break;
        case 3: Number(row.value, remote_.registration_port); break;
        case 4: Number(row.value, remote_.voice_port); break;
        case 5: AsciiText(row.value, remote_.username); break;
        case 6: if (remote_.password[0]) Text(row.value, U"******"); break;
        default: Text(row.value, kMenuArrow); break;
        }
        if (!row.value[0] && view.address_row != view.count - 1) Text(row.value, U"未设置");
    }
    if (selected_ == kRemoteBack && !portal_failed_) view.hint = U"短按返回";
}

void NetworkMenu::ReadView(NetworkMenuView& snapshot) const {
    portENTER_CRITICAL(&view_lock_);
    snapshot = view_;
    portEXIT_CRITICAL(&view_lock_);
}

void NetworkMenu::Refresh() {
    NetworkMenuView next{};
    if (screen_ == Screen::Wifi) PortalView(next);
    if (screen_ == Screen::Remote) RemoteView(next);
    if (next.address_row >= 0) next.address_started = xTaskGetTickCount();
    portENTER_CRITICAL(&view_lock_);
    next.revision = view_.revision + 1;
    view_ = next;
    portEXIT_CRITICAL(&view_lock_);
}

}  // namespace nationwide
