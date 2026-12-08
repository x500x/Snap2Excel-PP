"""Fetch the PDFium Windows x64 prebuilt binaries into third_party/pdfium.

PDFium backs the PDF text-layer extraction used for electronic bank statements
(src/pdf_text.cpp). The .dll/.lib are git-ignored like the other vendored
binaries (Paddle / OpenCV), so run this once after a fresh checkout:

    python tools/fetch_pdfium.py

It downloads the latest bblanchon/pdfium-binaries release and extracts it to
third_party/pdfium/ (include/, lib/pdfium.dll.lib, bin/pdfium.dll, LICENSE).
"""
import io
import pathlib
import sys
import tarfile
import urllib.request

URL = "https://github.com/bblanchon/pdfium-binaries/releases/latest/download/pdfium-win-x64.tgz"
ROOT = pathlib.Path(__file__).resolve().parent.parent
DEST = ROOT / "third_party" / "pdfium"


def main():
    print(f"Downloading {URL}", flush=True)
    with urllib.request.urlopen(URL, timeout=180) as resp:
        data = resp.read()
    print(f"Downloaded {len(data)} bytes; extracting to {DEST}", flush=True)
    DEST.mkdir(parents=True, exist_ok=True)
    with tarfile.open(fileobj=io.BytesIO(data), mode="r:gz") as tf:
        try:
            tf.extractall(DEST, filter="data")  # Python 3.12+
        except TypeError:
            tf.extractall(DEST)
    print(f"[OK] PDFium ready under {DEST}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
