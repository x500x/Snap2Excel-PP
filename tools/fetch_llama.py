"""Fetch a complete llama.cpp Windows x64 SDK and MinerU2.5-Pro GGUF weights.

MinerU Standard and Advanced use MinerU2.5-Pro-1.2B VLM via llama.cpp (CPU + GPU).
This helper provisions third_party/llama so both the native in-process backend and
the subprocess backend work:

  1. bin/  - official ggml-org/llama.cpp Windows x64 release zip (cpu / vulkan / cuda12;
             the Vulkan & CUDA builds also run on CPU).
  2. include/ - matching llama.cpp/ggml/mtmd headers from the same release tag.
  3. lib/  - import libraries (llama.lib / mtmd.lib / ggml.lib) synthesized from the
             shipped DLLs with the MSVC toolchain (needed to link the native backend).
  4. Optionally the MinerU2.5-Pro-2605-1.2B GGUF weights (decoder + mmproj) into
     models/MinerU2.5-Pro-1.2B/.

Usage:
    python tools/fetch_llama.py --backend vulkan                 # runtime + headers + libs
    python tools/fetch_llama.py --backend vulkan --download-model
    python tools/fetch_llama.py --backend cuda --tag b13098 --download-model
    python tools/fetch_llama.py --skip-runtime --download-model
"""
import argparse
import io
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import urllib.request
import zipfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
LLAMA_ROOT = ROOT / "third_party" / "llama"
LLAMA_BIN_DEST = LLAMA_ROOT / "bin"
LLAMA_INCLUDE_DEST = LLAMA_ROOT / "include"
LLAMA_LIB_DEST = LLAMA_ROOT / "lib"
MODEL_DEST = ROOT / "models" / "MinerU2.5-Pro-1.2B"

GITHUB_API_RELEASES = "https://api.github.com/repos/ggml-org/llama.cpp/releases"
CONTENTS_HEADER_URL = "https://api.github.com/repos/ggml-org/llama.cpp/contents/{path}?ref={tag}"
HF_GGUF_REPO = "mradermacher/MinerU2.5-Pro-2605-1.2B-GGUF"

BACKEND_PATTERNS = {
    "cpu": ("win-cpu-x64.zip",),
    "vulkan": ("win-vulkan-x64.zip",),
    "cuda": ("win-cuda-12.4-x64.zip", "win-cuda-cu12.4-x64.zip", "win-cuda-cu12.2-x64.zip"),
}

# Headers required by the native backend (src/mineru_vlm.cpp) and their upstream paths.
HEADER_FILES = (
    "include/llama.h",
    "ggml/include/ggml.h",
    "ggml/include/ggml-backend.h",
    "ggml/include/ggml-alloc.h",
    "ggml/include/ggml-cpu.h",
    "ggml/include/ggml-opt.h",
    "ggml/include/gguf.h",
    "tools/mtmd/mtmd.h",
    "tools/mtmd/mtmd-helper.h",
)


def _request(url: str, accept: str = "") -> urllib.request.Request:
    headers = {"User-Agent": "Snap2Excel-PP/1.0"}
    if accept:
        headers["Accept"] = accept
    token = os.environ.get("GITHUB_TOKEN", "")
    if token:
        headers["Authorization"] = f"Bearer {token}"
    return urllib.request.Request(url, headers=headers)


def download_bytes(url: str) -> bytes:
    with urllib.request.urlopen(_request(url), timeout=300) as resp:
        return resp.read()


def download_file(url: str, dest: pathlib.Path) -> None:
    dest.parent.mkdir(parents=True, exist_ok=True)
    if dest.exists() and dest.stat().st_size > 0:
        print(f"[SKIP] {dest} already exists ({dest.stat().st_size} bytes)", flush=True)
        return
    print(f"Downloading {url} -> {dest}", flush=True)
    tmp = dest.with_suffix(dest.suffix + ".tmp")
    with urllib.request.urlopen(_request(url), timeout=600) as resp, open(tmp, "wb") as out:
        while True:
            chunk = resp.read(1 << 20)
            if not chunk:
                break
            out.write(chunk)
    tmp.replace(dest)
    print(f"[OK] Saved {dest} ({dest.stat().st_size} bytes)", flush=True)


def _pick_asset(release: dict, patterns, exclude_prefix: str = "",
                require_prefix: str = "") -> dict | None:
    for pat in patterns:
        for asset in release.get("assets", []):
            name = asset.get("name", "")
            if exclude_prefix and name.startswith(exclude_prefix):
                continue
            if require_prefix and not name.startswith(require_prefix):
                continue
            if name.endswith(pat):
                return asset
    return None


