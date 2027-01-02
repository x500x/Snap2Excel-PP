"""Accuracy verification against ground-truth workbooks.

A ground-truth corpus is a directory (or nested directory tree) holding an image
and a hand-verified workbook for it (same stem in the same folder, or listed in
GT_MAP). The workbook is the source of truth; this script never writes or
regenerates it. It runs the requested recognition algorithms on each image and
compares the result, then reports accuracy per image, per category, and overall.

Comparison metrics:

  strict (default)
    - Merged ranges are expanded on both sides; rows above the header ("序号")
      are ignored; whitespace is ignored; position-sensitive.

  loose (--metric loose)
    - Position- and layout-insensitive cell-level text recall (bag of non-empty
      cells, whitespace/newlines ignored).

  teds (--metric teds)
    - Tree-Edit-Distance-based Similarity (Zhong et al., ECCV 2020) computed on
      the table DOM reconstructed from each workbook (preserving rowspan/colspan
      merges). Reports both full TEDS (structure + cell text) and S-TEDS
      (structure only).

  all (--metric all)
    - Computes loose recall, auto-aligned grid accuracy, S-TEDS, and TEDS
      together in a single pass, plus per-category summary, pass rates (>=95%,
      >=90%), median, and Top-5 weakest categories.

Usage:
    python tools/verify_accuracy.py [--algorithms self,mineru] [--gt-dir DIR]
                                    [--metric strict|loose|teds|all]
                                    [--min-accuracy N] [--skip-infer]
                                    [--json-out REPORT.json]
"""
import argparse
import hashlib
import json
import pathlib
import re
import statistics
import subprocess
import sys
import time
from collections import Counter

import openpyxl
import warnings
from rapidfuzz.distance import Levenshtein

warnings.filterwarnings(
    "ignore",
    message="Workbook contains no default style.*",
    category=UserWarning,
)

ROOT = pathlib.Path(__file__).resolve().parent.parent
if str(ROOT / "tools") not in sys.path:
    sys.path.insert(0, str(ROOT / "tools"))

import qa_metrics  # noqa: E402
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


def _trim_grid(grid):
    """Strip completely empty leading/trailing rows and columns."""
    non_empty_rows = [i for i, row in enumerate(grid) if any(normalize(v) for v in row)]
    if not non_empty_rows:
        return []
    r0, r1 = non_empty_rows[0], non_empty_rows[-1] + 1
    sub = grid[r0:r1]
    max_c = max((len(r) for r in sub), default=0)
    non_empty_cols = [c for c in range(max_c)
                      if any(c < len(row) and normalize(row[c]) for row in sub)]
    if not non_empty_cols:
        return []
    c0, c1 = non_empty_cols[0], non_empty_cols[-1] + 1
    return [[row[c] if c < len(row) else None for c in range(c0, c1)] for row in sub]


def compare_grid(gt_path, actual_path):
    """Trimmed position-sensitive cell accuracy without hardcoding a header token."""
    gt = _trim_grid(load_expanded(gt_path)[0])
    actual = _trim_grid(load_expanded(actual_path)[0])
    gt_rows, gt_cols = len(gt), (len(gt[0]) if gt else 0)
    ac_rows, ac_cols = len(actual), (len(actual[0]) if actual else 0)
    rows, cols = max(gt_rows, ac_rows), max(gt_cols, ac_cols)
    if rows == 0 or cols == 0:
        return {"gt_shape": (gt_rows, gt_cols), "actual_shape": (ac_rows, ac_cols),
                "matched": 0, "total": 0, "score": 0.0}
    matched = 0
    for r in range(rows):
        for c in range(cols):
            g = normalize(gt[r][c]) if r < gt_rows and c < gt_cols else ""
            a = normalize(actual[r][c]) if r < ac_rows and c < ac_cols else ""
            if g == a:
                matched += 1
    total = rows * cols
    return {
        "gt_shape": (gt_rows, gt_cols),
        "actual_shape": (ac_rows, ac_cols),
        "matched": matched,
        "total": total,
        "score": 100.0 * matched / max(1, total),
    }


