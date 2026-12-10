"""Build differential update packages (S2ED v1 binary delta + file-level diff).

Given a previous release (directory of release zips) and the current release's
per-variant file trees, this module produces compact per-variant differential
update archives:

    Snap2Excel-PP-diff-<from>-to-<to>-<variant>.zip

Each diff archive contains:
  - diff-manifest.json   format version, from/to versions, variant id, and
                         per-file operations ("patch", "replace", "delete")
  - files/<rel>          full copies for added or small/unpatchable files
  - patches/<rel>.s2ed   S2ED v1 binary deltas for modified files when the
                         compressed delta is smaller than the compressed file

Unchanged files (identical SHA-256) are omitted completely, so users on any of
the 4 variants (win64, cuda-vlm, cuda-ocr, cuda-full) only download what
actually changed without overwriting their CUDA OCR / VLM runtimes.

Can be imported by scripts/package_release.py or invoked standalone:
    python scripts/build_diff.py \\
        --prev-dir build/prev-release \\
        --curr-dir build/release \\
        --out-dir build/release
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import struct
import sys
import zipfile
import zlib
from dataclasses import dataclass
from pathlib import Path
from typing import Dict, Iterable, List, Optional, Tuple

S2ED_MAGIC = b"S2ED"
S2ED_VERSION = 1
OP_END = 0x00
OP_COPY = 0x01
OP_ADD = 0x02
OP_DIFF_COPY = 0x03

# Anchor window size for block matching. 32 bytes gives fast indexing and good
# alignment on x64 PE binaries without excessive hash collisions.
_ANCHOR = 32
_MAX_BUCKET = 4
_DIFF_BRIDGE_LOOKAHEAD = 24
_DIFF_BRIDGE_MATCH_MIN = 8
_MIN_BINARY_DIFF_BYTES = 4096              # small files (<4 KiB) are always stored as replace
_MAX_BINARY_DIFF_BYTES = 64 * 1024 * 1024  # 64 MiB cap for in-memory binary diffing


@dataclass
class FileSource:
    """Lazy file handle backed by a disk Path, a (zip_path, member) pair, or raw bytes."""
    path: Optional[Path] = None
    zip_ref: Optional[Tuple[Path, str]] = None
    raw: Optional[bytes] = None
    _sha256: Optional[str] = None
    _size: Optional[int] = None

    def size(self) -> int:
        if self._size is not None:
            return self._size
        if self.raw is not None:
            self._size = len(self.raw)
        elif self.path is not None:
            self._size = self.path.stat().st_size
        elif self.zip_ref is not None:
            zp, member = self.zip_ref
            with zipfile.ZipFile(zp, "r") as z:
                self._size = z.getinfo(member).file_size
        else:
            self._size = 0
        return self._size

    def sha256(self) -> str:
        if self._sha256 is not None:
            return self._sha256
        h = hashlib.sha256()
        total = 0
        if self.raw is not None:
            h.update(self.raw)
            total = len(self.raw)
        elif self.path is not None:
            with open(self.path, "rb") as f:
                for chunk in iter(lambda: f.read(1 << 20), b""):
                    h.update(chunk)
                    total += len(chunk)
        elif self.zip_ref is not None:
            zp, member = self.zip_ref
            with zipfile.ZipFile(zp, "r") as z:
                with z.open(member, "r") as f:
                    for chunk in iter(lambda: f.read(1 << 20), b""):
                        h.update(chunk)
                        total += len(chunk)
        self._sha256 = h.hexdigest()
        self._size = total
        return self._sha256

    def read_bytes(self) -> bytes:
        if self.raw is not None:
            return self.raw
        if self.path is not None:
            return self.path.read_bytes()
        if self.zip_ref is not None:
            zp, member = self.zip_ref
            with zipfile.ZipFile(zp, "r") as z:
                return z.read(member)
        return b""

    def write_into_zip(self, zf: zipfile.ZipFile, arcname: str) -> None:
        arcname = arcname.replace("\\", "/")
        if self.path is not None:
            zf.write(self.path, arcname)
        elif self.raw is not None:
            zf.writestr(arcname, self.raw)
        elif self.zip_ref is not None:
            zp, member = self.zip_ref
            with zipfile.ZipFile(zp, "r") as src_z:
                with src_z.open(member, "r") as src_f, zf.open(arcname, "w") as dst_f:
                    for chunk in iter(lambda: src_f.read(1 << 20), b""):
                        dst_f.write(chunk)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def encode_binary_delta(old: bytes, new: bytes) -> bytes:
    """Encode a S2ED v1 binary delta transforming `old` into `new`."""
    old_len = len(old)
    new_len = len(new)
    out = bytearray()
    out += struct.pack("<4sIQQ", S2ED_MAGIC, S2ED_VERSION, old_len, new_len)

    if new_len == 0:
        out.append(OP_END)
        return bytes(out)

    if old_len < _ANCHOR or new_len < _ANCHOR:
        out += struct.pack("<BI", OP_ADD, new_len)
        out += new
        out.append(OP_END)
        return bytes(out)

    # Index non-overlapping _ANCHOR-byte blocks from `old`.
    index: Dict[bytes, List[int]] = {}
    for pos in range(0, old_len - _ANCHOR + 1, _ANCHOR):
        key = old[pos:pos + _ANCHOR]
        bucket = index.get(key)
        if bucket is None:
            index[key] = [pos]
        elif len(bucket) < _MAX_BUCKET:
            bucket.append(pos)

    def emit_add(start: int, end: int) -> None:
        length = end - start
        if length <= 0:
            return
        out.append(OP_ADD)
        out.extend(struct.pack("<I", length))
        out.extend(new[start:end])

    def emit_copy(old_off: int, length: int) -> None:
        if length <= 0:
            return
        out.append(OP_COPY)
        out.extend(struct.pack("<QI", old_off, length))

    def emit_diff_copy(old_off: int, new_off: int, length: int) -> None:
        if length <= 0:
            return
        out.append(OP_DIFF_COPY)
        out.extend(struct.pack("<QI", old_off, length))
        out.extend((new[new_off + i] - old[old_off + i]) & 0xFF for i in range(length))

    lit_start = 0
    pos = 0
    limit = new_len - _ANCHOR

    while pos <= limit:
        candidates = index.get(new[pos:pos + _ANCHOR])
        if not candidates:
            pos += 1
            continue

        # Pick the candidate with the longest forward match.
        best_old = -1
        best_fwd = 0
        for cand in candidates:
            # Quick check beyond the anchor.
            fwd = _ANCHOR
            max_fwd = min(old_len - cand, new_len - pos)
            while fwd < max_fwd and old[cand + fwd] == new[pos + fwd]:
                fwd += 1
            if fwd > best_fwd:
                best_fwd = fwd
                best_old = cand

        if best_old < 0:
            pos += 1
            continue

        # Extend backward into the pending literal range.
        bwd = 0
        max_bwd = min(best_old, pos - lit_start)
        while bwd < max_bwd and old[best_old - 1 - bwd] == new[pos - 1 - bwd]:
            bwd += 1

        match_old = best_old - bwd
        match_new = pos - bwd
        match_len = bwd + best_fwd

        # Flush any preceding literals.
        emit_add(lit_start, match_new)

        # Emit exact COPY, and check whether small in-place edits (such as shifted
        # relative addresses in PE code) follow immediately so we can bridge them
        # with DIFF_COPY rather than breaking alignment.
        cur_old = match_old
        cur_new = match_new
        exact_len = match_len

        while True:
            emit_copy(cur_old, exact_len)
            cur_old += exact_len
            cur_new += exact_len

            # Look ahead up to _DIFF_BRIDGE_LOOKAHEAD bytes at the same alignment.
            rem_old = old_len - cur_old
            rem_new = new_len - cur_new
            rem = min(rem_old, rem_new)
            if rem <= _DIFF_BRIDGE_MATCH_MIN:
                break

            # Count consecutive mismatching bytes, then check if an aligned run follows.
            diff_span = 0
            max_span = min(_DIFF_BRIDGE_LOOKAHEAD, rem)
            while diff_span < max_span and old[cur_old + diff_span] != new[cur_new + diff_span]:
                diff_span += 1
            if diff_span == 0 or diff_span >= max_span:
                break

            # Verify that enough aligned matching bytes follow the mismatch.
            next_match = 0
            while (diff_span + next_match < rem and
                   old[cur_old + diff_span + next_match] == new[cur_new + diff_span + next_match]):
                next_match += 1
            if next_match < _DIFF_BRIDGE_MATCH_MIN:
                break

            emit_diff_copy(cur_old, cur_new, diff_span)
            cur_old += diff_span
            cur_new += diff_span
            exact_len = next_match

        pos = cur_new
        lit_start = pos

    emit_add(lit_start, new_len)
    out.append(OP_END)
    return bytes(out)


def apply_binary_delta(old: bytes, delta: bytes) -> bytes:
    """Reference S2ED v1 decoder in Python (used to self-verify every generated patch)."""
    if len(delta) < 24:
        raise ValueError("delta header truncated")
    magic, version, old_size, new_size = struct.unpack_from("<4sIQQ", delta, 0)
    if magic != S2ED_MAGIC or version != S2ED_VERSION:
        raise ValueError(f"invalid S2ED header: {magic!r} v{version}")
    if len(old) != old_size:
        raise ValueError(f"old size mismatch: {len(old)} != {old_size}")

    pos = 24
    out = bytearray()
    while pos < len(delta):
        op = delta[pos]
        pos += 1
        if op == OP_END:
            if len(out) != new_size:
                raise ValueError(f"new size mismatch: {len(out)} != {new_size}")
            return bytes(out)
        if op == OP_COPY:
            off, length = struct.unpack_from("<QI", delta, pos)
            pos += 12
            if off + length > old_size:
                raise ValueError("COPY out of bounds")
            out += old[off:off + length]
        elif op == OP_ADD:
            (length,) = struct.unpack_from("<I", delta, pos)
            pos += 4
            if pos + length > len(delta):
                raise ValueError("ADD out of bounds")
            out += delta[pos:pos + length]
            pos += length
        elif op == OP_DIFF_COPY:
            off, length = struct.unpack_from("<QI", delta, pos)
            pos += 12
            if off + length > old_size or pos + length > len(delta):
                raise ValueError("DIFF_COPY out of bounds")
            diff = delta[pos:pos + length]
            pos += length
            out += bytes((old[off + i] + diff[i]) & 0xFF for i in range(length))
        else:
            raise ValueError(f"unknown S2ED opcode 0x{op:02x}")
    raise ValueError("delta missing OP_END")


def load_zip_entries(zip_path: Path, unwrap_single_root: bool = False) -> Dict[str, FileSource]:
    """Return {relative_posix_path: FileSource} for all regular files inside `zip_path`."""
    entries: List[str] = []
    with zipfile.ZipFile(zip_path, "r") as z:
        for info in z.infolist():
            if info.is_dir():
                continue
            name = info.filename.replace("\\", "/").lstrip("/")
            if name.startswith("./"):
                name = name[2:]
            if name:
                entries.append(name)

    prefix = ""
    if unwrap_single_root and entries:
        tops = {e.split("/", 1)[0] for e in entries if "/" in e}
        has_root_file = any("/" not in e for e in entries)
        if not has_root_file and len(tops) == 1:
            prefix = next(iter(tops)) + "/"

    result: Dict[str, FileSource] = {}
    for member in entries:
        rel = member[len(prefix):] if prefix and member.startswith(prefix) else member
        if not rel or rel.endswith("/"):
            continue
        result[rel] = FileSource(zip_ref=(zip_path, member))
    return result


def infer_version_from_release_dir(release_dir: Path) -> Optional[str]:
    """Infer the release version from update.json or the main zip's top-level folder."""
    upd = release_dir / "update.json"
    if upd.is_file():
        try:
            data = json.loads(upd.read_text(encoding="utf-8"))
            ver = str(data.get("version", "")).strip()
            if ver:
                return ver
        except Exception:
            pass
    main_zip = release_dir / "Snap2Excel-PP-win64.zip"
    if main_zip.is_file():
        try:
            with zipfile.ZipFile(main_zip, "r") as z:
                for info in z.infolist():
                    top = info.filename.replace("\\", "/").split("/", 1)[0]
                    if top.startswith("Snap2Excel-PP-"):
                        ver = top[len("Snap2Excel-PP-"):].strip()
                        if ver:
                            return ver
        except Exception:
            pass
    return None


