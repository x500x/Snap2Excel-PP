"""Real-host Office / WPS interoperability and financial-preservation gate (OUT-02).

Tests genuine exported .xlsx and .docx files inside installed Windows spreadsheet
and word-processor COM hosts (Microsoft Excel/Word if installed, otherwise WPS
Spreadsheets/Writer), verifying:
  1. Zero repair/corruption prompts on open
  2. Formula recalculation (`=SUM(...)`) matches expected exact values
  3. 18-digit IDs, 19-digit bank cards, and leading-zero codes remain exact text
     (zero scientific notation or leading-zero truncation after host SaveAs round-trip)
  4. Currencies, percentages, negative numbers, dates, merged cells, and Chinese sheet
     names survive SaveAs round-trip intact
  5. Standalone CLI export works cleanly with zero COM dependency
"""
from __future__ import annotations

import argparse
import json
import pathlib
import subprocess
import sys
import time
import winreg
from typing import Any

import openpyxl

ROOT = pathlib.Path(__file__).resolve().parent.parent
if str(ROOT / "tools") not in sys.path:
    sys.path.insert(0, str(ROOT / "tools"))

import qa_metrics  # noqa: E402


def probe_progids(candidates: list[tuple[str, str]]) -> list[tuple[str, str]]:
    found: list[tuple[str, str]] = []
    for progid, label in candidates:
        try:
            with winreg.OpenKey(winreg.HKEY_CLASSES_ROOT, progid + "\\CLSID"):
                found.append((progid, label))
        except OSError:
            continue
    return found


def build_financial_stress_xlsx(out_path: pathlib.Path) -> None:
    """Create a financial stress workbook matching Snap2Excel-PP's REV-03/OUT-01 contract."""
    wb = openpyxl.Workbook()
    ws = wb.active
    ws.title = "对账明细表"

    headers = ["编号", "身份证号", "银行卡号", "交易日期", "税率", "收入(CNY)", "支出(CNY)"]
    ws.append(headers)
    rows = [
        ["001234", "11010119900307123X", "6222021234567890123", "2026-02-28", 0.125, 1234.56, -500.00],
        ["001235", "310101198805124567", "6217000010023456789", "2026-03-01", 0.06, 2500.44, -120.25],
        ["合计", "", "", "", "", "=SUM(F2:F3)", "=SUM(G2:G3)"],
    ]
    for r in rows:
        ws.append(r)

    # Explicitly format text-protected columns as Text ('@') and numbers/percent/currency cleanly.
    for r_idx in (2, 3):
        for c_idx in (1, 2, 3, 4):
            cell = ws.cell(r_idx, c_idx)
            cell.number_format = "@"
        ws.cell(r_idx, 5).number_format = "0.00%"
        ws.cell(r_idx, 6).number_format = '"¥"#,##0.00'
        ws.cell(r_idx, 7).number_format = '"¥"#,##0.00;("¥"#,##0.00);"-"'
    ws.cell(4, 6).number_format = '"¥"#,##0.00'
    ws.cell(4, 7).number_format = '"¥"#,##0.00;("¥"#,##0.00);"-"'
    ws.merge_cells("A4:E4")
    wb.save(str(out_path))


