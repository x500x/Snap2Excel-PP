"""QA-01 & QA-02 Provenance Collector and User-Loss / Business Metrics Evaluator.

Provides:
  1. Reproducible run provenance (commit, binary hashes, model hashes, OS/CPU/GPU/RAM).
  2. Strict financial-safe normalization preserving minus signs, decimal points, leading
     zeros, percentages, currency symbols, dates, and long identifiers.
  3. Per-table user-loss metrics:
       - Table-clean rate (整表免修率)
       - Structure exact rate (结构正确率)
       - Key numeric error rate & errors per 10,000 fields (关键数字错误率 / 每万字段错误数)
       - Critical sign/magnitude/shift error detection
       - Error taxonomy classification & earliest failing stage
  4. Paired before/after report comparison for A/B and regression reviews.
"""
from __future__ import annotations

import datetime
import hashlib
import json
import os
import pathlib
import platform
import re
import statistics
import subprocess
import warnings
from collections import Counter
from typing import Any

import openpyxl

warnings.filterwarnings(
    "ignore",
    message="Workbook contains no default style.*",
    category=UserWarning,
)

ROOT = pathlib.Path(__file__).resolve().parent.parent

_KEY_NUM_RE = re.compile(
    r"^(?:[+\-\u2212]?\s*(?:US\$|HK\$|RMB|CNY|USD|EUR|GBP|[¥￥$€£])?\s*"
    r"(?:\(\s*)?(?:[+\-\u2212]?)?\d[\d,]*(?:\.\d+)?(?:\s*\))?\s*(?:%|‰|万|亿|万元|亿元|元)?)$",
    re.IGNORECASE,
)
_ID_OR_LEADING_ZERO_RE = re.compile(r"^(?:0\d{2,}|\d{11,}|\d{17}[\dXx])$")
_DATE_RE = re.compile(
    r"^(?:\d{4}[-/.]\d{1,2}[-/.]\d{1,2}|\d{2}/\d{2}/\d{2,4}|\d{4}年\d{1,2}月\d{1,2}日)$"
)
_CURRENCY_RE = re.compile(r"(US\$|HK\$|RMB|CNY|USD|EUR|GBP|[¥￥$€£])", re.IGNORECASE)
_UNIT_RE = re.compile(r"(万元|亿元|万|亿|元|%|‰)")


def sha256_file(path: pathlib.Path, chunk_size: int = 1024 * 1024) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            buf = f.read(chunk_size)
            if not buf:
                break
            h.update(buf)
    return h.hexdigest()


def _run_cmd_text(cmd: list[str], timeout: float = 5.0) -> str:
    try:
        out = subprocess.check_output(
            cmd, cwd=str(ROOT), stderr=subprocess.DEVNULL, timeout=timeout
        )
        return out.decode("utf-8", errors="replace").strip()
    except Exception:
        return ""


def collect_hardware_env() -> dict[str, Any]:
    env: dict[str, Any] = {
        "os": platform.platform(),
        "os_version": platform.version(),
        "machine": platform.machine(),
        "python": platform.python_version(),
        "cpu_count_logical": os.cpu_count() or 0,
    }
    if os.name == "nt":
        ps = (
            "$os = Get-CimInstance Win32_OperatingSystem | Select-Object Caption,Version,BuildNumber,FreePhysicalMemory,TotalVisibleMemorySize;"
            "$cpu = Get-CimInstance Win32_Processor | Select-Object Name,NumberOfCores,NumberOfLogicalProcessors;"
            "$gpu = @(Get-CimInstance Win32_VideoController | Select-Object Name,DriverVersion,AdapterRAM);"
            "@{os=$os;cpu=$cpu;gpu=$gpu} | ConvertTo-Json -Depth 4 -Compress"
        )
        raw = _run_cmd_text(["powershell", "-NoProfile", "-Command", ps], timeout=8.0)
        if raw:
            try:
                parsed = json.loads(raw)
                env["windows_hw"] = parsed
            except json.JSONDecodeError:
                pass
    return env


def collect_model_inventory(models_dir: pathlib.Path, hash_files: bool = False) -> dict[str, Any]:
    inv: dict[str, Any] = {"models_dir": str(models_dir), "installed_dirs": [], "files": {}}
    if not models_dir.is_dir():
        return inv
    for sub in sorted(p for p in models_dir.iterdir() if p.is_dir()):
        inv["installed_dirs"].append(sub.name)
        entries = []
        for f in sorted(sub.iterdir()):
            if not f.is_file():
                continue
            if f.suffix.lower() not in (".onnx", ".gguf", ".yml", ".json"):
                continue
            rec: dict[str, Any] = {"name": f.name, "size": f.stat().st_size}
            if hash_files:
                rec["sha256"] = sha256_file(f)
            entries.append(rec)
        if entries:
            inv["files"][sub.name] = entries
    return inv