def load_variant_trees_from_release_dir(release_dir: Path) -> Dict[str, Dict[str, FileSource]]:
    """Reconstruct per-variant file trees from a release folder's modular zip assets.

    Overlay composition mirrors package_release.py:
      - win64:     Snap2Excel-PP-win64.zip
      - cuda-vlm:  win64 + Snap2Excel-PP-cuda-vlm.zip
      - cuda-ocr:  win64 + Snap2Excel-PP-cuda-ocr.zip  (GPU Paddle replaces CPU Paddle)
      - cuda-full: win64 + Snap2Excel-PP-cuda-ocr.zip + Snap2Excel-PP-cuda-vlm.zip
    """
    main_zip = release_dir / "Snap2Excel-PP-win64.zip"
    if not main_zip.is_file():
        return {}

    base = load_zip_entries(main_zip, unwrap_single_root=True)
    trees: Dict[str, Dict[str, FileSource]] = {"win64": base}

    vlm_zip = release_dir / "Snap2Excel-PP-cuda-vlm.zip"
    ocr_zip = release_dir / "Snap2Excel-PP-cuda-ocr.zip"
    vlm_overlay = load_zip_entries(vlm_zip, unwrap_single_root=False) if vlm_zip.is_file() else None
    ocr_overlay = load_zip_entries(ocr_zip, unwrap_single_root=False) if ocr_zip.is_file() else None

    if vlm_overlay is not None:
        t = dict(base)
        t.update(vlm_overlay)
        trees["cuda-vlm"] = t

    if ocr_overlay is not None:
        t = dict(base)
        t.update(ocr_overlay)
        trees["cuda-ocr"] = t

    if ocr_overlay is not None and vlm_overlay is not None:
        t = dict(base)
        t.update(ocr_overlay)
        t.update(vlm_overlay)
        trees["cuda-full"] = t

    return trees


