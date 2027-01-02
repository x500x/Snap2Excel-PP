"""Unified Multi-Tier Verification Orchestrator for Snap2Excel-PP.

Tiers:
  fast     (~2s)   Metadata/manifest consistency + root hygiene + C++17 unit tests (/W4 /WX)
  pdf      (~4s)   Electronic PDF native text-layer golden + --doc (.docx) OOXML integrity gate
  golden   (~40s)  [DEFAULT] fast + pdf + deterministic 6-model core OCR cell & merge golden gate
  dl       (~90s)  Shipping default Auto + full auxiliary DL models TEDS / S-TEDS gate
  realworld (~6m)  fast + golden + real-world long/watermarked tables in BOTH core and shipping auto
  bench    (var)   Accuracy / robustness suites (default --algorithms auto; --suite complex80|ext12|watermark|multiscale|shangmi|edge|docx_scan|docx_public|docx_all)
  release  (~10m)  fast + scanned/electronic DOCX + golden (core & dl) + realworld (auto) + PE64 / DELAYLOAD / DLL closure audit

Maintenance:
  python tools/verify.py --clean-out   # Purge out/verify/* without touching NTFS Junctions or dataset caches

Usage:
  verify.bat                           # Runs --tier golden
  verify.bat --tier fast               # Instant pre-commit / CI gate (~2s)
  verify.bat --tier pdf                # PDF + DOCX pipeline gate (~4s)
  verify.bat --tier dl                 # Full 28-model DL & Auto router gate
  verify.bat --tier bench --suite watermark --limit 6
  verify.bat --tier release --build-dir build
"""
from __future__ import annotations

import argparse
import os
import pathlib
import shutil
import stat
import subprocess
import sys
import time

ROOT = pathlib.Path(__file__).resolve().parent.parent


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

def run_step(title: str, cmd: list[str]) -> tuple[bool, float]:
    print(f"\n=== [{title}] ===", flush=True)
    t0 = time.perf_counter()
    rc = subprocess.run(cmd, cwd=str(ROOT)).returncode
    dt = time.perf_counter() - t0
    status = "OK" if rc == 0 else f"FAILED (exit {rc})"
    print(f"--- [{title}] {status} in {dt:.2f}s ---", flush=True)
    return rc == 0, dt


def clean_out_verify() -> int:
    """Clean temporary outputs inside out/ and stale (>7d) ov_cache blobs while strictly preserving NTFS Junctions."""
    out_root = ROOT / "out"
    removed = 0
    if out_root.exists():
        preserved = {"deps", "hf_cache", "public_bench_cache", "edge_suite", "cuda_ort"}
        for child in out_root.iterdir():
            if child.is_dir() and child.name in preserved:
                continue
            if child.is_dir():
                shutil.rmtree(child)
            else:
                child.unlink()
            removed += 1
        (out_root / "verify").mkdir(parents=True, exist_ok=True)
    cutoff = time.time() - 7 * 86400.0
    pruned_blobs = 0
    pruned_bytes = 0
    for bdir in ("build", "build_cmake"):
        ov_dir = ROOT / bdir / "ov_cache"
        if ov_dir.is_dir():
            for pat in ("*.blob", "*.cl_cache"):
                for blob in list(ov_dir.rglob(pat)):
                    try:
                        st = blob.stat()
                        if st.st_mtime < cutoff:
                            os.chmod(blob, stat.S_IWRITE)
                            blob.unlink()
                            pruned_blobs += 1
                            pruned_bytes += st.st_size
                    except OSError:
                        pass
    blob_msg = f"; pruned {pruned_blobs} stale ov_cache blob(s) ({pruned_bytes / 1e6:.1f} MB)" if pruned_blobs else ""
    print(f"[clean] removed {removed} temporary artifact entry(s) under out/ (junction & caches preserved){blob_msg}.")
    return 0


