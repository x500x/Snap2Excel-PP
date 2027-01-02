# M0 Baseline Forensics Audit (QA-01 / QA-02 / DOC-01)

> Auto-generated reproducible audit ledger. Reference `.xlsx` files under `verify/golden/` are untouched.

## 1. Golden Manifest Tolerated Diffs Ledger

| Sample | Type | Location | Expected | Actual | Category | Owner Module | Reason |
|---|---|---|---|---|---|---|---|
| Clipboard_20261206_204203 | merge_missing | R1C1:R1C6 | merged | unmerged | structure_merge | wired_grid / pdf_text | Commit 39dbf8f pruned trailing empty phantom 6th column (spanning headers R1/R2 narrowed 1..6 -> 1..5; 0 cell text diffs). |
| Clipboard_20261206_204203 | merge_missing | R2C1:R2C6 | merged | unmerged | structure_merge | wired_grid / pdf_text | Commit 39dbf8f pruned trailing empty phantom 6th column (spanning headers R1/R2 narrowed 1..6 -> 1..5; 0 cell text diffs). |
| Clipboard_20261206_204203 | merge_extra | R1C1:R1C5 | unmerged | merged | structure_merge | wired_grid / pdf_text | Commit 39dbf8f pruned trailing empty phantom 6th column (spanning headers R1/R2 narrowed 1..6 -> 1..5; 0 cell text diffs). |
| Clipboard_20261206_204203 | merge_extra | R2C1:R2C5 | unmerged | merged | structure_merge | wired_grid / pdf_text | Commit 39dbf8f pruned trailing empty phantom 6th column (spanning headers R1/R2 narrowed 1..6 -> 1..5; 0 cell text diffs). |
| 四个一体化_考评表 | merge_missing | R1C2:R1C6 | merged | unmerged | structure_merge | wired_grid / pdf_text | Top title row span unified from split R1C2:C6 + R1C7:C13 into R1C2:C13; all 13 body/header merges and all cell values match. |
| 四个一体化_考评表 | merge_missing | R1C7:R1C13 | merged | unmerged | structure_merge | wired_grid / pdf_text | Top title row span unified from split R1C2:C6 + R1C7:C13 into R1C2:C13; all 13 body/header merges and all cell values match. |
| 四个一体化_考评表 | merge_extra | R1C2:R1C13 | unmerged | merged | structure_merge | wired_grid / pdf_text | Top title row span unified from split R1C2:C6 + R1C7:C13 into R1C2:C13; all 13 body/header merges and all cell values match. |
| bank_statement_complex_online_6m_encrypted | merge_missing | R52C1:R52C3 | merged | unmerged | structure_merge | wired_grid / pdf_text | Native PDF text-layer keeps row 52 summary label in A52 without synthetic A52:C52 merge; all 52x7 cell texts match. |
| 测试图 | cell | S0 R29C11 | 钦北区 | 饮北区 | ocr_glyph_noise | OCR Rec / Small-Font Preproc | Pre-existing ONNX PP-OCRv6_small_rec single-glyph difference vs Paddle 3.0 PIR baseline (since v1.3.3). |
| 测试图 | cell | S0 R38C6 | 邢坡县 | 邪坡县 | ocr_glyph_noise | OCR Rec / Small-Font Preproc | Pre-existing ONNX PP-OCRv6_small_rec single-glyph difference vs Paddle 3.0 PIR baseline (since v1.3.3). |
| 52pj_808_exhibition_booth_form | cell | S0 R2C4 | ㎡ | m | ocr_glyph_noise | OCR Rec / Small-Font Preproc | PP-OCRv6_small_rec reads squared-meter ligature '㎡' on low-res JPEG blue background as 'm'. |
| 52pj_835_kpi_wide_eval | cell | S0 R8C45 | 总排 名 | 总名排 | ocr_other | OCR / Preproc | Single-cell small-font OCR transposition/slash read on 45-column dense KPI screenshot. |
| 52pj_835_kpi_wide_eval | cell | S0 R16C42 | / | 7 | ocr_other | OCR / Preproc | Single-cell small-font OCR transposition/slash read on 45-column dense KPI screenshot. |
| 52pj_835_tax_form_a | cell | S0 R1C1 | 个人所得税自行纳税申报表（A表） 税款所属期 月：年 月 日至 年 月 日 纳税人姓名： 纳税人 | 个人所得税自行纳税申报表（Α表） 税款所属期 月：年 月 日至 年 月 日 纳税人姓名： 纳税人 | ocr_glyph_noise | OCR Rec / Small-Font Preproc | Word formatting marks ('↵') and spellcheck underlines adjacent to glyphs in source screenshot. |
| 52pj_835_tax_form_a | cell | S0 R4C5 | 免税收 入 | 免税收 λ | ocr_glyph_noise | OCR Rec / Small-Font Preproc | Word formatting marks ('↵') and spellcheck underlines adjacent to glyphs in source screenshot. |
| 52pj_835_tax_form_a | cell | S0 R4C9 | 失业保 险费 | 失业保 险费+ | ocr_glyph_noise | OCR Rec / Small-Font Preproc | Word formatting marks ('↵') and spellcheck underlines adjacent to glyphs in source screenshot. |
| 52pj_835_tax_form_a | cell | S0 R4C22 | 应补退 税额 | 应补退 税額 | ocr_glyph_noise | OCR Rec / Small-Font Preproc | Word formatting marks ('↵') and spellcheck underlines adjacent to glyphs in source screenshot. |
| 52pj_835_tax_form_a | cell | S0 R5C1 | 1 | 1t | ocr_glyph_noise | OCR Rec / Small-Font Preproc | Word formatting marks ('↵') and spellcheck underlines adjacent to glyphs in source screenshot. |
| 52pj_835_tax_form_a | cell | S0 R5C5 | 5 | S | ocr_glyph_noise | OCR Rec / Small-Font Preproc | Word formatting marks ('↵') and spellcheck underlines adjacent to glyphs in source screenshot. |
| 52pj_835_tax_form_a | cell | S0 R5C17 | 17 | 174 | ocr_glyph_noise | OCR Rec / Small-Font Preproc | Word formatting marks ('↵') and spellcheck underlines adjacent to glyphs in source screenshot. |
| 52pj_539_telecom_call_log | cell | S0 R6C4 | 1736735 | 173673 | ocr_glyph_noise | OCR / Preproc | Faint scan / user white-out masking artifact on wireless call-detail sheet. |
| 52pj_539_telecom_call_log | cell | S0 R7C3 | 至2025年08月31日 | 至2025年08月 | ocr_glyph_noise | OCR / Preproc | Faint scan / user white-out masking artifact on wireless call-detail sheet. |
| 52pj_539_telecom_call_log | cell | S0 R9C11 | 转换 |  | ocr_glyph_noise | OCR / Preproc | Faint scan / user white-out masking artifact on wireless call-detail sheet. |
| 52pj_539_telecom_call_log | cell | S0 R9C12 | 备注 | 转换i备注 | ocr_glyph_noise | OCR / Preproc | Faint scan / user white-out masking artifact on wireless call-detail sheet. |
| 52pj_539_telecom_call_log | cell | S0 R20C4 | 2025-08-02 21:09:04 | 2025-08-0221:09:04 | ocr_glyph_noise | OCR / Preproc | Faint scan / user white-out masking artifact on wireless call-detail sheet. |
| 52pj_539_telecom_call_log | cell | S0 R21C8 | 十 | 十十 | ocr_glyph_noise | OCR / Preproc | Faint scan / user white-out masking artifact on wireless call-detail sheet. |
| 52pj_539_telecom_call_log | cell | S0 R22C8 | 十 |  | ocr_glyph_noise | OCR / Preproc | Faint scan / user white-out masking artifact on wireless call-detail sheet. |
| 52pj_539_telecom_call_log | cell | S0 R27C8 | 十 | 十. | ocr_glyph_noise | OCR / Preproc | Faint scan / user white-out masking artifact on wireless call-detail sheet. |
| 52pj_836_assembly_plan_1206 | cell | S0 R4C3 | WPG41/F1 | VPG41/F1 | ocr_glyph_noise | OCR Rec / Small-Font Preproc | 11px bitmap SimSun bold glyph / yellow-fill contrast OCR difference in PP-OCRv6_small_rec. |
| 52pj_836_assembly_plan_1206 | cell | S0 R4C9 | / | 7 | ocr_glyph_noise | OCR Rec / Small-Font Preproc | 11px bitmap SimSun bold glyph / yellow-fill contrast OCR difference in PP-OCRv6_small_rec. |
| 52pj_836_assembly_plan_1206 | cell | S0 R4C12 | DH2.3D0073*0 1 | DH2.3D0073*0 | ocr_glyph_noise | OCR Rec / Small-Font Preproc | 11px bitmap SimSun bold glyph / yellow-fill contrast OCR difference in PP-OCRv6_small_rec. |
| 52pj_836_assembly_plan_1206 | cell | S0 R5C14 | P0050207101 1 | P0050207101 | ocr_glyph_noise | OCR Rec / Small-Font Preproc | 11px bitmap SimSun bold glyph / yellow-fill contrast OCR difference in PP-OCRv6_small_rec. |
| 52pj_836_assembly_plan_1206 | cell | S0 R7C4 | DH23NFMK0050A005 | DH23NFK0050A005 | ocr_glyph_noise | OCR Rec / Small-Font Preproc | 11px bitmap SimSun bold glyph / yellow-fill contrast OCR difference in PP-OCRv6_small_rec. |
| 52pj_836_assembly_plan_1206 | cell | S0 R7C6 | 非入级 CCS | 丰入级 CCS | ocr_glyph_noise | OCR Rec / Small-Font Preproc | 11px bitmap SimSun bold glyph / yellow-fill contrast OCR difference in PP-OCRv6_small_rec. |
| 52pj_836_assembly_plan_1206 | cell | S0 R7C10 | 孚创 | 享创 | ocr_glyph_noise | OCR Rec / Small-Font Preproc | 11px bitmap SimSun bold glyph / yellow-fill contrast OCR difference in PP-OCRv6_small_rec. |
| 52pj_836_assembly_plan_1206 | cell | S0 R7C18 | 南通潍柴 | 南通淮柴 | ocr_glyph_noise | OCR Rec / Small-Font Preproc | 11px bitmap SimSun bold glyph / yellow-fill contrast OCR difference in PP-OCRv6_small_rec. |
| 52pj_836_assembly_plan_1206 | cell | S0 R9C13 | 潍柴牌 | 维柴牌 | ocr_glyph_noise | OCR Rec / Small-Font Preproc | 11px bitmap SimSun bold glyph / yellow-fill contrast OCR difference in PP-OCRv6_small_rec. |
| 52pj_836_assembly_plan_1206 | cell | S0 R9C18 | 唐山潍柴 | 唐山淮柴 | ocr_glyph_noise | OCR Rec / Small-Font Preproc | 11px bitmap SimSun bold glyph / yellow-fill contrast OCR difference in PP-OCRv6_small_rec. |
| 52pj_836_assembly_plan_1206 | cell | S0 R11C13 | 潍柴牌 | 葉柴牌 | ocr_glyph_noise | OCR Rec / Small-Font Preproc | 11px bitmap SimSun bold glyph / yellow-fill contrast OCR difference in PP-OCRv6_small_rec. |
| 52pj_836_assembly_plan_1206 | cell | S0 R13C12 | DHP06D0514*0 1 | DHP06D0514*0 | ocr_glyph_noise | OCR Rec / Small-Font Preproc | 11px bitmap SimSun bold glyph / yellow-fill contrast OCR difference in PP-OCRv6_small_rec. |
| 52pj_836_assembly_plan_1206 | cell | S0 R14C12 | DHM21D0132- 113*01 | DH21D0132- 113*01 | ocr_glyph_noise | OCR Rec / Small-Font Preproc | 11px bitmap SimSun bold glyph / yellow-fill contrast OCR difference in PP-OCRv6_small_rec. |
| 52pj_836_assembly_plan_1206 | cell | S0 R15C3 | WPG165L9 | VPG165L9 | ocr_glyph_noise | OCR Rec / Small-Font Preproc | 11px bitmap SimSun bold glyph / yellow-fill contrast OCR difference in PP-OCRv6_small_rec. |
| 52pj_836_assembly_plan_1206 | cell | S0 R15C8 | / | I | ocr_glyph_noise | OCR Rec / Small-Font Preproc | 11px bitmap SimSun bold glyph / yellow-fill contrast OCR difference in PP-OCRv6_small_rec. |
| 52pj_836_assembly_plan_1206 | cell | S0 R16C9 | / | I | ocr_glyph_noise | OCR Rec / Small-Font Preproc | 11px bitmap SimSun bold glyph / yellow-fill contrast OCR difference in PP-OCRv6_small_rec. |
| 52pj_836_assembly_plan_1206 | cell | S0 R17C4 | DHP13FMK0300A190 | DHP13FK0300A190 | ocr_glyph_noise | OCR Rec / Small-Font Preproc | 11px bitmap SimSun bold glyph / yellow-fill contrast OCR difference in PP-OCRv6_small_rec. |
| 52pj_836_assembly_plan_1206 | merge_missing | R1C1:R1C18 | merged | unmerged | structure_merge | wired_grid / pdf_text | Top title banner R1 split at C11/C12 boundary; all 16x18 header and data cells align 1:1. |
| 52pj_836_assembly_plan_1206 | merge_extra | R1C1:R1C11 | unmerged | merged | structure_merge | wired_grid / pdf_text | Top title banner R1 split at C11/C12 boundary; all 16x18 header and data cells align 1:1. |
| 52pj_836_assembly_plan_1206 | merge_extra | R1C12:R1C18 | unmerged | merged | structure_merge | wired_grid / pdf_text | Top title banner R1 split at C11/C12 boundary; all 16x18 header and data cells align 1:1. |

