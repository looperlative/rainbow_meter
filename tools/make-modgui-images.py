#!/usr/bin/env python3
# Copyright (C) 2026 Robert Amstadt
# SPDX-License-Identifier: GPL-3.0-only
"""Render the screenshot and thumbnail for the pedal.

Writes screenshot-rainbow-meter.png and thumbnail-rainbow-meter.png.

The live pedal UI is drawn by the browser from stylesheet-rainbow-meter.css -
these PNGs are only what mod-ui shows in the plugin browser and the pedalboard
constructor, which cannot run CSS. They are generated rather than hand-drawn so
the geometry below can be kept in step with the stylesheet by editing one place.

If modgui:screenshot / modgui:thumbnail are missing, mod-ui falls back to its own
default pedal image (webserver.py, EffectImage.parse_url_path) - so a stale image
here is a cosmetic bug, never a broken plugin.

    python3 tools/make-modgui-images.py

Needs Pillow on the HOST only; nothing generated here is built or run on device.
"""

import os
import sys

try:
    from PIL import Image, ImageDraw, ImageFont
except ImportError:
    sys.exit("Pillow is required: pip install --user Pillow")

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(HERE, "modgui")

# Geometry mirrors stylesheet-rainbow-meter.css. Supersampled and downscaled at
# the end, because PIL has no antialiased primitives.
SS = 4
W, H = 230, 540

# Graphite, so this and the amber sustain, green delay and blue-grey choruses
# are told apart at thumbnail size - and so the ladder is the only colour here.
BODY_TOP = (0x4A, 0x4F, 0x55)
BODY_MID = (0x33, 0x38, 0x3E)
BODY_BOT = (0x1C, 0x20, 0x24)

SCREW = (0x0D, 0x0F, 0x11)
WELL_TOP = (0x14, 0x17, 0x1A)
WELL_BOT = (0x0B, 0x0D, 0x0F)

BUTTON_TOP = (0x2B, 0x30, 0x37)
BUTTON_BOT = (0x17, 0x1A, 0x1E)

LABEL = (0xE6, 0xEC, 0xF2)
VALUE = (0xA8, 0xB2, 0xBC)

# The ladder, drawn loudest-first the way icon-rainbow-meter.html emits it.
# These are the .rm-lit colours from the stylesheet; the unlit ones are the same
# hues at low alpha over the well, flattened here since PIL draws no alpha.
LADDER_X, LADDER_Y = 60, 28
LADDER_W = 110
LADDER_PAD = 7
SEG_H, SEG_GAP = 19, 5

SEGMENTS = (
    ("red",     (0xFF, 0x20, 0x20), (0x3A, 0x18, 0x18)),
    ("yellow",  (0xFF, 0xE0, 0x20), (0x35, 0x33, 0x17)),
    ("green",   (0x30, 0xFF, 0x40), (0x18, 0x35, 0x1B)),
    ("cyan",    (0x30, 0xF0, 0xFF), (0x18, 0x33, 0x38)),
    ("blue",    (0x50, 0x60, 0xFF), (0x1B, 0x1E, 0x3C)),
    ("magenta", (0xFF, 0x40, 0xFF), (0x38, 0x18, 0x38)),
)

# Which segment is lit in the artwork. Green: the pedal's whole point is that
# green is where you want to be, and a screenshot showing red would read as a
# warning about the plugin rather than about a signal.
LIT_INDEX = 2
LIT_LEVEL = "-16.4"

# Button cap. 74x30, centred.
BUTTON_Y = 267
BUTTON_W, BUTTON_H = 74, 30


def lerp(a, b, t):
    return tuple(round(x + (y - x) * t) for x, y in zip(a, b))


def body_gradient(draw, w, h):
    """Vertical three-stop gradient, matching the CSS 0% / 46% / 100% stops."""
    for y in range(h):
        t = y / (h - 1)
        if t < 0.46:
            colour = lerp(BODY_TOP, BODY_MID, t / 0.46)
        else:
            colour = lerp(BODY_MID, BODY_BOT, (t - 0.46) / 0.54)
        draw.line([(0, y), (w, y)], fill=colour)


def rounded_mask(w, h, radius):
    mask = Image.new("L", (w, h), 0)
    ImageDraw.Draw(mask).rounded_rectangle([0, 0, w - 1, h - 1], radius, fill=255)
    return mask