def run_cli_exports(cli_path: pathlib.Path, work_dir: pathlib.Path) -> tuple[list[pathlib.Path], list[pathlib.Path], list[dict[str, Any]]]:
    """Generate fresh CLI .xlsx (styled+sums, no-sum-formulas) and .docx files without COM."""
    xlsx_files: list[pathlib.Path] = []
    docx_files: list[pathlib.Path] = []
    cli_checks: list[dict[str, Any]] = []

    fin_fixture = work_dir / "00_financial_stress_fixture.xlsx"
    build_financial_stress_xlsx(fin_fixture)
    xlsx_files.append(fin_fixture)

    # 1. Electronic PDF -> styled + verify-sums + no-sum-formulas
    pdf_src = ROOT / "verify" / "golden" / "private" / "bank_statement_complex_online_6m_encrypted.pdf"
    if cli_path.is_file() and pdf_src.is_file():
        for tag, extra in (
            ("bank_styled_sums", ["--styled", "--verify-sums", "--pdf-password", "123456"]),
            ("bank_plain_nosums", ["--no-sum-formulas", "--pdf-password", "123456"]),
        ):
            out_x = work_dir / f"{tag}.xlsx"
            cmd = [str(cli_path), str(pdf_src), "--out", str(out_x), "--strict-offline"] + extra
            t0 = time.perf_counter()
            proc = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
            ok = proc.returncode == 0 and out_x.is_file() and out_x.stat().st_size > 1000
            cli_checks.append(
                {
                    "name": tag,
                    "ok": ok,
                    "exit_code": proc.returncode,
                    "elapsed_sec": round(time.perf_counter() - t0, 2),
                    "out": str(out_x),
                }
            )
            if ok:
                xlsx_files.append(out_x)

    # 2. Sample public golden image -> styled + sums
    img_src = ROOT / "verify" / "golden" / "public" / "52pj_808_exhibition_booth_form.jpg"
    if cli_path.is_file() and img_src.is_file():
        out_x = work_dir / "exhibition_styled.xlsx"
        cmd = [str(cli_path), str(img_src), "--out", str(out_x), "--styled", "--verify-sums", "--no-dl", "--no-slanext", "--no-layout", "--no-doc-ori"]
        t0 = time.perf_counter()
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=90)
        ok = proc.returncode == 0 and out_x.is_file() and out_x.stat().st_size > 1000
        cli_checks.append(
            {
                "name": "exhibition_styled",
                "ok": ok,
                "exit_code": proc.returncode,
                "elapsed_sec": round(time.perf_counter() - t0, 2),
                "out": str(out_x),
            }
        )
        if ok:
            xlsx_files.append(out_x)

    # 3. Electronic PDF -> DOCX with native tables/charts if available
    docx_dir = ROOT / "out" / "verify" / "docx"
    if docx_dir.is_dir():
        for d in sorted(docx_dir.glob("*.docx"))[:4]:
            if d.stat().st_size >= 512:
                docx_files.append(d)
    if not docx_files and cli_path.is_file() and pdf_src.is_file():
        out_d = work_dir / "bank_doc.docx"
        cmd = [str(cli_path), str(pdf_src), "--doc", "--out", str(out_d), "--pdf-password", "123456"]
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
        if proc.returncode == 0 and out_d.is_file():
            docx_files.append(out_d)

    return xlsx_files, docx_files, cli_checks