**Summary**: 37 cell `known_diffs` + 11 merge `known_merge_diffs` = **48 total registered tolerances** (immutable baseline; zero waivers added).

## 2. Holdout Public Failure Forensics (Union of Dim-Diff & TEDS<60)

- Total `holdout_public` samples: 100
- Dimension mismatches: 33
- TEDS < 60: 14
- Deduplicated union: **36**

| # | Category | Image | GT Shape | Actual Shape | TEDS | S-TEDS | Loose | Grid | Preliminary Failure Class |
|---|---|---|---|---|---|---|---|---|---|
| 1 | pubtabnet_complex | pubtabnet_complex_08.png | 29x13 | 26x13 | 23.49 | 73.09 | 22.09 | 14.32 | row_split_or_wrapped_lines |
| 2 | fintabnet_complex | fintabnet_complex_10.png | 21x7 | 22x11 | 31.77 | 47.56 | 74.26 | 41.32 | col_over_or_under_split (borderless/financial) |
| 3 | fintabnet_complex | fintabnet_complex_11.png | 10x5 | 13x3 | 33.90 | 45.76 | 23.08 | 16.92 | col_over_or_under_split (borderless/financial) |
| 4 | fintabnet_simple | fintabnet_simple_19.png | 7x3 | 8x4 | 39.24 | 71.05 | 26.32 | 21.88 | minor_dim_diff_or_header_span |
| 5 | fintabnet_simple | fintabnet_simple_07.png | 3x4 | 5x5 | 50.54 | 51.61 | 83.33 | 36.00 | minor_dim_diff_or_header_span |
| 6 | fintabnet_simple | fintabnet_simple_25.png | 26x5 | 26x7 | 52.07 | 75.12 | 50.91 | 41.76 | col_over_or_under_split (borderless/financial) |
| 7 | fintabnet_simple | fintabnet_simple_17.png | 14x4 | 17x6 | 54.33 | 59.17 | 66.67 | 26.47 | col_over_or_under_split (borderless/financial) |
| 8 | pubtabnet_complex | pubtabnet_complex_20.png | 28x7 | 28x7 | 54.41 | 100.00 | 47.40 | 46.94 | ocr_text_or_cell_merge_split |
| 9 | pubtabnet_complex | pubtabnet_complex_16.png | 6x3 | 5x3 | 56.52 | 91.30 | 43.75 | 0.00 | minor_dim_diff_or_header_span |
| 10 | fintabnet_complex | fintabnet_complex_12.png | 27x3 | 27x3 | 56.64 | 96.33 | 31.88 | 38.27 | ocr_text_or_cell_merge_split |
| 11 | fintabnet_complex | fintabnet_complex_14.png | 19x6 | 19x8 | 57.72 | 77.11 | 58.33 | 38.82 | col_over_or_under_split (borderless/financial) |
| 12 | pubtabnet_complex | pubtabnet_complex_09.png | 30x8 | 30x8 | 57.85 | 100.00 | 46.58 | 43.75 | ocr_text_or_cell_merge_split |
| 13 | fintabnet_simple | fintabnet_simple_18.png | 7x5 | 9x6 | 58.10 | 67.19 | 67.86 | 50.00 | minor_dim_diff_or_header_span |
| 14 | fintabnet_simple | fintabnet_simple_03.png | 10x5 | 11x6 | 58.12 | 78.21 | 47.62 | 36.36 | minor_dim_diff_or_header_span |
| 15 | fintabnet_complex | fintabnet_complex_02.png | 25x6 | 23x7 | 60.77 | 81.62 | 57.28 | 35.43 | minor_dim_diff_or_header_span |
| 16 | fintabnet_complex | fintabnet_complex_09.png | 5x7 | 6x8 | 65.88 | 71.70 | 79.31 | 4.17 | minor_dim_diff_or_header_span |
| 17 | fintabnet_complex | fintabnet_complex_05.png | 16x6 | 16x9 | 65.94 | 68.39 | 78.05 | 31.25 | col_over_or_under_split (borderless/financial) |
| 18 | fintabnet_complex | fintabnet_complex_13.png | 13x6 | 13x8 | 68.19 | 75.00 | 76.81 | 26.92 | col_over_or_under_split (borderless/financial) |
| 19 | fintabnet_simple | fintabnet_simple_21.png | 7x6 | 9x6 | 70.00 | 78.12 | 78.05 | 20.37 | minor_dim_diff_or_header_span |
| 20 | fintabnet_complex | fintabnet_complex_06.png | 5x6 | 6x6 | 70.83 | 82.05 | 84.62 | 27.78 | minor_dim_diff_or_header_span |
| 21 | fintabnet_complex | fintabnet_complex_21.png | 13x5 | 14x6 | 71.14 | 79.79 | 92.45 | 17.86 | minor_dim_diff_or_header_span |
| 22 | fintabnet_simple | fintabnet_simple_11.png | 7x4 | 8x4 | 71.83 | 87.80 | 77.78 | 28.12 | minor_dim_diff_or_header_span |
| 23 | fintabnet_simple | fintabnet_simple_23.png | 19x3 | 23x3 | 73.23 | 82.80 | 80.49 | 28.99 | row_split_or_wrapped_lines |
| 24 | fintabnet_complex | fintabnet_complex_17.png | 26x5 | 25x5 | 74.69 | 96.69 | 57.55 | 33.85 | minor_dim_diff_or_header_span |
| 25 | fintabnet_complex | fintabnet_complex_08.png | 15x7 | 17x7 | 78.14 | 83.94 | 83.54 | 10.92 | minor_dim_diff_or_header_span |
| 26 | fintabnet_complex | fintabnet_complex_15.png | 5x5 | 5x6 | 79.89 | 84.85 | 54.55 | 43.33 | minor_dim_diff_or_header_span |
| 27 | pubtabnet_simple | pubtabnet_simple_14.png | 24x7 | 29x7 | 80.18 | 82.83 | 78.29 | 21.67 | row_split_or_wrapped_lines |
| 28 | fintabnet_complex | fintabnet_complex_24.png | 4x4 | 4x5 | 81.82 | 81.82 | 100.00 | 95.00 | minor_dim_diff_or_header_span |
| 29 | fintabnet_simple | fintabnet_simple_08.png | 5x3 | 6x3 | 82.08 | 84.00 | 91.67 | 16.67 | minor_dim_diff_or_header_span |
| 30 | fintabnet_complex | fintabnet_complex_16.png | 21x4 | 20x4 | 82.16 | 95.10 | 68.85 | 10.71 | minor_dim_diff_or_header_span |
| 31 | pubtabnet_complex | pubtabnet_complex_12.png | 12x7 | 13x7 | 83.26 | 86.67 | 92.41 | 89.01 | minor_dim_diff_or_header_span |
| 32 | fintabnet_complex | fintabnet_complex_22.png | 7x5 | 8x5 | 87.23 | 87.23 | 100.00 | 80.00 | minor_dim_diff_or_header_span |
| 33 | fintabnet_complex | fintabnet_complex_23.png | 10x7 | 11x7 | 88.31 | 92.77 | 78.12 | 68.83 | minor_dim_diff_or_header_span |
| 34 | pubtabnet_simple | pubtabnet_simple_09.png | 32x13 | 32x12 | 88.93 | 92.87 | 79.79 | 51.92 | minor_dim_diff_or_header_span |
| 35 | fintabnet_complex | fintabnet_complex_18.png | 12x3 | 13x3 | 90.06 | 92.31 | 78.12 | 7.69 | minor_dim_diff_or_header_span |
| 36 | fintabnet_simple | fintabnet_simple_09.png | 17x6 | 18x6 | 93.86 | 94.49 | 93.90 | 37.04 | minor_dim_diff_or_header_span |