def content_units(path):
    """Return one whitespace-free text unit per non-empty cell (cell-level accuracy)."""
    ws = openpyxl.load_workbook(path, data_only=True).active
    units = []
    for row in ws.iter_rows(values_only=True):
        for value in row:
            if value is None:
                continue
            unit = normalize(value)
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
        "score": 100.0 * matched / max(1, len(gt)),
        "missed": missed[:10],
    }


def _xlsx_to_row_trees(path):
    """Parse an xlsx worksheet into a list of rows, each a list of (rowspan, colspan, text)."""
    wb = openpyxl.load_workbook(path, data_only=True)
    ws = wb.active
    max_r, max_c = ws.max_row or 0, ws.max_column or 0
    if max_r == 0 or max_c == 0:
        return []

    raw = [[ws.cell(row=r, column=c).value for c in range(1, max_c + 1)]
           for r in range(1, max_r + 1)]

    span_map = {}
    covered = set()
    for rng in ws.merged_cells.ranges:
        r0, c0 = rng.min_row - 1, rng.min_col - 1
        rs = rng.max_row - rng.min_row + 1
        cs = rng.max_col - rng.min_col + 1
        span_map[(r0, c0)] = (rs, cs)
        for r in range(r0, r0 + rs):
            for c in range(c0, c0 + cs):
                if (r, c) != (r0, c0):
                    covered.add((r, c))

    # Find bounding box of non-empty cells (including their merged extents), clamping
    # trailing empty phantom columns that are only covered by a full-row title banner.
    used_rows = set()
    used_cols = set()
    non_banner_cols = set()
    for r in range(max_r):
        for c in range(max_c):
            if (r, c) in covered:
                continue
            if normalize(raw[r][c]):
                rs, cs = span_map.get((r, c), (1, 1))
                used_rows.update(range(r, min(max_r, r + rs)))
                used_cols.update(range(c, min(max_c, c + cs)))
                if not (c == 0 and cs == max_c and rs == 1):
                    non_banner_cols.update(range(c, min(max_c, c + cs)))
    if non_banner_cols:
        max_body_col = max(non_banner_cols)
        used_cols = {c for c in used_cols if c <= max_body_col}
    if not used_rows or not used_cols:
        return []
    r_min, r_max = min(used_rows), max(used_rows)
    c_min, c_max = min(used_cols), max(used_cols)

    rows = []
    for r in range(r_min, r_max + 1):
        row_cells = []
        for c in range(c_min, c_max + 1):
            if (r, c) in covered:
                continue
            rs, cs = span_map.get((r, c), (1, 1))
            rs = min(rs, r_max - r + 1)
            cs = min(cs, c_max - c + 1)
            row_cells.append((rs, cs, normalize(raw[r][c])))
        rows.append(row_cells)
    return rows


def _row_edit_distance(row_a, row_b, structure_only=False):
    """Sequence edit distance between two rows of (rowspan, colspan, text) cells."""
    na, nb = len(row_a), len(row_b)
    if na == 0:
        return float(nb)
    if nb == 0:
        return float(na)
    prev = [float(j) for j in range(nb + 1)]
    for i in range(1, na + 1):
        rs_a, cs_a, txt_a = row_a[i - 1]
        cur = [float(i)] + [0.0] * nb
        for j in range(1, nb + 1):
            rs_b, cs_b, txt_b = row_b[j - 1]
            if rs_a != rs_b or cs_a != cs_b:
                sub = 1.0
            elif structure_only:
                sub = 0.0
            elif txt_a == txt_b:
                sub = 0.0
            else:
                sub = Levenshtein.normalized_distance(txt_a, txt_b)
            del_c = prev[j] + 1.0
            ins_c = cur[j - 1] + 1.0
            rep_c = prev[j - 1] + sub
            cur[j] = del_c if del_c <= ins_c and del_c <= rep_c else (ins_c if ins_c <= rep_c else rep_c)
        prev = cur
    return prev[nb]


