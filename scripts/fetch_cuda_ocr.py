"""Fetch the CUDA OCR runtime used by the optional CUDA OCR / full release packs.

Downloads the official CUDA-enabled Paddle Inference 3.2.2 Windows package
(CUDA 11.8 / cuDNN 8.9), the CUDA 11.8 runtime components (cudart, cuBLAS, cuFFT,
cuRAND) and the cuDNN 8.9 inference DLLs, then prepares:

  out/cuda_paddle/paddle-gpu-lib/   GPU paddle_inference.dll / phi.dll / ...
  out/cuda_paddle/runtime/          CUDA + cuDNN runtime DLLs

Usage:
    python scripts/fetch_cuda_ocr.py
    python scripts/fetch_cuda_ocr.py --keep-archives
"""
import argparse
import hashlib
import json
import shutil
import subprocess
import sys
import urllib.request
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
WORK = ROOT / "out" / "cuda_paddle"
DL = WORK / "dl"
RUNTIME = WORK / "runtime"
GPU_LIB = WORK / "paddle-gpu-lib"

GPU_PADDLE_URL = (
    "https://paddle-inference-lib.bj.bcebos.com/3.2.2/cxx_c/Windows/GPU/"
    "x86-64_cuda11.8_cudnn8.6.0_trt8.5.1.7_mkl_avx_vs2019/paddle_inference.zip"
)
CUDA_REDIST_URLS = [
    "https://developer.download.nvidia.cn/compute/cuda/redist/redistrib_11.8.0.json",
    "https://developer.download.nvidia.com/compute/cuda/redist/redistrib_11.8.0.json",
]
CUDNN_REDIST_URLS = [
    "https://developer.download.nvidia.com/compute/cudnn/redist/redistrib_8.9.7.json",
    "https://developer.download.nvidia.cn/compute/cudnn/redist/redistrib_8.9.7.json",
]
CUDNN_ARCHIVE_URLS = [
    "https://developer.download.nvidia.cn/compute/cudnn/redist/cudnn/windows-x86_64/"
    "cudnn-windows-x86_64-8.9.7.29_cuda11-archive.zip",
    "https://developer.download.nvidia.com/compute/cudnn/redist/cudnn/windows-x86_64/"
    "cudnn-windows-x86_64-8.9.7.29_cuda11-archive.zip",
]
CUDA_COMPONENTS = ["cuda_cudart", "libcublas", "libcufft", "libcurand"]
CUDA_DLLS = {
    "cuda_cudart": ["cudart64_110.dll"],
    "libcublas": ["cublas64_11.dll", "cublasLt64_11.dll"],
    "libcufft": ["cufft64_10.dll"],
    "libcurand": ["curand64_10.dll"],
}
GPU_PADDLE_DLLS = [
    "paddle_inference.dll", "phi.dll", "common.dll",
    "mkldnn.dll", "mklml.dll", "libiomp5md.dll",
]
CUDNN_DLLS = [
    "cudnn64_8.dll", "cudnn_adv_infer64_8.dll",
    "cudnn_cnn_infer64_8.dll", "cudnn_ops_infer64_8.dll",
]


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def curl(url: str, dest: Path) -> None:
    dest.parent.mkdir(parents=True, exist_ok=True)
    if dest.is_file() and dest.stat().st_size > 0:
        print(f"[skip] {dest.name} ({dest.stat().st_size} bytes)")
        return
    tmp = dest.with_suffix(dest.suffix + ".tmp")
    print(f"[get ] {url}")
    cmd = ["curl", "-L", "--retry", "8", "--retry-delay", "5", "--retry-all-errors",
           "--max-time", "1800", "-o", str(tmp), url]
    if subprocess.run(cmd).returncode != 0:
        raise SystemExit(f"download failed: {url}")
    tmp.replace(dest)
    print(f"[ok  ] {dest.name} ({dest.stat().st_size} bytes)")


def fetch_json(url: str) -> dict:
    dest = DL / Path(url).name
    curl(url, dest)
    return json.loads(dest.read_text(encoding="utf-8"))


def extract_member(zip_path: Path, name: str, dest: Path) -> bool:
    with zipfile.ZipFile(zip_path) as z:
        for info in z.infolist():
            if info.filename.replace("\\", "/").endswith("/" + name) or info.filename == name:
                dest.parent.mkdir(parents=True, exist_ok=True)
                dest.write_bytes(z.read(info))
                return True
    return False


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--keep-archives", action="store_true")
    args = ap.parse_args()

    DL.mkdir(parents=True, exist_ok=True)
    RUNTIME.mkdir(parents=True, exist_ok=True)
    GPU_LIB.mkdir(parents=True, exist_ok=True)

    # CUDA-enabled Paddle Inference.
    gpu_zip = DL / "paddle_inference_gpu.zip"
    curl(GPU_PADDLE_URL, gpu_zip)
    for name in GPU_PADDLE_DLLS:
        if not extract_member(gpu_zip, name, GPU_LIB / name):
            raise SystemExit(f"missing {name} in {gpu_zip.name}")

    # CUDA 11.8 runtime components.
    cuda_redist = None
    for url in CUDA_REDIST_URLS:
        try:
            cuda_redist = fetch_json(url)
            break
        except SystemExit as e:
            print(f"[warn] {e}", file=sys.stderr)
    if cuda_redist is None:
        raise SystemExit("could not fetch the CUDA 11.8 redistributable manifest")
    for comp in CUDA_COMPONENTS:
        rel = cuda_redist[comp]["windows-x86_64"]["relative_path"]
        url = "https://developer.download.nvidia.com/compute/cuda/redist/" + rel
        archive = DL / Path(rel).name
        curl(url, archive)
        for name in CUDA_DLLS[comp]:
            if not extract_member(archive, name, RUNTIME / name):
                raise SystemExit(f"missing {name} in {archive.name}")

    # cuDNN 8.9 inference libraries.
    cudnn_archive = DL / "cudnn-windows-x86_64-8.9.7.29_cuda11-archive.zip"
    last_err = None
    for url in CUDNN_ARCHIVE_URLS:
        try:
            curl(url, cudnn_archive)
            break
        except SystemExit as e:
            last_err = e
    else:
        raise SystemExit(f"cuDNN download failed: {last_err}")
    for name in CUDNN_DLLS:
        if not extract_member(cudnn_archive, name, RUNTIME / name):
            raise SystemExit(f"missing {name} in {cudnn_archive.name}")

    if not args.keep_archives:
        for archive in DL.glob("*.zip"):
            archive.unlink()

    total = sum(p.stat().st_size for p in RUNTIME.glob("*.dll"))
    print(f"CUDA runtime DLLs -> {RUNTIME} ({total/1e6:.1f} MB)")
    print(f"GPU Paddle DLLs  -> {GPU_LIB}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
