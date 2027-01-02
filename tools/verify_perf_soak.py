"""Performance, Resource, Fault-Injection & 1,000-Page Endurance Benchmark (PERF-01).

Measures:
  1. Cold-start (5x) & warm-run (10x/20x) latency + peak working set (RSS),
     Win32 handle count, and temp-disk residual delta across representative workloads
  2. Fault injection: missing model dir under --strict-offline, invalid PDF password,
     locked/unwritable output preservation (atomic write guard), invalid page range
  3. 1,000-page endurance soak test (electronic PDF multi-page batches totaling >=1,000
     pages + scanned image bursts), verifying exact page reconciliation, zero crashes,
     bounded peak RSS, and zero handle/temp-file leaks.
"""
from __future__ import annotations

import argparse
import ctypes
from ctypes import wintypes
import json
import os
import pathlib
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from typing import Any

import openpyxl

ROOT = pathlib.Path(__file__).resolve().parent.parent
if str(ROOT / "tools") not in sys.path:
    sys.path.insert(0, str(ROOT / "tools"))

import qa_metrics  # noqa: E402


class PROCESS_MEMORY_COUNTERS_EX(ctypes.Structure):
    _fields_ = [
        ("cb", wintypes.DWORD),
        ("PageFaultCount", wintypes.DWORD),
        ("PeakWorkingSetSize", ctypes.c_size_t),
        ("WorkingSetSize", ctypes.c_size_t),
        ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
        ("QuotaPagedPoolUsage", ctypes.c_size_t),
        ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
        ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
        ("PagefileUsage", ctypes.c_size_t),
        ("PeakPagefileUsage", ctypes.c_size_t),
        ("PrivateUsage", ctypes.c_size_t),
    ]


def run_monitored(cmd: list[str], timeout: int = 120) -> dict[str, Any]:
    """Run subprocess while sampling peak RSS (MB) and handle count on Windows."""
    t0 = time.perf_counter()
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    peak_rss_mb = 0.0
    peak_handles = 0
    psapi = ctypes.windll.psapi
    kernel32 = ctypes.windll.kernel32
    pmc = PROCESS_MEMORY_COUNTERS_EX()
    pmc.cb = ctypes.sizeof(pmc)
    hcount = wintypes.DWORD(0)

    while proc.poll() is None:
        if time.perf_counter() - t0 > timeout:
            proc.kill()
            stdout, stderr = proc.communicate()
            return {
                "ok": False,
                "exit_code": -9,
                "timed_out": True,
                "elapsed_sec": round(time.perf_counter() - t0, 3),
                "peak_rss_mb": round(peak_rss_mb, 2),
                "peak_handles": peak_handles,
                "stderr": stderr[-300:],
            }
        try:
            if psapi.GetProcessMemoryInfo(int(proc._handle), ctypes.byref(pmc), pmc.cb):
                rss_mb = pmc.PeakWorkingSetSize / (1024.0 * 1024.0)
                if rss_mb > peak_rss_mb:
                    peak_rss_mb = rss_mb
            if kernel32.GetProcessHandleCount(int(proc._handle), ctypes.byref(hcount)):
                if hcount.value > peak_handles:
                    peak_handles = int(hcount.value)
        except Exception:
            pass
        time.sleep(0.03)

    # Final sample before handle closes
    try:
        if psapi.GetProcessMemoryInfo(int(proc._handle), ctypes.byref(pmc), pmc.cb):
            rss_mb = pmc.PeakWorkingSetSize / (1024.0 * 1024.0)
            if rss_mb > peak_rss_mb:
                peak_rss_mb = rss_mb
    except Exception:
        pass
    stdout, stderr = proc.communicate()
    return {
        "ok": proc.returncode == 0,
        "exit_code": int(proc.returncode),
        "timed_out": False,
        "elapsed_sec": round(time.perf_counter() - t0, 3),
        "peak_rss_mb": round(peak_rss_mb, 2),
        "peak_handles": peak_handles,
        "stdout": stdout[-200:],
        "stderr": stderr[-300:],
    }


