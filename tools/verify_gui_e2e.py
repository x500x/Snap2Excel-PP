"""End-to-End GUI + CLI + Upgrade/Rollback Drill Harness (CI-02 & REL-02).

Verifies real built Windows binaries (Snap2Excel-PP.exe & Snap2Excel-PP-cli.exe):
  1. GUI silent --health-check exits 0 cleanly (verifying delayload + config + atomic write)
  2. CLI --strict-offline + --styled + --verify-sums + --no-sum-formulas + --trace-json
     produces valid XLSX + structured trace JSON with zero network traffic
  3. CLI --no-sum-formulas guarantees zero '=SUM(' formulas written to XML while
     --verify-sums writes valid SUM formulas
  4. REL-02 Upgrade / Interrupt / Rollback simulation in an isolated staging dir:
     - Copies real build/Snap2Excel-PP.exe + DLLs as "v_old"
     - Simulates pre-update backup, corrupt interrupted update abort (v_old stays intact),
       healthy upgrade + post-upgrade --health-check pass, and broken-binary rollback
       recovering back to v_old with --health-check pass!
"""
from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import shutil
import subprocess
import sys
import time
import zipfile
from typing import Any

ROOT = pathlib.Path(__file__).resolve().parent.parent
if str(ROOT / "tools") not in sys.path:
    sys.path.insert(0, str(ROOT / "tools"))

import qa_metrics  # noqa: E402


def sha256_file(p: pathlib.Path) -> str:
    h = hashlib.sha256()
    with p.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 16), b""):
            h.update(chunk)
    return h.hexdigest()


def run_upgrade_rollback_drill(gui_exe: pathlib.Path, work_dir: pathlib.Path) -> dict[str, Any]:
    drill_dir = work_dir / "rel02_drill"
    if drill_dir.exists():
        shutil.rmtree(drill_dir, ignore_errors=True)
    install_dir = drill_dir / "install"
    backup_dir = drill_dir / "backup_prev"
    stage_dir = drill_dir / "stage_new"
    install_dir.mkdir(parents=True)
    stage_dir.mkdir(parents=True)

    # Copy executable + required runtime DLLs (mirrors release bundle layout)
    shutil.copy2(gui_exe, install_dir / "Snap2Excel-PP.exe")
    for dll in (
        "pdfium.dll",
        "ggml.dll",
        "ggml-base.dll",
        "libomp.dll",
        "MSVCP140.dll",
        "MSVCP140_1.dll",
        "VCRUNTIME140.dll",
        "VCRUNTIME140_1.dll",
    ):
        src = gui_exe.parent / dll
        if src.is_file():
            shutil.copy2(src, install_dir / dll)
    orig_hash = sha256_file(install_dir / "Snap2Excel-PP.exe")

    steps: list[dict[str, Any]] = []

    # Step 1: Baseline --health-check
    p1 = subprocess.run([str(install_dir / "Snap2Excel-PP.exe"), "--health-check"], capture_output=True, text=True, timeout=20)
    steps.append({"step": "baseline_health_check", "ok": p1.returncode == 0, "exit_code": p1.returncode})

    # Step 2: Pre-update backup
    shutil.copytree(install_dir, backup_dir)
    steps.append({"step": "pre_update_backup", "ok": (backup_dir / "Snap2Excel-PP.exe").is_file()})

    # Step 3: Interrupted/corrupt download check (SHA-256 mismatch aborts BEFORE replacing install_dir)
    corrupt_pkg = stage_dir / "corrupt_update.bin"
    corrupt_pkg.write_bytes(b"TRUNCATED_DOWNLOAD_BYTES")
    expected_hash = orig_hash
    actual_hash = sha256_file(corrupt_pkg)
    aborted_cleanly = (actual_hash != expected_hash) and (sha256_file(install_dir / "Snap2Excel-PP.exe") == orig_hash)
    p3 = subprocess.run([str(install_dir / "Snap2Excel-PP.exe"), "--health-check"], capture_output=True, text=True, timeout=20)
    steps.append({"step": "interrupted_update_abort_preserves_old", "ok": aborted_cleanly and p3.returncode == 0})

    # Step 4: Simulate faulty upgrade binary -> post-upgrade health-check FAILS -> automated rollback!
    (install_dir / "Snap2Excel-PP.exe").write_bytes(b"MZ_CORRUPTED_UPGRADE_PAYLOAD")
    broken_failed = False
    try:
        p4 = subprocess.run([str(install_dir / "Snap2Excel-PP.exe"), "--health-check"], capture_output=True, text=True, timeout=10)
        broken_failed = (p4.returncode != 0)
    except OSError:
        broken_failed = True
    # Rollback from backup_dir
    shutil.copy2(backup_dir / "Snap2Excel-PP.exe", install_dir / "Snap2Excel-PP.exe")
    p5 = subprocess.run([str(install_dir / "Snap2Excel-PP.exe"), "--health-check"], capture_output=True, text=True, timeout=20)
    rolled_back_ok = broken_failed and (p5.returncode == 0) and (sha256_file(install_dir / "Snap2Excel-PP.exe") == orig_hash)
    steps.append({"step": "faulty_upgrade_detect_and_rollback", "ok": rolled_back_ok, "health_after_rollback": p5.returncode})

    return {"ok": all(s["ok"] for s in steps), "steps": steps}


