#pragma once

#include <array>
#include <cstdint>

#include "wifi_setup.h"

namespace nationwide {

constexpr int kNetworkMenuRows = 5;
inline constexpr auto kMenuArrow = U"›";

struct NetworkMenuRow {
    const char32_t* label = nullptr;
    char32_t value[16]{};
    bool selected = false;
};

struct NetworkMenuView {
    const char32_t* title = nullptr;
    const char32_t* hint = nullptr;
    std::array<NetworkMenuRow, kNetworkMenuRows> rows{};
    int count = 0;
    bool error = false;
    uint32_t revision = 0;
    char address[sizeof(RemoteProfile::host)]{};
    int address_row = -1;
    TickType_t address_started = 0;
    int address_offset = 0;
};

class NetworkMenu {
public:
    void OpenRemote();
    bool OpenWifi();
    bool Open() const { return screen_ != Screen::Closed; }
    void Turn(int detents);
    void Click();
    void Back();
    void Poll();
    void ReadView(NetworkMenuView& snapshot) const;

private:
    enum class Screen { Closed, Remote, Wifi };

    void Refresh();
    void Close();
    void PortalView(NetworkMenuView& view) const;
    void RemoteView(NetworkMenuView& view) const;

    Screen screen_ = Screen::Closed;
    SetupStatus status_ = SetupStatus::Idle;
    int selected_ = 0;
    bool portal_failed_ = false;
    RemoteProfile remote_{};
    mutable portMUX_TYPE view_lock_ = portMUX_INITIALIZER_UNLOCKED;
    NetworkMenuView view_{};
};

}  // namespace nationwide
