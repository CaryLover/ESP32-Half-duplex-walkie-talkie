"""Render the Watcher LCD assets and the matching four-state PNG preview."""

from itertools import groupby
import json
from pathlib import Path

from PIL import Image, ImageChops, ImageColor, ImageDraw, ImageFont


ROOT = Path(__file__).resolve().parents[1]
MENU_TEXT = ROOT.parent / "Nationwide" / "firmware" / "settings_menu_text.json"
FONTS = Path(r"C:\Windows\Fonts")
SIZE = 412
SCALE = 2
DIGIT_WIDTH, DIGIT_HEIGHT, DIGIT_Y = 17, 30, 296
CHANNEL_X, RADIO_X = 135, 243
BACKGROUND = "#0D1725"
CARD = "#172538"
TEXT = "#EDF4FA"
MUTED = "#9EADC0"
HOME_TITLE = "对讲机"
HOME_TITLE_CENTER = (SIZE // 2, 62)
HOME_TITLE_SIZE = 22
HOME_STATE_CENTER = (SIZE // 2, 224)
HOME_STATE_SIZE = 37
HOME_IDLE_LABEL = "待机"
HOME_IDLE_COLOR = "#72E4BF"
HOME_RANGE_GAP = 9
HOME_HINT_CENTER = (SIZE // 2, 357)
HOME_HINT_SIZE = 17
HOME_WIFI_HINT_Y = HOME_HINT_CENTER[1] + 22

STATES = (
    ("Searching", "搜寻信道", "按住 FoloToy 的 OK 键", "#F8C272"),
    ("Idle", HOME_IDLE_LABEL, "按住滚轮说话", HOME_IDLE_COLOR),
    ("Sending", "发送中", "松开滚轮结束", "#FF8D79"),
    ("Receiving", "接收中", "正在播放对方语音", "#80B9FF"),
)


def text_font(size, *, bold=False, mono=False):
    face = "consolab.ttf" if mono else ("msyhbd.ttc" if bold else "msyh.ttc")
    return ImageFont.truetype(str(FONTS / face), size * SCALE)


def text(draw, xy, value, size, color, *, bold=False, mono=False):
    font = text_font(size, bold=bold, mono=mono)
    x, y = (coordinate * SCALE for coordinate in xy)
    box = draw.textbbox((0, 0), value, font=font)
    draw.text((x - (box[0] + box[2]) / 2, y - (box[1] + box[3]) / 2),
              value, font=font, fill=color)


def render_state(state, *, show_hint=True):
    key, label, hint, color = state
    image = Image.new("RGB", (SIZE * SCALE, SIZE * SCALE), "#060A10")
    draw = ImageDraw.Draw(image)

    def coords(*values):
        return tuple(v * SCALE for v in values)

    draw.ellipse(coords(3, 3, 408, 408), fill=BACKGROUND, outline="#2C3D53", width=2 * SCALE)
    text(draw, HOME_TITLE_CENTER, HOME_TITLE, HOME_TITLE_SIZE, MUTED, bold=True)
    draw.ellipse(coords(153, 91, 259, 197), fill="#132237", outline=color, width=2 * SCALE)
    if key == "Searching":
        for radius in (13, 23, 33):
            draw.arc(coords(206 - radius, 153 - radius, 206 + radius, 153 + radius),
                     217, 323, fill=color, width=4 * SCALE)
        draw.ellipse(coords(202, 152, 210, 160), fill=color)
    elif key == "Idle":
        draw.rounded_rectangle(coords(197, 118, 215, 151), radius=8 * SCALE, outline=color,
                               width=4 * SCALE)
        draw.arc(coords(189, 131, 223, 162), 0, 180, fill=color, width=4 * SCALE)
        draw.line(coords(206, 162, 206, 171), fill=color, width=4 * SCALE)
        draw.line(coords(197, 171, 215, 171), fill=color, width=4 * SCALE)
    else:
        bars = (12, 27, 42, 31, 17)
        if key == "Receiving":
            bars = tuple(reversed(bars))
        for i, height in enumerate(bars):
            x = 178 + i * 13
            draw.rounded_rectangle(coords(x, 144 - height / 2, x + 5, 144 + height / 2),
                                   radius=2 * SCALE, fill=color)
    text(draw, HOME_STATE_CENTER, label, HOME_STATE_SIZE, color, bold=True)

    for center, title in ((152, "对讲频道"), (260, "射频信道")):
        draw.rounded_rectangle(coords(center - 49, 267, center + 49, 332),
                               radius=17 * SCALE, fill=CARD, outline="#2B3D52",
                               width=SCALE)
        text(draw, (center, 284), title, 15, MUTED)
    if show_hint:
        text(draw, HOME_HINT_CENTER, hint, HOME_HINT_SIZE, MUTED)
    return image.resize((SIZE, SIZE), Image.Resampling.LANCZOS)


def digit(value):
    image = Image.new("RGB", (DIGIT_WIDTH * SCALE, DIGIT_HEIGHT * SCALE), CARD)
    text(ImageDraw.Draw(image), (DIGIT_WIDTH / 2, DIGIT_HEIGHT / 2),
         value, 25, TEXT, mono=True)
    return image.resize((DIGIT_WIDTH, DIGIT_HEIGHT), Image.Resampling.LANCZOS)


def rgb565(rgb):
    r, g, b = rgb
    return (r >> 3) << 11 | (g >> 2) << 5 | b >> 3


def wire565(rgb565_value):
    return ((rgb565_value & 0xFF) << 8) | (rgb565_value >> 8)


def quantize(image):
    result = Image.new("RGB", image.size)
    values = (rgb565(pixel) for pixel in image.get_flattened_data())
    result.putdata([((v >> 11) * 255 // 31, ((v >> 5) & 63) * 255 // 63,
                     (v & 31) * 255 // 31) for v in values])
    return result


def run_length(image):
    for value, pixels in groupby(map(rgb565, image.get_flattened_data())):
        count = sum(1 for _ in pixels)
        while count > 65535:
            yield 65535, wire565(value)
            count -= 65535
        yield count, wire565(value)


def write_values(file, values, width):
    for i in range(0, len(values), width):
        file.write("    " + ", ".join(values[i:i + width]) + ",\n")


def write_audio_menu_labels():
    labels = (
        ("SettingsTitle", "对讲设置", 25),
        ("HomeNear", "近距", 18),
        ("HomeFar", "远距", 18),
        ("HomeNoWifi", "未配网", 15),
        ("SpeakerLabel", "扬声器音量", 19),
        ("MicrophoneLabel", "麦克风灵敏度", 19),
        ("RadioLabel", "射频信道", 19),
        ("WalkieLabel", "对讲频道", 19),
        ("ReturnLabel", "返回", 19),
        ("AutoLabel", "自动", 19),
        ("SelectHint", "滚动选择  ·  按下调整", 15),
        ("EditHint", "滚动调整  ·  按下保存", 15),
        ("ReturnHint", "按下返回对讲", 15),
        ("SaveFailedHint", "保存失败  ·  按下重试", 15),
        ("PercentUnit", "%", 16),
        ("DecibelUnit", "dB", 16),
    ) + tuple((f"AudioDigit{value}", str(value), 24) for value in range(10))
    menu = json.loads(MENU_TEXT.read_text(encoding="utf-8"))
    menu_labels = [
        (f"Menu{name}", label, size)
        for category, size in (("labels", 19), ("hints", 15))
        for name, label in menu[category].items()
    ]
    home_labels = [(f"Menu{name}", label, HOME_HINT_SIZE) for name, label in menu["home_notices"].items()]
    faces = {
        **dict.fromkeys((f"Menu{name}" for name in menu["home_notices"]), "msyh.ttc"),
        **dict.fromkeys((f"AudioDigit{i}" for i in range(10)), "consolab.ttf"),
    }
    with (ROOT / "main" / "watcher_audio_menu_labels.inc").open(
            "w", encoding="utf-8", newline="\n") as out:
        out.write("// Generated by tools/generate_watcher_ui.py. Label masks are MSB first.\n")
        for name, label, size in (*labels, *menu_labels, *home_labels):
            face = faces.get(name, "msyhbd.ttc")
            font = ImageFont.truetype(str(FONTS / face), size * SCALE)
            left, top, right, bottom = font.getbbox(label)
            mask = Image.new("L", (right - left, bottom - top))
            ImageDraw.Draw(mask).text((-left, -top), label, font=font, fill=255)
            mask = mask.resize(((mask.width + 1) // SCALE, (mask.height + 1) // SCALE),
                               Image.Resampling.LANCZOS)
            packed = []
            for y in range(mask.height):
                for x in range(0, mask.width, 8):
                    packed.append(sum((mask.getpixel((x + bit, y)) >= 113) << (7 - bit)
                                      for bit in range(min(8, mask.width - x))))
            out.write(f"constexpr uint8_t k{name}Bits[] = {{\n")
            write_values(out, [f"0x{value:02x}" for value in packed], 16)
            out.write(f"}};\nconstexpr MenuLabel k{name}{{{mask.width}, {mask.height}, k{name}Bits}};\n")
        out.write("\nconstexpr nationwide::MenuCaption<MenuLabel> kMenuCaptions[] = {\n")
        for name, label, _ in menu_labels:
            out.write(f"    {{U{json.dumps(label, ensure_ascii=False)}, k{name}}},\n")
        out.write("};\n")
        out.write("\nconstexpr const MenuLabel* FindHomeNoticeMask(nationwide::HomeNotice notice) {\n")
        out.write("    using nationwide::HomeNotice;\n")
        out.write("    switch (notice) {\n")
        out.write("    case HomeNotice::None: return nullptr;\n")
        for name in menu["home_notices"]:
            out.write(f"    case HomeNotice::{name}: return &kMenu{name};\n")
        out.write("    }\n    return nullptr;\n}\n")


def write_home_layout(out, images):
    title_left, _, title_right, _ = text_font(HOME_TITLE_SIZE, bold=True).getbbox(HOME_TITLE)
    idle_left, _, idle_right, _ = text_font(HOME_STATE_SIZE, bold=True).getbbox(HOME_IDLE_LABEL)
    title_half_width = (title_right - title_left) // (2 * SCALE)
    idle_half_width = (idle_right - idle_left) // (2 * SCALE)

    # Include the downsampling fringe in the rectangle the firmware clears.
    hint_bounds = []
    for state, (_, image) in zip(STATES, images):
        if state[0] in ("Searching", "Idle"):
            base = render_state(state, show_hint=False)
            if bounds := ImageChops.difference(image, base).getbbox():
                hint_bounds.append(bounds)
    left = min((box[0] for box in hint_bounds), default=0)
    top = min((box[1] for box in hint_bounds), default=0)
    right = max((box[2] for box in hint_bounds), default=0)
    bottom = max((box[3] for box in hint_bounds), default=0)
    for name, value in (
        ("HomeTitleX", HOME_TITLE_CENTER[0]),
        ("HomeTitleY", HOME_TITLE_CENTER[1]),
        ("HomeTitleHalfWidth", title_half_width),
        ("HomeIdleY", HOME_STATE_CENTER[1]),
        ("HomeRangeX", HOME_STATE_CENTER[0] + idle_half_width + HOME_RANGE_GAP),
        ("HomeHintX", HOME_HINT_CENTER[0]),
        ("HomeHintY", HOME_HINT_CENTER[1]),
        ("HomeHintClearX", left),
        ("HomeHintClearWidth", right - left),
        ("HomeHintClearTop", top),
        ("HomeHintClearBottom", bottom),
        ("HomeWifiHintY", HOME_WIFI_HINT_Y),
    ):
        out.write(f"constexpr int k{name} = {value};\n")
    background = wire565(rgb565(ImageColor.getrgb(BACKGROUND)))
    idle_color = wire565(rgb565(ImageColor.getrgb(HOME_IDLE_COLOR)))
    out.write(f"constexpr uint16_t kHomeBackground = 0x{background:04x};\n")
    out.write(f"constexpr uint16_t kHomeIdleColor = 0x{idle_color:04x};\n")


def write_ui_assets(images, digits):
    with (ROOT / "main" / "watcher_ui_assets.inc").open("w", encoding="utf-8", newline="\n") as out:
        out.write("// Generated by tools/generate_watcher_ui.py. Pixels are in SPI wire order.\n")
        out.write(f"constexpr int kDisplaySize = {SIZE};\n")
        out.write(f"constexpr int kDigitWidth = {DIGIT_WIDTH};\n")
        out.write(f"constexpr int kDigitHeight = {DIGIT_HEIGHT};\n")
        out.write(f"constexpr int kDigitY = {DIGIT_Y};\n")
        out.write(f"constexpr int kChannelX = {CHANNEL_X};\n")
        out.write(f"constexpr int kRadioX = {RADIO_X};\n")
        write_home_layout(out, images)
        for key, image in images:
            runs = list(run_length(image))
            assert sum(n for n, _ in runs) == SIZE * SIZE
            out.write(f"constexpr PixelRun k{key}[] = {{\n")
            write_values(out, [f"{{{n}, 0x{color:04x}}}" for n, color in runs], 8)
            out.write("};\n")
        out.write("constexpr uint16_t kDigits[11][kDigitWidth * kDigitHeight] = {\n")
        for image in digits:
            out.write("    {\n")
            write_values(out, [f"0x{wire565(rgb565(pixel)):04x}" for pixel in
                               image.get_flattened_data()], 12)
            out.write("    },\n")
        out.write("};\n")


def main():
    write_audio_menu_labels()
    images = [(state[0], render_state(state)) for state in STATES]
    digits = [digit(value) for value in "0123456789-"]
    write_ui_assets(images, digits)
    preview = Image.new("RGB", (904, 904), "#202836")
    for i, (key, state_image) in enumerate(images):
        image = state_image.copy()
        for x, values in ((CHANNEL_X, (0, 1)), (RADIO_X, (10, 10) if key == "Searching" else (0, 9))):
            for offset, value in enumerate(values):
                image.paste(digits[value], (x + DIGIT_WIDTH * offset, DIGIT_Y))
        preview.paste(quantize(image), (28 + (i % 2) * 436, 28 + (i // 2) * 436))
    preview.save(ROOT / "watcher-ui-preview.png", optimize=True)


if __name__ == "__main__":
    main()
