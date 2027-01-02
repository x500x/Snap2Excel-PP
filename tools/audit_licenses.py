"""Automated License, Notice & Redistribution Audit Tool (LEGAL-01).

Audits:
  1. Required root license/notice files (LICENSE, NOTICE, LICENSES/MinerU-Open-Source-License.txt)
  2. Coverage of every third_party component, build runtime DLL, and model family in NOTICE
  3. Package bundle notice completeness (verify scripts/package_release.py includes LICENSE/NOTICE/LICENSES)
  4. Flags high-attention commercial/copyleft obligations (MinerU 100M MAU / $20M revenue &
     online-service attribution; WatermarkDet_YOLO11 Ultralytics AGPL-3.0 review item;
     NVIDIA CUDA/cuDNN EULA & Microsoft DirectML/VC++ redistributable terms).

Outputs a machine-readable JSON audit report under out/verify/reports/license_audit.json.
"""
from __future__ import annotations

import argparse
import json
import pathlib
import sys
from typing import Any

ROOT = pathlib.Path(__file__).resolve().parent.parent

REQUIRED_FILES = [
    "LICENSE",
    "NOTICE",
    "LICENSES/MinerU-Open-Source-License.txt",
    "third_party/miniz/LICENSE",
    "third_party/microtar/LICENSE",
    "third_party/minidocx/LICENSE",
    "docs/compliance/license_ledger.md",
]

REQUIRED_NOTICE_COMPONENTS = [
    ("MinerU", ["MinerU", "LICENSES/MinerU-Open-Source-License.txt"]),
    ("ONNX Runtime", ["ONNX Runtime"]),
    ("DirectML", ["DirectML"]),
    ("OpenVINO / oneTBB", ["OpenVINO", "oneTBB"]),
    ("OpenCL ICD Loader", ["OpenCL ICD Loader"]),
    ("LLVM OpenMP", ["LLVM OpenMP", "libomp"]),
    ("PaddleOCR", ["PaddleOCR"]),
    ("OpenCV", ["OpenCV"]),
    ("PDFium", ["PDFium"]),
    ("llama.cpp / ggml", ["llama.cpp", "ggml"]),
    ("Clipper", ["Clipper"]),
    ("nlohmann/json", ["nlohmann/json"]),
    ("minidocx", ["minidocx"]),
    ("pugixml", ["pugixml"]),
    ("miniz", ["miniz"]),
    ("microtar", ["microtar"]),
    ("MSVC Runtime", ["MSVCP140.dll", "VCRUNTIME140.dll"]),
    ("CUDA / cuDNN Runtime", ["CUDA", "cuDNN"]),
    ("LaMa", ["LaMa"]),
    ("RealESRGAN", ["RealESRGAN"]),
    ("WatermarkDet_YOLO11", ["WatermarkDet_YOLO11"]),
    ("WiredLineUNet", ["WiredLineUNet"]),
]


def main() -> int:
    ap = argparse.ArgumentParser(description="LEGAL-01 license, notice, and model redistribution auditor")
    ap.add_argument(
        "--json-out",
        type=pathlib.Path,
        default=ROOT / "out" / "verify" / "reports" / "license_audit.json",
    )
    args = ap.parse_args()

    errors: list[str] = []
    warnings: list[str] = []

    file_checks: list[dict[str, Any]] = []
    for rel in REQUIRED_FILES:
        p = ROOT / rel
        ok = p.is_file() and p.stat().st_size > 0
        file_checks.append({"path": rel, "exists": ok})
        if not ok:
            errors.append(f"Missing required compliance file: {rel}")

    notice_text = (ROOT / "NOTICE").read_text(encoding="utf-8") if (ROOT / "NOTICE").is_file() else ""
    component_checks: list[dict[str, Any]] = []
    for name, markers in REQUIRED_NOTICE_COMPONENTS:
        missing = [m for m in markers if m not in notice_text]
        ok = len(missing) == 0
        component_checks.append({"component": name, "ok": ok, "missing_markers": missing})
        if not ok:
            errors.append(f"NOTICE missing attribution for {name}: {missing}")

    # Audit every model in resources/models.json
    models_json = ROOT / "resources" / "models.json"
    models_audit: list[dict[str, Any]] = []
    if models_json.is_file():
        mdata = json.loads(models_json.read_text(encoding="utf-8"))
        for m in mdata.get("models", []):
            mid = m.get("id", "")
            risk = "low_permissive"
            note = "Apache-2.0 / BSD-3-Clause"
            if "YOLO11" in mid.upper():
                risk = "review_required_agpl"
                note = "Derived from YOLO11; legal counsel review required before commercial bundle inclusion (AGPL-3.0 risk); keep optional or replace with Apache-2.0 detector."
                warnings.append(f"Model {mid}: {note}")
            elif "RealESRGAN" in mid:
                risk = "low_bsd3"
                note = "BSD-3-Clause (retain copyright/notice)"
            elif "LaMa" in mid:
                risk = "low_apache2"
                note = "Apache-2.0"
            total_bytes = sum(int(f.get("size", 0)) for f in m.get("files", []))
            models_audit.append(
                {
                    "id": mid,
                    "type": m.get("type", ""),
                    "default": bool(m.get("default", False)),
                    "size_bytes": total_bytes,
                    "risk": risk,
                    "note": note,
                }
            )
        vlm = mdata.get("vlm", {})
        if vlm:
            models_audit.append(
                {
                    "id": vlm.get("dir", "MinerU2.5-Pro-1.2B"),
                    "type": "vlm",
                    "default": False,
                    "risk": "conditional_commercial",
                    "note": "MinerU Open Source License: commercial free below 100M MAU & $20M monthly revenue; online service attribution mandatory.",
                }
            )

    # Check scripts/package_release.py bundles LICENSE, NOTICE, LICENSES/
    pkg_script = (ROOT / "scripts" / "package_release.py").read_text(encoding="utf-8")
    bundle_ok = all(
        tok in pkg_script
        for tok in ('"LICENSE"', '"NOTICE"', 'LICENSES')
    )
    if not bundle_ok:
        errors.append("scripts/package_release.py does not copy LICENSE / NOTICE / LICENSES into staged bundle")

    # Check MinerU isolation boundary
    mineru_files = ["src/mineru_table.h", "src/mineru_table.cpp", "src/mineru_vlm.h", "src/mineru_vlm.cpp"]
    mineru_present = [f for f in mineru_files if (ROOT / f).is_file()]

    report = {
        "ok": len(errors) == 0,
        "errors": errors,
        "warnings": warnings,
        "required_files": file_checks,
        "notice_coverage": component_checks,
        "models_audit": models_audit,
        "package_release_bundles_notices": bundle_ok,
        "mineru_governed_sources": mineru_present,
        "external_legal_counsel_signoff": "pending_external_counsel",
    }

    args.json_out.parent.mkdir(parents=True, exist_ok=True)
    args.json_out.write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")

    print(f"LEGAL-01 audit: {'PASS' if report['ok'] else 'FAIL'} (errors={len(errors)}, warnings={len(warnings)})")
    for w in warnings:
        print(f"  [WARN] {w}")
    for e in errors:
        print(f"  [ERR]  {e}")
    print(f"  Report -> {args.json_out}")
    return 0 if report["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
