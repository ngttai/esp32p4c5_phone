#!/usr/bin/env python3
# Generates updater/main/font8x16.h from the Linux console font Lat15-VGA16 (PSF, kbd package).
# Usage: gen_font8x16.py /usr/share/consolefonts/Lat15-VGA16.psf.gz > main/font8x16.h
import gzip, sys
d = gzip.open(sys.argv[1]).read()
if d[:2] == b"\x36\x04":            # PSF1
    h = d[3]; off = 4
elif d[:4] == b"\x72\xb5\x4a\x86":  # PSF2
    off = int.from_bytes(d[8:12], "little"); h = int.from_bytes(d[18:22], "little")
    assert int.from_bytes(d[24:28], "little") == 8
else:
    sys.exit("not a PSF font")
assert h == 16
print("""/*
 * 8x16 ASCII bitmap font, characters 0x20..0x7E (95 glyphs), 16 bytes per glyph, one byte per row,
 * bit 7 = leftmost pixel.
 *
 * Source: the IBM VGA 8x16 text-mode font as shipped in the Linux console fonts (kbd package,
 * Lat15-VGA16.psf), decoded with updater/tools/gen_font8x16.py. The VGA ROM font is in the public domain.
 */
#pragma once
#include <stdint.h>

#define FONT8X16_FIRST 0x20
#define FONT8X16_LAST  0x7E

static const uint8_t font8x16[(FONT8X16_LAST - FONT8X16_FIRST + 1) * 16] = {""")
for c in range(0x20, 0x7F):
    g = d[off + c*h: off + (c+1)*h]
    print("    " + ", ".join("0x%02X" % b for b in g) + ",  /* '%s' */" % (chr(c) if chr(c) not in "\\" else "\\\\"))
print("};")
