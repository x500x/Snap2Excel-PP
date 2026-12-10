"""Build the Snap2Excel-PP release assets from an already-built build/ folder.

Outputs (under build/release/):
  Snap2Excel-PP-<ver>/                 staged main bundle (for verification)
  Snap2Excel-PP-win64.zip              main bundle: GUI + CPU/Vulkan runtime
  Snap2Excel-PP-cuda-vlm.zip           CUDA overlay for the VLM backend
  Snap2Excel-PP-cuda-ocr.zip           CUDA overlay for Paddle OCR (GPU Paddle + CUDA/cuDNN)
  Snap2Excel-PP-win64-cuda-full.zip    complete bundle (main + both CUDA backends)
  Snap2Excel-PP-diff-<from>-to-<ver>-<variant>.zip
                                       optional per-variant differential update zips
                                       (when --prev-release-dir is supplied)
  update.json                          self-update manifest (multi-variant + diffs)
  config.json / models.json            manifests fetched by the GUI
  SHA256SUMS.txt                       checksums for all release assets

The CUDA OCR/full bundles need the CUDA-enabled Paddle Inference package and the
CUDA/cuDNN runtime DLLs, provided via the --paddle-gpu-lib / --cuda-runtime options.
The VLM CUDA files come from --llama-cuda-dir (the llama.cpp CUDA release).

Usage:
    python scripts/package_release.py \
        --paddle-gpu-lib out/cuda_paddle/extract/paddle/lib \
        --cuda-runtime out/cuda_paddle/runtime \
        --llama-cuda-dir build/llama-cuda \
        --prev-release-dir build/prev-release
"""
import argparse
import hashlib
import json
import os
import shutil
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT / "scripts") not in sys.path:
    sys.path.insert(0, str(ROOT / "scripts"))

import build_diff

BUILD = ROOT / "build"
RELEASE = BUILD / "release"
VERSION = os.environ.get("SNAP2EXCEL_VERSION", "1.2.0")
STAGE_NAME = f"Snap2Excel-PP-{VERSION}"
STAGE = RELEASE / STAGE_NAME
MAIN_ZIP = RELEASE / "Snap2Excel-PP-win64.zip"
VLM_ZIP = RELEASE / "Snap2Excel-PP-cuda-vlm.zip"
OCR_ZIP = RELEASE / "Snap2Excel-PP-cuda-ocr.zip"
FULL_ZIP = RELEASE / "Snap2Excel-PP-win64-cuda-full.zip"

PADDLE = [
    "paddle_inference.dll", "phi.dll", "common.dll", "mkldnn.dll",
    "mklml.dll", "libiomp5md.dll", "vcomp140.dll",
]
REQUIRED = PADDLE + [
    "pdfium.dll", "ggml.dll", "ggml-base.dll", "libomp.dll",
]
VLM = ["llama.dll", "mtmd.dll"]
MSVC = ["MSVCP140.dll", "VCRUNTIME140.dll", "VCRUNTIME140_1.dll"]
VLM_CUDA = ["ggml-cuda.dll", "cudart64_12.dll", "cublas64_12.dll", "cublasLt64_12.dll"]
GPU_PADDLE = ["paddle_inference.dll", "phi.dll", "common.dll", "mkldnn.dll",
              "mklml.dll", "libiomp5md.dll"]

VARIANT_LABELS = {
    "win64": "标准版 (CPU + Vulkan)",
    "cuda-vlm": "CUDA VLM 加速版",
    "cuda-ocr": "CUDA OCR 加速版",
    "cuda-full": "完整 CUDA 版",
}

VLM_README = f"""Snap2Excel-PP CUDA VLM 加速包 {VERSION}
===========================================

用途
  为 MinerU Standard / Advanced 的 VLM 推理提供 CUDA 后端。

安装
  1. 先安装同版本的 Snap2Excel-PP {VERSION} 主包。
  2. 将本压缩包内的 llama\\ 目录解压到 Snap2Excel-PP.exe 同级目录，
     与主包已有的 llama\\ 合并。
  3. 启动程序，在「VLM 推理设备」中选择自动或仅 GPU。

注意
  - 仅匹配同一版本的主包；主包升级后若 llama.cpp 版本变化，请重新解压
    对应版本的 CUDA VLM 包。
  - 需要 NVIDIA 显卡与已安装的驱动（nvcuda.dll）；不满足时回退 Vulkan / CPU。
"""