def main() -> int:
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")

    ap = argparse.ArgumentParser(description="Unified Multi-Tier Verification Runner for Snap2Excel-PP.")
    ap.add_argument(
        "--tier",
        choices=("fast", "pdf", "golden", "dl", "realworld", "bench", "release"),
        default="golden",
        help="Verification tier to execute (default: golden)",
    )
    ap.add_argument(
        "--suite",
        choices=("complex80", "ext12", "realworld_long", "watermark", "multiscale", "shangmi", "edge", "holdout_pub", "holdout_synth", "docx_scan", "docx_public", "docx_all"),
        default="complex80",
        help="Benchmark suite when --tier bench is selected",
    )
    ap.add_argument("--cli", default=str(resolve_default_cli()))
    ap.add_argument("--models", default=str(ROOT / "models"))
    ap.add_argument("--build-dir", default="build", help="Target folder for --tier release bundle audit")
    ap.add_argument("--limit", type=int, default=0, help="Optional sample limit for watermark/docx benchmark")
    ap.add_argument("--algorithms", default="auto", help="Comma-separated algorithms for --tier bench (default: auto)")
    ap.add_argument("--run-id", default="", help="Optional isolated run ID for QA-01 provenance & non-stale outputs")
    ap.add_argument("--json-out", default="", help="Optional explicit JSON report output path")
    ap.add_argument("--extra-args", default="", help="Optional extra CLI arguments passed to underlying benchmark")
    ap.add_argument("--incremental", action="store_true", help="Reuse up-to-date golden outputs newer than CLI binary")
    ap.add_argument("--clean-out", action="store_true", help="Clean temporary out/ artifacts (preserves junctions & caches)")
    args = ap.parse_args()

    if args.clean_out:
        return clean_out_verify()

    py = sys.executable
    steps: list[tuple[str, list[str]]] = []

    if args.tier in ("fast", "golden", "realworld", "release"):
        steps.append(("Metadata & Hygiene Check", [py, str(ROOT / "tools" / "check_consistency.py")]))
        steps.append(("C++17 Core Unit Tests (/W4 /WX)", ["cmd.exe", "/c", str(ROOT / "tools" / "run_unit_tests.bat")]))

    if args.tier == "pdf":
        steps.append((
            "Electronic PDF Native Text-Layer Golden",
            [py, str(ROOT / "tools" / "verify_golden.py"), "--profile", "core", "--only-pdf", "--cli", args.cli, "--models", args.models],
        ))
        steps.append((
            "Full-Page Word (.docx) OOXML Pipeline",
            [py, str(ROOT / "tools" / "verify_docx.py"), "--cli", args.cli, "--models", args.models],
        ))

    inc_flags = ["--incremental"] if args.incremental else []

    if args.tier in ("golden", "realworld", "release"):
        docx_cmd = [py, str(ROOT / "tools" / "verify_docx.py"), "--cli", args.cli, "--models", args.models]
        if args.tier == "release":
            docx_cmd.append("--include-ocr")
        steps.append((
            "Full-Page Word (.docx) OOXML Pipeline" + (" (+OCR)" if args.tier == "release" else ""),
            docx_cmd,
        ))
        steps.append((
            "Core Deterministic Golden Regression (Cells + Merges)",
            [py, str(ROOT / "tools" / "verify_golden.py"), "--profile", "core", "--cli", args.cli, "--models", args.models, *inc_flags],
        ))

    if args.tier == "realworld":
        steps.append((
            "Extended Real-World Long-Table & Triage (core profile)",
            [py, str(ROOT / "tools" / "verify_realworld.py"), "--profile", "core", "--cli", args.cli, "--models", args.models, *inc_flags],
        ))
        steps.append((
            "Extended Real-World Long-Table & Triage (shipping auto)",
            [py, str(ROOT / "tools" / "verify_realworld.py"), "--profile", "auto", "--cli", args.cli, "--models", args.models, *inc_flags],
        ))

    if args.tier in ("dl", "release"):
        steps.append((
            "Full-DL & Auto Router Regression (TEDS / S-TEDS)",
            [py, str(ROOT / "tools" / "verify_golden.py"), "--profile", "dl", "--cli", args.cli, "--models", args.models, *inc_flags],
        ))

    if args.tier == "release":
        steps.append((
            "Extended Real-World Long-Table & Triage (shipping auto)",
            [py, str(ROOT / "tools" / "verify_realworld.py"), "--profile", "auto", "--cli", args.cli, "--models", args.models, *inc_flags],
        ))

    if args.tier == "bench":
        suite_dirs = {
            "complex80": ROOT / "verify" / "benchmarks" / "复杂表格80",
            "ext12": ROOT / "verify" / "benchmarks" / "复杂表格_扩展12类",
            "realworld_long": ROOT / "verify" / "benchmarks" / "realworld_long",
            "shangmi": ROOT / "verify" / "benchmarks" / "private" / "shangmi",
            "edge": ROOT / "out" / "edge_suite",
            "holdout_pub": ROOT / "verify" / "benchmarks" / "private" / "holdout_public",
            "holdout_synth": ROOT / "verify" / "benchmarks" / "private" / "holdout_synth",
        }
        if args.suite == "shangmi":
            sm_cmd = [
                py, str(ROOT / "tools" / "verify_realworld.py"),
                "--profile", "core" if args.algorithms == "self" else "auto",
                "--only", "shangmi",
                "--cli", args.cli,
                "--models", args.models,
                *inc_flags,
            ]
            if args.json_out:
                sm_cmd += ["--json-out", args.json_out]
            steps.append((f"Real-World Shangmi Scrolling Tables (profile={'core' if args.algorithms == 'self' else 'auto'})", sm_cmd))
        elif args.suite == "watermark":
            wm_prof = "core" if args.algorithms == "self" else "auto"
            wm_cmd = [py, str(ROOT / "tools" / "verify_watermark.py"), "--profile", wm_prof, "--cli", args.cli, "--models", args.models]
            if args.limit > 0:
                wm_cmd += ["--limit", str(args.limit)]
            steps.append((f"Watermark Interference & Negative-Control ({wm_prof})", wm_cmd))
        elif args.suite == "multiscale":
            ms_algo = "self" if args.algorithms == "self" else "auto"
            steps.append((
                f"Multi-Scale Metamorphic Cliff Stress Test ({ms_algo})",
                [py, str(ROOT / "tools" / "verify_multiscale.py"), "--cli", args.cli, "--algorithm", ms_algo],
            ))
        elif args.suite in ("docx_scan", "docx_public", "docx_all"):
            sub = args.suite.replace("docx_", "")
            db_cmd = [
                py, str(ROOT / "tools" / "verify_docx_bench.py"),
                "--suite", sub,
                "--cli", args.cli,
                "--models", args.models,
                *inc_flags,
            ]
            if args.limit > 0:
                db_cmd += ["--limit", str(args.limit)]
            if args.json_out:
                db_cmd += ["--json-out", args.json_out]
            if args.extra_args:
                db_cmd += ["--extra-args", args.extra_args]
            steps.append((f"Scanned Word (.docx) Quantitative Benchmark ({args.suite})", db_cmd))
        else:
            gt_dir = suite_dirs[args.suite]
            if args.json_out:
                report_json = pathlib.Path(args.json_out)
            elif args.run_id:
                report_json = ROOT / "out" / "verify" / "runs" / args.run_id / f"bench_{args.suite}.json"
            else:
                report_json = ROOT / "out" / "verify" / "reports" / f"bench_{args.suite}.json"
            report_json.parent.mkdir(parents=True, exist_ok=True)
            out_dir = (
                ROOT / "out" / "verify" / "runs" / args.run_id / f"bench_{args.suite}"
                if args.run_id
                else ROOT / "out" / "verify" / f"bench_{args.suite}"
            )
            acc_cmd = [
                py, str(ROOT / "tools" / "verify_accuracy.py"),
                "--cli", args.cli,
                "--models", args.models,
                "--gt-dir", str(gt_dir),
                "--algorithms", args.algorithms,
                "--metric", "all",
                "--out-dir", str(out_dir),
                "--json-out", str(report_json),
            ]
            if args.run_id:
                acc_cmd += ["--run-id", args.run_id]
            if args.extra_args:
                acc_cmd += ["--extra-cli-args", args.extra_args]
            steps.append((
                f"Accuracy Benchmark ({args.suite}, algo={args.algorithms})",
                acc_cmd,
            ))

    if args.tier == "release":
        steps.append((
            "Release Bundle PE64 & DLL Dependency Closure",
            [py, str(ROOT / "tools" / "verify_release_bundle.py"), "--dir", args.build_dir],
        ))

    t_total = time.perf_counter()
    results: list[tuple[str, bool, float]] = []
    all_ok = True
    for title, cmd in steps:
        ok, dt = run_step(title, cmd)
        results.append((title, ok, dt))
        if not ok:
            all_ok = False
            break

    total_dt = time.perf_counter() - t_total
    print("\n================ VERIFY SUMMARY ================", flush=True)
    for title, ok, dt in results:
        mark = "[PASS]" if ok else "[FAIL]"
        print(f"  {mark} {title:52s} ({dt:5.2f}s)", flush=True)
    overall = "PASSED" if all_ok else "FAILED"
    print(f"  Result: {overall} (tier={args.tier}, total={total_dt:.2f}s)", flush=True)
    return 0 if all_ok else 1


if __name__ == "__main__":
    sys.exit(main())
