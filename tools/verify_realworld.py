"""Extended Real-World Long-Table & Known-Limitation Non-Degradation Verifier.

Evaluates heavy scrolling tables and tracked real-world edge cases defined in
verify/realworld_manifest.json against true ground-truth workbooks and structural
non-degradation invariants (row/col/merge/cell floors, mandatory anchor strings,
Loose Recall, and S-TEDS).

Reference ground-truth workbooks are immutable and are NEVER written by this tool.
Actual outputs are written under out/verify/realworld/.

Usage:
    python tools/verify_realworld.py [--only ID ...] [--incremental] [--skip-infer]
                                     [--cli build/Snap2Excel-PP-cli.exe] [--models models]
"""
from __future__ import annotations

import argparse
import json
import pathlib
import subprocess
import sys
import time
from typing import Any

ROOT = pathlib.Path(__file__).resolve().parent.parent
if str(ROOT / "tools") not in sys.path:
    sys.path.insert(0, str(ROOT / "tools"))

import compare_xlsx  # noqa: E402
import verify_accuracy  # noqa: E402


def resolve_default_cli() -> pathlib.Path:
    existing = [
        cand
        for cand in (
            ROOT / "build" / "Snap2Excel-PP-cli.exe",
            ROOT / "build_cmake" / "Snap2Excel-PP-cli.exe",
        )
        if cand.is_file()
    ]
    if existing:
        return max(existing, key=lambda p: p.stat().st_mtime)
    return ROOT / "build" / "Snap2Excel-PP-cli.exe"