def collect_provenance(
    cli_path: pathlib.Path,
    models_dir: pathlib.Path,
    gt_dir: pathlib.Path | None = None,
    run_id: str = "",
    profile_name: str = "",
    cli_flags: list[str] | None = None,
    hash_models: bool = False,
) -> dict[str, Any]:
    commit = _run_cmd_text(["git", "rev-parse", "HEAD"])
    short_commit = _run_cmd_text(["git", "rev-parse", "--short", "HEAD"])
    dirty = bool(_run_cmd_text(["git", "status", "--porcelain"]))
    gui_path = cli_path.parent / "Snap2Excel-PP.exe"
    manifest_path = ROOT / "resources" / "models.json"
    prov: dict[str, Any] = {
        "schema_version": 2,
        "run_id": run_id or datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%dT%H%M%SZ"),
        "timestamp_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
        "profile": profile_name,
        "git_commit": commit,
        "git_short": short_commit,
        "git_dirty": dirty,
        "cli": {
            "path": str(cli_path),
            "exists": cli_path.is_file(),
            "size": cli_path.stat().st_size if cli_path.is_file() else 0,
            "sha256": sha256_file(cli_path) if cli_path.is_file() else "",
        },
        "gui": {
            "path": str(gui_path),
            "exists": gui_path.is_file(),
            "size": gui_path.stat().st_size if gui_path.is_file() else 0,
            "sha256": sha256_file(gui_path) if gui_path.is_file() else "",
        },
        "models_manifest_sha256": sha256_file(manifest_path) if manifest_path.is_file() else "",
        "models_inventory": collect_model_inventory(models_dir, hash_files=hash_models),
        "gt_dir": str(gt_dir) if gt_dir else "",
        "cli_flags": list(cli_flags or []),
        "hardware": collect_hardware_env(),
    }
    return prov


def strict_business_norm(val: Any) -> str:
    """Financial-safe normalization: collapses outer whitespace/linebreaks only.

    NEVER strips minus signs, decimal points, leading zeros, percent signs,
    currency symbols, dates, or long ID digits.
    """
    if val is None:
        return ""
    s = str(val).replace("\r\n", "\n").replace("\r", "\n").strip()
    # Normalize internal runs of ASCII spaces/tabs to single space while keeping exact tokens
    s = re.sub(r"[ \t]+", " ", s)
    return s


def relaxed_compare_norm(val: Any) -> str:
    """Domain-safe comparison norm: normalizes fullwidth ASCII digits/punctuation and spaces,
    while strictly preserving minus sign, decimal point, leading zeros, %, currency, units."""
    s = strict_business_norm(val)
    if not s:
        return ""
    out: list[str] = []
    for ch in s:
        code = ord(ch)
        if 0xFF01 <= code <= 0xFF5E:
            ch = chr(code - 0xFEE0)
        elif ch == "\u3000":
            ch = " "
        elif ch == "\u2212":
            ch = "-"
        out.append(ch)
    res = "".join(out)
    res = re.sub(r"\s+", "", res)
    return res


def is_key_numeric_field(raw: str) -> bool:
    s = relaxed_compare_norm(raw)
    if not s:
        return False
    if _ID_OR_LEADING_ZERO_RE.match(s):
        return True
    if _DATE_RE.match(s):
        return True
    if _KEY_NUM_RE.match(s):
        return True
    return False


def _try_float(raw: str) -> tuple[bool, float]:
    s = relaxed_compare_norm(raw)
    if not s or _ID_OR_LEADING_ZERO_RE.match(s) or _DATE_RE.match(s):
        return False, 0.0
    neg = False
    if s.startswith("(") and s.endswith(")"):
        neg = True
        s = s[1:-1]
    s = _CURRENCY_RE.sub("", s)
    s = _UNIT_RE.sub("", s)
    s = s.replace(",", "")
    try:
        v = float(s)
        return True, (-v if neg and v >= 0 else v)
    except ValueError:
        return False, 0.0