def font(size, bold=False):
    """Best-effort system font. Falls back to PIL's bitmap font, which is ugly
    but keeps the script working on a machine with no DejaVu installed."""
    names = (
        ["DejaVuSans-Bold.ttf", "LiberationSans-Bold.ttf"]
        if bold
        else ["DejaVuSans.ttf", "LiberationSans-Regular.ttf"]
    )
    for name in names:
        for root in ("/usr/share/fonts/truetype/dejavu", "/usr/share/fonts/truetype/liberation",
                     "/usr/share/fonts/TTF", "/usr/share/fonts"):
            path = os.path.join(root, name)
            if os.path.exists(path):
                return ImageFont.truetype(path, size)
    try:
        return ImageFont.truetype(names[0], size)
    except OSError:
        return ImageFont.load_default()


def centred(draw, y, text, fnt, fill, w):
    box = draw.textbbox((0, 0), text, font=fnt)
    draw.text(((w - (box[2] - box[0])) / 2 - box[0], y), text, font=fnt, fill=fill)


def centred_at(draw, cx, y, text, fnt, fill):
    box = draw.textbbox((0, 0), text, font=fnt)
    draw.text((cx - (box[2] - box[0]) / 2 - box[0], y), text, font=fnt, fill=fill)


def ladder(draw):
    """The six-segment meter, with exactly one segment lit - the same rule the
    browser follows, since the plugin reports a band and not a bar height."""
    x0 = LADDER_X * SS
    y0 = LADDER_Y * SS
    x1 = (LADDER_X + LADDER_W) * SS
    height = (LADDER_PAD * 2 + len(SEGMENTS) * SEG_H
              + (len(SEGMENTS) - 1) * SEG_GAP)
    y1 = (LADDER_Y + height) * SS

    # The recessed well the segments sit in.
    for i in range(round(y1 - y0)):
        colour = lerp(WELL_TOP, WELL_BOT, i / max(1, round(y1 - y0) - 1))
        draw.rectangle([x0, y0 + i, x1, y0 + i + 1], fill=colour)
    draw.rounded_rectangle([x0, y0, x1, y1], 8 * SS,
                           outline=BODY_MID, width=3 * SS)

    sx0 = (LADDER_X + LADDER_PAD) * SS
    sx1 = (LADDER_X + LADDER_W - LADDER_PAD) * SS
    for i, (_name, lit, dark) in enumerate(SEGMENTS):
        sy = (LADDER_Y + LADDER_PAD + i * (SEG_H + SEG_GAP)) * SS
        colour = lit if i == LIT_INDEX else dark
        draw.rounded_rectangle([sx0, sy, sx1, sy + SEG_H * SS], 3 * SS, fill=colour)


def button(draw, cx, cy):
    """An unlit .mod-button-cap. Select is a trigger, so the resting state is
    off - which is also the only state the pedal is in when nobody is pressing."""
    # cx/cy arrive already supersampled, so the cap size has to be scaled too.
    x0 = cx - BUTTON_W * SS / 2
    x1 = cx + BUTTON_W * SS / 2
    y0 = cy - BUTTON_H * SS / 2
    y1 = cy + BUTTON_H * SS / 2
    draw.rounded_rectangle([x0, y0 + 2 * SS, x1, y1 + 2 * SS], 6 * SS, fill=(0x10, 0x12, 0x15))
    height = max(1, round(y1 - y0))
    for i in range(height):
        colour = lerp(BUTTON_TOP, BUTTON_BOT, i / max(1, height - 1))
        draw.rectangle([x0, y0 + i, x1, y0 + i + 1], fill=colour)
    # Re-round the corners the flat scanlines above just squared off.
    draw.rounded_rectangle([x0, y0, x1, y1], 6 * SS,
                           outline=(0x3A, 0x40, 0x48), width=2 * SS)


