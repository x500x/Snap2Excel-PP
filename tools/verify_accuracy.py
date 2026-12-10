"""Accuracy verification against ground-truth workbooks.

A ground-truth corpus is a directory holding an image and a hand-verified
workbook for it (same stem, or listed in GT_MAP). The workbook is the source of
truth; this script never writes or regenerates it. It runs the requested
recognition algorithms on each image and compares the result cell by cell.

Comparison rules:
  - Merged ranges are expanded on both sides: the anchor value counts for every
    covered cell, so rowspan/colspan layout differences do not masquerade as
    content differences.
  - Rows above the header (e.g. a merged title row) are ignored on both sides;
    the header is the first row containing a cell equal to "序号".
  - Whitespace is ignored when comparing text.

Usage:
    python tools/verify_accuracy.py [--algorithms self,mineru] [--gt-dir verify/shangmi]
                                    [--min-accuracy 100]
"""
import argparse
import pathlib
import re
import subprocess
import sys

import openpyxl

ROOT = pathlib.Path(__file__).resolve().parent.parent
IMAGE_EXTS = {".png", ".jpg", ".jpeg", ".bmp", ".webp", ".pdf"}

# Ground-truth workbooks whose name is the table title rather than the image stem.
GT_MAP = {
    "scrolling_20261209_152404": "2022年以来全行先进模范党员汇总表_全国级省部级.xlsx",
    "scrolling_20261209_153709": "2022年以来全行先进模范党员汇总表_全国金融系统级总行级.xlsx",
}

HEADER_CELL = "序号"


def load_expanded(path):
    """Return (grid, merges) with every merged range expanded to the anchor value."""
    wb = openpyxl.load_workbook(path, data_only=True)
    ws = wb.active
    rows, cols = ws.max_row, ws.max_column
    grid = [[ws.cell(row=r, column=c).value for c in range(1, cols + 1)]
            for r in range(1, rows + 1)]
    for rng in ws.merged_cells.ranges:
        value = grid[rng.min_row - 1][rng.min_col - 1]
        for r in range(rng.min_row - 1, rng.max_row):
            for c in range(rng.min_col - 1, rng.max_col):
                grid[r][c] = value
    return grid, list(ws.merged_cells.ranges)


def normalize(value):
    if value is None:
        return ""
    return re.sub(r"\s+", "", str(value))


def header_index(grid):
    for i, row in enumerate(grid):
        if any(normalize(v) == HEADER_CELL for v in row):
            return i
    return 0


def compare(gt_path, actual_path):
    gt, _ = load_expanded(gt_path)
    actual, _ = load_expanded(actual_path)
    gt = gt[header_index(gt):]
    actual = actual[header_index(actual):]
    gt_rows, gt_cols = len(gt), max((len(r) for r in gt), default=0)
    ac_rows, ac_cols = len(actual), max((len(r) for r in actual), default=0)
    rows, cols = max(gt_rows, ac_rows), max(gt_cols, ac_cols)

    def cell(grid, r, c):
        return grid[r][c] if r < len(grid) and c < len(grid[r]) else None

    total = matched = 0
    diffs = []
    for r in range(rows):
        for c in range(cols):
            total += 1
            g, a = normalize(cell(gt, r, c)), normalize(cell(actual, r, c))
            if g == a:
                matched += 1
            elif len(diffs) < 10:
                diffs.append((r + 1, c + 1, cell(gt, r, c), cell(actual, r, c)))
    return {
        "gt_shape": (gt_rows, gt_cols),
        "actual_shape": (ac_rows, ac_cols),
        "matched": matched,
        "total": total,
        "diffs": diffs,
    }


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", default=str(ROOT / "build" / "Snap2Excel-PP-cli.exe"))
    parser.add_argument("--models", default=str(ROOT / "models"))
    parser.add_argument("--gt-dir", default=str(ROOT / "verify" / "shangmi"))
    parser.add_argument("--algorithms", default="self,mineru")
    parser.add_argument("--out-dir", default=str(ROOT / "out" / "accuracy"))
    parser.add_argument("--min-accuracy", type=float, default=100.0)
    args = parser.parse_args()

    gt_dir = pathlib.Path(args.gt_dir)
    images = sorted(p for p in gt_dir.iterdir() if p.suffix.lower() in IMAGE_EXTS)
    if not images:
        print(f"no images found in {gt_dir}", flush=True)
        return 1

    references = {}
    missing = []
    for image in images:
        ref = image.with_suffix(".xlsx")
        if not ref.exists() and image.stem in GT_MAP:
            ref = gt_dir / GT_MAP[image.stem]
        if ref.exists():
            references[image] = ref
        else:
            missing.append(image)
    for image in missing:
        print(f"missing ground truth: {image.name}", flush=True)
    if missing:
        return 1

    failed = False
    for algorithm in [a.strip() for a in args.algorithms.split(",") if a.strip()]:
        out_dir = pathlib.Path(args.out_dir) / algorithm
        out_dir.mkdir(parents=True, exist_ok=True)
        run = subprocess.run([args.cli, *map(str, images), "--models", args.models,
                              "--algorithm", algorithm, "--out-dir", str(out_dir)])
        if run.returncode != 0:
            print(f"[{algorithm}] recognition failed (exit {run.returncode})", flush=True)
            failed = True
            continue
        for image in images:
            actual = out_dir / f"{image.stem}.xlsx"
            print(f"== [{algorithm}] {image.name}", flush=True)
            if not actual.exists():
                print(f"   missing output: {actual}", flush=True)
                failed = True
                continue
            result = compare(references[image], actual)
            accuracy = 100.0 * result["matched"] / max(1, result["total"])
            print(f"   gt {result['gt_shape'][0]}x{result['gt_shape'][1]}  "
                  f"actual {result['actual_shape'][0]}x{result['actual_shape'][1]}  "
                  f"{result['matched']}/{result['total']} cells match "
                  f"({accuracy:.2f}%)", flush=True)
            for r, c, g, a in result["diffs"]:
                print(f"   [{r},{c}] gt={g!r} actual={a!r}", flush=True)
            if accuracy < args.min_accuracy:
                failed = True

    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
