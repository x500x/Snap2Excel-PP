"""Generate resources/app.ico — the window/taskbar icon for Snap2Excel-PP.

The design mirrors the badge drawn in the custom title bar (src/gui.cpp,
paintTitleBar): a modern gradient rounded squircle with a crisp spreadsheet
table card (filled header row + data cells) and subtle corner snap brackets.
Each size is rendered at 8x and downsampled so small frames stay crisp.

Usage: python tools/make_icon.py
"""

import io
from pathlib import Path
from struct import pack

from PIL import Image, ImageDraw

# Modern Windows 11 Fluent teal-blue accent gradient.
TOP_COLOR = (18, 138, 222)     # #128ADE
BOT_COLOR = (0, 88, 166)       # #0058A6
HIGHLIGHT = (255, 255, 255, 42)
WHITE = (255, 255, 255, 255)
SNAP_ACCENT = (138, 236, 255, 235)

SIZES = (16, 20, 24, 32, 40, 48, 64, 128, 256)
SS = 8  # supersampling factor


def make_gradient_squircle(s: int) -> Image.Image:
    """Create a vertical gradient rounded-square background with subtle top sheen."""
    grad = Image.new("RGBA", (s, s), (0, 0, 0, 0))
    px = grad.load()
    for y in range(s):
        t = y / max(1, s - 1)
        r = round(TOP_COLOR[0] + (BOT_COLOR[0] - TOP_COLOR[0]) * t)
        g = round(TOP_COLOR[1] + (BOT_COLOR[1] - TOP_COLOR[1]) * t)
        b = round(TOP_COLOR[2] + (BOT_COLOR[2] - TOP_COLOR[2]) * t)
        for x in range(s):
            px[x, y] = (r, g, b, 255)

    mask = Image.new("L", (s, s), 0)
    md = ImageDraw.Draw(mask)
    margin = s * 0.03
    radius = s * 0.24
    md.rounded_rectangle((margin, margin, s - margin, s - margin), radius=radius, fill=255)

    bg = Image.new("RGBA", (s, s), (0, 0, 0, 0))
    bg.paste(grad, (0, 0), mask)

    overlay = Image.new("RGBA", (s, s), (0, 0, 0, 0))
    od = ImageDraw.Draw(overlay)
    stroke = max(round(s * 0.018), SS)
    od.rounded_rectangle(
        (margin + stroke * 0.5, margin + stroke * 0.5, s - margin - stroke * 0.5, s - margin - stroke * 0.5),
        radius=radius * 0.96,
        outline=HIGHLIGHT,
        width=stroke,
    )
    return Image.alpha_composite(bg, overlay)


def draw_rounded_segment(d: ImageDraw.ImageDraw, x1: float, y1: float, x2: float, y2: float, w: float, color):
    """Draw a clean rounded-cap line segment."""
    r = w * 0.5
    d.line((x1, y1, x2, y2), fill=color, width=round(w))
    d.ellipse((x1 - r, y1 - r, x1 + r, y1 + r), fill=color)
    d.ellipse((x2 - r, y2 - r, x2 + r, y2 + r), fill=color)


def render(size: int) -> Image.Image:
    """Draw one frame at 8x then downsample; proportions match the title bar badge."""
    s = size * SS
    img = make_gradient_squircle(s)
    d = ImageDraw.Draw(img)

    small = size <= 24
    pad_x = s * (0.19 if small else 0.22)
    pad_y = s * (0.21 if small else 0.235)
    left, top, right, bottom = pad_x, pad_y, s - pad_x, s - pad_y
    card_w = right - left
    card_h = bottom - top

    stroke = max(round(s * (0.072 if small else 0.052)), SS)
    card_r = s * (0.08 if small else 0.10)

    # Crisp table outer frame
    d.rounded_rectangle((left, top, right, bottom), radius=card_r, outline=WHITE, width=stroke)

    # Filled top header bar inside the table frame
    hdr_h = card_h * 0.30
    d.rounded_rectangle(
        (left + stroke * 0.35, top + stroke * 0.35, right - stroke * 0.35, top + hdr_h),
        radius=card_r * 0.55,
        fill=WHITE,
    )
    d.rectangle(
        (left + stroke * 0.35, top + hdr_h * 0.55, right - stroke * 0.35, top + hdr_h),
        fill=WHITE,
    )

    # Horizontal divider between row 1 and row 2 of body (pure white, inset cleanly)
    body_top = top + hdr_h
    body_mid_y = body_top + (bottom - body_top) * 0.50
    inner_sw = max(round(stroke * 0.80), SS)
    half_sw = inner_sw / 2.0
    d.rectangle((left + stroke * 0.8, body_mid_y - half_sw, right - stroke * 0.8, body_mid_y + half_sw), fill=WHITE)

    # Vertical column divider (slightly left of center for a natural table look)
    col_x = left + card_w * 0.44
    d.rectangle((col_x - half_sw, body_top - 1, col_x + half_sw, bottom - stroke * 0.8), fill=WHITE)

    # Subtle cyan corner snap brackets on larger icons (>= 32px) for "Snap2Excel" identity
    if not small:
        cm = s * 0.14
        clen = s * 0.095
        csw = max(round(s * 0.032), SS)
        # Top-left bracket
        draw_rounded_segment(d, cm, cm + clen, cm, cm, csw, SNAP_ACCENT)
        draw_rounded_segment(d, cm, cm, cm + clen, cm, csw, SNAP_ACCENT)
        # Bottom-right bracket
        draw_rounded_segment(d, s - cm - clen, s - cm, s - cm, s - cm, csw, SNAP_ACCENT)
        draw_rounded_segment(d, s - cm, s - cm, s - cm, s - cm - clen, csw, SNAP_ACCENT)

    return img.resize((size, size), Image.LANCZOS)


def dib_entry(img: Image.Image) -> bytes:
    """BITMAPINFOHEADER + 32bpp BGRA rows (bottom-up) + 1bpp AND mask."""
    w, h = img.size
    px = img.load()
    xor = bytearray()
    for y in range(h - 1, -1, -1):
        for x in range(w):
            r, g, b, a = px[x, y]
            xor += bytes((b, g, r, a))
    mask_row = ((w + 31) // 32) * 4
    and_mask = bytes(mask_row * h)  # 32bpp alpha makes the mask redundant
    header = pack("<IiiHHIIiiII", 40, w, h * 2, 1, 32, 0, len(xor) + len(and_mask), 0, 0, 0, 0)
    return header + xor + and_mask


def main() -> None:
    frames = [(size, render(size)) for size in SIZES]
    out = Path(__file__).resolve().parent.parent / "resources" / "app.ico"

    offset = 6 + 16 * len(frames)
    entries = bytearray()
    blobs = bytearray()
    for size, img in frames:
        # PNG-compress large frames; keep small ones as classic DIB entries.
        if size <= 64:
            data = dib_entry(img)
        else:
            buf = io.BytesIO()
            img.save(buf, format="PNG")
            data = buf.getvalue()
        entries += pack("<BBBBHHII", size % 256, size % 256, 0, 0, 1, 32, len(data), offset)
        blobs += data
        offset += len(data)

    out.write_bytes(pack("<HHH", 0, 1, len(frames)) + entries + blobs)
    print(f"wrote {out} ({out.stat().st_size} bytes, {len(frames)} sizes)")


if __name__ == "__main__":
    main()