def numeric_values_business_equal(gt_raw: str, act_raw: str) -> tuple[bool, str]:
    """Check strict business equivalence for key numeric/ID/date fields.

    Returns (is_equal, reason_if_not).
    """
    gn = relaxed_compare_norm(gt_raw)
    an = relaxed_compare_norm(act_raw)
    if gn == an:
        return True, ""
    if not an:
        return False, "missing_value"
    # Leading-zero codes, IDs, dates must match verbatim (no numeric coercion tolerance)
    if _ID_OR_LEADING_ZERO_RE.match(gn):
        return False, "id_or_leading_zero_loss"
    if _DATE_RE.match(gn):
        return False, "date_mismatch"
    # Currency / unit / percent mismatch is always a business error
    if _CURRENCY_RE.findall(gn) != _CURRENCY_RE.findall(an):
        return False, "currency_mismatch"
    if _UNIT_RE.findall(gn) != _UNIT_RE.findall(an):
        return False, "unit_or_percent_mismatch"
    g_ok, gv = _try_float(gn)
    a_ok, av = _try_float(an)
    if g_ok and a_ok:
        if (gv < 0) != (av < 0) and (abs(gv) > 1e-9 or abs(av) > 1e-9):
            return False, "sign_error"
        if abs(gv - av) <= max(1e-6, abs(gv) * 1e-9):
            # Same mathematical value, e.g., thousand separator difference only
            return True, ""
        # Check magnitude (10x / 100x / 1000x decimal slip)
        if abs(gv) > 1e-9 and abs(av) > 1e-9:
            ratio = abs(av / gv)
            if ratio >= 5.0 or ratio <= 0.2:
                return False, "magnitude_error"
        return False, "numeric_value_error"
    return False, "numeric_parse_error"


def _canonicalize_trimmed_region(
    raw: list[list[Any]],
    merges: set[tuple[int, int, int, int]],
    r0: int,
    r1: int,
    c0: int,
    c1: int,
) -> dict[str, Any]:
    """Trim a worksheet sub-region and collapse strictly-redundant unsplit padding columns."""
    span_map: dict[tuple[int, int], tuple[int, int]] = {}
    covered: set[tuple[int, int]] = set()
    for mr0, mc0, mr1, mc1 in merges:
        if mr0 >= r0 and mr1 < r1 and mc0 >= c0 and mc1 < c1:
            rs = mr1 - mr0 + 1
            cs = mc1 - mc0 + 1
            span_map[(mr0, mc0)] = (rs, cs)
            for rr in range(mr0, mr1 + 1):
                for cc in range(mc0, mc1 + 1):
                    if (rr, cc) != (mr0, mc0):
                        covered.add((rr, cc))

    active = {c0, c1}
    for r in range(r0, r1):
        for c in range(c0, c1):
            if (r, c) in covered:
                continue
            _, cs = span_map.get((r, c), (1, 1))
            active.add(c)
            active.add(min(c1, c + cs))
    bounds = sorted(active)
    b_idx = {b: i for i, b in enumerate(bounds)}
    nrows = r1 - r0
    ncols = len(bounds) - 1

    trimmed = [[""] * ncols for _ in range(nrows)]
    norm_merges: set[tuple[int, int, int, int]] = set()
    for r in range(r0, r1):
        for c in range(c0, c1):
            if (r, c) in covered:
                continue
            rs, cs = span_map.get((r, c), (1, 1))
            cc0 = b_idx[c]
            cc1 = b_idx[min(c1, c + cs)] - 1
            rr0 = r - r0
            rr1 = min(nrows - 1, rr0 + rs - 1)
            trimmed[rr0][cc0] = strict_business_norm(raw[r][c])
            if rr1 > rr0 or cc1 > cc0:
                norm_merges.add((rr0, cc0, rr1, cc1))
    return {
        "rows": trimmed,
        "merges": norm_merges,
        "shape": (nrows, ncols),
    }