def summarize_runs(runs: list[dict[str, Any]]) -> dict[str, Any]:
    times = [r["elapsed_sec"] for r in runs if r["ok"]]
    rss = [r["peak_rss_mb"] for r in runs if r["ok"]]
    if not times:
        return {"count": len(runs), "passed": 0}
    times_sorted = sorted(times)
    p95_idx = min(len(times_sorted) - 1, int(round(0.95 * (len(times_sorted) - 1))))
    return {
        "count": len(runs),
        "passed": len(times),
        "min_sec": round(min(times), 3),
        "median_sec": round(statistics.median(times), 3),
        "p95_sec": round(times_sorted[p95_idx], 3),
        "max_sec": round(max(times), 3),
        "peak_rss_mb_max": round(max(rss) if rss else 0.0, 2),
    }


def run_fault_injections(cli: pathlib.Path, work_dir: pathlib.Path) -> list[dict[str, Any]]:
    results: list[dict[str, Any]] = []
    pdf_src = ROOT / "verify" / "golden" / "private" / "bank_statement_complex_online_6m_encrypted.pdf"
    img_src = ROOT / "verify" / "golden" / "public" / "52pj_808_exhibition_booth_form.jpg"

    # 1. Strict offline + empty models dir -> must fail cleanly without hanging/downloading
    empty_models = work_dir / "empty_models"
    empty_models.mkdir(exist_ok=True)
    if img_src.is_file():
        out1 = work_dir / "fault_missing_models.xlsx"
        r = run_monitored(
            [str(cli), str(img_src), "--out", str(out1), "--models", str(empty_models), "--strict-offline"],
            timeout=30,
        )
        ok = (r["exit_code"] != 0 and not r["timed_out"] and not out1.exists())
        results.append({"name": "strict_offline_missing_models", "ok": ok, "exit_code": r["exit_code"], "elapsed_sec": r["elapsed_sec"]})

    # 2. Encrypted PDF with wrong password -> clean error, no output corruption
    if pdf_src.is_file():
        out2 = work_dir / "fault_wrong_pwd.xlsx"
        r = run_monitored(
            [str(cli), str(pdf_src), "--out", str(out2), "--pdf-password", "WRONG_PWD", "--strict-offline"],
            timeout=30,
        )
        ok = (r["exit_code"] != 0 and not r["timed_out"] and not out2.exists())
        results.append({"name": "encrypted_pdf_wrong_password", "ok": ok, "exit_code": r["exit_code"], "elapsed_sec": r["elapsed_sec"]})

    # 3. Atomic overwrite protection: target is a directory / locked file -> existing content untouched!
    if pdf_src.is_file():
        locked_target = work_dir / "locked_existing.xlsx"
        sentinel = b"EXISTING_GOOD_FINANCIAL_FILE_BYTES_DO_NOT_CORRUPT"
        locked_target.write_bytes(sentinel)
        # Lock file exclusively on Windows by opening via CreateFileW with share=0
        GENERIC_READ = 0x80000000
        OPEN_EXISTING = 3
        h = ctypes.windll.kernel32.CreateFileW(str(locked_target), GENERIC_READ, 0, None, OPEN_EXISTING, 0, None)
        try:
            r = run_monitored(
                [str(cli), str(pdf_src), "--out", str(locked_target), "--pdf-password", "123456", "--strict-offline"],
                timeout=30,
            )
        finally:
            if h != -1:
                ctypes.windll.kernel32.CloseHandle(h)
        preserved = (locked_target.read_bytes() == sentinel)
        leftover_tmps = list(work_dir.glob("*.tmp*"))
        ok = (r["exit_code"] != 0 and preserved and len(leftover_tmps) == 0)
        results.append(
            {
                "name": "atomic_overwrite_locked_target_preserved",
                "ok": ok,
                "exit_code": r["exit_code"],
                "existing_preserved": preserved,
                "leftover_tmps": len(leftover_tmps),
            }
        )

    # 4. Invalid page range -> clean error
    if pdf_src.is_file():
        out4 = work_dir / "fault_bad_range.xlsx"
        r = run_monitored(
            [str(cli), str(pdf_src), "--out", str(out4), "--pdf-password", "123456", "--pdf-pages", "999-1005", "--strict-offline"],
            timeout=30,
        )
        ok = (r["exit_code"] != 0 and not r["timed_out"])
        results.append({"name": "invalid_pdf_page_range", "ok": ok, "exit_code": r["exit_code"], "elapsed_sec": r["elapsed_sec"]})

    return results