def compare_teds(gt_path, actual_path):
    """Compute TEDS and S-TEDS on the table DOM (table -> tr -> td).

    Because every table DOM has fixed depth 3 (table -> tr -> td), exact tree
    edit distance reduces cleanly to row-level sequence alignment where
    substituting row A with row B costs the cell-level sequence edit distance
    and deleting/inserting a row costs 1 + len(row) nodes.
    """
    rows_g = _xlsx_to_row_trees(gt_path)
    rows_a = _xlsx_to_row_trees(actual_path)
    nodes_g = 1 + sum(1 + len(r) for r in rows_g)
    nodes_a = 1 + sum(1 + len(r) for r in rows_a)
    denom = max(nodes_g, nodes_a, 1)

    if not rows_g and not rows_a:
        return {"teds": 100.0, "s_teds": 100.0, "gt_nodes": nodes_g, "actual_nodes": nodes_a}
    if not rows_g or not rows_a:
        return {"teds": 0.0, "s_teds": 0.0, "gt_nodes": nodes_g, "actual_nodes": nodes_a}

    def tree_dist(structure_only):
        ng, na = len(rows_g), len(rows_a)
        cost_g = [1.0 + len(r) for r in rows_g]
        cost_a = [1.0 + len(r) for r in rows_a]
        prev = [0.0] * (na + 1)
        for j in range(1, na + 1):
            prev[j] = prev[j - 1] + cost_a[j - 1]
        for i in range(1, ng + 1):
            cur = [0.0] * (na + 1)
            cur[0] = prev[0] + cost_g[i - 1]
            rg = rows_g[i - 1]
            cg = cost_g[i - 1]
            for j in range(1, na + 1):
                sub = _row_edit_distance(rg, rows_a[j - 1], structure_only=structure_only)
                del_c = prev[j] + cg
                ins_c = cur[j - 1] + cost_a[j - 1]
                rep_c = prev[j - 1] + sub
                cur[j] = del_c if del_c <= ins_c and del_c <= rep_c else (ins_c if ins_c <= rep_c else rep_c)
            prev = cur
        return prev[na]

    d_full = tree_dist(structure_only=False)
    d_struct = tree_dist(structure_only=True)
    teds = max(0.0, 1.0 - d_full / denom) * 100.0
    s_teds = max(0.0, 1.0 - d_struct / denom) * 100.0
    return {
        "teds": teds,
        "s_teds": s_teds,
        "gt_nodes": nodes_g,
        "actual_nodes": nodes_a,
    }


