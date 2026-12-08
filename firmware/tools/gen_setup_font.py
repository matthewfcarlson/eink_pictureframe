#!/usr/bin/env python3
"""Generates lib/common/setup_font.h: scalable glyph data for the welcome screen.

Why: the 5x7 bitmap font in eink_text_display.h only scales in whole-pixel
steps and has no lowercase, so the out-of-box screen looked blocky. This turns
two open-licensed fonts into signed-distance-field (SDF) glyphs the firmware
can draw at any size with a bilinear sample + threshold (setup_font_render.h) -
no font engine on the device, and nothing to load at runtime.

  Quicksand Bold   (rounded, friendly - matches the QR's round dots)  -> SetupFont::Rounded
  DM Mono Medium   (monospace - URL and device id)                    -> SetupFont::Mono

Both are SIL OFL 1.1 (licences next to the .ttf files in tools/fonts/). Only
glyph *shapes* are embedded, as distance samples, never the font software.

Run (from firmware/; needs Pillow + numpy):   python3 tools/gen_setup_font.py
The inputs are checked in (tools/fonts/) and pinned by SHA-256 below, so the
output is reproducible. Rerun after changing the fonts, EM or SPREAD.
"""
import hashlib
import math
import os
import sys

import numpy as np
from PIL import Image, ImageDraw, ImageFont

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "..", "lib", "common", "setup_font.h")

EM = 56        # px per em the SDF is stored at; drawn scaled from this
SPREAD = 8     # SDF range in em-px either side of the outline (127 steps over it)
SS = 2         # supersample factor while measuring distances
FIRST, LAST = 32, 126  # printable ASCII

FONTS = [
    # (C++ name, file, variable-font instance, sha256)
    ("Rounded", "Quicksand-VF.ttf", "Bold", "39c9b64223561f56aaff6062a6f04063c4fc86809ad6768722c06614d977e1cc"),
    ("Mono", "DMMono-Medium.ttf", None, "fd327daf461db87b44a87def475d251bf03b997f7c07d9680592d75dbbfaad0b"),
]

# Everything setup_screen.h draws, so a glyph can never silently go missing.
SCREEN_TEXT = {
    "Rounded": ["Welcome", "Set up your", "picture frame", "Scan with your phone"],
    "Mono": ["eink.matthewc.dev/provision", "DEVICE 0123456789ABCDEF"],
}


