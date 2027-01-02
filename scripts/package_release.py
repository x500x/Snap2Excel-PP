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
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT / "scripts") not in sys.path:
    sys.path.insert(0, str(ROOT / "scripts"))

import build_diff

BUILD = ROOT / "build"
RELEASE = BUILD / "release"
VERSION = os.environ.get("SNAP2EXCEL_VERSION", "1.3.4")
STAGE_NAME = f"Snap2Excel-PP-{VERSION}"
STAGE = RELEASE / STAGE_NAME
MAIN_ZIP = RELEASE / "Snap2Excel-PP-win64.zip"
VLM_ZIP = RELEASE / "Snap2Excel-PP-cuda-vlm.zip"
OCR_ZIP = RELEASE / "Snap2Excel-PP-cuda-ocr.zip"
FULL_ZIP = RELEASE / "Snap2Excel-PP-win64-cuda-full.zip"
FULL_7Z = RELEASE / "Snap2Excel-PP-win64-cuda-full.7z"

ORT_RUNTIME = [
    "onnxruntime.dll", "onnxruntime_providers_shared.dll", "DirectML.dll",
    "openvino_c.dll", "openvino.dll", "openvino_intel_cpu_plugin.dll",
    "openvino_intel_gpu_plugin.dll", "OpenCL.dll", "cache.json",
    "openvino_onnx_frontend.dll", "tbb12.dll", "tbbbind_2_5.dll", "tbbmalloc.dll",
]
REQUIRED = ORT_RUNTIME + [
    "pdfium.dll", "ggml.dll", "ggml-base.dll", "libomp.dll",
]
VLM = ["llama.dll", "mtmd.dll"]
MSVC = ["MSVCP140.dll", "MSVCP140_1.dll", "VCRUNTIME140.dll", "VCRUNTIME140_1.dll"]
VLM_CUDA = ["ggml-cuda.dll", "cudart64_12.dll", "cublas64_12.dll", "cublasLt64_12.dll"]
GPU_ORT = ["onnxruntime_providers_cuda.dll"]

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
  为 PP-OCR / SLANet / PP-LCNet / RT-DETR 添加 ONNX Runtime CUDA 12 执行提供器，
  与 MinerU VLM 共享 CUDA 12 运行时（无需重复打包 CUDA 11.8）。

安装
  1. 先安装同版本的 Snap2Excel-PP {VERSION} 主包。
  2. 将本压缩包内的所有 DLL 解压到 Snap2Excel-PP.exe 同级目录。
  3. 启动程序，在「OCR 推理设备」中选择自动或仅 GPU。

注意
  - 仅匹配同一版本的主包；需要 NVIDIA GPU（CUDA 12 / cuDNN 9）。
  - 主包已内置 DirectML，AMD / Intel / NVIDIA 显卡均可直接选择 GPU 模式；
    本加速包用于 NVIDIA 显卡进一步释放 CUDA 极限性能。
"""

FULL_README = f"""Snap2Excel-PP 完整 CUDA 包 {VERSION}
=====================================

这是一个独立完整包，已包含：
  - 主包的全部 GUI / ONNX Runtime DirectML / OpenVINO / PDFium / 文档
  - ONNX Runtime CUDA 12 执行提供器（onnxruntime_providers_cuda.dll）
  - CUDA 12 / cuDNN 9 运行时（OCR 与 VLM 共享）
  - VLM CUDA 12 后端（MinerU Standard / Advanced）
  - OpenVINO / DirectML / Vulkan / CPU 自动回退

直接解压到本地目录，双击 Snap2Excel-PP.exe 运行。
没有 NVIDIA GPU 时，程序会自动回退到 OpenVINO / DirectML / Vulkan / CPU。

注意：完整包体积较大；普通用户直接下载小体积主包即可（已内置 DirectML 与 OpenVINO 加速）。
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
    write_archive_files(out_zip, pairs)


