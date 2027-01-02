"""Watermark & Stamp Interference Benchmark Evaluator for Snap2Excel-PP.

Evaluates verify/benchmarks/watermark_test/ by running the CLI on clean ground_truth/
images (to establish exact reference .xlsx tables) and on watermarked inputs/ with
--enhance-watermark, then measuring TEDS, S-TEDS, and Loose text recall across:
  - Positive watermarked tables (01..26)
  - Clean negative control tables (27..28, verifying no destructive false-positive damage)

Usage:
    python tools/verify_watermark.py [--limit 8] [--cli build/Snap2Excel-PP-cli.exe]
"""
from __future__ import annotations

import argparse
import json
import pathlib
import statistics
import subprocess
import sys
import time

ROOT = pathlib.Path(__file__).resolve().parent.parent
if str(ROOT / "tools") not in sys.path:
    sys.path.insert(0, str(ROOT / "tools"))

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

    ap = argparse.ArgumentParser(description="Evaluate watermark suppression & negative controls.")
    ap.add_argument("--cli", default=str(resolve_default_cli()))
    ap.add_argument("--models", default=str(ROOT / "models"))
    ap.add_argument("--suite-dir", default=str(ROOT / "verify" / "benchmarks" / "watermark_test"))
    ap.add_argument("--profile", choices=("auto", "core"), default="auto",
                    help="auto=shipping default auto + all DL models (no manual flags); core=deterministic 6-model self + --enhance-watermark")
    ap.add_argument("--enhance-watermark", action="store_true",
                    help="Explicitly force --enhance-watermark even in auto profile")
    ap.add_argument("--limit", type=int, default=0, help="Optional cap on positive cases (always includes negative controls 27 & 28)")
    ap.add_argument("--min-neg-teds", type=float, default=96.0, help="Minimum TEDS on clean negative controls")
    ap.add_argument("--min-pos-loose", type=float, default=85.0, help="Minimum mean Loose recall on watermarked cases")
    ap.add_argument("--min-pos-teds", type=float, default=80.0, help="Minimum mean TEDS on watermarked cases")
    args = ap.parse_args()

    suite = pathlib.Path(args.suite_dir)
    inputs_dir = suite / "inputs"
    gt_dir = suite / "ground_truth"
    if not inputs_dir.is_dir() or not gt_dir.is_dir():
        print(f"[skip] local watermark benchmark not present at {suite}", flush=True)
        return 0

    cli_path = pathlib.Path(args.cli)
    if not cli_path.is_file():
        print(f"[X] CLI binary not found: {cli_path}", flush=True)
        return 1

    all_inputs = sorted(p for p in inputs_dir.iterdir() if p.is_file() and p.suffix.lower() in {".png", ".jpg", ".jpeg"})
    neg_inputs = [p for p in all_inputs if p.name.startswith(("27_", "28_"))]
    pos_inputs = [p for p in all_inputs if p not in neg_inputs]
    if args.limit > 0:
        pos_inputs = pos_inputs[: args.limit]
    selected = pos_inputs + neg_inputs

    pairs: list[tuple[pathlib.Path, pathlib.Path, bool]] = []
    for inp in selected:
        gt_img = gt_dir / f"{inp.stem}_gt.png"
        if gt_img.is_file():
            pairs.append((inp, gt_img, inp in neg_inputs))

    if not pairs:
        print("[X] no matched watermark input/ground_truth pairs found", flush=True)
        return 1

    out_root = ROOT / "out" / "verify" / f"watermark_{args.profile}"
    gt_xlsx_dir = out_root / "gt_xlsx"
    wm_xlsx_dir = out_root / "wm_xlsx"
    gt_xlsx_dir.mkdir(parents=True, exist_ok=True)
    wm_xlsx_dir.mkdir(parents=True, exist_ok=True)

    core_flags = [
        "--models", str(args.models),
        "--algorithm", "self",
        "--no-dl", "--no-slanext", "--no-layout", "--no-doc-ori", "--no-auto-download",
    ]
    if args.profile == "auto":
        run_flags = ["--models", str(args.models), "--algorithm", "auto", "--no-auto-download"]
        use_enhance = bool(args.enhance_watermark)
    else:
        run_flags = list(core_flags)
        use_enhance = True

    # Regenerate clean ground-truth .xlsx under the same profile whenever missing or older than CLI
    cli_mtime = cli_path.stat().st_mtime if cli_path.is_file() else 0.0
    missing_gt = [
        gt for _, gt, _ in pairs
        if not (gt_xlsx_dir / f"{gt.stem}.xlsx").is_file()
        or (gt_xlsx_dir / f"{gt.stem}.xlsx").stat().st_mtime < cli_mtime
    ]
    if missing_gt:
        print(f"[watermark:{args.profile}] generating {len(missing_gt)} clean ground-truth reference workbook(s)...", flush=True)
        rc = subprocess.run([str(cli_path), *map(str, missing_gt), *run_flags, "--out-dir", str(gt_xlsx_dir)]).returncode
        if rc != 0:
            print(f"[X] ground-truth CLI run failed ({rc})", flush=True)
            return 1

    for inp, _, _ in pairs:
        stale = wm_xlsx_dir / f"{inp.stem}.xlsx"
        if stale.exists():
            stale.unlink()

    t0 = time.perf_counter()
    extra_wm = ["--enhance-watermark"] if use_enhance else []
    print(f"[watermark:{args.profile}] running {'--enhance-watermark' if use_enhance else 'out-of-the-box auto'} on {len(pairs)} sample(s)...", flush=True)
    rc = subprocess.run([
        str(cli_path),
        *(str(inp) for inp, _, _ in pairs),
        *run_flags,
        *extra_wm,
        "--out-dir", str(wm_xlsx_dir),
    ]).returncode
    dt = time.perf_counter() - t0
    if rc != 0:
        print(f"[X] watermark CLI run failed ({rc})", flush=True)
        return 1

    pos_loose: list[float] = []
    pos_teds: list[float] = []
    neg_teds: list[float] = []
    failures = 0
    items = []

    for inp, gt, is_neg in pairs:
        ref_xlsx = gt_xlsx_dir / f"{gt.stem}.xlsx"
        act_xlsx = wm_xlsx_dir / f"{inp.stem}.xlsx"
        if not act_xlsx.is_file():
            print(f"  [FAIL] {inp.name}: missing output", flush=True)
            failures += 1
            continue
        t_res = verify_accuracy.compare_teds(ref_xlsx, act_xlsx)
        l_res = verify_accuracy.compare_loose(ref_xlsx, act_xlsx)
        teds = round(t_res["teds"], 2)
        steds = round(t_res["s_teds"], 2)
        loose = round(l_res["score"], 2)
        kind = "NEG-CTRL" if is_neg else "POS-WM  "
        ok = (teds >= args.min_neg_teds) if is_neg else True
        if not ok:
            failures += 1
        if is_neg:
            neg_teds.append(teds)
        else:
            pos_loose.append(loose)
            pos_teds.append(teds)
        print(f"  [{'PASS' if ok else 'FAIL'}] [{kind}] {inp.name:42s} | TEDS={teds:5.1f}% S-TEDS={steds:5.1f}% Loose={loose:5.1f}%", flush=True)
        items.append({"sample": inp.name, "negative_control": is_neg, "teds": teds, "s_teds": steds, "loose": loose})

    mean_pos_loose = statistics.mean(pos_loose) if pos_loose else 100.0
    mean_pos_teds = statistics.mean(pos_teds) if pos_teds else 100.0
    mean_neg_teds = statistics.mean(neg_teds) if neg_teds else 100.0
    if pos_loose and mean_pos_loose < args.min_pos_loose:
        failures += 1
    if pos_teds and mean_pos_teds < args.min_pos_teds:
        failures += 1

    report_dir = ROOT / "out" / "verify" / "reports"
    report_dir.mkdir(parents=True, exist_ok=True)
    report_name = f"watermark_eval_{args.profile}.json"
    (report_dir / report_name).write_text(
        json.dumps({
            "profile": args.profile,
            "enhance_watermark_flag": use_enhance,
            "elapsed_sec": round(dt, 2),
            "mean_positive_teds": round(mean_pos_teds, 2),
            "mean_positive_loose": round(mean_pos_loose, 2),
            "mean_negative_control_teds": round(mean_neg_teds, 2),
            "failures": failures,
            "items": items,
        }, ensure_ascii=False, indent=2) + "\n",
        encoding="utf-8",
    )
    print(
        f"[summary:watermark:{args.profile}] pos TEDS={mean_pos_teds:.1f}% Loose={mean_pos_loose:.1f}% | "
        f"neg-ctrl TEDS={mean_neg_teds:.1f}% failures={failures} ({dt:.1f}s)",
        flush=True,
    )
    return 0 if failures == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