def _extract_ws_subtables(ws: Any) -> tuple[dict[str, Any] | None, list[dict[str, Any]], int]:
    """Extract physically separated 4-connected sub-tables from a worksheet."""
    max_r, max_c = ws.max_row or 0, ws.max_column or 0
    if max_r == 0 or max_c == 0:
        return None, [], 0
    raw = [
        [ws.cell(row=r, column=c).value for c in range(1, max_c + 1)]
        for r in range(1, max_r + 1)
    ]
    merges: set[tuple[int, int, int, int]] = set()
    span_map: dict[tuple[int, int], tuple[int, int]] = {}
    covered: set[tuple[int, int]] = set()
    for rng in ws.merged_cells.ranges:
        if rng.max_row > rng.min_row or rng.max_col > rng.min_col:
            merges.add((rng.min_row - 1, rng.min_col - 1, rng.max_row - 1, rng.max_col - 1))
        r0, c0 = rng.min_row - 1, rng.min_col - 1
        rs, cs = rng.max_row - rng.min_row + 1, rng.max_col - rng.min_col + 1
        span_map[(r0, c0)] = (rs, cs)
        for rr in range(r0, r0 + rs):
            for cc in range(c0, c0 + cs):
                if (rr, cc) != (r0, c0):
                    covered.add((rr, cc))

    occ = [[False] * max_c for _ in range(max_r)]
    non_empty_rows: set[int] = set()
    non_empty_cols: set[int] = set()
    non_banner_cols: set[int] = set()
    for r in range(max_r):
        for c in range(max_c):
            if (r, c) in covered:
                continue
            if strict_business_norm(raw[r][c]):
                rs, cs = span_map.get((r, c), (1, 1))
                re_ = min(max_r, r + rs)
                ce_ = min(max_c, c + cs)
                non_empty_rows.update(range(r, re_))
                non_empty_cols.update(range(c, ce_))
                if not (c == 0 and cs == max_c and rs == 1):
                    non_banner_cols.update(range(c, ce_))
                for rr in range(r, re_):
                    for cc in range(c, ce_):
                        occ[rr][cc] = True
    if non_banner_cols:
        max_body = max(non_banner_cols)
        non_empty_cols = {c for c in non_empty_cols if c <= max_body}
    if not non_empty_rows or not non_empty_cols:
        return None, [], 0
    r0, r1 = min(non_empty_rows), max(non_empty_rows) + 1
    c0, c1 = min(non_empty_cols), max(non_empty_cols) + 1

    def find_comps(r_lo: int, r_hi: int, c_lo: int, c_hi: int) -> list[tuple[int, int, int, int]]:
        vis = [[False] * (c_hi - c_lo) for _ in range(r_hi - r_lo)]
        comps: list[tuple[int, int, int, int]] = []
        for r in range(r_lo, r_hi):
            for c in range(c_lo, c_hi):
                if occ[r][c] and not vis[r - r_lo][c - c_lo]:
                    q = [(r, c)]
                    vis[r - r_lo][c - c_lo] = True
                    cr0 = cr1 = r
                    cc0 = cc1 = c
                    while q:
                        xr, xc = q.pop()
                        cr0, cr1 = min(cr0, xr), max(cr1, xr)
                        cc0, cc1 = min(cc0, xc), max(cc1, xc)
                        for dr, dc in ((-1, 0), (1, 0), (0, -1), (0, 1)):
                            nr, nc = xr + dr, xc + dc
                            if r_lo <= nr < r_hi and c_lo <= nc < c_hi:
                                if occ[nr][nc] and not vis[nr - r_lo][nc - c_lo]:
                                    vis[nr - r_lo][nc - c_lo] = True
                                    q.append((nr, nc))
                    comps.append((cr0, cr1 + 1, cc0, cc1 + 1))
        comps.sort(key=lambda b: (b[0], b[2]))
        return comps

    comps = find_comps(r0, r1, c0, c1)
    banner_cells = 0
    if len(comps) == 1 and r1 - r0 > 1:
        top_cells = [c for c in range(c0, c1)
                     if (r0, c) not in covered and strict_business_norm(raw[r0][c])]
        if len(top_cells) == 1:
            tc = top_cells[0]
            trs, tcs = span_map.get((r0, tc), (1, 1))
            if trs == 1 and tc == c0 and tcs >= (c1 - c0):
                sub_comps = find_comps(r0 + 1, r1, c0, c1)
                if len(sub_comps) >= 2:
                    comps = sub_comps
                    banner_cells = 1

    valid = [b for b in comps if (b[1] - b[0]) >= 2 and (b[3] - b[2]) >= 2]
    whole = _canonicalize_trimmed_region(raw, merges, r0, r1, c0, c1)
    if len(valid) < 2:
        return whole, [whole], 0
    return whole, [_canonicalize_trimmed_region(raw, merges, cr0, cr1, cc0, cc1) for cr0, cr1, cc0, cc1 in valid], banner_cells


def _load_trimmed_sheet(path: pathlib.Path) -> dict[str, Any]:
    wb = openpyxl.load_workbook(path, data_only=True)
    sheet_count = len(wb.worksheets)
    whole, subs, banner_cells = _extract_ws_subtables(wb.active)
    all_subs: list[dict[str, Any]] = []
    if sheet_count > 1:
        for ws in wb.worksheets:
            _, ws_subs, _ = _extract_ws_subtables(ws)
            all_subs.extend(ws_subs)
        banner_cells = 0
    else:
        all_subs = subs
    wb.close()
    if whole is None:
        return {"sheet_count": sheet_count, "rows": [], "merges": set(), "shape": (0, 0),
                "subtables": [], "banner_cells": 0}
    return {
        "sheet_count": sheet_count,
        "rows": whole["rows"],
        "merges": whole["merges"],
        "shape": whole["shape"],
        "subtables": all_subs,
        "banner_cells": banner_cells,
    }


def _subtable_token_bag(sub: dict[str, Any]) -> Counter[str]:
    bag: Counter[str] = Counter()
    for row in sub["rows"]:
        for v in row:
            nv = relaxed_compare_norm(v)
            if nv:
                bag[nv] += 1
    return bag


