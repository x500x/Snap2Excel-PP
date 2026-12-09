"""Golden verification: recognize every image in verify/ and compare against its reference.

Usage:
    python tools/verify_golden.py [--cli <path>] [--models <dir>]

Reference: verify/<image stem>.xlsx
Actual:    out/verify_actual/<image stem>.xlsx
Exit code 0 only when every image matches its reference cell by cell.
"""
import argparse
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
IMAGE_EXTS = {".png", ".jpg", ".jpeg", ".bmp", ".webp", ".pdf"}

# Per-image extra CLI flags, keyed by image stem. Images absent from this map run with
# the default pipeline. Only use a flag here when the reference itself was produced with
# it — the reference and the actual output must come from the same settings.
IMAGE_ARGS = {
    # Translucent page stamp ("第1页") crosses the data rows; removing it is the only way
    # to keep those cells clean.
    "四个一体化_考评表": ["--enhance-watermark"],
    # Encrypted (RC4) online-banking PDF; PDFium decrypts with this password.
    "bank_statement_complex_online_6m_encrypted": ["--pdf-password", "123456"],
}

# Samples that are intentionally NOT part of the strict cell-by-cell gate, with the reason.
# bank_statement_complex_terminal_scan_2p.pdf is a pure scanned/printed image PDF (no text
# layer). A red business seal is stamped opaquely over several transaction cells, so the
# underlying strokes are physically lost: no DPI / enhancement / OCR post-processing can
# recover the reference characters (verified 200 & 400 DPI). It is kept in verify/ as a
# manual sample but cannot be used as an exact golden.
SKIP_STRICT = {
    "bank_statement_complex_terminal_scan_2p": "扫描件无文本层且红章压字，OCR 无法逐格对齐（已知限制）",
}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", default=str(ROOT / "build" / "Snap2Excel-PP-cli.exe"))
    parser.add_argument("--models", default=str(ROOT / "models"))
    args = parser.parse_args()

    verify_dir = ROOT / "verify"
    candidates = sorted(p for p in verify_dir.iterdir() if p.suffix.lower() in IMAGE_EXTS)
    for p in candidates:
        if p.stem in SKIP_STRICT:
            print(f"skip (not strict): verify/{p.name} — {SKIP_STRICT[p.stem]}", flush=True)
    images = [p for p in candidates if p.stem not in SKIP_STRICT]
    if not images:
        print(f"no images found in {verify_dir}", flush=True)
        return 1

    missing = [p for p in images if not p.with_suffix(".xlsx").exists()]
    for p in missing:
        print(f"missing reference: verify/{p.stem}.xlsx", flush=True)
    if missing:
        return 1

    actual_dir = ROOT / "out" / "verify_actual"
    actual_dir.mkdir(parents=True, exist_ok=True)

    # Group images by their extra flags so the default-pipeline images still share one
    # CLI run (model load dominates; per-image invocations would reload every time).
    batches = {}
    for image in images:
        batches.setdefault(tuple(IMAGE_ARGS.get(image.stem, [])), []).append(image)
    for extra, batch in batches.items():
        # The checked-in references were accepted from the self-developed pipeline, so the
        # gate always pins it explicitly now that MinerU is the product default. Images in
        # IMAGE_ARGS may override this if a future reference is generated differently.
        run = subprocess.run([args.cli, *map(str, batch), "--models", args.models,
                              "--algorithm", "self",
                              "--out-dir", str(actual_dir), *extra])
        if run.returncode != 0:
            print(f"recognition failed (exit {run.returncode})", flush=True)
            return 1

    failures = 0
    for image in images:
        reference = image.with_suffix(".xlsx")
        actual = actual_dir / f"{image.stem}.xlsx"
        print(f"== {image.name}", flush=True)
        if not actual.exists():
            print(f"missing output: {actual}", flush=True)
            failures += 1
            continue
        result = subprocess.run([sys.executable, str(ROOT / "tools" / "compare_xlsx.py"),
                                 str(reference), str(actual)])
        if result.returncode != 0:
            failures += 1

    print(f"{len(images) - failures}/{len(images)} image(s) match, {failures} failed", flush=True)
    return 0 if failures == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