OCR_README = f"""Snap2Excel-PP CUDA OCR 加速包 {VERSION}
===========================================

用途
  将 PP-OCR / SLANet / PP-LCNet / RT-DETR 的推理运行时替换为 CUDA GPU 版
  Paddle Inference，并附带 CUDA 11.8 / cuDNN 8.9 运行时 DLL。

安装
  1. 先安装同版本的 Snap2Excel-PP {VERSION} 主包。
  2. 将本压缩包内的所有 DLL 解压到 Snap2Excel-PP.exe 同级目录，覆盖同名文件。
  3. 启动程序，在「OCR 推理设备」中选择自动或仅 GPU。

包含
  - CUDA 版 paddle_inference.dll / phi.dll / common.dll / mkldnn.dll / mklml.dll
  - CUDA 11.8 运行时：cudart / cuBLAS / cuFFT / cuRAND
  - cuDNN 8.9 运行时

注意
  - 仅匹配同一版本的主包；仅支持 NVIDIA GPU（CUDA 11.8 / cuDNN 8.9）。
  - 不含 TensorRT；Paddle 的 TensorRT 加速不会启用。
  - 主包升级后请重新解压对应版本的 CUDA OCR 包。
"""

FULL_README = f"""Snap2Excel-PP 完整 CUDA 包 {VERSION}
=====================================

这是一个独立完整包，已包含：
  - 主包的全部 GUI / 文档 / 卸载脚本
  - CUDA 版 Paddle Inference（PP-OCR / 表格模型 GPU）
  - CUDA 11.8 / cuDNN 8.9 运行时
  - VLM CUDA 后端（MinerU Standard / Advanced）
  - CPU / Vulkan 回退

直接解压到本地英文路径，双击 Snap2Excel-PP.exe 运行。
没有 NVIDIA GPU 时，程序会自动回退到 CPU / Vulkan。

注意：完整包体积较大；仅需 CPU 的用户请下载小体积主包。
"""


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def copy_into(dest: Path, src: Path, rel: str) -> None:
    target = dest / rel
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(src, target)


def write_zip(src_dir: Path, out_zip: Path, arc_root: str) -> None:
    pairs = []
    for path in sorted(src_dir.rglob("*")):
        if path.is_file():
            rel = path.relative_to(src_dir).as_posix()
            pairs.append((path, f"{arc_root}/{rel}" if arc_root else rel))
    write_zip_files(out_zip, pairs)