def _evaluate_multi_subtable_loss(
    gt_subs: list[dict[str, Any]],
    act_subs: list[dict[str, Any]],
    banner_cells: int,
    s_teds_score: float,
) -> dict[str, Any]:
    """Evaluate business loss across optimally matched sub-tables on multi-table workbooks."""
    ng, na = len(gt_subs), len(act_subs)
    gt_bags = [_subtable_token_bag(s) for s in gt_subs]
    act_bags = [_subtable_token_bag(s) for s in act_subs]

    # Match each GT sub-table to the actual sheet with highest token overlap.
    used_g: set[int] = set()
    used_a: set[int] = set()
    pairs: list[tuple[int, int]] = []
    cand = []
    for i in range(ng):
        for j in range(na):
            ov = sum(min(gt_bags[i][k], act_bags[j][k]) for k in gt_bags[i])
            tot = max(1, sum(gt_bags[i].values()) + sum(act_bags[j].values()))
            cand.append((2.0 * ov / tot, i, j))
    cand.sort(reverse=True)
    for _, i, j in cand:
        if i not in used_g and j not in used_a:
            used_g.add(i)
            used_a.add(j)
            pairs.append((i, j))

    sheet_count_match = (ng == na)
    all_dim_match = sheet_count_match
    all_merges_match = sheet_count_match
    all_cells_match = sheet_count_match and (banner_cells == 0)
    empty_mismatch = banner_cells
    text_typos = 0
    text_omissions = banner_cells
    gt_non_empty = banner_cells
    key_total = 0
    key_errors = 0
    key_missing = 0
    key_extra = 0
    critical_errors = 0
    shift_hits = 0
    sample_diffs: list[dict[str, Any]] = []

    for gi, ai in pairs:
        g_rows, a_rows = gt_subs[gi]["rows"], act_subs[ai]["rows"]
        gr, gc = gt_subs[gi]["shape"]
        ar, ac = act_subs[ai]["shape"]
        dm = (gr == ar and gc == ac)
        mm = (gt_subs[gi]["merges"] == act_subs[ai]["merges"])
        all_dim_match = all_dim_match and dm
        all_merges_match = all_merges_match and mm

        gt_key_fields: list[tuple[int, int, str]] = []
        for r in range(gr):
            for c in range(gc):
                v = g_rows[r][c]
                if v:
                    gt_non_empty += 1
                    if is_key_numeric_field(v):
                        gt_key_fields.append((r, c, v))
        key_total += len(gt_key_fields)
        gt_num_coords = {(r, c) for r, c, _ in gt_key_fields}

        for r in range(max(gr, ar)):
            for c in range(max(gc, ac)):
                gv = g_rows[r][c] if r < gr and c < gc else ""
                av = a_rows[r][c] if r < ar and c < ac else ""
                if bool(gv) != bool(av):
                    empty_mismatch += 1
                    if gv and not av:
                        text_omissions += 1
                elif gv and relaxed_compare_norm(gv) != relaxed_compare_norm(av):
                    text_typos += 1

        for r, c, gv in gt_key_fields:
            av = a_rows[r][c] if (r < ar and c < ac) else ""
            ok, why = numeric_values_business_equal(gv, av)
            if not ok:
                key_errors += 1
                if why == "missing_value":
                    key_missing += 1
                if why in ("sign_error", "magnitude_error", "id_or_leading_zero_loss", "currency_mismatch"):
                    critical_errors += 1
                if len(sample_diffs) < 8:
                    sample_diffs.append({"row": r + 1, "col": c + 1, "gt": gv, "actual": av, "reason": why})

        for r in range(ar):
            for c in range(ac):
                if (r, c) not in gt_num_coords and is_key_numeric_field(a_rows[r][c]):
                    gv = g_rows[r][c] if (r < gr and c < gc) else ""
                    if not gv:
                        key_extra += 1

        pair_clean = (
            dm and mm
            and all(
                (
                    numeric_values_business_equal(g_rows[r][c], a_rows[r][c])[0]
                    if is_key_numeric_field(g_rows[r][c])
                    else relaxed_compare_norm(g_rows[r][c]) == relaxed_compare_norm(a_rows[r][c])
                )
                for r in range(gr)
                for c in range(gc)
            )
        )
        all_cells_match = all_cells_match and pair_clean

    for gi in range(ng):
        if gi in used_g:
            continue
        all_cells_match = False
        for row in gt_subs[gi]["rows"]:
            for v in row:
                if v:
                    gt_non_empty += 1
                    text_omissions += 1
                    empty_mismatch += 1
                    if is_key_numeric_field(v):
                        key_total += 1
                        key_errors += 1
                        key_missing += 1
                        critical_errors += 1

    structure_exact = sheet_count_match and all_dim_match and all_merges_match and (empty_mismatch == 0)
    cats: list[str] = []
    if not sheet_count_match:
        cats.append("multi_table_miss_or_merge")
    if not all_dim_match or not all_merges_match:
        cats.append("structure_dim_or_merge_error")
    if not all_dim_match and s_teds_score < 85.0:
        cats.append("row_or_col_shift")
    if text_omissions > 0:
        cats.append("text_omission")
    if text_typos > 0:
        cats.append("char_typo")
    if key_errors > 0:
        cats.append("numeric_value_error")
    if not cats and not all_cells_match:
        cats.append("visual_style")

    if not sheet_count_match:
        stage = "table_detection"
    elif not all_dim_match or not all_merges_match:
        stage = "grid_structure"
    elif key_errors > 0 or text_omissions > 0 or text_typos > 0:
        stage = "ocr_text_or_number"
    else:
        stage = "none"

    if not sheet_count_match:
        impact = "critical_data_loss"
    elif critical_errors > 0:
        impact = "critical_numeric_error"
    elif not all_dim_match or not all_merges_match or key_errors > 0:
        impact = "structural_rework" if (not all_dim_match or not all_merges_match) else "numeric_rework"
    elif not all_cells_match:
        impact = "minor_text_edit"
    else:
        impact = "clean"

    return {
        "table_clean": all_cells_match,
        "structure_exact": structure_exact,
        "sheet_count_match": sheet_count_match,
        "gt_cells_non_empty": gt_non_empty,
        "key_numeric_total": key_total,
        "key_numeric_errors": key_errors,
        "key_numeric_missing": key_missing,
        "key_numeric_extra": key_extra,
        "critical_numeric_errors": critical_errors,
        "shift_hits": shift_hits,
        "error_categories": cats,
        "earliest_stage": stage,
        "user_impact": impact,
        "sample_numeric_diffs": sample_diffs,
    }


