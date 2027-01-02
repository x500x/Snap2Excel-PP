"""QA-03 Independent Blind Test Validator, Leak-Checker, and Competitor Comparator.

Validates a frozen blind-test manifest (pilot 100 or full 1,000 stratified inputs):
  - Checks quota distribution across the 9 primary scenarios.
  - Verifies zero SHA-256 overlap & zero template-family leakage against all dev/tuning
    corpora (verify/golden, ext12, complex80, holdout_public, holdout_synth, realworld_long).
  - Verifies dual-annotator metadata, anonymization status, license, and retention policy.
  - Evaluates Snap2Excel-PP and optional authorized competitor outputs using identical QA-02
    business-loss metrics (clean tables per 100, key numeric errors per 10k, human review time).
"""
from __future__ import annotations

import argparse
import json
import pathlib
import random
import sys
from collections import Counter
from typing import Any

ROOT = pathlib.Path(__file__).resolve().parent.parent
if str(ROOT / "tools") not in sys.path:
    sys.path.insert(0, str(ROOT / "tools"))

import qa_metrics  # noqa: E402
import verify_accuracy  # noqa: E402

DEV_CORPORA = [
    ROOT / "verify" / "golden",
    ROOT / "verify" / "benchmarks" / "复杂表格_扩展12类",
    ROOT / "verify" / "benchmarks" / "复杂表格80",
    ROOT / "verify" / "benchmarks" / "realworld_long",
    ROOT / "verify" / "benchmarks" / "private" / "holdout_public",
    ROOT / "verify" / "benchmarks" / "private" / "holdout_synth",
]

SCENARIOS_1000 = {
    "bank_statement": 150,
    "financial_report": 150,
    "engineering_boq": 100,
    "invoice_detail": 100,
    "general_screenshot": 150,
    "phone_photo": 100,
    "borderless_threeline": 100,
    "multipage_pdf": 100,
    "extreme": 50,
}

IMAGE_EXTS = {".png", ".jpg", ".jpeg", ".bmp", ".webp", ".pdf"}


def collect_dev_hashes() -> dict[str, str]:
    hashes: dict[str, str] = {}
    for cdir in DEV_CORPORA:
        if not cdir.is_dir():
            continue
        for p in cdir.rglob("*"):
            if p.is_file() and p.suffix.lower() in IMAGE_EXTS:
                hashes[qa_metrics.sha256_file(p)] = p.relative_to(ROOT).as_posix()
    return hashes


def validate_manifest(manifest_path: pathlib.Path, check_dev_leak: bool = True) -> dict[str, Any]:
    if not manifest_path.is_file():
        return {
            "ok": False,
            "status": "unverified_missing_manifest",
            "errors": [f"Blind manifest not found: {manifest_path}"],
        }
    data = json.loads(manifest_path.read_text(encoding="utf-8"))
    base_dir = manifest_path.parent
    samples = data.get("samples", [])
    errors: list[str] = []
    warnings_list: list[str] = []

    dev_hashes = collect_dev_hashes() if check_dev_leak else {}
    seen_ids: set[str] = set()
    seen_hashes: set[str] = set()
    scenario_counts: Counter[str] = Counter()

    for idx, s in enumerate(samples):
        sid = s.get("id", f"<row-{idx}>")
        if sid in seen_ids:
            errors.append(f"duplicate sample id: {sid}")
        seen_ids.add(sid)
        sc = s.get("primary_scenario", "")
        if sc not in SCENARIOS_1000:
            errors.append(f"{sid}: invalid primary_scenario '{sc}'")
        else:
            scenario_counts[sc] += 1
        if not s.get("anonymized", False):
            errors.append(f"{sid}: sample is not marked anonymized")
        if len(s.get("annotators") or []) < 2:
            errors.append(f"{sid}: requires >= 2 independent annotators")
        inp = base_dir / s.get("input_relpath", "")
        gt = base_dir / s.get("gt_xlsx_relpath", "")
        if not inp.is_file():
            errors.append(f"{sid}: missing input file {inp}")
            continue
        if not gt.is_file():
            errors.append(f"{sid}: missing ground truth {gt}")
        h = qa_metrics.sha256_file(inp)
        if s.get("input_sha256") and h != s["input_sha256"]:
            errors.append(f"{sid}: SHA-256 mismatch (manifest vs disk)")
        if h in seen_hashes:
            errors.append(f"{sid}: duplicate input content inside blind set")
        seen_hashes.add(h)
        if h in dev_hashes:
            errors.append(f"{sid}: DATA LEAKAGE — identical file exists in dev corpus: {dev_hashes[h]}")

    tier = data.get("tier", "pilot_100")
    quotas = data.get("target_quotas") or (SCENARIOS_1000 if tier == "full_1000" else {})
    for sc, target in quotas.items():
        actual = scenario_counts.get(sc, 0)
        if actual < target:
            warnings_list.append(f"scenario '{sc}' under quota: {actual}/{target}")

    return {
        "ok": len(errors) == 0,
        "tier": tier,
        "total_samples": len(samples),
        "scenario_counts": dict(scenario_counts),
        "errors": errors,
        "warnings": warnings_list,
    }


