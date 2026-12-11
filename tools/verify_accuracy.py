"""Accuracy verification against ground-truth workbooks.

A ground-truth corpus is a directory (or nested directory tree) holding an image
and a hand-verified workbook for it (same stem in the same folder, or listed in
GT_MAP). The workbook is the source of truth; this script never writes or
regenerates it. It runs the requested recognition algorithms on each image and
compares the result, then reports accuracy per image, per category, and overall.

Two comparison metrics:

  strict (default)
    - Merged ranges are expanded on both sides: the anchor value counts for every
      covered cell, so rowspan/colspan layout differences do not masquerade as
      content differences.
    - Rows above the header (e.g. a merged title row) are ignored on both sides;
      the header is the first row containing a cell equal to "序号".
    - Whitespace is ignored when comparing text.
    - Position-sensitive: a value in the wrong cell never matches.

  loose (--metric loose)
    - Intended for hard, real-world complex tables where the recognizer may wrap
      a multi-line source cell across several output rows, drop title rows, or
      reorder columns.
    - Whitespace and line breaks are ignored.
    - Each non-empty source cell is split on line breaks into separate text units
      (so a multi-line cell matches the recognizer spitting it into several
      rows); a unit counts as correct anywhere it appears in the actual sheet.
    - Reports content recall (correct source units / total source units). It is
      deliberately position- and layout-insensitive, so it measures how much of
      the source text was read, not where it landed.

Usage:
    python tools/verify_accuracy.py [--algorithms self,mineru] [--gt-dir DIR]
                                    [--metric strict|loose] [--min-accuracy N]

  For the complex-table benchmark (report only, no gate):
    python tools/verify_accuracy.py --gt-dir verify/复杂表格80 --metric loose --algorithms self

  --min-accuracy defaults to 100 for strict and 0 (report only) for loose.
"""
import argparse
import pathlib
import re
import subprocess
import sys
from collections import Counter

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


def content_units(path):
    """Return the sheet's non-empty cell texts as whitespace-free units.

    Each cell is split on line breaks first, so a source cell whose value holds
    several lines ("■外观无划痕\n■尺寸公差合格") contributes one unit per line and
    still matches a recognizer that emits those lines as separate cells/rows.
    Merged non-anchor cells are empty and skipped, so a merged title counts once.
    """
    ws = openpyxl.load_workbook(path, data_only=True).active
    units = []
    for row in ws.iter_rows(values_only=True):
        for value in row:
            if value is None:
                continue
            for part in re.split(r"[\r\n]+", str(value)):
                unit = normalize(part)
                if unit:
                    units.append(unit)
    return units


def compare_loose(gt_path, actual_path):
    """Position-insensitive content recall: how many source units were read."""
    gt = content_units(gt_path)
    actual = content_units(actual_path)
    gt_count, actual_count = Counter(gt), Counter(actual)
    matched = sum(min(gt_count[u], actual_count[u]) for u in gt_count)
    missed = [(u, gt_count[u], actual_count.get(u, 0))
              for u in gt_count if gt_count[u] > actual_count.get(u, 0)]
    missed.sort(key=lambda item: item[1] - item[2], reverse=True)
    return {
        "gt_units": len(gt),
        "actual_units": len(actual),
        "matched": matched,
        "total": len(gt),
        "missed": missed[:10],
    }


