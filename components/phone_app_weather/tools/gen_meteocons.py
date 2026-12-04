#!/usr/bin/env python3
"""Make the weather icons of the Weather app: Meteocons "fill" SVGs to LVGL images (RGB565A8, not compressed).

Usage (from components/phone_app_weather):
    PYTHONPATH=<dir with cairosvg> python3 tools/gen_meteocons.py

Reads meteocons/svg/*.svg and writes meteocons.h, meteocons_120.c and meteocons_56.c.
Needs cairosvg (pip install cairosvg) and Pillow.

Icons: Meteocons by Bas Milius, MIT license (meteocons/LICENSE), npm @meteocons/svg-static 3.0.0-next.10, fill/.
The "N/A" text of not-available.svg is dark blue on the dark page: it is drawn light grey instead.
"""
import io
import os
import sys

import cairosvg
from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
COMP = os.path.dirname(HERE)
SVG_DIR = os.path.join(COMP, "meteocons", "svg")

# the order of the enum in meteocons.h
ICONS = [
    "clear-day", "clear-night", "mostly-clear-day", "mostly-clear-night",
    "partly-cloudy-day", "partly-cloudy-night", "overcast", "fog",
    "drizzle", "extreme-drizzle", "sleet", "rain", "extreme-rain",
    "snow", "extreme-snow",
    "partly-cloudy-day-rain", "partly-cloudy-night-rain",
    "partly-cloudy-day-snow", "partly-cloudy-night-snow",
    "thunderstorms-day-rain", "thunderstorms-night-rain",
    "thunderstorms-day-hail", "thunderstorms-night-hail",
    "not-available",
]
SIZES = [120, 56]
RECOLOR = {"not-available": [("#202939", "#9AA5B1")]}


def ident(name):
    return name.replace("-", "_")


def render(name, size):
    with open(os.path.join(SVG_DIR, name + ".svg"), encoding="utf-8") as f:
        svg = f.read()
    for old, new in RECOLOR.get(name, []):
        svg = svg.replace(old, new)
    png = cairosvg.svg2png(bytestring=svg.encode(), output_width=size, output_height=size)
    img = Image.open(io.BytesIO(png)).convert("RGBA")
    assert img.size == (size, size), (name, img.size)
    return img


def rgb565a8(img):
    """RGB565 plane (little endian, stride w * 2) then the A8 plane; colour 0 where fully transparent"""
    color = bytearray()
    alpha = bytearray()
    px = img.tobytes()
    for i in range(0, len(px), 4):
        r, g, b, a = px[i:i + 4]
        if a == 0:
            r = g = b = 0
        v = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)
        color += bytes((v & 0xFF, v >> 8))
        alpha.append(a)
    return bytes(color + alpha)


def c_bytes(data, per_line=40):
    """Decimal, no spaces: about half the size of the usual 0x.. text"""
    lines = []
    for i in range(0, len(data), per_line):
        lines.append("    " + ",".join(str(b) for b in data[i:i + per_line]) + ",")
    return "\n".join(lines)


def write_size(size):
    out = [
        f"/* Meteocons weather icons, {size} x {size}, RGB565A8. Made by tools/gen_meteocons.py: do not edit.",
        " * Meteocons by Bas Milius, MIT license (meteocons/LICENSE). */",
        '#include "meteocons.h"',
        "",
        "#ifndef LV_ATTRIBUTE_MEM_ALIGN",
        "#define LV_ATTRIBUTE_MEM_ALIGN",
        "#endif",
        "",
    ]
    total = 0
    for name in ICONS:
        data = rgb565a8(render(name, size))
        total += len(data)
        out.append(f"static const LV_ATTRIBUTE_MEM_ALIGN uint8_t {ident(name)}_{size}_map[] = {{")
        out.append(c_bytes(data))
        out.append("};")
        out.append("")
    out.append(f"const lv_image_dsc_t meteocons_{size}[METEO_COUNT] = {{")
    for name in ICONS:
        out.append("    {")
        out.append("        .header = {")
        out.append("            .magic = LV_IMAGE_HEADER_MAGIC,")
        out.append("            .cf = LV_COLOR_FORMAT_RGB565A8,")
        out.append(f"            .w = {size},")
        out.append(f"            .h = {size},")
        out.append(f"            .stride = {size * 2},")
        out.append("        },")
        out.append(f"        .data_size = {size * size * 3},")
        out.append(f"        .data = {ident(name)}_{size}_map,")
        out.append("    },")
    out.append("};")
    out.append("")
    with open(os.path.join(COMP, f"meteocons_{size}.c"), "w", encoding="utf-8") as f:
        f.write("\n".join(out))
    print(f"meteocons_{size}.c: {len(ICONS)} icons, {total} bytes")


def write_header():
    out = [
        "/* Meteocons weather icons (RGB565A8). Made by tools/gen_meteocons.py: do not edit.",
        " * Meteocons by Bas Milius, MIT license (meteocons/LICENSE). */",
        "#pragma once",
        '#include "lvgl.h"',
        "",
        "#ifdef __cplusplus",
        'extern "C" {',
        "#endif",
        "",
        "typedef enum {",
    ]
    for name in ICONS:
        out.append(f"    METEO_{ident(name).upper()},")
    out += [
        "    METEO_COUNT,",
        "} meteo_icon_t;",
        "",
    ]
    for size in SIZES:
        out.append(f"extern const lv_image_dsc_t meteocons_{size}[METEO_COUNT];")
    out += [
        "",
        "#ifdef __cplusplus",
        "}",
        "#endif",
        "",
    ]
    with open(os.path.join(COMP, "meteocons.h"), "w", encoding="utf-8") as f:
        f.write("\n".join(out))


def main():
    missing = [n for n in ICONS if not os.path.exists(os.path.join(SVG_DIR, n + ".svg"))]
    if missing:
        sys.exit("missing SVG: " + ", ".join(missing))
    write_header()
    for size in SIZES:
        write_size(size)


if __name__ == "__main__":
    main()
