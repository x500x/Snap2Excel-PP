"""Automated Quality Gate Evaluator for CI & Release Pipelines (CI-01).

Enforces objective numeric & integrity release gates on benchmark JSON reports:
  1. Missing / failed sample count must be 0 (or below strict budget)
  2. Accuracy / business-loss / Word-fidelity thresholds
  3. Golden manifest waiver anti-tampering check (fails if known_diffs or
     known_merge_diffs counts exceed frozen baseline without explicit approval flag)
"""
from __future__ import annotations

import argparse
import json
import pathlib
import sys
from typing import Any

ROOT = pathlib.Path(__file__).resolve().parent.parent

FROZEN_GOLDEN_CELL_WAIVERS = 37
FROZEN_GOLDEN_MERGE_WAIVERS = 11


def check_golden_manifest_waivers(manifest_path: pathlib.Path, allow_waiver_increase: bool) -> list[str]:
    errs: list[str] = []
    if not manifest_path.is_file():
        return [f"Missing golden manifest: {manifest_path}"]
    data = json.loads(manifest_path.read_text(encoding="utf-8"))
    cell_w = 0
    merge_w = 0
    for _name, ov in data.get("sample_overrides", {}).items():
        if not isinstance(ov, dict):
            continue
        cell_w += len(ov.get("known_diffs", []))
        kmd = ov.get("known_merge_diffs", {})
        if isinstance(kmd, dict):
            merge_w += len(kmd.get("missing", [])) + len(kmd.get("extra", []))
        elif isinstance(kmd, list):
            merge_w += len(kmd)
    print(f"  [gate] golden waivers: cell={cell_w} (limit {FROZEN_GOLDEN_CELL_WAIVERS}), merge={merge_w} (limit {FROZEN_GOLDEN_MERGE_WAIVERS})")
    if not allow_waiver_increase:
        if cell_w > FROZEN_GOLDEN_CELL_WAIVERS:
            errs.append(f"Golden cell known_diffs increased ({cell_w} > {FROZEN_GOLDEN_CELL_WAIVERS}) without approval")
        if merge_w > FROZEN_GOLDEN_MERGE_WAIVERS:
            errs.append(f"Golden known_merge_diffs increased ({merge_w} > {FROZEN_GOLDEN_MERGE_WAIVERS}) without approval")
    return errs


def check_accuracy_report(path: pathlib.Path, algo: str, min_teds: float | None, max_dim_diff: int | None, max_teds_lt60: int | None) -> list[str]:
    errs: list[str] = []
    if not path.is_file():
        return [f"Missing accuracy report: {path}"]
    d = json.loads(path.read_text(encoding="utf-8"))
    algos = d.get("algorithms", {})
    if algo not in algos:
        return [f"Algorithm '{algo}' not found in {path.name} (available: {list(algos.keys())})"]
    ov = algos[algo].get("overall", {})
    biz = ov.get("business", {}) if isinstance(ov.get("business"), dict) else {}
    teds = float(ov.get("teds_mean", 0.0))
    dim_diff = int(biz.get("dim_diff_count", ov.get("dim_mismatch_count", 0)))
    lt60 = int(biz.get("teds_below_60", ov.get("teds_lt_60_count", 0)))
    failed = int(ov.get("failed", ov.get("failed_count", 0)))
    print(f"  [gate] {path.name} [{algo}]: TEDS={teds:.2f}% dim_diff={dim_diff} teds<60={lt60} failed={failed}")
    if failed > 0:
        errs.append(f"{path.name} [{algo}]: failed_count={failed} > 0")
    if min_teds is not None and teds < min_teds:
        errs.append(f"{path.name} [{algo}]: TEDS {teds:.2f}% < {min_teds:.2f}%")
    if max_dim_diff is not None and dim_diff > max_dim_diff:
        errs.append(f"{path.name} [{algo}]: dim_diff {dim_diff} > {max_dim_diff}")
    if max_teds_lt60 is not None and lt60 > max_teds_lt60:
        errs.append(f"{path.name} [{algo}]: teds<60 {lt60} > {max_teds_lt60}")
    return errs


def check_docx_bench_report(path: pathlib.Path, require_zero_missing: bool) -> list[str]:
    errs: list[str] = []
    if not path.is_file():
        return [f"Missing docx bench report: {path}"]
    d = json.loads(path.read_text(encoding="utf-8"))
    for s in d.get("suites", []):
        name = s.get("suite", "unknown")
        ov = s.get("overall", {})
        tot = int(ov.get("total", 0))
        valid = int(ov.get("ooxml_valid", 0))
        ned = float(ov.get("text_ned_mean", 0.0))
        tbl = ov.get("table_teds_mean")
        print(f"  [gate] {path.name} [{name}]: ooxml_valid={valid}/{tot} text_ned={ned:.2f}% table_teds={tbl}")
        if require_zero_missing and valid < tot:
            errs.append(f"{path.name} [{name}]: ooxml_valid {valid}/{tot} < {tot}")
    return errs


def main() -> int:
    ap = argparse.ArgumentParser(description="CI-01 objective release gate checker")
    ap.add_argument("--golden-manifest", type=pathlib.Path, default=ROOT / "verify" / "golden_manifest.json")
    ap.add_argument("--allow-waiver-increase", action="store_true")
    ap.add_argument("--accuracy-report", type=pathlib.Path, default=None)
    ap.add_argument("--algo", default="auto")
    ap.add_argument("--min-teds", type=float, default=None)
    ap.add_argument("--max-dim-diff", type=int, default=None)
    ap.add_argument("--max-teds-lt60", type=int, default=None)
    ap.add_argument("--docx-report", type=pathlib.Path, default=None)
    ap.add_argument("--require-zero-missing-docx", action="store_true")
    args = ap.parse_args()

    errs: list[str] = []
    errs.extend(check_golden_manifest_waivers(args.golden_manifest, args.allow_waiver_increase))
    if args.accuracy_report:
        errs.extend(
            check_accuracy_report(
                args.accuracy_report, args.algo, args.min_teds, args.max_dim_diff, args.max_teds_lt60
            )
        )
    if args.docx_report:
        errs.extend(check_docx_bench_report(args.docx_report, args.require_zero_missing_docx))

    if errs:
        print("[GATE FAILED]")
        for e in errs:
            print("  -", e)
        return 1
    print("[GATE PASSED]")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