def write_archive_files(out_path: Path, entries, text_entries=None, fmt: str = "zip") -> None:
    """Create a .zip or .7z archive using multi-threaded 7-Zip when available, else zipfile."""
    if out_path.exists():
        out_path.unlink()
    text_entries = text_entries or []

    seven = build_diff.find_7z()
    if seven:
        with tempfile.TemporaryDirectory(prefix="s2e_pkg_", dir=out_path.parent) as tmp:
            tmp_dir = Path(tmp)
            seen = set()
            for src, arc in entries:
                arc = arc.replace("\\", "/")
                if arc in seen:
                    continue
                seen.add(arc)
                build_diff.link_or_copy(src, tmp_dir / arc)
            for arc, text in text_entries:
                arc = arc.replace("\\", "/")
                dst = tmp_dir / arc
                dst.parent.mkdir(parents=True, exist_ok=True)
                dst.write_text(text, encoding="utf-8")
            if fmt == "7z":
                cmd = [seven, "a", "-t7z", "-m0=lzma2", "-mx=5", "-mmt=on", "-y", "-bso0", "-bsp0", str(out_path), "*"]
            else:
                cmd = [seven, "a", "-tzip", "-mm=Deflate", "-mx=5", "-mmt=on", "-mcu=on", "-y", "-bso0", "-bsp0", str(out_path), "*"]
            res = subprocess.run(cmd, cwd=str(tmp_dir), check=False)
            if res.returncode == 0:
                return
            if out_path.exists():
                out_path.unlink()
            if fmt == "7z":
                raise RuntimeError(f"7z failed to create {out_path} (exit {res.returncode})")

    if fmt == "7z":
        raise RuntimeError(f"7-Zip is required to create {out_path}")

    seen = set()
    with zipfile.ZipFile(out_path, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as z:
        for src, arc in entries:
            arc = arc.replace("\\", "/")
            if arc in seen:
                continue
            seen.add(arc)
            z.write(src, arc)
        for arc, text in text_entries:
            z.writestr(arc.replace("\\", "/"), text)


def find_signtool() -> str | None:
    found = shutil.which("signtool") or shutil.which("signtool.exe")
    if found:
        return found
    kits = Path(r"C:\Program Files (x86)\Windows Kits\10\bin")
    if kits.is_dir():
        cands = sorted(kits.glob("*/x64/signtool.exe"), reverse=True)
        if cands:
            return str(cands[0])
    return None


def sign_and_verify_pe(path: Path, pfx: Path | None, pfx_pwd: str, thumbprint: str,
                       timestamp_url: str) -> None:
    signtool = find_signtool()
    if not signtool:
        raise RuntimeError("signtool.exe not found in PATH or Windows Kits 10")
    cmd = [signtool, "sign", "/fd", "SHA256", "/tr", timestamp_url, "/td", "SHA256"]
    if pfx is not None:
        cmd += ["/f", str(pfx)]
        if pfx_pwd:
            cmd += ["/p", pfx_pwd]
    elif thumbprint:
        cmd += ["/sha1", thumbprint]
    else:
        raise RuntimeError("No Authenticode certificate (--sign-cert-pfx or --sign-thumbprint) configured")
    cmd.append(str(path))
    res = subprocess.run(cmd, capture_output=True, text=True, check=False)
    if res.returncode != 0:
        raise RuntimeError(f"signtool sign failed for {path.name}: {res.stderr or res.stdout}")
    vres = subprocess.run([signtool, "verify", "/pa", "/v", str(path)], capture_output=True, text=True, check=False)
    if vres.returncode != 0:
        raise RuntimeError(f"signtool verify failed for {path.name}: {vres.stderr or vres.stdout}")
    print(f"[signed+verified] {path.name}")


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
    copy_into(stage, ROOT / "NOTICE", "NOTICE")
    for src in sorted((ROOT / "LICENSES").glob("*.txt")):
        copy_into(stage, src, f"LICENSES/{src.name}")
    for src in sorted((ROOT / "guides").glob("*.md")):
        copy_into(stage, src, f"guides/{src.name}")
    copy_into(stage, ROOT / "docs" / "DEPLOY.md", "docs/DEPLOY.md")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--ort-gpu-lib", "--paddle-gpu-lib", dest="ort_gpu_lib", type=Path,
                    default=ROOT / "out" / "cuda_ort" / "ort-gpu-lib")
    ap.add_argument("--cuda-runtime", type=Path,
                    default=ROOT / "out" / "cuda_ort" / "runtime")
    ap.add_argument("--llama-cuda-dir", type=Path, default=BUILD / "llama-cuda")
    ap.add_argument("--skip-cuda", action="store_true",
                    help="Only build the main + VLM assets (no CUDA OCR/full).")
    ap.add_argument("--prev-release-dir", type=Path, default=None,
                    help="Optional directory holding previous release zips for diff generation.")
    ap.add_argument("--prev-version", default="",
                    help="Override previous version string when --prev-release-dir is used.")
    ap.add_argument("--full-format", choices=("auto", "zip", "7z"), default="auto",
                    help="Archive format for the full CUDA bundle (auto picks 7z when >1.9 GB raw and 7z is available).")
    ap.add_argument("--sign-cert-pfx", type=Path, default=None,
                    help="Path to Authenticode .pfx/.p12 code-signing certificate (REL-01).")
    ap.add_argument("--sign-cert-password-env", default="SIGN_CERT_PASSWORD",
                    help="Environment variable holding PFX password (never logged).")
    ap.add_argument("--sign-thumbprint", default="",
                    help="Certificate SHA-1 thumbprint in Windows Cert Store (alternative to --sign-cert-pfx).")
    ap.add_argument("--timestamp-url", default="http://timestamp.digicert.com",
                    help="RFC 3161 trusted timestamp server URL.")
    ap.add_argument("--require-signed", action="store_true",
                    help="Fail packaging if Authenticode signing + verification cannot run (official release gate).")
    ap.add_argument("--allow-unsigned-dev", action="store_true",
                    help="Explicitly allow unsigned local/dev/draft builds.")
    args = ap.parse_args()

    if not (BUILD / "Snap2Excel-PP.exe").is_file():
        print("[X] build/Snap2Excel-PP.exe not found; build first", file=sys.stderr)
        return 1

    has_sign_creds = bool((args.sign_cert_pfx and args.sign_cert_pfx.is_file()) or args.sign_thumbprint)
    official_tag = os.environ.get("GITHUB_REF_TYPE", "") == "tag" and not args.allow_unsigned_dev
    if (args.require_signed or official_tag) and not has_sign_creds:
        print(
            "[X] REL-01 release gate blocked: official/required-signed build cannot proceed "
            "without Authenticode signing credentials (--sign-cert-pfx / --sign-thumbprint). "
            "Pass --allow-unsigned-dev only for internal unsigned dev/draft builds.",
            file=sys.stderr,
        )
        return 2

    RELEASE.mkdir(parents=True, exist_ok=True)
    if STAGE.exists():
        shutil.rmtree(STAGE)
    STAGE.mkdir(parents=True)
    build_main(STAGE)

    signed_ok = False
    if has_sign_creds:
        pfx_pwd = os.environ.get(args.sign_cert_password_env, "")
        for pe_name in ("Snap2Excel-PP.exe",):
            pe_path = STAGE / pe_name
            if pe_path.is_file():
                sign_and_verify_pe(pe_path, args.sign_cert_pfx, pfx_pwd, args.sign_thumbprint, args.timestamp_url)
        signed_ok = True
    else:
        print("[WARN] Building UNSIGNED package (dev/draft mode). Official commercial channels require Authenticode signing.")

    # Archive & S2ED deltas are always computed AFTER signing so SHA-256 and diffs match signed bytes!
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
    write_archive_files(
        VLM_ZIP,
        [(llama_cuda / name, f"llama/{name}") for name in VLM_CUDA],
        text_entries=[("README-CUDA-VLM.txt", VLM_README)],
        fmt="zip",
    )

    vlm_overlay = {f"llama/{name}": build_diff.FileSource(path=llama_cuda / name)
                   for name in VLM_CUDA}
    vlm_overlay["README-CUDA-VLM.txt"] = build_diff.FileSource(raw=VLM_README.encode("utf-8"))
    cuda_vlm_tree = dict(win64_tree)
    cuda_vlm_tree.update(vlm_overlay)
    curr_trees["cuda-vlm"] = cuda_vlm_tree

    # CUDA OCR overlay + full package.
    full_archive = FULL_ZIP
    if args.skip_cuda:
        print("[i] --skip-cuda: OCR/full assets not built")
    else:
        gpu_lib = args.ort_gpu_lib
        cuda_runtime = args.cuda_runtime
        for name in GPU_ORT:
            if not (gpu_lib / name).is_file():
                print(f"[X] missing CUDA ORT DLL: {gpu_lib / name}", file=sys.stderr)
                return 1
        cuda_dlls = sorted(cuda_runtime.glob("*.dll"))
        if not cuda_dlls:
            print(f"[X] no CUDA runtime DLLs in {cuda_runtime}", file=sys.stderr)
            return 1
        for name in VLM_CUDA:
            if not (llama_cuda / name).is_file():
                print(f"[X] missing llama CUDA DLL: {llama_cuda / name}", file=sys.stderr)
                return 1

        ocr_entries = [(gpu_lib / name, name) for name in GPU_ORT]
        ocr_entries += [(dll, dll.name) for dll in cuda_dlls]
        write_archive_files(
            OCR_ZIP,
            ocr_entries,
            text_entries=[("README-CUDA-OCR.txt", OCR_README)],
            fmt="zip",
        )

        ocr_overlay = {name: build_diff.FileSource(path=gpu_lib / name) for name in GPU_ORT}
        for dll in cuda_dlls:
            ocr_overlay[dll.name] = build_diff.FileSource(path=dll)
        ocr_overlay["README-CUDA-OCR.txt"] = build_diff.FileSource(raw=OCR_README.encode("utf-8"))

        cuda_ocr_tree = dict(win64_tree)
        cuda_ocr_tree.update(ocr_overlay)
        curr_trees["cuda-ocr"] = cuda_ocr_tree

        cuda_full_tree = dict(cuda_ocr_tree)
        cuda_full_tree.update(vlm_overlay)
        curr_trees["cuda-full"] = cuda_full_tree

        replaced = set(GPU_ORT)
        full_entries = []
        for path in sorted(STAGE.rglob("*")):
            if path.is_file() and path.name not in replaced:
                rel = path.relative_to(STAGE).as_posix()
                full_entries.append((path, f"{STAGE_NAME}-cuda-full/{rel}"))
        full_entries += [(gpu_lib / name, f"{STAGE_NAME}-cuda-full/{name}") for name in GPU_ORT]
        full_entries += [(dll, f"{STAGE_NAME}-cuda-full/{dll.name}") for dll in cuda_dlls]
        full_entries += [(llama_cuda / name, f"{STAGE_NAME}-cuda-full/llama/{name}")
                         for name in VLM_CUDA]

        raw_full_bytes = sum(src.stat().st_size for src, _ in full_entries)
        use_7z = (
            args.full_format == "7z"
            or (args.full_format == "auto" and raw_full_bytes > 1_900_000_000 and build_diff.find_7z() is not None)
        )
        full_archive = FULL_7Z if use_7z else FULL_ZIP
        for stale in (FULL_ZIP, FULL_7Z):
            if stale != full_archive and stale.exists():
                stale.unlink()
        write_archive_files(
            full_archive,
            full_entries,
            text_entries=[(f"{STAGE_NAME}-cuda-full/README-CUDA-FULL.txt", FULL_README)],
            fmt="7z" if use_7z else "zip",
        )

    # Hash modular archives in parallel once and reuse for update.json + SHA256SUMS.txt.
    to_hash = [MAIN_ZIP, VLM_ZIP]
    if not args.skip_cuda:
        to_hash += [OCR_ZIP, full_archive]
    with ThreadPoolExecutor(max_workers=min(4, len(to_hash))) as pool:
        hash_map = dict(zip([p.name for p in to_hash], pool.map(sha256, to_hash)))

    # Modular package metadata for multi-variant full fallback updates.
    packages = {
        "win64": {
            "zip": MAIN_ZIP.name,
            "sha256": hash_map[MAIN_ZIP.name],
            "size": MAIN_ZIP.stat().st_size,
        },
        "cuda-vlm": {
            "zip": VLM_ZIP.name,
            "sha256": hash_map[VLM_ZIP.name],
            "size": VLM_ZIP.stat().st_size,
        },
    }
    if not args.skip_cuda:
        packages["cuda-ocr"] = {
            "zip": OCR_ZIP.name,
            "sha256": hash_map[OCR_ZIP.name],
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
            delta_cache = {}
            for variant, pkg_ids in variant_pkg_order.items():
                if variant not in prev_trees or variant not in curr_trees:
                    continue
                full_limit = sum(packages[pid]["size"] for pid in pkg_ids)
                diff_zip = RELEASE / f"Snap2Excel-PP-diff-{prev_ver}-to-{VERSION}-{variant}.zip"
                diff_info = build_diff.build_variant_diff(
                    prev_ver, VERSION, variant,
                    prev_trees[variant], curr_trees[variant],
                    diff_zip, full_size_limit=full_limit,
                    delta_cache=delta_cache,
                )
                if diff_info:
                    variant_diffs[variant].append(diff_info)
                    diff_assets.append(diff_info["zip"])
                    hash_map[diff_info["zip"]] = diff_info["sha256"]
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

    # Manifest and release notes. Keep top-level version/zip/sha256 first so legacy
    # clients and scripts/build-pages.sh's sed helper continue to read them directly.
    if (ROOT / "RELEASE_NOTES.md").is_file():
        shutil.copy2(ROOT / "RELEASE_NOTES.md", RELEASE / "RELEASE_NOTES.md")
    update = {
        "version": VERSION,
        "tag": f"v{VERSION}",
        "zip": MAIN_ZIP.name,
        "sha256": packages["win64"]["sha256"],
        "size": packages["win64"]["size"],
        "signed": signed_ok,
        "signing_verified": signed_ok,
        "packages": packages,
        "variants": variants,
    }
    update_path = RELEASE / "update.json"
    update_path.write_text(
        json.dumps(update, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    hash_map["update.json"] = sha256(update_path)

    assets = [MAIN_ZIP.name, VLM_ZIP.name]
    if not args.skip_cuda:
        assets += [OCR_ZIP.name, full_archive.name]
    assets += diff_assets
    assets += ["update.json"]
    sums = [f"{hash_map.get(name) or sha256(RELEASE / name)}  {name}" for name in assets]
    (RELEASE / "SHA256SUMS.txt").write_text("\n".join(sums) + "\n", encoding="utf-8")

    for name in assets:
        p = RELEASE / name
        print(f"{name:55s} {p.stat().st_size/1e6:9.1f} MB")
    print(f"stage: {STAGE}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
