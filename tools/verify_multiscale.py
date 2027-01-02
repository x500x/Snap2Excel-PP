#!/usr/bin/env python3
"""Multi-scale metamorphic stress test for Snap2Excel-PP (`self` engine).

Takes clean ground-truth PNG+XLSX pairs, generates scaled copies (0.75x, 0.85x,
1.0x, 1.25x, 1.5x), evaluates them via tools/verify_accuracy.py, and reports
threshold cliffs where accuracy drops sharply across scales.
"""

from __future__ import annotations

import argparse
import json
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Dict, List, Tuple

from PIL import Image

DEFAULT_SCALES = [0.75, 0.85, 1.0, 1.25, 1.5]

DEFAULT_SEEDS = [
    # Golden public/private clean tables
    "verify/golden/public/Clipboard_20261206_150103.png",
    "verify/golden/public/Clipboard_20261206_204203.png",
    "verify/golden/public/测试图.png",
    "verify/golden/private/issue7_colored_header_table.png",
    "verify/golden/private/issue7_dotted_grid_merged.png",
    # Representative edge-suite tables
    "out/edge_suite/01_宽表分辨率悬崖/wide_cliff_03_w1570_c18.png",
    "out/edge_suite/02_强高亮底色与窄列单数字/highlight_narrow_01.png",
    "out/edge_suite/03_复杂多级合并与跨列标题/complex_merge_01.png",
    "out/edge_suite/08_无线与三线财务报表/financial_01_threeline.png",
]


def prepare_multiscale_gt(repo: Path, seeds: List[str], scales: List[float], gt_root: Path) -> List[Tuple[str, Path]]:
    if gt_root.exists():
        shutil.rmtree(gt_root)
    gt_root.mkdir(parents=True, exist_ok=True)
    prepared: List[Tuple[str, Path]] = []

    for rel in seeds:
        src_img = repo / rel
        src_xlsx = src_img.with_suffix(".xlsx")
        if not src_img.exists() or not src_xlsx.exists():
            print(f"[skip] missing pair: {rel}")
            continue
        stem = src_img.stem
        cat_dir = gt_root / stem
        cat_dir.mkdir(parents=True, exist_ok=True)
        with Image.open(src_img) as im:
            im = im.convert("RGB")
            w0, h0 = im.size
            for sc in scales:
                tag = f"s{int(round(sc * 100)):03d}"
                nw = max(64, int(round(w0 * sc)))
                nh = max(32, int(round(h0 * sc)))
                out_img = cat_dir / f"{stem}_{tag}_{nw}x{nh}.png"
                out_xlsx = out_img.with_suffix(".xlsx")
                if abs(sc - 1.0) < 1e-6:
                    im.save(out_img)
                else:
                    im.resize((nw, nh), Image.Resampling.BICUBIC).save(out_img)
                shutil.copy2(src_xlsx, out_xlsx)
        prepared.append((stem, src_img))
    return prepared


def main() -> None:
    parser = argparse.ArgumentParser(description="Multi-scale metamorphic stress test")
    parser.add_argument("--cli", default="build/Snap2Excel-PP-cli.exe")
    parser.add_argument("--algorithm", choices=("auto", "self"), default="auto")
    parser.add_argument("--out-dir", default="out/verify/multiscale")
    parser.add_argument("--scales", default="0.75,0.85,1.0,1.25,1.5")
    parser.add_argument("--batch-size", type=int, default=20)
    args = parser.parse_args()

    repo = Path.cwd()
    scales = [float(s.strip()) for s in args.scales.split(",") if s.strip()]
    out_root = repo / f"{args.out_dir}_{args.algorithm}"
    gt_root = out_root / "gt"
    infer_dir = out_root / "infer"
    json_out = out_root / "report.json"

    prepared = prepare_multiscale_gt(repo, DEFAULT_SEEDS, scales, gt_root)
    print(f"Prepared {len(prepared)} seed tables x {len(scales)} scales = {len(prepared) * len(scales)} images in {gt_root} (algo={args.algorithm})")

    cmd = [
        sys.executable,
        str(repo / "tools" / "verify_accuracy.py"),
        "--cli", str(repo / args.cli),
        "--gt-dir", str(gt_root),
        "--algorithms", args.algorithm,
        "--out-dir", str(infer_dir),
        "--metric", "all",
        "--batch-size", str(args.batch_size),
        "--quiet-items",
        "--json-out", str(json_out),
    ]
    proc = subprocess.run(cmd, cwd=str(repo))
    if proc.returncode != 0 and not json_out.exists():
        print(f"verify_accuracy failed with rc={proc.returncode}")
        sys.exit(proc.returncode)

    data = json.loads(json_out.read_text(encoding="utf-8"))
    items = data.get("algorithms", {}).get(args.algorithm, {}).get("items", [])
    by_seed: Dict[str, List[dict]] = {}
    for it in items:
        cat = it.get("category", "")
        by_seed.setdefault(cat, []).append(it)

    print("\n=== MULTI-SCALE STABILITY MATRIX (TEDS / Grid) ===")
    cliffs = []
    for seed_name, rows in sorted(by_seed.items()):
        rows.sort(key=lambda x: x["image"])
        parts = []
        teds_vals = []
        grid_vals = []
        for r in rows:
            t = r.get("teds", 0.0)
            g = r.get("grid", 0.0)
            teds_vals.append(t)
            grid_vals.append(g)
            # Extract scale tag s075 / s100 etc.
            nm = r["image"]
            idx = nm.rfind("_s")
            tag = nm[idx + 1:] if idx >= 0 else nm
            parts.append(f"{tag}:{t:.1f}/{g:.1f}")
        spread_t = max(teds_vals) - min(teds_vals) if teds_vals else 0.0
        spread_g = max(grid_vals) - min(grid_vals) if grid_vals else 0.0
        flag = " [CLIFF!]" if (spread_t >= 5.0 or spread_g >= 10.0) else ""
        if flag:
            cliffs.append((seed_name, spread_t, spread_g, parts))
        print(f"  {seed_name:32s} | spread TEDS={spread_t:5.1f} Grid={spread_g:5.1f}{flag}")
        print(f"    " + "  ".join(parts))

    print(f"\nDetected {len(cliffs)} scale-cliff table(s) (TEDS spread >= 5% or Grid spread >= 10%).")


if __name__ == "__main__":
    main()