def write_zip_files(out_zip: Path, entries) -> None:
    if out_zip.exists():
        out_zip.unlink()
    seen = set()
    with zipfile.ZipFile(out_zip, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as z:
        for src, arc in entries:
            arc = arc.replace("\\", "/")
            if arc in seen:
                continue
            seen.add(arc)
            z.write(src, arc)


def append_text(out_zip: Path, arc: str, text: str) -> None:
    with zipfile.ZipFile(out_zip, "a", zipfile.ZIP_DEFLATED, compresslevel=6) as z:
        z.writestr(arc.replace("\\", "/"), text)


def build_main(stage: Path) -> None:
    copy_into(stage, BUILD / "Snap2Excel-PP.exe", "Snap2Excel-PP.exe")
    for name in REQUIRED + VLM:
        copy_into(stage, BUILD / name, name)
    system_root = Path(os.environ.get("SYSTEMROOT", r"C:\Windows"))
    for name in MSVC:
        src = system_root / "System32" / name
        if not src.is_file():
            raise SystemExit(f"MSVC runtime not found: {src}")
        copy_into(stage, src, name)

    llama_src = BUILD / "llama"
    cpu_plugins = sorted(llama_src.glob("ggml-cpu-*.dll"))
    if not cpu_plugins:
        raise SystemExit("build/llama/ggml-cpu-*.dll not found")
    for src in cpu_plugins:
        copy_into(stage, src, f"llama/{src.name}")
    copy_into(stage, llama_src / "ggml-vulkan.dll", "llama/ggml-vulkan.dll")

    copy_into(stage, ROOT / "README.md", "README.md")
    copy_into(stage, ROOT / "LICENSE", "LICENSE")
    copy_into(stage, ROOT / "uninstall.bat", "uninstall.bat")
    for src in sorted((ROOT / "guides").glob("*.md")):
        copy_into(stage, src, f"guides/{src.name}")
    copy_into(stage, ROOT / "docs" / "DEPLOY.md", "docs/DEPLOY.md")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--paddle-gpu-lib", type=Path,
                    default=ROOT / "out" / "cuda_paddle" / "extract" / "paddle" / "lib")
    ap.add_argument("--cuda-runtime", type=Path,
                    default=ROOT / "out" / "cuda_paddle" / "runtime")
    ap.add_argument("--llama-cuda-dir", type=Path, default=BUILD / "llama-cuda")
    ap.add_argument("--skip-cuda", action="store_true",
                    help="Only build the main + VLM assets (no CUDA OCR/full).")
    ap.add_argument("--prev-release-dir", type=Path, default=None,
                    help="Optional directory holding previous release zips for diff generation.")
    ap.add_argument("--prev-version", default="",
                    help="Override previous version string when --prev-release-dir is used.")
    args = ap.parse_args()

    if not (BUILD / "Snap2Excel-PP.exe").is_file():
        print("[X] build/Snap2Excel-PP.exe not found; build first", file=sys.stderr)
        return 1

    RELEASE.mkdir(parents=True, exist_ok=True)
    if STAGE.exists():
        shutil.rmtree(STAGE)
    STAGE.mkdir(parents=True)
    build_main(STAGE)
    write_zip(STAGE, MAIN_ZIP, STAGE_NAME)

    # Track current release file trees per variant (lazy FileSource, zero extra disk copy).
    win64_tree = {
        path.relative_to(STAGE).as_posix(): build_diff.FileSource(path=path)
        for path in sorted(STAGE.rglob("*"))
        if path.is_file()
    }
    curr_trees = {"win64": win64_tree}

    # VLM CUDA overlay (built directly from the llama CUDA release).
    llama_cuda = args.llama_cuda_dir
    for name in VLM_CUDA:
        if not (llama_cuda / name).is_file():
            print(f"[X] missing llama CUDA DLL: {llama_cuda / name}", file=sys.stderr)
            return 1
    write_zip_files(
        VLM_ZIP,
        [(llama_cuda / name, f"llama/{name}") for name in VLM_CUDA],
    )
    append_text(VLM_ZIP, "README-CUDA-VLM.txt", VLM_README)

    vlm_overlay = {f"llama/{name}": build_diff.FileSource(path=llama_cuda / name)
                   for name in VLM_CUDA}
    vlm_overlay["README-CUDA-VLM.txt"] = build_diff.FileSource(raw=VLM_README.encode("utf-8"))
    cuda_vlm_tree = dict(win64_tree)
    cuda_vlm_tree.update(vlm_overlay)
    curr_trees["cuda-vlm"] = cuda_vlm_tree

    # CUDA OCR overlay + full package.
    if args.skip_cuda:
        print("[i] --skip-cuda: OCR/full assets not built")
    else:
        gpu_lib = args.paddle_gpu_lib
        cuda_runtime = args.cuda_runtime
        for name in GPU_PADDLE:
            if not (gpu_lib / name).is_file():
                print(f"[X] missing CUDA Paddle DLL: {gpu_lib / name}", file=sys.stderr)
                return 1
        cuda_dlls = sorted(cuda_runtime.glob("*.dll"))
        if not cuda_dlls:
            print(f"[X] no CUDA runtime DLLs in {cuda_runtime}", file=sys.stderr)
            return 1
        for name in VLM_CUDA:
            if not (llama_cuda / name).is_file():
                print(f"[X] missing llama CUDA DLL: {llama_cuda / name}", file=sys.stderr)
                return 1

        ocr_entries = [(gpu_lib / name, name) for name in GPU_PADDLE]
        ocr_entries += [(dll, dll.name) for dll in cuda_dlls]
        write_zip_files(OCR_ZIP, ocr_entries)
        append_text(OCR_ZIP, "README-CUDA-OCR.txt", OCR_README)

        ocr_overlay = {name: build_diff.FileSource(path=gpu_lib / name) for name in GPU_PADDLE}
        for dll in cuda_dlls:
            ocr_overlay[dll.name] = build_diff.FileSource(path=dll)
        ocr_overlay["README-CUDA-OCR.txt"] = build_diff.FileSource(raw=OCR_README.encode("utf-8"))

        cuda_ocr_tree = dict(win64_tree)
        cuda_ocr_tree.update(ocr_overlay)
        curr_trees["cuda-ocr"] = cuda_ocr_tree

        cuda_full_tree = dict(cuda_ocr_tree)
        cuda_full_tree.update(vlm_overlay)
        curr_trees["cuda-full"] = cuda_full_tree

        # Full bundle: main stage + GPU Paddle + CUDA/cuDNN + VLM CUDA. Build the
        # archive directly so we never duplicate ~4 GB on disk.
        replaced = set(GPU_PADDLE)
        full_entries = []
        for path in sorted(STAGE.rglob("*")):
            if path.is_file() and path.name not in replaced:
                rel = path.relative_to(STAGE).as_posix()
                full_entries.append((path, f"{STAGE_NAME}-cuda-full/{rel}"))
        full_entries += [(gpu_lib / name, f"{STAGE_NAME}-cuda-full/{name}") for name in GPU_PADDLE]
        full_entries += [(dll, f"{STAGE_NAME}-cuda-full/{dll.name}") for dll in cuda_dlls]
        full_entries += [(llama_cuda / name, f"{STAGE_NAME}-cuda-full/llama/{name}")
                         for name in VLM_CUDA]
        write_zip_files(FULL_ZIP, full_entries)
        append_text(FULL_ZIP, f"{STAGE_NAME}-cuda-full/README-CUDA-FULL.txt", FULL_README)

    # Modular package metadata for multi-variant full fallback updates.
    packages = {
        "win64": {
            "zip": MAIN_ZIP.name,
            "sha256": sha256(MAIN_ZIP),
            "size": MAIN_ZIP.stat().st_size,
        },
        "cuda-vlm": {
            "zip": VLM_ZIP.name,
            "sha256": sha256(VLM_ZIP),
            "size": VLM_ZIP.stat().st_size,
        },
    }
    if not args.skip_cuda:
        packages["cuda-ocr"] = {
            "zip": OCR_ZIP.name,
            "sha256": sha256(OCR_ZIP),
            "size": OCR_ZIP.stat().st_size,
        }

    variant_pkg_order = {
        "win64": ["win64"],
        "cuda-vlm": ["win64", "cuda-vlm"],
    }
    if not args.skip_cuda:
        variant_pkg_order["cuda-ocr"] = ["win64", "cuda-ocr"]
        variant_pkg_order["cuda-full"] = ["win64", "cuda-ocr", "cuda-vlm"]

    # Clean up any stale diff zips from earlier local runs.
    for old_diff in RELEASE.glob("Snap2Excel-PP-diff-*.zip"):
        old_diff.unlink()

    # Optional differential packages against the previous release.
    diff_assets = []
    variant_diffs = {k: [] for k in variant_pkg_order}
    if args.prev_release_dir and args.prev_release_dir.is_dir():
        prev_ver = args.prev_version or build_diff.infer_version_from_release_dir(
            args.prev_release_dir) or ""
        if prev_ver and prev_ver != VERSION:
            prev_trees = build_diff.load_variant_trees_from_release_dir(args.prev_release_dir)
            for variant, pkg_ids in variant_pkg_order.items():
                if variant not in prev_trees or variant not in curr_trees:
                    continue
                full_limit = sum(packages[pid]["size"] for pid in pkg_ids)
                diff_zip = RELEASE / f"Snap2Excel-PP-diff-{prev_ver}-to-{VERSION}-{variant}.zip"
                diff_info = build_diff.build_variant_diff(
                    prev_ver, VERSION, variant,
                    prev_trees[variant], curr_trees[variant],
                    diff_zip, full_size_limit=full_limit,
                )
                if diff_info:
                    variant_diffs[variant].append(diff_info)
                    diff_assets.append(diff_info["zip"])
                    print(f"[diff] {diff_info['zip']} ({diff_info['size']/1e6:.2f} MB vs "
                          f"{full_limit/1e6:.1f} MB full)")
        else:
            print(f"[i] skipping diff generation (prev_version={prev_ver!r}, current={VERSION!r})")

    variants = {}
    for variant, pkg_ids in variant_pkg_order.items():
        variants[variant] = {
            "label": VARIANT_LABELS[variant],
            "packages": pkg_ids,
            "diffs": variant_diffs[variant],
        }

    # Manifests and release notes. Keep top-level version/zip/sha256 first so legacy
    # clients and scripts/build-pages.sh's sed helper continue to read them directly.
    for name in ("config.json", "models.json"):
        shutil.copy2(ROOT / "resources" / name, RELEASE / name)
    if (ROOT / "RELEASE_NOTES.md").is_file():
        shutil.copy2(ROOT / "RELEASE_NOTES.md", RELEASE / "RELEASE_NOTES.md")
    update = {
        "version": VERSION,
        "tag": f"v{VERSION}",
        "zip": MAIN_ZIP.name,
        "sha256": packages["win64"]["sha256"],
        "size": packages["win64"]["size"],
        "packages": packages,
        "variants": variants,
    }
    (RELEASE / "update.json").write_text(
        json.dumps(update, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

    assets = [MAIN_ZIP.name, VLM_ZIP.name]
    if not args.skip_cuda:
        assets += [OCR_ZIP.name, FULL_ZIP.name]
    assets += diff_assets
    assets += ["update.json", "config.json", "models.json"]
    sums = [f"{sha256(RELEASE / name)}  {name}" for name in assets]
    (RELEASE / "SHA256SUMS.txt").write_text("\n".join(sums) + "\n", encoding="utf-8")

    for name in assets:
        p = RELEASE / name
        print(f"{name:55s} {p.stat().st_size/1e6:9.1f} MB")
    print(f"stage: {STAGE}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
