"""Generate the menu fonts and SVG masks (see network_font.OFL.txt)."""

import argparse
import math
from pathlib import Path
import re
import struct
import xml.etree.ElementTree as ET

from PIL import Image, ImageDraw, ImageFont


HERE = Path(__file__).resolve().parent


def coverage_bytes(image):
    values = [(value + 8) // 17 for value in image.tobytes()]
    if len(values) % 2:
        values.append(0)
    return bytes(first << 4 | second for first, second in zip(values[::2], values[1::2]))


def latin_assets(font_path):
    height = 26
    for device, size, width_scale, baseline in (("passport", 19, 0.77, 19), ("watcher", 21, 0.84, 20)):
        font = ImageFont.truetype(font_path, size)
        font.set_variation_by_axes([650])
        index = bytearray()
        coverage = bytearray()
        for code in range(32, 127):
            char = chr(code)
            left, top, right, bottom = font.getbbox(char, anchor="ls")
            assert baseline + top >= 0 and baseline + bottom <= height, char
            left = min(left, 0)
            width = max(math.ceil(font.getlength(char)), right) - left
            image = Image.new("L", (width, height))
            ImageDraw.Draw(image).text((-left, baseline), char, font=font, fill=255, anchor="ls")
            advance = max(1, round(width * width_scale))
            bitmap = image.resize((advance, height), Image.Resampling.LANCZOS)
            index.extend(struct.pack("<HB", len(coverage), advance))
            coverage.extend(coverage_bytes(bitmap))
        (HERE / f"network_latin_{device}.bin").write_bytes(index + coverage)


def font_asset(font_path):
    ascii_font = ImageFont.truetype(font_path, 13)
    cjk_font = ImageFont.truetype(font_path, 16)
    characters = set(map(chr, range(32, 127))) | {"…", "·", "←", "→", "↑", "↓", "›"}
    for high in range(0xA1, 0xF8):
        for low in range(0xA1, 0xFF):
            try:
                characters.add(bytes((high, low)).decode("gb2312"))
            except UnicodeDecodeError:
                continue

    data = bytearray()
    for char in sorted(characters):
        font, width = (ascii_font, 9) if char.isascii() else (cjk_font, 16)
        image = Image.new("L", (width, 16))
        left, top, right, bottom = font.getbbox(char)
        origin = ((width - (right - left)) // 2 - left, (16 - (bottom - top)) // 2 - top)
        ImageDraw.Draw(image).text(origin, char, fill=255, font=font)
        data.extend(struct.pack("<H", ord(char)))
        for y in range(16):
            bits = sum(1 << x for x in range(width) if image.getpixel((x, y)) >= 100)
            data.extend(struct.pack("<H", bits))
    (HERE / "network_font.bin").write_bytes(data)


def svg_contours(path):
    tokens = re.findall(r"[A-Za-z]|[-+]?(?:\d*\.\d+|\d+)", path)
    arity = {"m": 2, "l": 2, "h": 1, "v": 1, "c": 6, "a": 7}
    contours, points = [], []
    x = y = 0.0
    index = 0
    command = ""
    while index < len(tokens):
        if tokens[index].isalpha():
            command = tokens[index]
            index += 1
        kind = command.lower()
        if kind == "z":
            x, y = points[0]
            contours.append(points)
            points = []
            continue
        count = arity[kind]
        args = list(map(float, tokens[index:index + count]))
        index += count
        dx, dy = (x, y) if command.islower() else (0, 0)
        if kind == "h":
            x = dx + args[0]
        elif kind == "v":
            y = dy + args[0]
        elif kind == "c":
            p1, p2 = (dx + args[0], dy + args[1]), (dx + args[2], dy + args[3])
            end = (dx + args[4], dy + args[5])
            for i in range(1, 17):
                t = i / 16
                weights = ((1 - t)**3, 3 * (1 - t)**2 * t, 3 * (1 - t) * t**2, t**3)
                points.append(tuple(sum(w * p[j] for w, p in zip(weights, ((x, y), p1, p2, end)))
                                    for j in range(2)))
            x, y = end
            continue
        elif kind == "a":
            radius, ry, rotation, large, clockwise, end_x, end_y = args
            if radius != ry or rotation:
                raise ValueError("The relay icon's arcs must be circular")
            end_x, end_y = dx + end_x, dy + end_y
            vx, vy = end_x - x, end_y - y
            chord = math.hypot(vx, vy)
            radius = max(radius, chord / 2)
            factor = math.sqrt(max(0, (radius / chord)**2 - 0.25))
            if large == clockwise:
                factor = -factor
            cx, cy = (x + end_x) / 2 - vy * factor, (y + end_y) / 2 + vx * factor
            start = math.atan2(y - cy, x - cx)
            delta = (math.atan2(end_y - cy, end_x - cx) - start) % math.tau
            if not clockwise:
                delta -= math.tau
            for i in range(1, 17):
                angle = start + delta * i / 16
                points.append((cx + radius * math.cos(angle), cy + radius * math.sin(angle)))
            x, y = end_x, end_y
            continue
        else:
            x, y = dx + args[0], dy + args[1]
            if kind == "m":
                command = "l" if command.islower() else "L"
        points.append((x, y))
    return contours


def relay_asset():
    size, scale = 21, 8
    svg = ET.parse(HERE / "relay_icon.svg").getroot()
    _, _, width, height = map(float, svg.attrib["viewBox"].split())
    path = svg.find("{http://www.w3.org/2000/svg}path").attrib["d"]
    mask = Image.new("1", (size * scale, size * scale))
    for contour in svg_contours(path):
        if len(contour) < 3:
            continue
        polygon = [
            (round(x * size * scale / width), round(y * size * scale / height))
            for x, y in contour
        ]
        layer = Image.new("1", mask.size)
        ImageDraw.Draw(layer).polygon(polygon, fill=1)
        mask = Image.frombytes("1", mask.size, bytes(a ^ b for a, b in zip(mask.tobytes(), layer.tobytes())))
    mask = mask.convert("L").resize((size, size), Image.Resampling.LANCZOS)
    rows = [sum(1 << x for x in range(size) if mask.getpixel((x, y)) >= 105) for y in range(size)]
    data = ",\n".join("    " + ", ".join(f"0x{row:06x}" for row in rows[i:i + 5])
                      for i in range(0, size, 5))
    (HERE / "relay_icon.h").write_text(
        "#pragma once\n\n#include <cstdint>\n\nnamespace nationwide {\n\n"
        f"constexpr int kRelayIconWidth = {size};\nconstexpr int kRelayIconHeight = {size};\n"
        f"constexpr uint32_t kRelayIconRows[] = {{\n{data},\n}};\n\n"
        "}  // namespace nationwide\n", encoding="utf-8"
    )


def arrow_asset():
    svg = ET.parse(HERE / "arrow_icon.svg").getroot()
    path = svg.find("{http://www.w3.org/2000/svg}path").attrib["d"]
    contour, = svg_contours(path)
    xs, ys = zip(*contour)
    left, top = min(xs), min(ys)
    span_x, span_y = max(xs) - left, max(ys) - top
    definitions = ["#pragma once", "", "#include <cstdint>", "", "namespace nationwide {", "",
                   "struct MenuArrow { int width; int height; const uint8_t* data; };", ""]
    scale = 8
    for device, height in (("Passport", 14), ("Watcher", 18)):
        width = round(height * span_x / span_y)
        mask = Image.new("L", (width * scale, height * scale))
        points = [((x - left) * width * scale / span_x, (y - top) * height * scale / span_y)
                  for x, y in contour]
        ImageDraw.Draw(mask).polygon(points, fill=255)
        data = coverage_bytes(mask.resize((width, height), Image.Resampling.LANCZOS))
        definitions.append(f"constexpr uint8_t k{device}ArrowPixels[] = {{")
        for start in range(0, len(data), 16):
            definitions.append("    " + ", ".join(f"0x{x:02x}" for x in data[start:start + 16]) + ",")
        definitions.extend(["};",
                            f"constexpr MenuArrow k{device}Arrow{{{width}, {height}, k{device}ArrowPixels}};", ""])
    definitions.extend(["}  // namespace nationwide", ""])
    (HERE / "arrow_icon.h").write_text("\n".join(definitions), encoding="utf-8", newline="\n")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--font", type=Path, required=True, help="Path to Noto Sans SC TrueType font")
    args = parser.parse_args()
    font_asset(args.font)
    latin_assets(args.font)
    relay_asset()
    arrow_asset()