## 3. DOC-01 Missing Output Forensics (Baseline Binary `97d5082`)

- Target sample: `omni_20_colorful_textbook_jiaocaineedrop_chem-203343.pdf_121` (`colorful_textbook/omni_20_colorful_textbook_jiaocaineedrop_chem-203343.pdf_121.jpg`, 1700x2200)
- Prior report error: `output .docx missing or empty`
- Reproduced on untouched baseline binary (`build/Snap2Excel-PP-cli.exe`):
  - Default `--doc` run: hung inside Stage 6 `FormulaRecModel::recognize` (`PP-FormulaNet_plus-M/model.onnx` ORT CPU autoregressive loop) for >180s (127s+ CPU time, 1.71 GB working set), exceeding `verify_docx_bench.py`'s 180s per-doc timeout so no `.docx` was written.
  - Isolation run with `--no-formula`: completed cleanly in 19.2s (`EXIT=0`), producing a valid 265,098-byte `.docx` (`paragraphs=9, images=9`).
- Root causes identified:
  1. `src/doc_converter.cpp` Stage 6 checks `fElapsed > 38.0` ONLY after `displayFormulaCount + inlineFormulaCount >= 3`, allowing 1-3 runaway autoregressive formula crops to consume >180s before the guard ever executes.
  2. `src/engine.h::Engine::runSingleInto` has no per-call `Ort::RunOptions::SetTerminate()` watchdog timeout or cancellation hook, so a single runaway `PP-FormulaNet_plus-M` decoder loop cannot be interrupted cleanly.
  3. `src/dl_models.cpp::FormulaRecModel::recognize` uses a fixed `gray < 225` threshold which fails to normalize tinted/colored textbook backgrounds and does not cap oversized text-heavy multi-line equation crops cleanly.

## 4. Reference Machine Environment (QA-01)

```json
{
  "os": "Windows-11-10.0.26100-SP0",
  "os_version": "10.0.26100",
  "machine": "AMD64",
  "python": "3.13.5",
  "cpu_count_logical": 8,
  "windows_hw": {
    "gpu": [
      {
        "Name": "GameViewer Virtual Display Adapter",
        "DriverVersion": "15.6.5.199",
        "AdapterRAM": null
      },
      {
        "Name": "MuMu Virtual Display Adapter",
        "DriverVersion": "20.36.41.498",
        "AdapterRAM": null
      },
      {
        "Name": "Intel(R) Iris(R) Xe Graphics",
        "DriverVersion": "30.0.100.9955",
        "AdapterRAM": 1073741824
      }
    ],
    "cpu": {
      "Name": "11th Gen Intel(R) Core(TM) i5-1155G7 @ 2.50GHz",
      "NumberOfCores": 4,
      "NumberOfLogicalProcessors": 8
    },
    "os": {
      "Caption": "Microsoft Windows 11 专业工作站版",
      "Version": "10.0.26100",
      "BuildNumber": "26100",
      "FreePhysicalMemory": 3422464,
      "TotalVisibleMemorySize": 16555320
    }
  }
}
```

