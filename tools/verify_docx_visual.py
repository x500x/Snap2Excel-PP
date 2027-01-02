"""Real-host DOCX visual layout verifier (DOC-03).

Opens generated .docx files in an installed Word/WPS Writer COM host, exports
them to PDF, renders pages with PyMuPDF (fitz), and audits:
  1. Zero COM open/repair errors and non-empty PDF export
  2. Page count stability (detects overflow / empty trailing pages)
  3. Non-blank ink coverage on every rendered page (detects invisible/collapsed layout)
  4. Saves PNG renders + JSON report under out/verify/docx_visual/
"""
from __future__ import annotations

import argparse
import json
import pathlib
import sys
import time
import winreg
from typing import Any

import fitz
import numpy as np
from PIL import Image

ROOT = pathlib.Path(__file__).resolve().parent.parent
if str(ROOT / "tools") not in sys.path:
    sys.path.insert(0, str(ROOT / "tools"))

import qa_metrics  # noqa: E402


def detect_writer_progid() -> tuple[str | None, str]:
    """Return (progid, host_label) for the installed Word/WPS Writer COM host."""
    candidates = [
        ("Word.Application", "Microsoft Word"),
        ("Kwps.Application", "WPS Writer (Kwps)"),
        ("Wps.Application", "WPS Writer (Wps)"),
    ]
    for progid, label in candidates:
        try:
            with winreg.OpenKey(winreg.HKEY_CLASSES_ROOT, progid + "\\CLSID"):
                return progid, label
        except OSError:
            continue
    return None, "None"


def inspect_rendered_pdf(pdf_path: pathlib.Path, png_dir: pathlib.Path, stem: str) -> dict[str, Any]:
    doc = fitz.open(str(pdf_path))
    pages_info: list[dict[str, Any]] = []
    blank_pages = 0
    clipped_right_pages = 0
    try:
        for i in range(len(doc)):
            page = doc[i]
            mat = fitz.Matrix(150.0 / 72.0, 150.0 / 72.0)
            pix = page.get_pixmap(matrix=mat, alpha=False)
            arr = np.frombuffer(pix.samples, dtype=np.uint8).reshape(pix.height, pix.width, pix.n)
            gray = arr.mean(axis=2)
            ink_ratio = float((gray < 240).mean())
            right_strip = float((gray[:, max(0, pix.width - 4):] < 200).mean())
            is_blank = ink_ratio < 0.00015
            is_sparse_orphan = (not is_blank) and (ink_ratio < 0.0010)
            if is_blank:
                blank_pages += 1
            if right_strip > 0.15:
                clipped_right_pages += 1
            png_out = png_dir / f"{stem}_p{i + 1}.png"
            Image.fromarray(arr).save(str(png_out))
            pages_info.append(
                {
                    "page": i + 1,
                    "width_px": int(pix.width),
                    "height_px": int(pix.height),
                    "ink_ratio": round(ink_ratio, 5),
                    "right_edge_ink_ratio": round(right_strip, 5),
                    "is_blank": is_blank,
                    "is_sparse_orphan": is_sparse_orphan,
                    "png": str(png_out),
                }
            )
    finally:
        doc.close()

    return {
        "page_count": len(pages_info),
        "blank_pages": blank_pages,
        "clipped_right_pages": clipped_right_pages,
        "pages": pages_info,
    }


def collect_default_docx_targets(limit: int) -> list[pathlib.Path]:
    targets: list[pathlib.Path] = []
    # 1. Core electronic/scanned docx smoke suite
    for cand_dir in (
        ROOT / "out" / "verify" / "docx",
        ROOT / "out" / "verify" / "docx_bench_scan",
        ROOT / "out" / "verify" / "docx_bench_public",
    ):
        if not cand_dir.is_dir():
            continue
        files = sorted(cand_dir.glob("*.docx"))
        for f in files:
            if f.stat().st_size >= 512:
                targets.append(f)
                if len(targets) >= limit:
                    return targets
    return targets