def main() -> int:
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")

    ap = argparse.ArgumentParser(description="Extended Real-World Non-Degradation Verifier.")
    ap.add_argument("--cli", default=str(resolve_default_cli()))
    ap.add_argument("--models", default=str(ROOT / "models"))
    ap.add_argument("--manifest", default=str(ROOT / "verify" / "realworld_manifest.json"))
    ap.add_argument("--profile", choices=("core", "auto"), default="core",
                    help="core=deterministic manifest base_args; auto=out-of-the-box default auto + full DL models")
    ap.add_argument("--only", nargs="*", default=None, help="Filter by case id substring(s)")
    ap.add_argument("--incremental", action="store_true", help="Reuse up-to-date outputs newer than CLI & input")
    ap.add_argument("--skip-infer", action="store_true", help="Verify existing outputs without running CLI")
    ap.add_argument("--json-out", default="")
    args = ap.parse_args()

    cli_path = pathlib.Path(args.cli)
    if not args.skip_infer and not cli_path.is_file():
        print(f"[X] CLI binary not found: {cli_path}", flush=True)
        return 1

    manifest = json.loads(pathlib.Path(args.manifest).read_text(encoding="utf-8"))
    if args.profile == "auto":
        base_args: list[str] = ["--algorithm", "auto", "--no-auto-download"]
        out_dir = ROOT / "out" / "verify" / "realworld_auto"
    else:
        base_args = list(manifest.get("base_args", []))
        out_dir = ROOT / "out" / "verify" / "realworld"
    out_dir.mkdir(parents=True, exist_ok=True)

    active_cases: list[dict[str, Any]] = []
    for case in manifest.get("cases", []):
        cid = case["id"]
        if args.only and not any(tok.lower() in cid.lower() for tok in args.only):
            continue
        inp = ROOT / case["input"]
        gt = ROOT / case["ground_truth"]
        if not inp.is_file():
            if case.get("required"):
                print(f"[X] required real-world input missing: {case['input']}", flush=True)
                return 1
            print(f"[skip] {cid} — local optional file not present ({case['input']})", flush=True)
            continue
        if not gt.is_file():
            print(f"[X] missing ground truth for {cid}: {case['ground_truth']}", flush=True)
            return 1
        active_cases.append(case)

    if not active_cases:
        print("[skip] no matching real-world cases present", flush=True)
        return 0

    t_start = time.perf_counter()
    cli_mtime = cli_path.stat().st_mtime if cli_path.is_file() else 0.0

    for case in active_cases:
        cid = case["id"]
        inp = ROOT / case["input"]
        act = out_dir / f"{cid}.xlsx"
        if not args.skip_infer:
            if args.incremental and act.is_file():
                am = act.stat().st_mtime
                if am >= cli_mtime and am >= inp.stat().st_mtime:
                    continue
            if act.exists():
                act.unlink()
            extra = list(case.get("extra_args", []))
            if args.profile == "auto":
                # Out-of-the-box user default test: do not force manual --enhance-watermark
                extra = [x for x in extra if x != "--enhance-watermark"]
            print(f"[run:realworld:{args.profile}] {cid} ({inp.name}) ...", flush=True)
            t0 = time.perf_counter()
            cmd = [
                str(cli_path),
                str(inp),
                "--models",
                str(args.models),
                *base_args,
                *extra,
                "--out",
                str(act),
            ]
            proc = subprocess.run(cmd)
            dt = time.perf_counter() - t0
            if proc.returncode != 0:
                print(f"[X] CLI failed on {cid} with exit code {proc.returncode} ({dt:.1f}s)", flush=True)
                return 1
            print(f"[done:realworld] {cid} in {dt:.2f}s", flush=True)

    total_dt = time.perf_counter() - t_start
    failures = 0
    items: list[dict[str, Any]] = []

    for case in active_cases:
        cid = case["id"]
        gt = ROOT / case["ground_truth"]
        act = out_dir / f"{cid}.xlsx"
        inv = case.get("invariants", {})
        reasons: list[str] = []

        if not act.is_file():
            failures += 1
            print(f"  [FAIL] {cid}: missing output {act}", flush=True)
            items.append({"id": cid, "ok": False, "reasons": ["missing output"]})
            continue

        sheets = compare_xlsx._load_workbook_sheets(act)
        sh0 = sheets[0] if sheets else {"rows": [], "merges": set()}
        rows = len(sh0["rows"])
        cols = max((len(r) for r in sh0["rows"]), default=0)
        merges = len(sh0["merges"])
        non_empty = sum(1 for r in sh0["rows"] for c in r if c.strip())
        joined_text = "\n".join(c for r in sh0["rows"] for c in r if c)

        t_res = verify_accuracy.compare_teds(gt, act)
        l_res = verify_accuracy.compare_loose(gt, act)
        teds = round(t_res["teds"], 2)
        steds = round(t_res["s_teds"], 2)
        loose = round(l_res["score"], 2)

        if rows < int(inv.get("min_rows", 0)):
            reasons.append(f"rows {rows} < {inv['min_rows']}")
        if cols < int(inv.get("min_cols", 0)):
            reasons.append(f"cols {cols} < {inv['min_cols']}")
        if non_empty < int(inv.get("min_non_empty", 0)):
            reasons.append(f"non_empty {non_empty} < {inv['min_non_empty']}")
        if merges < int(inv.get("min_merges", 0)):
            reasons.append(f"merges {merges} < {inv['min_merges']}")
        if "min_loose" in inv and loose < float(inv["min_loose"]):
            reasons.append(f"loose {loose}% < {inv['min_loose']}%")
        if "min_s_teds" in inv and steds < float(inv["min_s_teds"]):
            reasons.append(f"s_teds {steds}% < {inv['min_s_teds']}%")
        if "min_teds" in inv and teds < float(inv["min_teds"]):
            reasons.append(f"teds {teds}% < {inv['min_teds']}%")
        for anchor in inv.get("required_anchors", []):
            if anchor not in joined_text:
                reasons.append(f"missing anchor {anchor!r}")

        ok = len(reasons) == 0
        if not ok:
            failures += 1
        tag = "PASS" if ok else "FAIL"
        st_label = case.get("status", "verified")
        print(
            f"  [{tag}] {cid:34s} [{st_label:24s}] | {rows}x{cols} (ne={non_empty}, m={merges}) "
            f"| Loose={loose:5.1f}% S-TEDS={steds:5.1f}% TEDS={teds:5.1f}%",
            flush=True,
        )
        for r_msg in reasons:
            print(f"         invariant violated: {r_msg}", flush=True)

        items.append({
            "id": cid,
            "status": st_label,
            "ok": ok,
            "shape": [rows, cols],
            "non_empty": non_empty,
            "merges": merges,
            "loose": loose,
            "s_teds": steds,
            "teds": teds,
            "reasons": reasons,
        })

    report_dir = ROOT / "out" / "verify" / "reports"
    report_dir.mkdir(parents=True, exist_ok=True)
    if args.json_out:
        report_path = pathlib.Path(args.json_out)
        if not report_path.is_absolute():
            report_path = (ROOT / report_path).resolve()
    else:
        report_path = report_dir / ("realworld_auto.json" if args.profile == "auto" else "realworld.json")
    report_path.parent.mkdir(parents=True, exist_ok=True)
    report_path.write_text(
        json.dumps(
            {
                "profile": args.profile,
                "total_cases": len(active_cases),
                "passed": len(active_cases) - failures,
                "failed": failures,
                "elapsed_sec": round(total_dt, 2),
                "items": items,
            },
            ensure_ascii=False,
            indent=2,
        )
        + "\n",
        encoding="utf-8",
    )
    try:
        rel_report = report_path.relative_to(ROOT).as_posix()
    except ValueError:
        rel_report = str(report_path)
    print(
        f"[summary:realworld:{args.profile}] {len(active_cases) - failures}/{len(active_cases)} case(s) passed, "
        f"{failures} failed ({total_dt:.1f}s) -> {rel_report}",
        flush=True,
    )
    return 0 if failures == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