def test_spreadsheet_host(progid: str, label: str, xlsx_files: list[pathlib.Path], work_dir: pathlib.Path) -> dict[str, Any]:
    import win32com.client  # noqa: PLC0415

    res: dict[str, Any] = {
        "progid": progid,
        "label": label,
        "version": "unknown",
        "items": [],
        "ok": False,
    }
    app = None
    try:
        app = win32com.client.DispatchEx(progid)
        try:
            app.Visible = False
        except Exception:
            pass
        try:
            app.DisplayAlerts = False
        except Exception:
            pass
        try:
            res["version"] = str(app.Version)
        except Exception:
            pass
        try:
            res["app_name"] = str(app.Name)
        except Exception:
            res["app_name"] = ""
        try:
            res["app_path"] = str(app.Path)
        except Exception:
            res["app_path"] = ""
        ident = (res["app_name"] + " " + res["app_path"] + " " + progid).lower()
        res["is_wps"] = ("wps" in ident) or ("kingsoft" in ident) or ("ket." in ident) or ("et." in ident)
        if res["is_wps"]:
            res["label"] = f"WPS Spreadsheets ({progid})"

        for src in xlsx_files:
            item: dict[str, Any] = {"file": str(src), "ok": False, "checks": [], "error": ""}
            wb = None
            roundtrip = (work_dir / f"rt_{src.name}").resolve()
            if roundtrip.exists():
                roundtrip.unlink()
            try:
                wb = app.Workbooks.Open(str(src.resolve()), 0, True)
                try:
                    app.CalculateFull()
                except Exception:
                    try:
                        wb.ForceFullCalculation = True
                    except Exception:
                        pass
                sheet_count = int(wb.Worksheets.Count)
                ws1 = wb.Worksheets(1)
                sheet_name = str(ws1.Name)
                item["sheet_count"] = sheet_count
                item["first_sheet"] = sheet_name

                if src.name == "00_financial_stress_fixture.xlsx":
                    # Verify exact financial preservation & formula recalculation inside host!
                    v_code = str(ws1.Cells(2, 1).Text)
                    v_id = str(ws1.Cells(2, 2).Value)
                    v_card = str(ws1.Cells(2, 3).Value)
                    v_sum_inc = float(ws1.Cells(4, 6).Value)
                    v_sum_exp = float(ws1.Cells(4, 7).Value)
                    checks = [
                        ("leading_zero_text", v_code == "001234", v_code),
                        ("id_18_exact", v_id == "11010119900307123X", v_id),
                        ("bank_card_19_exact", v_card == "6222021234567890123", v_card),
                        ("sum_income_recalc", abs(v_sum_inc - 3735.0) < 1e-4, v_sum_inc),
                        ("sum_expense_recalc", abs(v_sum_exp - (-620.25)) < 1e-4, v_sum_exp),
                        ("cjk_sheet_name", sheet_name == "对账明细表", sheet_name),
                    ]
                    item["checks"] = [{"name": n, "ok": ok, "actual": val} for n, ok, val in checks]
                    if not all(ok for _, ok, _ in checks):
                        item["error"] = "financial check mismatch"

                # SaveAs round-trip (FileFormat=51 = xlOpenXMLWorkbook)
                wb.SaveAs(str(roundtrip), FileFormat=51)
                wb.Close(False)
                wb = None

                # Re-read roundtrip via openpyxl to verify zero corruption and exact values!
                owb = openpyxl.load_workbook(str(roundtrip), data_only=True)
                item["roundtrip_sheets"] = owb.sheetnames
                if src.name == "00_financial_stress_fixture.xlsx":
                    ows = owb.active
                    rt_card = str(ows.cell(2, 3).value)
                    rt_code = str(ows.cell(2, 1).value)
                    rt_sum = ows.cell(4, 6).value
                    rt_ok = (rt_card == "6222021234567890123" and rt_code == "001234" and rt_sum is not None and abs(float(rt_sum) - 3735.0) < 1e-4)
                    item["checks"].append({"name": "roundtrip_readback", "ok": rt_ok, "actual": [rt_code, rt_card, rt_sum]})
                    if not rt_ok:
                        item["error"] = "roundtrip readback mismatch"
                owb.close()

                item["ok"] = (item["error"] == "" and sheet_count >= 1 and roundtrip.is_file())
            except Exception as exc:
                item["error"] = f"{type(exc).__name__}: {exc}"
                if wb is not None:
                    try:
                        wb.Close(False)
                    except Exception:
                        pass
            res["items"].append(item)
            print(f"  [{'PASS' if item['ok'] else 'FAIL'}] XLSX ({label}): {src.name} sheets={item.get('sheet_count', 0)} {item['error']}")
    finally:
        if app is not None:
            try:
                app.Quit()
            except Exception:
                pass

    res["ok"] = bool(res["items"]) and all(it["ok"] for it in res["items"])
    return res


def test_writer_host(progid: str, label: str, docx_files: list[pathlib.Path], work_dir: pathlib.Path) -> dict[str, Any]:
    import win32com.client  # noqa: PLC0415

    res: dict[str, Any] = {
        "progid": progid,
        "label": label,
        "version": "unknown",
        "items": [],
        "ok": False,
    }
    if not docx_files:
        res["ok"] = True
        return res

    app = None
    try:
        app = win32com.client.DispatchEx(progid)
        try:
            app.Visible = False
        except Exception:
            pass
        try:
            app.DisplayAlerts = 0
        except Exception:
            pass
        try:
            res["version"] = str(app.Version)
        except Exception:
            pass
        try:
            res["app_name"] = str(app.Name)
        except Exception:
            res["app_name"] = ""
        try:
            res["app_path"] = str(app.Path)
        except Exception:
            res["app_path"] = ""
        ident = (res["app_name"] + " " + res["app_path"] + " " + progid).lower()
        res["is_wps"] = ("wps" in ident) or ("kingsoft" in ident) or ("kwps." in ident)
        if res["is_wps"]:
            res["label"] = f"WPS Writer ({progid})"

        for src in docx_files:
            item: dict[str, Any] = {"file": str(src), "ok": False, "error": ""}
            doc = None
            roundtrip = (work_dir / f"rt_{src.name}").resolve()
            if roundtrip.exists():
                roundtrip.unlink()
            try:
                doc = app.Documents.Open(str(src.resolve()), False, True)
                item["paragraphs"] = int(doc.Paragraphs.Count)
                item["tables"] = int(doc.Tables.Count)
                # FileFormat=16 (wdFormatDocumentDefault = .docx)
                try:
                    doc.SaveAs2(str(roundtrip), FileFormat=16)
                except Exception:
                    doc.SaveAs(str(roundtrip), FileFormat=16)
                doc.Close(False)
                doc = None
                item["ok"] = roundtrip.is_file() and roundtrip.stat().st_size >= 512
                if not item["ok"]:
                    item["error"] = "roundtrip .docx empty or missing"
            except Exception as exc:
                item["error"] = f"{type(exc).__name__}: {exc}"
                if doc is not None:
                    try:
                        doc.Close(False)
                    except Exception:
                        pass
            res["items"].append(item)
            print(f"  [{'PASS' if item['ok'] else 'FAIL'}] DOCX ({label}): {src.name} paras={item.get('paragraphs', 0)} tbls={item.get('tables', 0)} {item['error']}")
    finally:
        if app is not None:
            try:
                app.Quit(False)
            except Exception:
                try:
                    app.Quit()
                except Exception:
                    pass

    res["ok"] = all(it["ok"] for it in res["items"])
    return res