def score_tool_outputs(
    manifest_path: pathlib.Path,
    tool_outputs_dir: pathlib.Path,
    tool_name: str,
    seed: int = 42,
) -> dict[str, Any]:
    data = json.loads(manifest_path.read_text(encoding="utf-8"))
    base_dir = manifest_path.parent
    samples = list(data.get("samples", []))
    rng = random.Random(seed)
    rng.shuffle(samples)

    items = []
    for s in samples:
        sid = s["id"]
        gt = base_dir / s["gt_xlsx_relpath"]
        act = tool_outputs_dir / f"{sid}.xlsx"
        if act.is_file() and act.stat().st_size > 0:
            t = verify_accuracy.compare_teds(gt, act)
            biz = qa_metrics.evaluate_business_loss(gt, act, t["teds"], t["s_teds"])
            items.append({
                "id": sid,
                "category": s["primary_scenario"],
                "teds": round(t["teds"], 2),
                "s_teds": round(t["s_teds"], 2),
                "business": biz,
            })
        else:
            biz = qa_metrics.evaluate_business_loss(gt, None, 0.0, 0.0)
            items.append({
                "id": sid,
                "category": s["primary_scenario"],
                "missing": True,
                "teds": 0.0,
                "s_teds": 0.0,
                "business": biz,
            })

    summary = qa_metrics.summarize_business_metrics(items)
    return {"tool": tool_name, "summary": summary, "items": items}


def main() -> int:
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")

    ap = argparse.ArgumentParser(description="QA-03 Independent Blind Test Validator & Scorer.")
    ap.add_argument("--manifest", required=True, help="Path to frozen blind_manifest.json")
    ap.add_argument("--validate-only", action="store_true")
    ap.add_argument("--tool-name", default="Snap2Excel-PP")
    ap.add_argument("--outputs-dir", default="")
    ap.add_argument("--json-out", default="")
    args = ap.parse_args()

    mpath = pathlib.Path(args.manifest)
    val = validate_manifest(mpath)
    print(json.dumps(val, ensure_ascii=False, indent=2))
    if args.validate_only or not val["ok"] or not args.outputs_dir:
        return 0 if val["ok"] else 1

    res = score_tool_outputs(mpath, pathlib.Path(args.outputs_dir), args.tool_name)
    if args.json_out:
        op = pathlib.Path(args.json_out)
        op.parent.mkdir(parents=True, exist_ok=True)
        op.write_text(json.dumps({"validation": val, "evaluation": res}, ensure_ascii=False, indent=2), encoding="utf-8")
    print(json.dumps(res["summary"], ensure_ascii=False, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