def evaluate_business_loss(
    gt_path: pathlib.Path,
    actual_path: pathlib.Path | None,
    teds_score: float = 0.0,
    s_teds_score: float = 0.0,
) -> dict[str, Any]:
    gt = _load_trimmed_sheet(gt_path)
    gt_rows = gt["rows"]
    gr, gc = gt["shape"]

    # Count key numeric fields in GT
    gt_key_fields: list[tuple[int, int, str]] = []
    gt_non_empty = 0
    for r in range(gr):
        for c in range(gc):
            v = gt_rows[r][c]
            if v:
                gt_non_empty += 1
                if is_key_numeric_field(v):
                    gt_key_fields.append((r, c, v))

    if actual_path is None or not actual_path.is_file() or actual_path.stat().st_size == 0:
        return {
            "table_clean": False,
            "structure_exact": False,
            "sheet_count_match": False,
            "gt_cells_non_empty": gt_non_empty,
            "key_numeric_total": len(gt_key_fields),
            "key_numeric_errors": len(gt_key_fields),
            "key_numeric_missing": len(gt_key_fields),
            "key_numeric_extra": 0,
            "critical_numeric_errors": len(gt_key_fields),
            "error_categories": ["multi_table_miss_or_merge"],
            "earliest_stage": "missing_output",
            "user_impact": "critical_data_loss",
            "sample_numeric_diffs": [],
        }

    act = _load_trimmed_sheet(actual_path)
    if (gt["sheet_count"] >= 2 or act["sheet_count"] >= 2) and len(gt.get("subtables", [])) >= 2 and act.get("subtables"):
        return _evaluate_multi_subtable_loss(
            gt["subtables"], act["subtables"], gt.get("banner_cells", 0), s_teds_score
        )
    act_rows = act["rows"]
    ar, ac = act["shape"]
    sheet_count_match = (gt["sheet_count"] == act["sheet_count"])
    dim_match = (gr == ar and gc == ac)
    merges_match = (gt["merges"] == act["merges"])

    # Empty position match on overlapping grid
    empty_mismatch = 0
    text_typos = 0
    text_omissions = 0
    for r in range(max(gr, ar)):
        for c in range(max(gc, ac)):
            gv = gt_rows[r][c] if r < gr and c < gc else ""
            av = act_rows[r][c] if r < ar and c < ac else ""
            if bool(gv) != bool(av):
                empty_mismatch += 1
                if gv and not av:
                    text_omissions += 1
            elif gv and relaxed_compare_norm(gv) != relaxed_compare_norm(av):
                text_typos += 1

    structure_exact = sheet_count_match and dim_match and merges_match and (empty_mismatch == 0)

    # Evaluate key numeric fields (strictly positional when dims match; otherwise check shift too)
    key_errors = 0
    key_missing = 0
    critical_errors = 0
    shift_hits = 0
    sample_diffs: list[dict[str, Any]] = []
    gt_num_coords = {(r, c) for r, c, _ in gt_key_fields}

    for r, c, gv in gt_key_fields:
        av = act_rows[r][c] if (r < ar and c < ac) else ""
        ok, why = numeric_values_business_equal(gv, av)
        if not ok:
            key_errors += 1
            if why == "missing_value":
                key_missing += 1
            if why in ("sign_error", "magnitude_error", "id_or_leading_zero_loss", "currency_mismatch"):
                critical_errors += 1
            # Check if same value appears shifted in same row or neighbor row
            shifted = False
            gn = relaxed_compare_norm(gv)
            for rr in range(max(0, r - 1), min(ar, r + 2)):
                for cc in range(ac):
                    if (rr, cc) != (r, c) and relaxed_compare_norm(act_rows[rr][cc]) == gn:
                        shifted = True
                        break
                if shifted:
                    break
            if shifted:
                shift_hits += 1
            if len(sample_diffs) < 8:
                sample_diffs.append({
                    "row": r + 1, "col": c + 1, "gt": gv, "actual": av,
                    "reason": "shifted_" + why if shifted else why,
                })

    # Spurious extra numeric cells not in GT
    key_extra = 0
    for r in range(ar):
        for c in range(ac):
            if (r, c) not in gt_num_coords and is_key_numeric_field(act_rows[r][c]):
                gv = gt_rows[r][c] if (r < gr and c < gc) else ""
                if not gv:
                    key_extra += 1

    all_cells_match = (
        dim_match and merges_match and sheet_count_match
        and all(
            (
                numeric_values_business_equal(gt_rows[r][c], act_rows[r][c])[0]
                if is_key_numeric_field(gt_rows[r][c])
                else relaxed_compare_norm(gt_rows[r][c]) == relaxed_compare_norm(act_rows[r][c])
            )
            for r in range(gr)
            for c in range(gc)
        )
    )

    cats: list[str] = []
    if not sheet_count_match:
        cats.append("multi_table_miss_or_merge")
    if not dim_match or not merges_match:
        cats.append("structure_dim_or_merge_error")
    if shift_hits >= 2 or (not dim_match and s_teds_score < 85.0):
        cats.append("row_or_col_shift")
    if text_omissions > 0:
        cats.append("text_omission")
    if text_typos > 0:
        cats.append("char_typo")
    if key_errors > 0:
        cats.append("numeric_value_error")
    if not cats and not all_cells_match:
        cats.append("visual_style")

    if not sheet_count_match:
        stage = "table_detection"
    elif not dim_match or not merges_match:
        stage = "grid_structure"
    elif shift_hits >= 2:
        stage = "cell_alignment"
    elif key_errors > 0 or text_omissions > 0 or text_typos > 0:
        stage = "ocr_text_or_number"
    else:
        stage = "none"

    if not sheet_count_match or (ar == 0 or ac == 0):
        impact = "critical_data_loss"
    elif critical_errors > 0 or (shift_hits >= 3):
        impact = "critical_numeric_error"
    elif not dim_match or not merges_match or key_errors > 0:
        impact = "structural_rework" if (not dim_match or not merges_match) else "numeric_rework"
    elif not all_cells_match:
        impact = "minor_text_edit"
    else:
        impact = "clean"

    return {
        "table_clean": all_cells_match,
        "structure_exact": structure_exact,
        "sheet_count_match": sheet_count_match,
        "gt_cells_non_empty": gt_non_empty,
        "key_numeric_total": len(gt_key_fields),
        "key_numeric_errors": key_errors,
        "key_numeric_missing": key_missing,
        "key_numeric_extra": key_extra,
        "critical_numeric_errors": critical_errors,
        "shift_hits": shift_hits,
        "error_categories": cats,
        "earliest_stage": stage,
        "user_impact": impact,
        "sample_numeric_diffs": sample_diffs,
    }