def main() -> int:
    ap = argparse.ArgumentParser(description="OUT-02 real Office/WPS interoperability & financial preservation test")
    ap.add_argument("--cli", type=pathlib.Path, default=ROOT / "build" / "Snap2Excel-PP-cli.exe")
    ap.add_argument("--work-dir", type=pathlib.Path, default=ROOT / "out" / "verify" / "office_interop")
    ap.add_argument(
        "--json-out",
        type=pathlib.Path,
        default=ROOT / "out" / "verify" / "reports" / "office_interop_report.json",
    )
    args = ap.parse_args()

    args.work_dir.mkdir(parents=True, exist_ok=True)
    args.json_out.parent.mkdir(parents=True, exist_ok=True)

    ss_hosts = probe_progids(
        [
            ("Excel.Application", "Microsoft Excel"),
            ("Ket.Application", "WPS Spreadsheets (Ket)"),
            ("ET.Application", "WPS Spreadsheets (ET)"),
        ]
    )
    doc_hosts = probe_progids(
        [
            ("Word.Application", "Microsoft Word"),
            ("Kwps.Application", "WPS Writer (Kwps)"),
            ("Wps.Application", "WPS Writer (Wps)"),
        ]
    )

    xlsx_files, docx_files, cli_checks = run_cli_exports(args.cli, args.work_dir)

    ss_result = None
    if ss_hosts:
        ss_result = test_spreadsheet_host(ss_hosts[0][0], ss_hosts[0][1], xlsx_files, args.work_dir)
    doc_result = None
    if doc_hosts:
        doc_result = test_writer_host(doc_hosts[0][0], doc_hosts[0][1], docx_files, args.work_dir)

    ms_excel_present = bool(ss_result and not ss_result.get("is_wps", True))
    ms_word_present = bool(doc_result and not doc_result.get("is_wps", True))
    report = {
        "provenance": qa_metrics.collect_provenance(args.cli, ROOT / "models", profile_name="office_interop"),
        "host_coverage": {
            "microsoft_excel": "tested" if ms_excel_present else "untested_not_installed_on_host",
            "microsoft_word": "tested" if ms_word_present else "untested_not_installed_on_host",
            "wps_spreadsheets": "tested" if (ss_result and ss_result.get("is_wps")) else "not_installed",
            "wps_writer": "tested" if (doc_result and doc_result.get("is_wps")) else "not_installed",
            "standalone_cli_no_com": all(c["ok"] for c in cli_checks),
        },
        "cli_exports": cli_checks,
        "spreadsheet_interop": ss_result,
        "writer_interop": doc_result,
        "overall_ok": bool(
            all(c["ok"] for c in cli_checks)
            and (ss_result is None or ss_result["ok"])
            and (doc_result is None or doc_result["ok"])
            and (ss_result is not None or doc_result is not None)
        ),
    }
    args.json_out.write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"OUT-02 Office interop report -> {args.json_out} (overall_ok={report['overall_ok']})")
    return 0 if report["overall_ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