def main():
    # Source cells may hold characters the default Windows console codec (GBK)
    # cannot encode (e.g. ¥). Emit UTF-8 so the report never crashes mid-run.
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")

    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", default=str(ROOT / "build" / "Snap2Excel-PP-cli.exe"))
    parser.add_argument("--models", default=str(ROOT / "models"))
    parser.add_argument("--gt-dir", default=str(ROOT / "verify" / "shangmi"))
    parser.add_argument("--algorithms", default="self,mineru")
    parser.add_argument("--out-dir", default=str(ROOT / "out" / "accuracy"))
    parser.add_argument("--metric", choices=["strict", "loose"], default="strict")
    parser.add_argument("--min-accuracy", type=float, default=None,
                        help="gate; defaults to 100 for strict and 0 (report only) for loose")
    parser.add_argument("--batch-size", type=int, default=20,
                        help="images per CLI process; a single huge batch has been seen to "
                             "crash the recognizer with an access violation on long corpora")
    args = parser.parse_args()

    min_accuracy = args.min_accuracy
    if min_accuracy is None:
        min_accuracy = 0.0 if args.metric == "loose" else 100.0
    compare_fn = compare_loose if args.metric == "loose" else compare

    gt_dir = pathlib.Path(args.gt_dir)
    images = sorted(p for p in gt_dir.rglob("*")
                    if p.is_file() and p.suffix.lower() in IMAGE_EXTS)
    if not images:
        print(f"no images found in {gt_dir}", flush=True)
        return 1

    references = {}
    missing = []
    for image in images:
        ref = image.with_suffix(".xlsx")
        if not ref.exists() and image.stem in GT_MAP:
            ref = image.parent / GT_MAP[image.stem]
        if ref.exists():
            references[image] = ref
        else:
            missing.append(image)
    for image in missing:
        print(f"missing ground truth: {image.name}", flush=True)
    if missing:
        return 1

    def category_of(image):
        rel = image.parent.relative_to(gt_dir).as_posix()
        return rel if rel and rel != "." else "(root)"

    failed = False
    for algorithm in [a.strip() for a in args.algorithms.split(",") if a.strip()]:
        out_dir = pathlib.Path(args.out_dir) / algorithm
        out_dir.mkdir(parents=True, exist_ok=True)
        for stale in out_dir.glob("*.xlsx"):
            stale.unlink()

        def run_batch(subset):
            return subprocess.run([args.cli, *map(str, subset), "--models", args.models,
                                   "--algorithm", algorithm, "--out-dir", str(out_dir)]).returncode

        # Run in bounded batches: a single 80-image invocation has been observed to
        # die with an access violation (~60 images in, cumulative resource growth),
        # losing everything after the crash. Small batches keep memory bounded; if a
        # batch still fails, retry its images one by one so one bad image cannot take
        # the whole run down.
        batch_size = max(1, args.batch_size)
        for start in range(0, len(images), batch_size):
            chunk = images[start:start + batch_size]
            rc = run_batch(chunk)
            if rc != 0:
                print(f"[{algorithm}] batch {start // batch_size + 1} exited {rc}; "
                      f"retrying its {len(chunk)} image(s) individually", flush=True)
                for image in chunk:
                    if not (out_dir / f"{image.stem}.xlsx").exists():
                        rc2 = run_batch([image])
                        if rc2 != 0:
                            print(f"[{algorithm}] {image.name} failed alone (exit {rc2})",
                                  flush=True)

        by_cat = {}
        for image in images:
            actual = out_dir / f"{image.stem}.xlsx"
            print(f"== [{algorithm}] {image.name}", flush=True)
            if not actual.exists():
                print(f"   missing output: {actual}", flush=True)
                failed = True
                continue
            result = compare_fn(references[image], actual)
            accuracy = 100.0 * result["matched"] / max(1, result["total"])
            if args.metric == "loose":
                head = (f"   src units {result['gt_units']}  actual units "
                        f"{result['actual_units']}  {result['matched']}/{result['total']} "
                        f"units match ({accuracy:.2f}%)")
            else:
                head = (f"   gt {result['gt_shape'][0]}x{result['gt_shape'][1]}  "
                        f"actual {result['actual_shape'][0]}x{result['actual_shape'][1]}  "
                        f"{result['matched']}/{result['total']} cells match ({accuracy:.2f}%)")
            print(head, flush=True)
            if args.metric == "loose":
                for unit, gc, ac in result["missed"]:
                    print(f"   miss gt={unit!r} (gt {gc} vs actual {ac})", flush=True)
            else:
                for r, c, g, a in result["diffs"]:
                    print(f"   [{r},{c}] gt={g!r} actual={a!r}", flush=True)
            cat = category_of(image)
            acc = by_cat.setdefault(cat, [0, 0])
            acc[0] += result["matched"]
            acc[1] += result["total"]
            if accuracy < min_accuracy:
                failed = True

        print(f"\n[{algorithm}] per-category:", flush=True)
        for cat in sorted(by_cat):
            m, t = by_cat[cat]
            print(f"   {cat}: {m}/{t} ({100.0 * m / max(1, t):.2f}%)", flush=True)
        gm = sum(v[0] for v in by_cat.values())
        gtotal = sum(v[1] for v in by_cat.values())
        print(f"[{algorithm}] OVERALL {gm}/{gtotal} ({100.0 * gm / max(1, gtotal):.2f}%) "
              f"over {len(images)} image(s), metric={args.metric}\n", flush=True)

    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