def percentile(values: list[float], p: float) -> float:
    if not values:
        return 0.0
    sv = sorted(values)
    k = (len(sv) - 1) * (p / 100.0)
    f = int(k)
    c = min(len(sv) - 1, f + 1)
    if f == c:
        return sv[f]
    return sv[f] + (sv[c] - sv[f]) * (k - f)


def summarize_business_metrics(items: list[dict[str, Any]]) -> dict[str, Any]:
    n = len(items)
    if n == 0:
        return {"count": 0}
    teds_vals = [float(it.get("teds", 0.0)) for it in items]
    cell_weights = [max(1, int(it.get("business", {}).get("gt_cells_non_empty", 1))) for it in items]
    weighted_teds = sum(t * w for t, w in zip(teds_vals, cell_weights)) / max(1, sum(cell_weights))

    clean_cnt = sum(1 for it in items if it.get("business", {}).get("table_clean"))
    struct_cnt = sum(1 for it in items if it.get("business", {}).get("structure_exact"))
    dim_diff_cnt = sum(
        1 for it in items
        if it.get("gt_shape") and it.get("actual_shape") and it["gt_shape"] != it["actual_shape"]
    )
    key_tot = sum(int(it.get("business", {}).get("key_numeric_total", 0)) for it in items)
    key_err = sum(int(it.get("business", {}).get("key_numeric_errors", 0)) for it in items)
    key_miss = sum(int(it.get("business", {}).get("key_numeric_missing", 0)) for it in items)
    key_extra = sum(int(it.get("business", {}).get("key_numeric_extra", 0)) for it in items)
    crit_err = sum(int(it.get("business", {}).get("critical_numeric_errors", 0)) for it in items)

    cat_counter: Counter[str] = Counter()
    impact_counter: Counter[str] = Counter()
    size_slices: dict[str, list[dict[str, Any]]] = {"small": [], "medium": [], "large": []}
    for it in items:
        biz = it.get("business", {})
        for ec in biz.get("error_categories", []):
            cat_counter[ec] += 1
        impact_counter[biz.get("user_impact", "unknown")] += 1
        nc = int(biz.get("gt_cells_non_empty", 0))
        if nc <= 40:
            size_slices["small"].append(it)
        elif nc <= 200:
            size_slices["medium"].append(it)
        else:
            size_slices["large"].append(it)

    size_summary = {}
    for sname, slist in size_slices.items():
        if not slist:
            size_summary[sname] = {"count": 0}
        else:
            size_summary[sname] = {
                "count": len(slist),
                "teds_mean": round(statistics.mean(float(x.get("teds", 0.0)) for x in slist), 2),
                "table_clean_rate": round(100.0 * sum(1 for x in slist if x.get("business", {}).get("table_clean")) / len(slist), 2),
            }

    return {
        "count": n,
        "table_clean_count": clean_cnt,
        "table_clean_rate": round(100.0 * clean_cnt / n, 2),
        "structure_exact_count": struct_cnt,
        "structure_exact_rate": round(100.0 * struct_cnt / n, 2),
        "dim_diff_count": dim_diff_cnt,
        "teds_macro_mean": round(statistics.mean(teds_vals), 2),
        "teds_cell_weighted_mean": round(weighted_teds, 2),
        "teds_p10": round(percentile(teds_vals, 10.0), 2),
        "teds_median": round(statistics.median(teds_vals), 2),
        "teds_below_60": sum(1 for v in teds_vals if v < 60.0),
        "teds_below_80": sum(1 for v in teds_vals if v < 80.0),
        "key_numeric_total": key_tot,
        "key_numeric_errors": key_err,
        "key_numeric_missing": key_miss,
        "key_numeric_extra": key_extra,
        "critical_numeric_errors": crit_err,
        "key_numeric_error_rate": round(100.0 * key_err / key_tot, 4) if key_tot > 0 else None,
        "key_numeric_errors_per_10k": round(10000.0 * key_err / key_tot, 2) if key_tot > 0 else None,
        "error_taxonomy": dict(cat_counter),
        "user_impact_counts": dict(impact_counter),
        "size_slices": size_summary,
    }