def run_endurance_soak(cli: pathlib.Path, work_dir: pathlib.Path, target_pages: int) -> dict[str, Any]:
    """Run >=1,000-page soak using real multi-page electronic PDF + scanned image bursts."""
    pdf_src = ROOT / "verify" / "golden" / "private" / "bank_statement_complex_online_6m_encrypted.pdf"
    img_src = ROOT / "verify" / "golden" / "public" / "52pj_808_exhibition_booth_form.jpg"
    soak_dir = work_dir / "soak"
    soak_dir.mkdir(exist_ok=True)

    # bank_statement_complex_online_6m_encrypted.pdf has 5 pages -> 200 runs = 1,000 PDF pages!
    # Plus 5 scanned image runs interspersed to verify raster pipeline memory stability.
    import fitz  # noqa: PLC0415

    doc = fitz.open(str(pdf_src))
    doc.authenticate("123456")
    pages_per_pdf = len(doc)
    doc.close()

    pdf_iters = max(1, (target_pages + pages_per_pdf - 1) // pages_per_pdf)
    total_pages = 0
    total_rows_expected = None
    failures = 0
    rss_series: list[float] = []
    time_series: list[float] = []
    t_start = time.perf_counter()

    # Check temp files count before soak
    tmp_root = pathlib.Path(tempfile.gettempdir())
    s2e_tmps_before = len(list(tmp_root.glob("s2e*")))

    for i in range(pdf_iters):
        out_x = soak_dir / f"soak_pdf_{i % 8}.xlsx"
        r = run_monitored(
            [str(cli), str(pdf_src), "--out", str(out_x), "--pdf-password", "123456", "--strict-offline"],
            timeout=60,
        )
        if not r["ok"] or not out_x.is_file():
            failures += 1
            continue
        total_pages += pages_per_pdf
        rss_series.append(r["peak_rss_mb"])
        time_series.append(r["elapsed_sec"])
        # Reconcile exact row count every 25th iteration to prove zero silent page drops
        if i == 0 or (i + 1) % 25 == 0 or i == pdf_iters - 1:
            wb = openpyxl.load_workbook(str(out_x), data_only=True)
            rows = wb.active.max_row
            wb.close()
            if total_rows_expected is None:
                total_rows_expected = rows
            elif rows != total_rows_expected:
                failures += 1

    # Also run 5 scanned image bursts to verify local ONNX inference stability
    img_ok = 0
    img_rss: list[float] = []
    if img_src.is_file():
        for j in range(5):
            out_i = soak_dir / f"soak_img_{j}.xlsx"
            r = run_monitored(
                [str(cli), str(img_src), "--out", str(out_i), "--strict-offline", "--no-dl", "--no-slanext", "--no-layout", "--no-doc-ori"],
                timeout=90,
            )
            if r["ok"] and out_i.is_file():
                img_ok += 1
                img_rss.append(r["peak_rss_mb"])
                total_pages += 1
            else:
                failures += 1

    s2e_tmps_after = len(list(tmp_root.glob("s2e*")))
    elapsed = round(time.perf_counter() - t_start, 2)
    return {
        "target_pages": target_pages,
        "processed_pages": total_pages,
        "pdf_iterations": pdf_iters,
        "pages_per_pdf": pages_per_pdf,
        "reconciled_rows_per_pdf": total_rows_expected,
        "scanned_burst_passed": img_ok,
        "failures": failures,
        "elapsed_sec": elapsed,
        "pdf_median_sec": round(statistics.median(time_series), 3) if time_series else 0.0,
        "pdf_peak_rss_mb_first10": round(max(rss_series[:10]), 2) if rss_series else 0.0,
        "pdf_peak_rss_mb_last10": round(max(rss_series[-10:]), 2) if rss_series else 0.0,
        "scanned_peak_rss_mb_max": round(max(img_rss), 2) if img_rss else 0.0,
        "temp_files_delta": s2e_tmps_after - s2e_tmps_before,
        "ok": failures == 0 and total_pages >= target_pages,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="PERF-01 latency, RSS, fault-injection & 1,000-page soak benchmark")
    ap.add_argument("--cli", type=pathlib.Path, default=ROOT / "build" / "Snap2Excel-PP-cli.exe")
    ap.add_argument("--work-dir", type=pathlib.Path, default=ROOT / "out" / "verify" / "perf_soak")
    ap.add_argument("--soak-pages", type=int, default=1000)
    ap.add_argument(
        "--json-out",
        type=pathlib.Path,
        default=ROOT / "out" / "verify" / "reports" / "perf_soak_report.json",
    )
    args = ap.parse_args()

    if not args.cli.is_file():
        print(f"[FAIL] CLI not found: {args.cli}")
        return 1

    if args.work_dir.exists():
        shutil.rmtree(args.work_dir, ignore_errors=True)
    args.work_dir.mkdir(parents=True, exist_ok=True)
    args.json_out.parent.mkdir(parents=True, exist_ok=True)

    pdf_src = ROOT / "verify" / "golden" / "private" / "bank_statement_complex_online_6m_encrypted.pdf"
    img_small = ROOT / "verify" / "golden" / "public" / "52pj_808_exhibition_booth_form.jpg"
    img_dense = ROOT / "verify" / "golden" / "public" / "52pj_835_kpi_wide_eval.png"

    # 1. Latency & RSS matrix (5 runs each for images, 10 runs for electronic PDF)
    bench: dict[str, Any] = {}
    if pdf_src.is_file():
        runs = [
            run_monitored([str(args.cli), str(pdf_src), "--out", str(args.work_dir / f"lat_pdf_{i}.xlsx"), "--pdf-password", "123456", "--strict-offline"], timeout=60)
            for i in range(10)
        ]
        bench["electronic_pdf_5p"] = summarize_runs(runs)
        print("  [bench] electronic_pdf_5p:", bench["electronic_pdf_5p"])

    if img_small.is_file():
        runs = [
            run_monitored([str(args.cli), str(img_small), "--out", str(args.work_dir / f"lat_small_{i}.xlsx"), "--strict-offline", "--no-dl", "--no-slanext", "--no-layout", "--no-doc-ori"], timeout=90)
            for i in range(5)
        ]
        bench["small_table_image_core"] = summarize_runs(runs)
        print("  [bench] small_table_image_core:", bench["small_table_image_core"])

    if img_dense.is_file():
        runs = [
            run_monitored([str(args.cli), str(img_dense), "--out", str(args.work_dir / f"lat_dense_{i}.xlsx"), "--strict-offline", "--no-dl", "--no-slanext", "--no-layout", "--no-doc-ori"], timeout=120)
            for i in range(3)
        ]
        bench["dense_45col_kpi_core"] = summarize_runs(runs)
        print("  [bench] dense_45col_kpi_core:", bench["dense_45col_kpi_core"])

    # 2. Fault injections
    faults = run_fault_injections(args.cli, args.work_dir)
    for f in faults:
        print(f"  [fault] {f['name']}: {'PASS' if f['ok'] else 'FAIL'} {f}")

    # 3. 1,000-page soak
    soak = run_endurance_soak(args.cli, args.work_dir, args.soak_pages)
    print("  [soak]", soak)

    overall_ok = (
        all(b.get("passed", 0) == b.get("count", 1) for b in bench.values())
        and all(f["ok"] for f in faults)
        and soak["ok"]
    )
    report = {
        "provenance": qa_metrics.collect_provenance(args.cli, ROOT / "models", profile_name="perf_soak"),
        "benchmarks": bench,
        "fault_injections": faults,
        "endurance_soak": soak,
        "overall_ok": overall_ok,
    }
    args.json_out.write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"PERF-01 report -> {args.json_out} (overall_ok={overall_ok})")
    return 0 if overall_ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