def render(label):
    w, h = W * SS, H * SS
    img = Image.new("RGB", (w, h), BODY_BOT)
    draw = ImageDraw.Draw(img)

    body_gradient(draw, w, h)

    # Corner screws
    for x in (18 * SS, w - 18 * SS):
        for y in (16 * SS, h - 16 * SS):
            draw.ellipse([x - 4 * SS, y - 4 * SS, x + 4 * SS, y + 4 * SS], fill=SCREW)

    ladder(draw)

    # Level readout, matching .rm-readout at top: 192px.
    level_font = font(20 * SS)
    unit_font = font(10 * SS)
    box = draw.textbbox((0, 0), LIT_LEVEL, font=level_font)
    tw = box[2] - box[0]
    ubox = draw.textbbox((0, 0), "DB", font=unit_font)
    uw = ubox[2] - ubox[0]
    lx = (w - (tw + 3 * SS + uw)) / 2
    draw.text((lx - box[0], 192 * SS - box[1]), LIT_LEVEL, font=level_font,
              fill=(0xF2, 0xF5, 0xF8))
    draw.text((lx + tw + 3 * SS - ubox[0], 200 * SS - ubox[1]), "DB",
              font=unit_font, fill=VALUE)

    # Pair lamps, matching .rm-pair at top: 220px. A is lit: instantiate() and
    # activate() both start the pedal on pair A.
    pair_font = font(11 * SS, bold=True)
    pair_y = 226 * SS
    for cx_css, lit, text in ((94, True, "A"), (130, False, "B")):
        cx = cx_css * SS
        r = 4.5 * SS
        draw.ellipse([cx - r, pair_y - r, cx + r, pair_y + r],
                     fill=(0xFF, 0xFF, 0xFF) if lit else (0x2A, 0x2F, 0x35))
        centred_at(draw, cx + 12 * SS, pair_y - 7 * SS, text, pair_font, LABEL)

    # Select, unlit.
    button(draw, w / 2, BUTTON_Y * SS)
    centred(draw, (BUTTON_Y + 21) * SS, "SELECT", font(10 * SS, bold=True), LABEL, w)

    # Brand plate. Unspaced: "LOOPERLATIVE" is twelve characters, and tracking it
    # the way a six-character brand can be would overrun a 230px pedal.
    brand = font(15 * SS, bold=True)
    text = "LOOPERLATIVE"
    box = draw.textbbox((0, 0), text, font=brand)
    tw, th = box[2] - box[0], box[3] - box[1]
    bx, by = (w - tw) / 2, 314 * SS
    draw.rounded_rectangle(
        [bx - 11 * SS, by - 5 * SS, bx + tw + 11 * SS, by + th + 8 * SS],
        9 * SS, outline=(0xA8, 0xB2, 0xBC), width=2 * SS,
    )
    draw.text((bx - box[0], by - box[1]), text, font=brand, fill=(0xD4, 0xDC, 0xE4))

    # Bypass light, lit
    draw.ellipse([w / 2 - 7 * SS, 353 * SS, w / 2 + 7 * SS, 367 * SS], fill=(0xE8, 0x3B, 0x3B))
    draw.ellipse([w / 2 - 3 * SS, 356 * SS, w / 2 + 3 * SS, 362 * SS], fill=(0xFF, 0xB0, 0xB0))

    # Footswitch: CSS puts it at bottom:96px, height 66, so its centre is
    # H - 96 - 33.
    fx, fy, fr = w / 2, (H - 96 - 33) * SS, 33 * SS
    draw.ellipse([fx - fr, fy - fr, fx + fr, fy + fr], fill=(0x10, 0x13, 0x16))
    draw.ellipse([fx - fr + 5 * SS, fy - fr + 4 * SS, fx + fr - 5 * SS, fy + fr - 6 * SS],
                 fill=(0x8E, 0x96, 0x9E))
    draw.ellipse([fx - fr + 11 * SS, fy - fr + 9 * SS, fx + fr - 11 * SS, fy + fr - 13 * SS],
                 fill=(0xC6, 0xCE, 0xD6))

    centred(draw, 456 * SS, label, font(20 * SS), (0xF7, 0xF3, 0xEF), w)

    img = img.resize((W, H), Image.LANCZOS)
    img = img.convert("RGBA")
    img.putalpha(rounded_mask(W, H, 16))
    return img


# slug -> the name drawn on the pedal. The slug matches the filenames in
# modgui.ttl; change one, change both.
VARIANTS = (
    ("rainbow-meter", "Rainbow Meter"),
)


def main():
    os.makedirs(OUT, exist_ok=True)

    for slug, label in VARIANTS:
        shot = render(label)

        screenshot = os.path.join(OUT, "screenshot-%s.png" % slug)
        thumbnail = os.path.join(OUT, "thumbnail-%s.png" % slug)

        shot.save(screenshot)
        # 64px tall, same aspect - the size mod-ui's own default thumbnail uses.
        shot.resize((round(W * 64 / H), 64), Image.LANCZOS).save(thumbnail)

        for path in (screenshot, thumbnail):
            print("  wrote %s (%d bytes)"
                  % (os.path.relpath(path, HERE), os.path.getsize(path)))


if __name__ == "__main__":
    main()