def compare_paired_items(
    items_a: list[dict[str, Any]],
    items_b: list[dict[str, Any]],
    label_a: str = "A",
    label_b: str = "B",
) -> dict[str, Any]:
    map_a = {it.get("rel_path") or it.get("image"): it for it in items_a}
    map_b = {it.get("rel_path") or it.get("image"): it for it in items_b}
    common = sorted(set(map_a) & set(map_b))
    improved = []
    regressed = []
    unchanged = 0
    for key in common:
        a, b = map_a[key], map_b[key]
        dt = round(float(b.get("teds", 0.0)) - float(a.get("teds", 0.0)), 2)
        dnum = int(b.get("business", {}).get("key_numeric_errors", 0)) - int(
            a.get("business", {}).get("key_numeric_errors", 0)
        )
        if abs(dt) < 0.05 and dnum == 0:
            unchanged += 1
        elif dt > 0 or (dt == 0 and dnum < 0):
            improved.append({"sample": key, "teds_a": a.get("teds"), "teds_b": b.get("teds"), "delta_teds": dt, "delta_num_err": dnum})
        else:
            regressed.append({"sample": key, "teds_a": a.get("teds"), "teds_b": b.get("teds"), "delta_teds": dt, "delta_num_err": dnum})
    improved.sort(key=lambda x: x["delta_teds"], reverse=True)
    regressed.sort(key=lambda x: x["delta_teds"])
    return {
        "label_a": label_a,
        "label_b": label_b,
        "common_count": len(common),
        "improved_count": len(improved),
        "regressed_count": len(regressed),
        "unchanged_count": unchanged,
        "top_improved": improved[:15],
        "top_regressed": regressed[:15],
    }
