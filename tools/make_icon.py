"""Generate resources/app.ico — the window/taskbar icon for table_rec_gui.

The design mirrors the badge drawn in the custom title bar (src/gui.cpp,
paintTitleBar): a Windows-accent-blue rounded square with a white table grid.
Each size is rendered at 8x and downsampled so small frames stay crisp.

Usage: python tools/make_icon.py
"""

import io
from pathlib import Path
from struct import pack

from PIL import Image, ImageDraw

ACCENT = (0, 103, 192, 255)  # Windows 11 default light accent (#0067C0)
GRID = (255, 255, 255, 255)
SIZES = (16, 20, 24, 32, 40, 48, 64, 128, 256)
SS = 8  # supersampling factor


def render(size: int) -> Image.Image:
    """Draw one frame at 8x then downsample; proportions match the title bar badge."""
    s = size * SS
    img = Image.new("RGBA", (s, s), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)

    # Rounded-square background.
    margin = s * 0.02
    radius = s * 0.22
    d.rounded_rectangle((margin, margin, s - margin, s - margin), radius=radius, fill=ACCENT)

    # White table grid: outlined box split by a horizontal and a vertical line (2x2).
    # Small frames get a bolder, wider grid so the cells stay visible after downscaling.
    small = size <= 24
    inset = s * (0.18 if small else 0.225)
    box = (inset, inset, s - inset, s - inset)
    stroke = max(s * (0.085 if small else 0.06), SS)  # >= 1 device pixel after downsampling
    grid_radius = s * (0.06 if small else 0.11)
    d.rounded_rectangle(box, radius=grid_radius, outline=GRID, width=round(stroke))

    cx = cy = s / 2
    half = round(stroke / 2)
    d.rectangle((box[0], cy - half, box[2], cy + half - 1), fill=GRID)
    d.rectangle((cx - half, box[1], cx + half - 1, box[3]), fill=GRID)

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