def build_variant_diff(
    from_version: str,
    to_version: str,
    variant: str,
    prev_files: Dict[str, FileSource],
    curr_files: Dict[str, FileSource],
    out_zip: Path,
    full_size_limit: Optional[int] = None,
    max_binary_diff_bytes: int = _MAX_BINARY_DIFF_BYTES,
) -> Optional[dict]:
    """Generate a verified differential update zip for one variant.

    Returns the update.json diff entry dict, or None if there are no changes or
    the resulting diff is not meaningfully smaller than `full_size_limit`.
    """
    entries: List[dict] = []
    # Pending zip writes: (arcname, FileSource or bytes)
    payloads: List[Tuple[str, object]] = []

    all_paths = sorted(set(prev_files.keys()) | set(curr_files.keys()))
    for rel in all_paths:
        prev_src = prev_files.get(rel)
        curr_src = curr_files.get(rel)

        if curr_src is None:
            entries.append({"path": rel, "op": "delete"})
            continue

        new_sha = curr_src.sha256()
        new_size = curr_src.size()

        if prev_src is None:
            arc = f"files/{rel}"
            entries.append({
                "path": rel,
                "op": "replace",
                "file": arc,
                "new_sha256": new_sha,
                "new_size": new_size,
            })
            payloads.append((arc, curr_src))
            continue

        old_sha = prev_src.sha256()
        old_size = prev_src.size()
        if old_sha == new_sha and old_size == new_size:
            continue  # unchanged

        # Modified file: try S2ED binary delta when within size cap.
        use_patch = False
        delta_bytes: Optional[bytes] = None
        if _MIN_BINARY_DIFF_BYTES <= max(old_size, new_size) <= max_binary_diff_bytes and old_size > 0 and new_size > 0:
            old_bytes = prev_src.read_bytes()
            new_bytes = curr_src.read_bytes()
            candidate = encode_binary_delta(old_bytes, new_bytes)
            # Self-verify before accepting.
            if apply_binary_delta(old_bytes, candidate) != new_bytes:
                raise RuntimeError(f"S2ED self-verification failed for {rel}")
            comp_delta = len(zlib.compress(candidate, 6))
            comp_full = len(zlib.compress(new_bytes, 6))
            if comp_delta < int(comp_full * 0.85):
                use_patch = True
                delta_bytes = candidate

        if use_patch and delta_bytes is not None:
            arc = f"patches/{rel}.s2ed"
            entries.append({
                "path": rel,
                "op": "patch",
                "patch": arc,
                "old_sha256": old_sha,
                "old_size": old_size,
                "new_sha256": new_sha,
                "new_size": new_size,
            })
            payloads.append((arc, delta_bytes))
        else:
            arc = f"files/{rel}"
            entries.append({
                "path": rel,
                "op": "replace",
                "file": arc,
                "new_sha256": new_sha,
                "new_size": new_size,
            })
            payloads.append((arc, curr_src))

    if not entries:
        return None

    manifest = {
        "format": 1,
        "from_version": from_version,
        "to_version": to_version,
        "variant": variant,
        "entries": entries,
    }

    out_zip.parent.mkdir(parents=True, exist_ok=True)
    if out_zip.exists():
        out_zip.unlink()

    with zipfile.ZipFile(out_zip, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as z:
        z.writestr(
            "diff-manifest.json",
            json.dumps(manifest, ensure_ascii=False, indent=2) + "\n",
        )
        for arc, data in payloads:
            if isinstance(data, FileSource):
                data.write_into_zip(z, arc)
            else:
                z.writestr(arc.replace("\\", "/"), data)

    diff_size = out_zip.stat().st_size
    if full_size_limit is not None and diff_size >= int(full_size_limit * 0.90):
        out_zip.unlink()
        return None

    return {
        "from": from_version,
        "zip": out_zip.name,
        "sha256": sha256_file(out_zip),
        "size": diff_size,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="Build per-variant differential update zips.")
    ap.add_argument("--prev-dir", type=Path, required=True,
                    help="Directory containing previous release zips")
    ap.add_argument("--curr-dir", type=Path, required=True,
                    help="Directory containing current release zips")
    ap.add_argument("--out-dir", type=Path, default=None,
                    help="Output directory for diff zips (defaults to --curr-dir)")
    ap.add_argument("--from-version", default="",
                    help="Previous version string (auto-detected if omitted)")
    ap.add_argument("--to-version", default="",
                    help="Current version string (auto-detected if omitted)")
    args = ap.parse_args()

    out_dir = args.out_dir or args.curr_dir
    from_ver = args.from_version or infer_version_from_release_dir(args.prev_dir) or ""
    to_ver = args.to_version or infer_version_from_release_dir(args.curr_dir) or ""
    if not from_ver or not to_ver:
        print("[X] could not determine --from-version / --to-version", file=sys.stderr)
        return 1
    if from_ver == to_ver:
        print(f"[i] skipping diff: from_version == to_version ({from_ver})")
        return 0

    prev_trees = load_variant_trees_from_release_dir(args.prev_dir)
    curr_trees = load_variant_trees_from_release_dir(args.curr_dir)
    if not prev_trees or not curr_trees:
        print("[X] missing Snap2Excel-PP-win64.zip in prev-dir or curr-dir", file=sys.stderr)
        return 1

    for variant in ("win64", "cuda-vlm", "cuda-ocr", "cuda-full"):
        if variant not in prev_trees or variant not in curr_trees:
            continue
        out_zip = out_dir / f"Snap2Excel-PP-diff-{from_ver}-to-{to_ver}-{variant}.zip"
        info = build_variant_diff(
            from_ver, to_ver, variant, prev_trees[variant], curr_trees[variant], out_zip
        )
        if info:
            print(f"[ok] {info['zip']} ({info['size']/1e6:.2f} MB) sha256={info['sha256'][:12]}...")
        else:
            print(f"[i] no diff generated for {variant}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
