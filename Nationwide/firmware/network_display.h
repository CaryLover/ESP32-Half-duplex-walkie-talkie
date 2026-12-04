#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>

#include "nationwide_link.h"
#include "network_menu.h"
#include "watcher_audio_menu.h"

namespace nationwide {

constexpr int kNetworkTextHeight = 26;
constexpr int kNetworkCjkHeight = 16;
constexpr int kNetworkCjkTop = (kNetworkTextHeight - kNetworkCjkHeight) / 2;
constexpr int kLatinRecordSize = 3;
constexpr int kLatinIndexSize = (U'~' - U' ' + 1) * kLatinRecordSize;
constexpr int kActionGap = 8;
constexpr int kAddressScrollGap = 18;

constexpr uint16_t Blend565(uint16_t foreground, uint16_t background, unsigned alpha) {
    const unsigned inverse = 15 - alpha;
    const unsigned red = ((foreground >> 11) * alpha + (background >> 11) * inverse + 7) / 15;
    const unsigned green = (((foreground >> 5) & 63) * alpha +
                            ((background >> 5) & 63) * inverse + 7) / 15;
    const unsigned blue = ((foreground & 31) * alpha + (background & 31) * inverse + 7) / 15;
    return (red << 11) | (green << 5) | blue;
}

template <typename Mask>
struct MenuCaption {
    std::u32string_view text;
    const Mask& mask;
};

template <typename Mask, std::size_t Size>
const Mask* FindMenuCaption(const MenuCaption<Mask> (&captions)[Size], std::u32string_view text) {
    for (const auto& caption : captions) {
        if (caption.text == text) return &caption.mask;
    }
    return nullptr;
}

extern const uint8_t kNetworkFontStart[] asm("_binary_network_font_bin_start");
extern const uint8_t kNetworkFontEnd[] asm("_binary_network_font_bin_end");
extern const uint8_t kNetworkLatinFont[] asm("_binary_network_latin_font_bin_start");

inline uint16_t NetworkFontWord(const uint8_t* bytes) {
    return static_cast<uint16_t>(bytes[0] | (bytes[1] << 8));
}

inline const uint8_t* NetworkGlyph(char32_t value) {
    constexpr int kGlyphBytes = 2 + 2 * kNetworkCjkHeight;
    int first = 0;
    int end = (kNetworkFontEnd - kNetworkFontStart) / kGlyphBytes;
    const int count = end;
    while (first < end) {
        const int middle = first + (end - first) / 2;
        const auto code = NetworkFontWord(kNetworkFontStart + middle * kGlyphBytes);
        if (code < value) first = middle + 1;
        else end = middle;
    }
    if (first < count) {
        const auto* glyph = kNetworkFontStart + first * kGlyphBytes;
        if (NetworkFontWord(glyph) == value) return glyph + 2;
    }
    return kNetworkFontStart + (U'?' - U' ') * kGlyphBytes + 2;
}

inline const uint8_t* LatinGlyphRecord(char32_t value) {
    return value >= U' ' && value <= U'~'
        ? kNetworkLatinFont + (value - U' ') * kLatinRecordSize : nullptr;
}

inline int NetworkGlyphWidth(char32_t value) {
    const auto* record = LatinGlyphRecord(value);
    return record ? record[2] : 16;
}

template <typename Char>
int NetworkTextWidth(const Char* text) {
    int width = 0;
    for (; *text; ++text) width += NetworkGlyphWidth(*text);
    return width;
}

inline int ActionValueWidth(int row_width, int label_width) {
    return std::max(22, row_width - kActionGap - label_width);
}

template <typename Mask, std::size_t Size>
void UpdateAddressScroll(NetworkMenuView& view, TickType_t now, int row_width,
                         const MenuCaption<Mask> (&captions)[Size]) {
    view.address_offset = 0;
    if (view.address_row < 0) return;
    const auto* label = view.rows[view.address_row].label;
    const auto* caption = FindMenuCaption(captions, label);
    const int available = ActionValueWidth(row_width, caption ? caption->width : NetworkTextWidth(label));
    const int width = NetworkTextWidth(view.address);
    if (width <= available) return;
    constexpr auto kPause = pdMS_TO_TICKS(900);
    constexpr auto kStep = pdMS_TO_TICKS(75);
    const auto elapsed = now - view.address_started;
    const auto steps = elapsed > kPause ? (elapsed - kPause) / kStep : 0;
    view.address_offset = static_cast<int>(steps * 2 % (width + kAddressScrollGap));
}

template <typename PutPixel>
void DrawCoverageRow(const uint8_t* coverage, int width, int x, int row, PutPixel pixel) {
    const int start = width * row;
    for (int column = 0; column < width; ++column) {
        const int index = start + column;
        const uint8_t pair = coverage[index / 2];
        const unsigned alpha = index % 2 == 0 ? pair >> 4 : pair & 15;
        if (alpha != 0) pixel(x + column, alpha);
    }
}

template <typename PutPixel>
void DrawNetworkGlyphRow(char32_t value, int x, int row, PutPixel pixel) {
    const int width = NetworkGlyphWidth(value);
    if (const auto* record = LatinGlyphRecord(value)) {
        DrawCoverageRow(kNetworkLatinFont + kLatinIndexSize + NetworkFontWord(record),
                        width, x, row, pixel);
    } else if (row >= kNetworkCjkTop && row < kNetworkCjkTop + kNetworkCjkHeight) {
        const auto bits = NetworkFontWord(NetworkGlyph(value) + (row - kNetworkCjkTop) * 2);
        for (int column = 0; column < width; ++column) {
            if (bits & (uint16_t{1} << column)) pixel(x + column, 15);
        }
    }
}

template <typename PutPixel>
void DrawAddressRow(const char* address, int left, int right, int row, int offset, PutPixel pixel) {
    if (row < 0 || row >= kNetworkTextHeight) return;
    const auto draw = [&](int x) {
        for (const char* character = address; *character && x < right; ++character) {
            const auto value = static_cast<unsigned char>(*character);
            const int width = NetworkGlyphWidth(value);
            if (x + width > left) {
                DrawNetworkGlyphRow(value, x, row, [&](int column, unsigned alpha) {
                    if (column >= left && column < right) pixel(column, alpha);
                });
            }
            x += width;
        }
    };
    draw(left - offset);
    if (offset != 0) draw(left - offset + NetworkTextWidth(address) + kAddressScrollGap);
}

template <typename PutPixel>
void DrawNetworkTextRow(const char32_t* text, int x, int row, PutPixel pixel,
                        int right = std::numeric_limits<int>::max()) {
    if (row < 0 || row >= kNetworkTextHeight) return;
    const bool clipped = NetworkTextWidth(text) > right - x;
    for (; *text; ++text) {
        auto value = *text;
        const int width = NetworkGlyphWidth(value);
        const bool ellipsis = clipped && x + width + NetworkGlyphWidth(U'…') > right;
        if (ellipsis) value = U'…';
        const int visible = NetworkGlyphWidth(value);
        if (x + visible > right) break;
        DrawNetworkGlyphRow(value, x, row, pixel);
        if (ellipsis) break;
        x += width;
    }
}

inline const char32_t* NetworkSettingLabel(SettingsItem item) {
    switch (item) {
    case SettingsItem::Network: return U"WIFI设置";
    case SettingsItem::RemoteConfig: return U"远程对讲";
    case SettingsItem::TalkMode: return U"对讲模式";
    case SettingsItem::Factory: return U"恢复出厂设置";
    case SettingsItem::Return: return U"返回";
    default: return U"";
    }
}

inline const char32_t* TalkModeLabel(const SettingsMenu& menu, bool online_selected) {
    const bool remote = menu.EditingTalkMode() ? menu.remote_mode : online_selected;
    return remote ? U"远距" : U"近距";
}

inline const char32_t* TalkModeConnectionHint(bool online_selected, bool relay_connected, TalkStatus status) {
    if (online_selected && !relay_connected) return U"远距连接中";
    if (!online_selected && status == TalkStatus::RelayUnavailable) return U"远距连接失败";
    return nullptr;
}

inline int SettingsFirstRow(SettingsItem selected) {
    return std::max(0, static_cast<int>(selected) - 4);
}

enum class HomeNotice : uint8_t {
    None,
    PeerOnline,
    PeerUnavailable,
    TalkBusy,
    TalkTimeout,
    TalkInterrupted,
    RelayUnavailable,
};

constexpr HomeNotice ConnectionNotice(TalkStatus talk, PeerStatus peer) {
    switch (talk) {
    case TalkStatus::Busy: return HomeNotice::TalkBusy;
    case TalkStatus::PeerUnavailable: return HomeNotice::PeerUnavailable;
    case TalkStatus::Timeout: return HomeNotice::TalkTimeout;
    case TalkStatus::Interrupted: return HomeNotice::TalkInterrupted;
    case TalkStatus::RelayUnavailable: return HomeNotice::RelayUnavailable;
    case TalkStatus::Idle: break;
    }
    if (peer == PeerStatus::Ready) return HomeNotice::PeerOnline;
    if (peer == PeerStatus::Unavailable) return HomeNotice::PeerUnavailable;
    return HomeNotice::None;
}

}  // namespace nationwide