def main():
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")

    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", default=str(ROOT / "build" / "Snap2Excel-PP-cli.exe"))
    parser.add_argument("--models", default=str(ROOT / "models"))
    parser.add_argument("--gt-dir", default=str(ROOT / "verify" / "benchmarks" / "复杂表格80"))
    parser.add_argument("--algorithms", default="self")
    parser.add_argument("--out-dir", default=str(ROOT / "out" / "verify" / "accuracy"))
    parser.add_argument("--metric", choices=["strict", "loose", "teds", "all"], default="strict")
    parser.add_argument("--min-accuracy", type=float, default=None,
                        help="gate; defaults to 100 for strict and 0 (report only) otherwise")
    parser.add_argument("--batch-size", type=int, default=20,
                        help="images per CLI process; keeps memory bounded on large corpora")
    parser.add_argument("--skip-infer", action="store_true",
                        help="skip running CLI and score existing .xlsx outputs in --out-dir")
    parser.add_argument("--json-out", default="",
                        help="optional path to save structured JSON evaluation report")
    parser.add_argument("--run-id", default="",
                        help="optional run identifier; isolates outputs and refuses stale pre-existing outputs")
    parser.add_argument("--extra-cli-args", default="",
                        help="optional space-separated extra CLI flags (e.g. '--no-dl --no-slanext')")
    parser.add_argument("--hash-models", action="store_true",
                        help="compute SHA-256 of every model file in provenance metadata")
    parser.add_argument("--timeout", type=int, default=300,
                        help="per-batch CLI timeout in seconds")
    parser.add_argument("--quiet-items", action="store_true",
                        help="suppress per-image detail lines and print category/overall summary")
    args = parser.parse_args()

    min_accuracy = args.min_accuracy
    if min_accuracy is None:
        min_accuracy = 100.0 if args.metric == "strict" else 0.0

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

    # Detect duplicate stems across subdirectories so inputs never overwrite each other.
    stem_counts = Counter(img.stem.lower() for img in images)
    has_dup_stems = any(cnt > 1 for cnt in stem_counts.values())

    def output_path_for(algo_out_dir: pathlib.Path, image: pathlib.Path) -> pathlib.Path:
        if not has_dup_stems:
            return algo_out_dir / f"{image.stem}.xlsx"
        rel = image.parent.relative_to(gt_dir)
        sub = algo_out_dir / rel
        sub.mkdir(parents=True, exist_ok=True)
        return sub / f"{image.stem}.xlsx"

    def category_of(image):
        rel = image.parent.relative_to(gt_dir).as_posix()
        return rel if rel and rel != "." else "(root)"

    def anon_id_of(image: pathlib.Path) -> str:
        rel = image.relative_to(gt_dir).as_posix()
        return hashlib.sha256(rel.encode("utf-8")).hexdigest()[:12]

    extra_cli_flags = [tok for tok in args.extra_cli_args.split() if tok]
    provenance = qa_metrics.collect_provenance(
        cli_path=pathlib.Path(args.cli),
        models_dir=pathlib.Path(args.models),
        gt_dir=gt_dir,
        run_id=args.run_id,
        profile_name=args.algorithms,
        cli_flags=extra_cli_flags,
        hash_models=args.hash_models,
    )

    report = {
        "provenance": provenance,
        "gt_dir": str(gt_dir),
        "metric": args.metric,
        "expected_images": len(images),
        "total_images": len(images),
        "duplicate_stems_detected": has_dup_stems,
        "algorithms": {},
        "paired_comparisons": [],
    }

    failed = False
    algo_list = [a.strip() for a in args.algorithms.split(",") if a.strip()]
    for algorithm in algo_list:
        out_dir = pathlib.Path(args.out_dir) / algorithm
        if args.run_id and not args.skip_infer and out_dir.exists() and any(out_dir.rglob("*.xlsx")):
            print(f"[X] QA-01 isolation error: run-id '{args.run_id}' target dir already has .xlsx outputs: {out_dir}", flush=True)
            return 2
        out_dir.mkdir(parents=True, exist_ok=True)

        infer_sec = 0.0
        first_attempt_failures: dict[pathlib.Path, str] = {}
        retry_recovered: set[pathlib.Path] = set()
        per_image_status: dict[pathlib.Path, str] = {}
        executed_count = 0

        if not args.skip_infer:
            for stale in out_dir.rglob("*.xlsx"):
                stale.unlink()

            def run_subset(subset, target_dir):
                cmd = [args.cli, *map(str, subset), "--models", args.models,
                       "--algorithm", algorithm, "--out-dir", str(target_dir),
                       *extra_cli_flags]
                try:
                    proc = subprocess.run(cmd, timeout=args.timeout)
                    return proc.returncode, ""
                except subprocess.TimeoutExpired:
                    return -999, "timeout"

            t0 = time.perf_counter()
            if has_dup_stems:
                # Group by relative parent directory so every output stays collision-free
                by_parent: dict[pathlib.Path, list[pathlib.Path]] = {}
                for img in images:
                    by_parent.setdefault(img.parent.relative_to(gt_dir), []).append(img)
                groups = [(out_dir / rel, imgs) for rel, imgs in sorted(by_parent.items())]
            else:
                groups = [(out_dir, images)]

            batch_size = max(1, args.batch_size)
            for target_dir, group_imgs in groups:
                target_dir.mkdir(parents=True, exist_ok=True)
                for start in range(0, len(group_imgs), batch_size):
                    chunk = group_imgs[start:start + batch_size]
                    executed_count += len(chunk)
                    rc, err_tag = run_subset(chunk, target_dir)
                    if rc != 0:
                        reason = err_tag or f"batch_exit_{rc}"
                        print(f"[{algorithm}] batch {start // batch_size + 1} failed ({reason}); "
                              f"retrying its {len(chunk)} image(s) individually", flush=True)
                        for image in chunk:
                            out_f = output_path_for(out_dir, image)
                            if not out_f.exists() or out_f.stat().st_size == 0:
                                first_attempt_failures[image] = reason
                                rc2, err2 = run_subset([image], target_dir)
                                if rc2 == 0 and out_f.exists() and out_f.stat().st_size > 0:
                                    retry_recovered.add(image)
                                else:
                                    per_image_status[image] = err2 or f"exit_{rc2}"
                                    print(f"[{algorithm}] {image.name} failed alone ({per_image_status[image]})",
                                          flush=True)
            infer_sec = time.perf_counter() - t0
        else:
            executed_count = len(images)

        if args.metric in ("teds", "all"):
            items = []
            by_cat = {}
            missing_outputs = 0
            empty_outputs = 0
            failed_outputs = 0
            for image in images:
                actual = output_path_for(out_dir, image)
                cat = category_of(image)
                rel_p = image.relative_to(gt_dir).as_posix()
                aid = anon_id_of(image)
                if not actual.exists():
                    missing_outputs += 1
                    failed_outputs += 1
                    failed = True
                    st = per_image_status.get(image, "missing")
                    biz = qa_metrics.evaluate_business_loss(references[image], None, 0.0, 0.0) if args.metric == "all" else {}
                    rec = {
                        "anon_id": aid, "rel_path": rel_p, "image": image.name, "category": cat,
                        "status": st, "first_attempt_error": first_attempt_failures.get(image, ""),
                        "missing": True, "loose": 0.0, "grid": 0.0, "s_teds": 0.0, "teds": 0.0,
                        "business": biz,
                    }
                    items.append(rec)
                    by_cat.setdefault(cat, []).append(rec)
                    if not args.quiet_items:
                        print(f"== [{algorithm}] {image.name}  MISSING OUTPUT ({st})", flush=True)
                    continue
                if actual.stat().st_size == 0:
                    empty_outputs += 1
                    failed_outputs += 1
                    failed = True
                    biz = qa_metrics.evaluate_business_loss(references[image], None, 0.0, 0.0) if args.metric == "all" else {}
                    rec = {
                        "anon_id": aid, "rel_path": rel_p, "image": image.name, "category": cat,
                        "status": "empty", "first_attempt_error": first_attempt_failures.get(image, "empty_file"),
                        "missing": True, "loose": 0.0, "grid": 0.0, "s_teds": 0.0, "teds": 0.0,
                        "business": biz,
                    }
                    items.append(rec)
                    by_cat.setdefault(cat, []).append(rec)
                    if not args.quiet_items:
                        print(f"== [{algorithm}] {image.name}  EMPTY OUTPUT", flush=True)
                    continue

                t_res = compare_teds(references[image], actual)
                st = "retry_ok" if image in retry_recovered else "ok"
                if args.metric == "all":
                    l_res = compare_loose(references[image], actual)
                    g_res = compare_grid(references[image], actual)
                    biz = qa_metrics.evaluate_business_loss(
                        references[image], actual, t_res["teds"], t_res["s_teds"]
                    )
                    rec = {
                        "anon_id": aid,
                        "rel_path": rel_p,
                        "image": image.name,
                        "category": cat,
                        "status": st,
                        "first_attempt_error": first_attempt_failures.get(image, ""),
                        "loose": round(l_res["score"], 2),
                        "grid": round(g_res["score"], 2),
                        "s_teds": round(t_res["s_teds"], 2),
                        "teds": round(t_res["teds"], 2),
                        "gt_shape": list(g_res["gt_shape"]),
                        "actual_shape": list(g_res["actual_shape"]),
                        "business": biz,
                    }
                    primary = t_res["teds"]
                    if not args.quiet_items:
                        print(f"== [{algorithm}] {image.name}  "
                              f"TEDS={rec['teds']:5.1f}%  S-TEDS={rec['s_teds']:5.1f}%  "
                              f"Loose={rec['loose']:5.1f}%  Grid={rec['grid']:5.1f}%  "
                              f"shape={rec['gt_shape'][0]}x{rec['gt_shape'][1]}->{rec['actual_shape'][0]}x{rec['actual_shape'][1]}  "
                              f"clean={'Y' if biz['table_clean'] else 'N'} numErr={biz['key_numeric_errors']}/{biz['key_numeric_total']}",
                              flush=True)
                else:
                    rec = {
                        "anon_id": aid,
                        "rel_path": rel_p,
                        "image": image.name,
                        "category": cat,
                        "status": st,
                        "first_attempt_error": first_attempt_failures.get(image, ""),
                        "s_teds": round(t_res["s_teds"], 2),
                        "teds": round(t_res["teds"], 2),
                    }
                    primary = t_res["teds"]
                    if not args.quiet_items:
                        print(f"== [{algorithm}] {image.name}  "
                              f"TEDS={rec['teds']:5.1f}%  S-TEDS={rec['s_teds']:5.1f}%",
                              flush=True)

                items.append(rec)
                by_cat.setdefault(cat, []).append(rec)
                if primary < min_accuracy:
                    failed = True

            cat_summary = {}
            print(f"\n[{algorithm}] per-category ({args.metric}):", flush=True)
            for cat in sorted(by_cat):
                recs = by_cat[cat]
                n = len(recs)
                m_teds = statistics.mean(r["teds"] for r in recs)
                m_steds = statistics.mean(r["s_teds"] for r in recs)
                p95 = sum(1 for r in recs if r["teds"] >= 95.0)
                p90 = sum(1 for r in recs if r["teds"] >= 90.0)
                entry = {
                    "count": n,
                    "teds": round(m_teds, 2),
                    "s_teds": round(m_steds, 2),
                    "pass_95": round(100.0 * p95 / n, 1),
                    "pass_90": round(100.0 * p90 / n, 1),
                }
                if args.metric == "all":
                    m_loose = statistics.mean(r["loose"] for r in recs)
                    m_grid = statistics.mean(r["grid"] for r in recs)
                    cat_biz = qa_metrics.summarize_business_metrics(recs)
                    entry["loose"] = round(m_loose, 2)
                    entry["grid"] = round(m_grid, 2)
                    entry["table_clean_rate"] = cat_biz["table_clean_rate"]
                    entry["structure_exact_rate"] = cat_biz["structure_exact_rate"]
                    entry["dim_diff_count"] = cat_biz["dim_diff_count"]
                    entry["key_numeric_errors"] = cat_biz["key_numeric_errors"]
                    entry["key_numeric_total"] = cat_biz["key_numeric_total"]
                    print(f"   {cat:34s} n={n:2d}  TEDS={m_teds:5.1f}%  S-TEDS={m_steds:5.1f}%  "
                          f"Loose={m_loose:5.1f}%  Grid={m_grid:5.1f}%  Clean={cat_biz['table_clean_rate']:5.1f}%  >=90%:{p90}/{n}", flush=True)
                else:
                    print(f"   {cat:34s} n={n:2d}  TEDS={m_teds:5.1f}%  S-TEDS={m_steds:5.1f}%  "
                          f">=90%:{p90}/{n}", flush=True)
                cat_summary[cat] = entry

            all_teds = [r["teds"] for r in items]
            all_steds = [r["s_teds"] for r in items]
            succeeded_outputs = len(items) - failed_outputs
            overall = {
                "expected": len(images),
                "executed": executed_count,
                "succeeded": succeeded_outputs,
                "count": len(items),
                "missing": missing_outputs,
                "empty": empty_outputs,
                "failed": failed_outputs,
                "retry_recovered": len(retry_recovered),
                "e2e_sec": round(infer_sec, 1),
                "infer_sec": round(infer_sec, 1),
                "sec_per_image": round(infer_sec / max(1, len(items)), 2) if infer_sec else 0.0,
                "teds_mean": round(statistics.mean(all_teds), 2),
                "teds_median": round(statistics.median(all_teds), 2),
                "teds_p10": round(qa_metrics.percentile(all_teds, 10.0), 2),
                "s_teds_mean": round(statistics.mean(all_steds), 2),
                "pass_95": round(100.0 * sum(1 for v in all_teds if v >= 95.0) / len(items), 1),
                "pass_90": round(100.0 * sum(1 for v in all_teds if v >= 90.0) / len(items), 1),
            }
            biz_summary = {}
            if args.metric == "all":
                overall["loose_mean"] = round(statistics.mean(r["loose"] for r in items), 2)
                overall["grid_mean"] = round(statistics.mean(r["grid"] for r in items), 2)
                biz_summary = qa_metrics.summarize_business_metrics(items)
                overall["business"] = biz_summary

            worst5 = sorted(cat_summary.items(), key=lambda kv: kv[1]["teds"])[:5]
            print(f"\n[{algorithm}] WORST-5 CATEGORIES (by TEDS):", flush=True)
            for cat, st_d in worst5:
                print(f"   {cat:34s} TEDS={st_d['teds']:5.1f}%  S-TEDS={st_d['s_teds']:5.1f}%", flush=True)

            if args.metric == "all":
                nerr10k = biz_summary.get("key_numeric_errors_per_10k")
                nerr_str = f"{nerr10k:.1f}/10k" if nerr10k is not None else "N/A"
                print(f"\n[{algorithm}] OVERALL over {len(items)}/{len(images)} image(s) "
                      f"(ok={succeeded_outputs}, missing={missing_outputs}, empty={empty_outputs}, retry_ok={len(retry_recovered)}, {overall['sec_per_image']}s/img):\n"
                      f"   TEDS={overall['teds_mean']:.2f}% (weighted {biz_summary['teds_cell_weighted_mean']:.2f}%, P10 {overall['teds_p10']:.2f}%, median {overall['teds_median']:.2f}%)  "
                      f"S-TEDS={overall['s_teds_mean']:.2f}%  Loose={overall['loose_mean']:.2f}%  Grid={overall['grid_mean']:.2f}%\n"
                      f"   CleanTable={biz_summary['table_clean_rate']:.1f}% ({biz_summary['table_clean_count']}/{len(items)})  "
                      f"StructExact={biz_summary['structure_exact_rate']:.1f}%  DimDiff={biz_summary['dim_diff_count']}  TEDS<60={biz_summary['teds_below_60']}\n"
                      f"   KeyNumericErr={biz_summary['key_numeric_errors']}/{biz_summary['key_numeric_total']} ({nerr_str}, critical={biz_summary['critical_numeric_errors']})  "
                      f"Pass>=90%={overall['pass_90']:.1f}%  Pass>=95%={overall['pass_95']:.1f}%\n",
                      flush=True)
            else:
                print(f"\n[{algorithm}] OVERALL over {len(items)} image(s): "
                      f"TEDS={overall['teds_mean']:.2f}% (median {overall['teds_median']:.2f}%)  "
                      f"S-TEDS={overall['s_teds_mean']:.2f}%  "
                      f"Pass>=90%={overall['pass_90']:.1f}%  Pass>=95%={overall['pass_95']:.1f}%\n",
                      flush=True)

            report["algorithms"][algorithm] = {
                "overall": overall,
                "categories": cat_summary,
                "worst5": [c for c, _ in worst5],
                "items": items,
            }
            continue

        # Legacy strict / loose paths
        compare_fn = compare_loose if args.metric == "loose" else compare
        by_cat = {}
        for image in images:
            actual = output_path_for(out_dir, image)
            if not args.quiet_items:
                print(f"== [{algorithm}] {image.name}", flush=True)
            if not actual.exists():
                print(f"   missing output: {actual}", flush=True)
                failed = True
                continue
            result = compare_fn(references[image], actual)
            accuracy = 100.0 * result["matched"] / max(1, result["total"])
            if not args.quiet_items:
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

    # Paired algorithm comparison when >= 2 algorithms were evaluated with --metric all/teds
    if len(algo_list) >= 2 and args.metric in ("teds", "all"):
        base_alg = algo_list[0]
        if base_alg in report["algorithms"]:
            for other_alg in algo_list[1:]:
                if other_alg in report["algorithms"]:
                    pc = qa_metrics.compare_paired_items(
                        report["algorithms"][base_alg]["items"],
                        report["algorithms"][other_alg]["items"],
                        label_a=base_alg,
                        label_b=other_alg,
                    )
                    report["paired_comparisons"].append(pc)
                    print(
                        f"[paired {base_alg} -> {other_alg}] improved={pc['improved_count']} "
                        f"regressed={pc['regressed_count']} unchanged={pc['unchanged_count']}",
                        flush=True,
                    )

    if args.json_out:
        jp = pathlib.Path(args.json_out)
        jp.parent.mkdir(parents=True, exist_ok=True)
        jp.write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
        print(f"Saved JSON report to {jp}", flush=True)

    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
