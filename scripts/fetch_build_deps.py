"""Provision the build-only dependencies that are gitignored.

Downloads the official CPU Paddle Inference 3.2.2 Windows package and lays it out
the way build.bat / build_gui.bat / CMake expect:

  third_party/paddle/include, third_party/paddle/lib
  third_party/third_party/install/{onednn,mklml}/lib

Usage:
    python scripts/fetch_build_deps.py
"""
import argparse
import shutil
import subprocess
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DL = ROOT / "out" / "deps"
PADDLE_CPU_URL = (
    "https://paddle-inference-lib.bj.bcebos.com/3.2.2/cxx_c/Windows/CPU/"
    "x86-64_avx-mkl-vs2019/paddle_inference.zip"
)


def curl(url: str, dest: Path) -> None:
    dest.parent.mkdir(parents=True, exist_ok=True)
    if dest.is_file() and dest.stat().st_size > 0:
        print(f"[skip] {dest.name}")
        return
    tmp = dest.with_suffix(dest.suffix + ".tmp")
    print(f"[get ] {url}")
    cmd = ["curl", "-L", "--retry", "8", "--retry-delay", "5", "--retry-all-errors",
           "--max-time", "1800", "-o", str(tmp), url]
    if subprocess.run(cmd).returncode != 0:
        raise SystemExit(f"download failed: {url}")
    tmp.replace(dest)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--keep-archive", action="store_true")
    args = ap.parse_args()

    paddle = ROOT / "third_party" / "paddle"
    if (paddle / "lib" / "paddle_inference.dll").is_file():
        print("[skip] third_party/paddle already provisioned")
        return 0

    DL.mkdir(parents=True, exist_ok=True)
    archive = DL / "paddle_inference_cpu.zip"
    curl(PADDLE_CPU_URL, archive)

    extract = DL / "paddle_cpu"
    if extract.exists():
        shutil.rmtree(extract)
    with zipfile.ZipFile(archive) as z:
        z.extractall(extract)

    src_paddle = extract / "paddle"
    src_third = extract / "third_party" / "install"
    if not src_paddle.is_dir():
        raise SystemExit("unexpected Paddle package layout: missing paddle/")
    if paddle.exists():
        shutil.rmtree(paddle)
    shutil.copytree(src_paddle, paddle)

    dst_install = ROOT / "third_party" / "third_party" / "install"
    for name in ("onednn", "mklml"):
        src = src_third / name
        if src.is_dir():
            dst = dst_install / name
            if dst.exists():
                shutil.rmtree(dst)
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copytree(src, dst)

    if not args.keep_archive:
        archive.unlink()
        shutil.rmtree(extract)
    print("[ok  ] third_party/paddle provisioned")
    return 0


if __name__ == "__main__":
    sys.exit(main())