def _resolve_release(backend: str, tag: str) -> tuple[str, dict]:
    patterns = BACKEND_PATTERNS[backend]
    if tag:
        release = json.loads(download_bytes(f"{GITHUB_API_RELEASES}/tags/{tag}").decode("utf-8"))
        if not _pick_asset(release, patterns, exclude_prefix="cudart-"):
            raise SystemExit(f"Release {tag} has no asset matching {patterns}")
        return release.get("tag_name", tag), release
    # /releases/latest can point at a metadata-only stub, so page through recent
    # releases and return the newest asset that actually matches the backend.
    for page in range(1, 6):
        releases = json.loads(download_bytes(f"{GITHUB_API_RELEASES}?per_page=10&page={page}").decode("utf-8"))
        if not releases:
            break
        for release in releases:
            if _pick_asset(release, patterns, exclude_prefix="cudart-"):
                return release.get("tag_name", ""), release
    raise SystemExit(f"Could not find any Windows x64 llama.cpp asset matching {patterns}")


def _extract_asset(asset: dict, dest: pathlib.Path) -> None:
    print(f"Downloading {asset['name']} ({asset.get('size', 0)} bytes)...", flush=True)
    data = download_bytes(asset["browser_download_url"])
    dest.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(io.BytesIO(data)) as zf:
        for info in zf.infolist():
            if info.is_dir():
                continue
            base = pathlib.Path(info.filename).name
            if not base:
                continue
            (dest / base).write_bytes(zf.read(info))


def fetch_llama_runtime(backend: str, dest: pathlib.Path, tag: str) -> tuple[str, str]:
    print(f"Resolving llama.cpp ({backend}) release...", flush=True)
    resolved_tag, release = _resolve_release(backend, tag)
    patterns = BACKEND_PATTERNS[backend]
    chosen = _pick_asset(release, patterns, exclude_prefix="cudart-")
    if not chosen:
        raise SystemExit(f"Release {resolved_tag} has no asset matching {patterns}")
    _extract_asset(chosen, dest)

    # CUDA releases ship the CUDA runtime (cudart/cuBLAS) as a separate
    # "cudart-llama-..." asset; the main llama zip only has ggml-cuda.dll.
    if backend == "cuda":
        cudart = _pick_asset(release, patterns, require_prefix="cudart-")
        if cudart:
            _extract_asset(cudart, dest)
        else:
            print("[warn] no cudart-llama CUDA runtime asset found", flush=True)
    print(f"[OK] llama.cpp ({backend}) runtime extracted to {dest}", flush=True)
    return resolved_tag, chosen["name"]


def fetch_headers(tag: str, dest: pathlib.Path) -> None:
    if not tag:
        raise SystemExit("Cannot fetch headers without a release tag")
    dest.mkdir(parents=True, exist_ok=True)
    for path in HEADER_FILES:
        url = CONTENTS_HEADER_URL.format(path=path, tag=tag)
        with urllib.request.urlopen(_request(url, "application/vnd.github.raw"), timeout=120) as resp:
            data = resp.read()
        (dest / pathlib.Path(path).name).write_bytes(data)
        print(f"[OK] header {pathlib.Path(path).name} ({len(data)} bytes)", flush=True)


def _vcvars_path() -> str | None:
    env = os.environ.get("VCVARS64")
    if env and pathlib.Path(env).exists():
        return env
    vswhere = pathlib.Path(os.environ.get("ProgramFiles(x86)", "")) / "Microsoft Visual Studio/Installer/vswhere.exe"
    if vswhere.exists():
        out = subprocess.run(
            [str(vswhere), "-latest", "-products", "*",
             "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
             "-property", "installationPath"],
            capture_output=True, text=True,
        ).stdout.strip()
        if out:
            cand = pathlib.Path(out) / "VC/Auxiliary/Build/vcvars64.bat"
            if cand.exists():
                return str(cand)
    # Fall back to deriving the VS root from MSBuild.exe on PATH (matches build.bat).
    msbuild = shutil.which("MSBuild.exe")
    if msbuild:
        parts = pathlib.Path(msbuild).parts
        if "MSBuild" in parts:
            root = pathlib.Path(*parts[:parts.index("MSBuild")])
            cand = root / "VC/Auxiliary/Build/vcvars64.bat"
            if cand.exists():
                return str(cand)
    for root in (r"C:\Program Files\Microsoft Visual Studio\2022\Community",
                 r"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools",
                 r"D:\vs\2022\Community"):
        cand = pathlib.Path(root) / "VC/Auxiliary/Build/vcvars64.bat"
        if cand.exists():
            return str(cand)
    return None


def _run_vs(vcvars: str, command: str) -> subprocess.CompletedProcess:
    return subprocess.run(f'call "{vcvars}" >nul 2>&1 && {command}',
                          shell=True, capture_output=True, text=True)