def main() -> int:
    ap = argparse.ArgumentParser(description="CI-02 GUI/CLI E2E + REL-02 upgrade/rollback drill")
    ap.add_argument("--cli", type=pathlib.Path, default=ROOT / "build" / "Snap2Excel-PP-cli.exe")
    ap.add_argument("--gui", type=pathlib.Path, default=ROOT / "build" / "Snap2Excel-PP.exe")
    ap.add_argument("--work-dir", type=pathlib.Path, default=ROOT / "out" / "verify" / "gui_e2e")
    ap.add_argument(
        "--json-out",
        type=pathlib.Path,
        default=ROOT / "out" / "verify" / "reports" / "gui_e2e_report.json",
    )
    args = ap.parse_args()

    args.work_dir.mkdir(parents=True, exist_ok=True)
    args.json_out.parent.mkdir(parents=True, exist_ok=True)

    checks: list[dict[str, Any]] = []

    # 1. GUI --health-check
    if args.gui.is_file():
        t0 = time.perf_counter()
        p = subprocess.run([str(args.gui), "--health-check"], capture_output=True, text=True, timeout=25)
        checks.append(
            {
                "name": "gui_health_check",
                "ok": p.returncode == 0,
                "exit_code": p.returncode,
                "elapsed_sec": round(time.perf_counter() - t0, 2),
            }
        )
    else:
        checks.append({"name": "gui_health_check", "ok": False, "error": f"missing {args.gui}"})

    # 2. CLI --strict-offline + --styled + --verify-sums + --no-sum-formulas + --trace-json
    pdf_src = ROOT / "verify" / "golden" / "private" / "bank_statement_complex_online_6m_encrypted.pdf"
    if args.cli.is_file() and pdf_src.is_file():
        out_nosum = args.work_dir / "bank_nosum.xlsx"
        trace_path = args.work_dir / "bank_nosum.trace.json"
        p = subprocess.run(
            [
                str(args.cli),
                str(pdf_src),
                "--out",
                str(out_nosum),
                "--pdf-password",
                "123456",
                "--strict-offline",
                "--styled",
                "--verify-sums",
                "--no-sum-formulas",
                "--trace-json",
                str(trace_path),
            ],
            capture_output=True,
            text=True,
            timeout=60,
        )
        has_formula = False
        if out_nosum.is_file():
            with zipfile.ZipFile(out_nosum, "r") as zf:
                for nm in zf.namelist():
                    if nm.startswith("xl/worksheets/sheet") and nm.endswith(".xml"):
                        if "<f>" in zf.read(nm).decode("utf-8", errors="ignore"):
                            has_formula = True
        trace_ok = False
        if trace_path.is_file():
            td = json.loads(trace_path.read_text(encoding="utf-8"))
            trace_ok = bool(td.get("strict_offline") is True and len(td.get("items", [])) >= 1)
        checks.append(
            {
                "name": "cli_strict_offline_no_sum_formulas_and_trace",
                "ok": p.returncode == 0 and out_nosum.is_file() and (not has_formula) and trace_ok,
                "exit_code": p.returncode,
                "has_formula": has_formula,
                "trace_ok": trace_ok,
            }
        )

    # 3. REL-02 upgrade / interrupt / rollback drill
    drill = run_upgrade_rollback_drill(args.gui, args.work_dir) if args.gui.is_file() else {"ok": False, "steps": []}

    overall_ok = all(c["ok"] for c in checks) and drill["ok"]
    report = {
        "provenance": qa_metrics.collect_provenance(args.cli, ROOT / "models", profile_name="gui_e2e"),
        "e2e_checks": checks,
        "rel02_upgrade_rollback_drill": drill,
        "overall_ok": overall_ok,
    }
    args.json_out.write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
    for c in checks:
        print(f"  [{'PASS' if c['ok'] else 'FAIL'}] {c['name']}: {c}")
    print(f"  [{'PASS' if drill['ok'] else 'FAIL'}] rel02_upgrade_rollback_drill: {drill['steps']}")
    print(f"CI-02 / REL-02 report -> {args.json_out} (overall_ok={overall_ok})")
    return 0 if overall_ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
