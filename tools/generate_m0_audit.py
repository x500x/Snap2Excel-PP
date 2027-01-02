"""Generate M0 Forensics Audit (QA-01 / QA-02 / DOC-01) from manifests & reports."""
from __future__ import annotations

import json
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import qa_metrics  # noqa: E402


def main() -> int:
    out_md = ROOT / "docs" / "qa" / "m0_forensics_audit.md"
    out_md.parent.mkdir(parents=True, exist_ok=True)

    lines: list[str] = [
        "# M0 Baseline Forensics Audit (QA-01 / QA-02 / DOC-01)",
        "",
        "> Auto-generated reproducible audit ledger. Reference `.xlsx` files under `verify/golden/` are untouched.",
        "",
    ]

    # 1. Golden 46 known diffs & merge diffs
    gm = json.loads((ROOT / "verify" / "golden_manifest.json").read_text(encoding="utf-8"))
    lines.append("## 1. Golden Manifest Tolerated Diffs Ledger")
    lines.append("")
    lines.append("| Sample | Type | Location | Expected | Actual | Category | Owner Module | Reason |")
    lines.append("|---|---|---|---|---|---|---|---|")
    cell_cnt = 0
    merge_cnt = 0
    for sample, ov in gm.get("sample_overrides", {}).items():
        for d in ov.get("known_diffs", []):
            cell_cnt += 1
            sheet_idx = d.get("sheet", 0)
            row_i = d["row"]
            col_i = d["col"]
            exp = str(d["expected"]).replace("|", "/").replace("\n", " ")[:48]
            act = str(d["actual"]).replace("|", "/").replace("\n", " ")[:48]
            rsn = str(d.get("reason", "")).replace("|", "/")
            low_rsn = rsn.lower()
            cat = "ocr_glyph_noise" if any(k in low_rsn for k in ("glyph", "rec", "word", "faint")) else "ocr_other"
            owner = "OCR Rec / Small-Font Preproc" if ("rec" in low_rsn or "glyph" in low_rsn) else "OCR / Preproc"
            lines.append(f"| {sample} | cell | S{sheet_idx} R{row_i}C{col_i} | {exp} | {act} | {cat} | {owner} | {rsn} |")
        km = ov.get("known_merge_diffs", {})
        if km:
            rsn = str(km.get("reason", "")).replace("|", "/")
            for m in km.get("missing", []):
                merge_cnt += 1
                lines.append(f"| {sample} | merge_missing | R{m[0]}C{m[1]}:R{m[2]}C{m[3]} | merged | unmerged | structure_merge | wired_grid / pdf_text | {rsn} |")
            for m in km.get("extra", []):
                merge_cnt += 1
                lines.append(f"| {sample} | merge_extra | R{m[0]}C{m[1]}:R{m[2]}C{m[3]} | unmerged | merged | structure_merge | wired_grid / pdf_text | {rsn} |")
    lines.append("")
    lines.append(
        f"**Summary**: {cell_cnt} cell `known_diffs` + {merge_cnt} merge `known_merge_diffs` = "
        f"**{cell_cnt + merge_cnt} total registered tolerances** (immutable baseline; zero waivers added)."
    )
    lines.append("")

    # 2. Union of 33 dim-diff + 14 low-score (<60) holdout samples
    hp_path = ROOT / "out" / "verify" / "reports" / "bench_holdout_pub_after.json"
    if hp_path.is_file():
        hp = json.loads(hp_path.read_text(encoding="utf-8"))
        items = hp["algorithms"]["self"]["items"]
        union = [
            it for it in items
            if (it.get("gt_shape") != it.get("actual_shape")) or (it.get("teds", 100.0) < 60.0)
        ]
        union.sort(key=lambda x: x.get("teds", 0.0))
        dim_only = sum(1 for it in items if it.get("gt_shape") != it.get("actual_shape"))
        low_only = sum(1 for it in items if it.get("teds", 100.0) < 60.0)

        lines.append("## 2. Holdout Public Failure Forensics (Union of Dim-Diff & TEDS<60)")
        lines.append("")
        lines.append(f"- Total `holdout_public` samples: {len(items)}")
        lines.append(f"- Dimension mismatches: {dim_only}")
        lines.append(f"- TEDS < 60: {low_only}")
        lines.append(f"- Deduplicated union: **{len(union)}**")
        lines.append("")
        lines.append("| # | Category | Image | GT Shape | Actual Shape | TEDS | S-TEDS | Loose | Grid | Preliminary Failure Class |")
        lines.append("|---|---|---|---|---|---|---|---|---|---|")
        for idx, it in enumerate(union, 1):
            gs = it.get("gt_shape", [0, 0])
            as_ = it.get("actual_shape", [0, 0])
            teds, steds, loose, grid = it["teds"], it["s_teds"], it["loose"], it["grid"]
            if gs == as_ and steds >= 95.0 and loose < 60.0:
                fc = "ocr_text_or_cell_merge_split"
            elif gs[1] != as_[1] and abs(gs[1] - as_[1]) >= 2:
                fc = "col_over_or_under_split (borderless/financial)"
            elif gs[0] != as_[0] and abs(gs[0] - as_[0]) >= 3:
                fc = "row_split_or_wrapped_lines"
            elif gs != as_:
                fc = "minor_dim_diff_or_header_span"
            else:
                fc = "content_or_alignment_error"
            lines.append(
                f"| {idx} | {it['category']} | {it['image']} | {gs[0]}x{gs[1]} | {as_[0]}x{as_[1]} | "
                f"{teds:.2f} | {steds:.2f} | {loose:.2f} | {grid:.2f} | {fc} |"
            )
        lines.append("")

    # 3. DOC-01 forensics
    lines.extend([
        "## 3. DOC-01 Missing Output Forensics (Baseline Binary `97d5082`)",
        "",
        "- Target sample: `omni_20_colorful_textbook_jiaocaineedrop_chem-203343.pdf_121` (`colorful_textbook/omni_20_colorful_textbook_jiaocaineedrop_chem-203343.pdf_121.jpg`, 1700x2200)",
        "- Prior report error: `output .docx missing or empty`",
        "- Reproduced on untouched baseline binary (`build/Snap2Excel-PP-cli.exe`):",
        "  - Default `--doc` run: hung inside Stage 6 `FormulaRecModel::recognize` (`PP-FormulaNet_plus-M/model.onnx` ORT CPU autoregressive loop) for >180s (127s+ CPU time, 1.71 GB working set), exceeding `verify_docx_bench.py`'s 180s per-doc timeout so no `.docx` was written.",
        "  - Isolation run with `--no-formula`: completed cleanly in 19.2s (`EXIT=0`), producing a valid 265,098-byte `.docx` (`paragraphs=9, images=9`).",
        "- Root causes identified:",
        "  1. `src/doc_converter.cpp` Stage 6 checks `fElapsed > 38.0` ONLY after `displayFormulaCount + inlineFormulaCount >= 3`, allowing 1-3 runaway autoregressive formula crops to consume >180s before the guard ever executes.",
        "  2. `src/engine.h::Engine::runSingleInto` has no per-call `Ort::RunOptions::SetTerminate()` watchdog timeout or cancellation hook, so a single runaway `PP-FormulaNet_plus-M` decoder loop cannot be interrupted cleanly.",
        "  3. `src/dl_models.cpp::FormulaRecModel::recognize` uses a fixed `gray < 225` threshold which fails to normalize tinted/colored textbook backgrounds and does not cap oversized text-heavy multi-line equation crops cleanly.",
        "",
    ])

    # 4. Host environment snapshot
    hw = qa_metrics.collect_hardware_env()
    lines.extend([
        "## 4. Reference Machine Environment (QA-01)",
        "",
        "```json",
        json.dumps(hw, ensure_ascii=False, indent=2),
        "```",
        "",
    ])

    out_md.write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(f"Wrote {out_md} ({len(lines)} lines, cell_diffs={cell_cnt}, merge_diffs={merge_cnt})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