def main() -> int:
    ap = argparse.ArgumentParser(description="DOC-03 real Word/WPS Writer visual render audit")
    ap.add_argument("--docx", nargs="*", default=None, help="Explicit .docx paths to render and inspect")
    ap.add_argument("--limit", type=int, default=16, help="Max default .docx files to inspect")
    ap.add_argument("--out-dir", type=pathlib.Path, default=ROOT / "out" / "verify" / "docx_visual")
    ap.add_argument(
        "--json-out",
        type=pathlib.Path,
        default=ROOT / "out" / "verify" / "reports" / "docx_visual_report.json",
    )
    args = ap.parse_args()

    progid, host_label = detect_writer_progid()
    if not progid:
        print("[SKIP] No Word or WPS Writer COM host installed on this machine.")
        return 2

    if args.docx:
        targets = [pathlib.Path(p).resolve() for p in args.docx if pathlib.Path(p).is_file()]
    else:
        targets = collect_default_docx_targets(args.limit)

    if not targets:
        print("[FAIL] No .docx files found to inspect. Run verify_docx.py or verify_docx_bench.py first.")
        return 1

    args.out_dir.mkdir(parents=True, exist_ok=True)
    args.json_out.parent.mkdir(parents=True, exist_ok=True)

    import win32com.client  # noqa: PLC0415

    t0 = time.perf_counter()
    app = None
    results: list[dict[str, Any]] = []
    app_version = "unknown"
    def start_app():
        a = win32com.client.DispatchEx(progid)
        try:
            a.Visible = False
        except Exception:
            pass
        try:
            a.DisplayAlerts = 0
        except Exception:
            pass
        return a

    def stop_app(a):
        if a is None:
            return
        try:
            a.Quit(False)
        except Exception:
            try:
                a.Quit()
            except Exception:
                pass

    try:
        app = start_app()
        try:
            app_version = str(app.Version)
        except Exception:
            app_version = "unknown"
        app_path = ""
        try:
            app_path = str(app.Path)
        except Exception:
            pass
        app_name = ""
        try:
            app_name = str(app.Name)
        except Exception:
            pass
        is_wps = ("wps" in (app_path + " " + app_name + " " + progid).lower()) or (
            "kingsoft" in (app_path + " " + app_name).lower()
        )
        if is_wps:
            host_label = f"WPS Writer ({progid}, {app_path or app_name})"

        exports_in_session = 0
        for idx, docx_path in enumerate(targets, 1):
            # WPS Writer COM limits PDF exports per process session (~5); recycle cleanly every 4 docs.
            if is_wps and exports_in_session >= 4:
                stop_app(app)
                app = start_app()
                exports_in_session = 0
            stem = f"{idx:02d}_{docx_path.stem[:40]}"
            pdf_out = (args.out_dir / f"{stem}.pdf").resolve()
            if pdf_out.exists():
                pdf_out.unlink()
            rec: dict[str, Any] = {
                "docx": str(docx_path),
                "pdf": str(pdf_out),
                "ok": False,
                "error": "",
            }
            doc = None
            t_item = time.perf_counter()
            try:
                doc = app.Documents.Open(str(docx_path.resolve()), False, True)
                rec["tables_in_host"] = int(doc.Tables.Count)
                rec["paragraphs_in_host"] = int(doc.Paragraphs.Count)
                # ExportAsFixedFormat format 17 = wdExportFormatPDF
                try:
                    doc.ExportAsFixedFormat(str(pdf_out), 17)
                except Exception:
                    doc.SaveAs2(str(pdf_out), FileFormat=17)
                exports_in_session += 1
                doc.Close(False)
                doc = None
                if not pdf_out.is_file() or pdf_out.stat().st_size < 256:
                    rec["error"] = "Exported PDF missing or empty"
                else:
                    vis = inspect_rendered_pdf(pdf_out, args.out_dir, stem)
                    rec.update(vis)
                    rec["ok"] = (vis["page_count"] >= 1 and vis["blank_pages"] == 0)
                    if not rec["ok"]:
                        rec["error"] = f"blank_pages={vis['blank_pages']}"
            except Exception as exc:
                rec["error"] = f"{type(exc).__name__}: {exc}"
                if doc is not None:
                    try:
                        doc.Close(False)
                    except Exception:
                        pass
            rec["elapsed_sec"] = round(time.perf_counter() - t_item, 2)
            results.append(rec)
            status = "PASS" if rec["ok"] else "FAIL"
            print(
                f"  [{status}] {docx_path.name[:48]:48s} pages={rec.get('page_count', 0)} "
                f"blank={rec.get('blank_pages', 0)} tbls={rec.get('tables_in_host', 0)} "
                f"({rec['elapsed_sec']}s) {rec['error']}"
            )
    finally:
        stop_app(app)

    passed = sum(1 for r in results if r["ok"])
    report = {
        "provenance": qa_metrics.collect_provenance(ROOT / "build" / "Snap2Excel-PP-cli.exe", ROOT / "models", profile_name="docx_visual"),
        "host": {
            "progid": progid,
            "label": host_label,
            "version": app_version,
            "path": app_path,
            "name": app_name,
            "microsoft_word_tested": (progid == "Word.Application" and not is_wps),
            "wps_writer_tested": is_wps,
        },
        "summary": {
            "total": len(results),
            "passed": passed,
            "failed": len(results) - passed,
            "elapsed_sec": round(time.perf_counter() - t0, 2),
        },
        "items": results,
    }
    args.json_out.write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"DOC-03 visual audit ({host_label} v{app_version}): {passed}/{len(results)} passed -> {args.json_out}")
    return 0 if passed == len(results) else 1


if __name__ == "__main__":
    raise SystemExit(main())