def build_import_libs(bin_dir: pathlib.Path, lib_dir: pathlib.Path) -> bool:
    """Synthesize llama.lib / mtmd.lib / ggml.lib import libraries from the released DLLs."""
    if sys.platform != "win32":
        print("[SKIP] Import library synthesis requires Windows + MSVC.", flush=True)
        return False
    vcvars = _vcvars_path()
    if not vcvars:
        print("[SKIP] MSVC (vcvars64.bat) not found; cannot synthesize import libraries.", flush=True)
        return False
    lib_dir.mkdir(parents=True, exist_ok=True)
    ok = True
    for name in ("llama", "mtmd", "ggml"):
        dll = bin_dir / f"{name}.dll"
        if not dll.exists():
            print(f"[SKIP] {dll} missing", flush=True)
            ok = False
            continue
        dump = _run_vs(vcvars, f'dumpbin /exports "{dll}"').stdout
        names, started = [], False
        for line in dump.splitlines():
            low = line.lower()
            if "ordinal" in low and "name" in low:
                started = True
                continue
            if not started:
                continue
            toks = line.split()
            nm = toks[3] if len(toks) >= 4 and toks[0].isdigit() else (
                toks[2] if len(toks) == 3 and toks[0].isdigit() else None)
            if nm and re.match(r"^[A-Za-z_]\w*$", nm):
                names.append(nm)
        if not names:
            print(f"[WARN] no C exports parsed from {dll.name}", flush=True)
            ok = False
            continue
        def_file = lib_dir / f"{name}.def"
        def_file.write_text(f"LIBRARY {name}.dll\nEXPORTS\n" + "\n".join(names) + "\n")
        out_lib = lib_dir / f"{name}.lib"
        res = _run_vs(vcvars, f'lib /nologo /def:"{def_file}" /machine:x64 /out:"{out_lib}"')
        if out_lib.exists():
            print(f"[OK] {out_lib.name} ({len(names)} symbols)", flush=True)
        else:
            print(f"[ERR] lib failed for {name}: {res.stdout}\n{res.stderr}", flush=True)
            ok = False
    return ok


def fetch_mineru_gguf(dest: pathlib.Path, quant: str, mmproj_quant: str, hf_endpoint: str) -> None:
    base = hf_endpoint.rstrip("/")
    model_file = f"MinerU2.5-Pro-2605-1.2B.{quant}.gguf"
    mmproj_file = f"MinerU2.5-Pro-2605-1.2B.mmproj-{mmproj_quant}.gguf"
    download_file(f"{base}/{HF_GGUF_REPO}/resolve/main/{model_file}", dest / model_file)
    download_file(f"{base}/{HF_GGUF_REPO}/resolve/main/{mmproj_file}", dest / mmproj_file)
    print(f"[OK] MinerU2.5-Pro-1.2B GGUF ready under {dest}", flush=True)


def main() -> int:
    ap = argparse.ArgumentParser(description="Fetch llama.cpp SDK (runtime+headers+libs) and MinerU2.5-Pro GGUF.")
    ap.add_argument("--backend", choices=["cpu", "vulkan", "cuda"], default="vulkan",
                    help="llama.cpp Windows x64 runtime backend (vulkan/cuda also support CPU)")
    ap.add_argument("--llama-dest", type=pathlib.Path, default=LLAMA_BIN_DEST)
    ap.add_argument("--include-dest", type=pathlib.Path, default=LLAMA_INCLUDE_DEST)
    ap.add_argument("--lib-dest", type=pathlib.Path, default=LLAMA_LIB_DEST)
    ap.add_argument("--tag", default="",
                    help="Pin a specific llama.cpp release tag (e.g. b13098); default = newest with assets")
    ap.add_argument("--skip-runtime", action="store_true",
                    help="Only download GGUF model weights without llama.cpp binaries")
    ap.add_argument("--skip-headers", action="store_true", help="Do not fetch llama/ggml/mtmd headers")
    ap.add_argument("--skip-import-libs", action="store_true",
                    help="Do not synthesize llama.lib/mtmd.lib/ggml.lib from the DLLs")
    ap.add_argument("--download-model", action="store_true",
                    help="Also download MinerU2.5-Pro-1.2B GGUF + mmproj into models/")
    ap.add_argument("--model-dest", type=pathlib.Path, default=MODEL_DEST)
    ap.add_argument("--quant", default="Q4_K_M", help="GGUF quant (Q4_K_M, Q6_K, Q8_0, f16)")
    ap.add_argument("--mmproj-quant", default="f16", help="mmproj quant (f16 or Q8_0)")
    ap.add_argument("--hf-endpoint", default="https://huggingface.co",
                    help="Hugging Face endpoint or mirror (e.g. https://hf-mirror.com)")
    args = ap.parse_args()

    if not args.skip_runtime:
        tag, _ = fetch_llama_runtime(args.backend, args.llama_dest, args.tag)
        if not args.skip_headers:
            fetch_headers(tag or args.tag, args.include_dest)
        if not args.skip_import_libs:
            build_import_libs(args.llama_dest, args.lib_dest)
    if args.download_model:
        fetch_mineru_gguf(args.model_dest, args.quant, args.mmproj_quant, args.hf_endpoint)
    return 0


if __name__ == "__main__":
    sys.exit(main())
