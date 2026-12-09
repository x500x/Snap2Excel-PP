"""Fetch llama.cpp Windows x64 runtime (CPU / Vulkan / CUDA) and MinerU2.5-Pro-1.2B GGUF.

MinerU Standard and Advanced use MinerU2.5-Pro-1.2B VLM via llama.cpp (CPU + GPU).
This helper downloads:
  1. Official ggml-org/llama.cpp Windows x64 release zip into third_party/llama/bin/
     (supports cpu, vulkan, cuda12 backends; Vulkan & CUDA builds also include CPU fallback).
  2. Optional MinerU2.5-Pro-2605-1.2B GGUF weights (text decoder + mmproj vision encoder)
     into models/MinerU2.5-Pro-1.2B/.

Usage:
    python tools/fetch_llama.py --backend vulkan --download-model
    python tools/fetch_llama.py --backend cpu --download-model
    python tools/fetch_llama.py --backend cuda --download-model --quant Q8_0
"""
import argparse
import io
import json
import pathlib
import sys
import urllib.request
import zipfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
LLAMA_BIN_DEST = ROOT / "third_party" / "llama" / "bin"
MODEL_DEST = ROOT / "models" / "MinerU2.5-Pro-1.2B"

GITHUB_API_LATEST = "https://api.github.com/repos/ggml-org/llama.cpp/releases/latest"
HF_GGUF_REPO = "mradermacher/MinerU2.5-Pro-2605-1.2B-GGUF"

BACKEND_PATTERNS = {
    "cpu": ("win-cpu-x64.zip",),
    "vulkan": ("win-vulkan-x64.zip",),
    "cuda": ("win-cuda-12.4-x64.zip", "win-cuda-cu12.4-x64.zip", "win-cuda-cu12.2-x64.zip"),
}


def download_bytes(url: str) -> bytes:
    req = urllib.request.Request(url, headers={"User-Agent": "Snap2Excel-PP/1.0"})
    with urllib.request.urlopen(req, timeout=300) as resp:
        return resp.read()


def download_file(url: str, dest: pathlib.Path) -> None:
    dest.parent.mkdir(parents=True, exist_ok=True)
    if dest.exists() and dest.stat().st_size > 0:
        print(f"[SKIP] {dest} already exists ({dest.stat().st_size} bytes)", flush=True)
        return
    print(f"Downloading {url} -> {dest}", flush=True)
    req = urllib.request.Request(url, headers={"User-Agent": "Snap2Excel-PP/1.0"})
    tmp = dest.with_suffix(dest.suffix + ".tmp")
    with urllib.request.urlopen(req, timeout=600) as resp, open(tmp, "wb") as out:
        while True:
            chunk = resp.read(1 << 20)
            if not chunk:
                break
            out.write(chunk)
    tmp.replace(dest)
    print(f"[OK] Saved {dest} ({dest.stat().st_size} bytes)", flush=True)


def fetch_llama_runtime(backend: str, dest: pathlib.Path) -> None:
    print(f"Querying {GITHUB_API_LATEST} for llama.cpp ({backend})...", flush=True)
    release = json.loads(download_bytes(GITHUB_API_LATEST).decode("utf-8"))
    assets = release.get("assets", [])
    patterns = BACKEND_PATTERNS[backend]
    chosen = None
    for pat in patterns:
        for asset in assets:
            name = asset.get("name", "")
            if name.endswith(pat):
                chosen = asset
                break
        if chosen:
            break
    if not chosen:
        raise SystemExit(f"Could not find Windows x64 llama.cpp asset matching {patterns}")

    url = chosen["browser_download_url"]
    print(f"Downloading {chosen['name']} ({chosen.get('size', 0)} bytes)...", flush=True)
    data = download_bytes(url)
    dest.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(io.BytesIO(data)) as zf:
        for info in zf.infolist():
            if info.is_dir():
                continue
            base = pathlib.Path(info.filename).name
            if not base:
                continue
            target = dest / base
            with zf.open(info) as src, open(target, "wb") as dst:
                dst.write(src.read())
    print(f"[OK] llama.cpp ({backend}) runtime extracted to {dest}", flush=True)


def fetch_mineru_gguf(dest: pathlib.Path, quant: str, mmproj_quant: str, hf_endpoint: str) -> None:
    base = hf_endpoint.rstrip("/")
    model_file = f"MinerU2.5-Pro-2605-1.2B.{quant}.gguf"
    mmproj_file = f"MinerU2.5-Pro-2605-1.2B.mmproj-{mmproj_quant}.gguf"
    download_file(f"{base}/{HF_GGUF_REPO}/resolve/main/{model_file}", dest / model_file)
    download_file(f"{base}/{HF_GGUF_REPO}/resolve/main/{mmproj_file}", dest / mmproj_file)
    print(f"[OK] MinerU2.5-Pro-1.2B GGUF ready under {dest}", flush=True)


def main() -> int:
    ap = argparse.ArgumentParser(description="Fetch llama.cpp runtime and MinerU2.5-Pro GGUF.")
    ap.add_argument("--backend", choices=["cpu", "vulkan", "cuda"], default="vulkan",
                    help="llama.cpp Windows x64 runtime backend (vulkan/cuda also support CPU)")
    ap.add_argument("--llama-dest", type=pathlib.Path, default=LLAMA_BIN_DEST)
    ap.add_argument("--skip-runtime", action="store_true",
                    help="Only download GGUF model weights without llama.cpp binaries")
    ap.add_argument("--download-model", action="store_true",
                    help="Also download MinerU2.5-Pro-1.2B GGUF + mmproj into models/")
    ap.add_argument("--model-dest", type=pathlib.Path, default=MODEL_DEST)
    ap.add_argument("--quant", default="Q4_K_M", help="GGUF quant (Q4_K_M, Q6_K, Q8_0, f16)")
    ap.add_argument("--mmproj-quant", default="f16", help="mmproj quant (f16 or Q8_0)")
    ap.add_argument("--hf-endpoint", default="https://huggingface.co",
                    help="Hugging Face endpoint or mirror (e.g. https://hf-mirror.com)")
    args = ap.parse_args()

    if not args.skip_runtime:
        fetch_llama_runtime(args.backend, args.llama_dest)
    if args.download_model:
        fetch_mineru_gguf(args.model_dest, args.quant, args.mmproj_quant, args.hf_endpoint)
    return 0


if __name__ == "__main__":
    sys.exit(main())