def sdf_for_char(font, ch):
    """Returns (adv_px, xoff, yoff, w, h, bytes) for one glyph, in EM-px units."""
    adv = font.getlength(ch) / SS
    l, t, r, b = font.getbbox(ch, anchor="ls")  # SS px, relative to origin on baseline
    if r <= l or b <= t:
        return adv, 0, 0, 0, 0, b""
    pad = (SPREAD + 2) * SS
    ox = pad - l
    oy = pad - t
    ox += ox % 2
    oy += oy % 2
    W = ox + r + pad
    H = oy + b + pad
    W += W % 2
    H += H % 2
    img = Image.new("L", (W, H), 0)
    ImageDraw.Draw(img).text((ox, oy), ch, font=font, fill=255, anchor="ls")
    inside = np.asarray(img) >= 128

    # Boundary pixels on each side of the outline.
    up = np.pad(inside, 1, constant_values=False)
    nb_in = up[:-2, 1:-1] | up[2:, 1:-1] | up[1:-1, :-2] | up[1:-1, 2:]
    pad_out = np.pad(~inside, 1, constant_values=True)
    nb_out = pad_out[:-2, 1:-1] | pad_out[2:, 1:-1] | pad_out[1:-1, :-2] | pad_out[1:-1, 2:]
    edge_out = (~inside) & nb_in   # outside pixels touching the glyph
    edge_in = inside & nb_out      # inside pixels touching the outside

    ys, xs = np.mgrid[0:H, 0:W]
    pts = np.stack([ys.ravel(), xs.ravel()], axis=1).astype(np.float32)

    def nearest(edge):
        e = np.argwhere(edge).astype(np.float32)
        if len(e) == 0:
            return np.full(pts.shape[0], 1e6, dtype=np.float32)
        out = np.empty(pts.shape[0], dtype=np.float32)
        for i in range(0, pts.shape[0], 4096):
            d = pts[i:i + 4096, None, :] - e[None, :, :]
            out[i:i + 4096] = np.sqrt((d * d).sum(axis=2)).min(axis=1)
        return out

    d_to_out = nearest(edge_out).reshape(H, W)
    d_to_in = nearest(edge_in).reshape(H, W)
    signed = np.where(inside, d_to_out - 0.5, -(d_to_in - 0.5)) / SS  # em-px, + inside

    # Average SS x SS blocks down to EM resolution.
    signed = signed.reshape(H // SS, SS, W // SS, SS).mean(axis=(1, 3))
    val = np.clip(np.rint(128 + signed * (127.0 / SPREAD)), 0, 255).astype(np.uint8)

    rows = np.where(val.max(axis=1) > 0)[0]
    cols = np.where(val.max(axis=0) > 0)[0]
    y0, y1, x0, x1 = rows[0], rows[-1] + 1, cols[0], cols[-1] + 1
    crop = val[y0:y1, x0:x1]
    xoff = x0 - ox // SS
    yoff = y0 - oy // SS
    return adv, xoff, yoff, crop.shape[1], crop.shape[0], crop.tobytes()


def build(name, fname, variation, sha):
    path = os.path.join(HERE, "fonts", fname)
    got = hashlib.sha256(open(path, "rb").read()).hexdigest()
    if got != sha:
        sys.exit(f"{fname}: sha256 {got} != pinned {sha}")
    font = ImageFont.truetype(path, EM * SS)
    if variation:
        font.set_variation_by_name(variation)
    asc, desc = font.getmetrics()
    cap = -font.getbbox("H", anchor="ls")[1] / SS
    xh = -font.getbbox("x", anchor="ls")[1] / SS

    # Only glyphs the screen actually draws are emitted (the table still spans
    # FIRST..LAST so lookup is a plain index; the rest are blank with zero
    # advance). Add new screen text to SCREEN_TEXT and rerun.
    needed = set("".join(SCREEN_TEXT[name]))
    glyphs, data = [], bytearray()
    for code in range(FIRST, LAST + 1):
        if chr(code) not in needed:
            glyphs.append((0, 0, 0, 0, 0, 0))
            continue
        adv, xoff, yoff, w, h, blob = sdf_for_char(font, chr(code))
        assert -128 <= xoff <= 127 and -128 <= yoff <= 127 and w < 256 and h < 256, (chr(code), xoff, yoff, w, h)
        glyphs.append((round(adv * 4), xoff, yoff, w, h, len(data)))
        data += blob

    for line in SCREEN_TEXT[name]:
        for ch in line:
            assert FIRST <= ord(ch) <= LAST, f"{name}: '{ch}' outside generated range"
            g = glyphs[ord(ch) - FIRST]
            assert ch == " " or g[3] > 0, f"{name}: no outline for '{ch}'"
    return dict(name=name, asc=round(asc / SS), desc=round(desc / SS), cap=round(cap), xh=round(xh),
                glyphs=glyphs, data=bytes(data))


def emit(fonts):
    o = []
    o.append("#pragma once")
    o.append("// GENERATED by tools/gen_setup_font.py (Pillow + numpy) - do not edit by hand.")
    o.append("// Signed-distance-field glyphs for the welcome screen (draw with setup_font_render.h).")
    o.append("// Quicksand Bold (c) 2011 The Quicksand Project Authors and DM Mono Medium (c) 2020 The DM Mono")
    o.append("// Project Authors, both SIL OFL 1.1 - see tools/fonts/*-OFL.txt. Only distance samples of the")
    o.append("// glyph shapes are embedded; no font software ships in the firmware.")
    o.append(f"// EM={EM}px, SPREAD={SPREAD}px, ASCII {FIRST}..{LAST}. 128 = on the outline, >128 inside.")
    o.append("#include <stdint.h>")
    o.append("")
    o.append("namespace SetupFont {")
    o.append("")
    o.append("struct Glyph {")
    o.append("    uint16_t adv4;  // advance in quarter em-px (at EM px/em)")
    o.append("    int8_t xoff;    // bitmap left edge, em-px right of the pen")
    o.append("    int8_t yoff;    // bitmap top edge, em-px below the baseline (negative = above)")
    o.append("    uint8_t w, h;   // bitmap size, em-px (0 = blank glyph, e.g. space)")
    o.append("    uint32_t off;   // byte offset into the font's data")
    o.append("};")
    o.append("struct Font {")
    o.append("    uint8_t em, spread, ascent, descent, capHeight, xHeight, first, last;")
    o.append("    const Glyph* glyphs;")
    o.append("    const uint8_t* data;")
    o.append("};")
    o.append("")
    for f in fonts:
        n = f["name"]
        o.append(f"inline constexpr Glyph {n}Glyphs[] = {{")
        for i, g in enumerate(f["glyphs"]):
            o.append(f"    {{{g[0]},{g[1]},{g[2]},{g[3]},{g[4]},{g[5]}}},  // {FIRST + i}")
        o.append("};")
        o.append(f"inline constexpr uint8_t {n}Data[] = {{")
        d = f["data"]
        for i in range(0, len(d), 32):
            o.append("    " + ",".join(str(b) for b in d[i:i + 32]) + ",")
        o.append("};")
        o.append(f"inline constexpr Font {n} = {{{EM},{SPREAD},{f['asc']},{f['desc']},{f['cap']},{f['xh']},{FIRST},{LAST},{n}Glyphs,{n}Data}};")
        o.append("")
    o.append("}  // namespace SetupFont")
    o.append("")
    with open(OUT, "w") as fh:
        fh.write("\n".join(o))
    for f in fonts:
        print(f"{f['name']}: {len(f['data'])} bytes, asc {f['asc']} desc {f['desc']} cap {f['cap']} xh {f['xh']}")


def check_qr_url():
    """The URL printed under the QR comes from setup_qr.h (gen_setup_qr.mjs)."""
    import re
    src = open(os.path.join(HERE, "..", "lib", "common", "setup_qr.h")).read()
    url = re.search(r'URL_TEXT = "([^"]+)"', src).group(1)
    missing = set(url) - set("".join(SCREEN_TEXT["Mono"]))
    if missing:
        sys.exit(f"setup_qr.h URL_TEXT has characters not in SCREEN_TEXT['Mono']: {sorted(missing)}")


if __name__ == "__main__":
    check_qr_url()
    emit([build(*spec) for spec in FONTS])
