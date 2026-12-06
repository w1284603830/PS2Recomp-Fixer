# Adapted from exoteric33/ps2-native-recomp f6d3068 (MIT). See THIRD_PARTY.md.
"""Build PS2PACK1/2 archives for a supplied compatible runner and extracted virtual disc."""

from __future__ import annotations

import collections
import concurrent.futures
import hashlib
import json
import os
import shutil
import stat
import struct
import time
import zlib
from .iso9660 import is_inside_directory
from typing import Callable, Dict, List, Optional, Tuple

BUNDLE_MAGIC = b"PS2PACK1"     # every offset is a byte offset in the file (packs of before; written with store=True)
BUNDLE_MAGIC_V2 = b"PS2PACK2"  # the disc's files in compressed blocks; runners of before refuse it

KIND_ASSET = 0
KIND_DISC_SPAN = 1
KIND_BLOCK_INDEX = 2           # PS2PACK2: where the block index lies; its disk_offset is the packed stream's length
FLAG_PACKED = 1                # a TOC entry whose bundle_offset is an offset in the packed stream

# PS2PACK2: the disc's files form one stream, cut into blocks of BLOCK_SIZE bytes; each block is compressed on its own with raw
# deflate (zlib) at level 1, or stored as it is when that saves less than 3 % (films and sound that are compressed already).
# Identical blocks share their stored bytes. Each block can be read independently.
BLOCK_SIZE = 128 * 1024
DEFLATE_LEVEL = 1
STORE_IF_SAVES_LESS = 3        # percent
CODEC_STORED = 0
CODEC_DEFLATE = 1
BLOCK_INDEX_HEADER = struct.Struct("<4sIII")  # "BLK1", block size, block count, 0 (Ps2BundleBlockIndexHeader)
BLOCK_ENTRY = struct.Struct("<QIB3x")         # offset, stored length, codec (Ps2BundleBlock)
assert BLOCK_INDEX_HEADER.size == 16 and BLOCK_ENTRY.size == 16

# Matches `struct Ps2BundleFooter` in `runtime/include/ps2/disc_bundle.hpp` (64 bytes)
FOOTER_STRUCT = struct.Struct("<8sQQQQII16s")
# Matches `struct Ps2BundleTocEntryHeader` in `runtime/include/ps2/disc_bundle.hpp` (32 bytes)
TOC_ENTRY_STRUCT = struct.Struct("<BBHIQQQ")

assert FOOTER_STRUCT.size == 64
assert TOC_ENTRY_STRUCT.size == 32

# Windows refuses to start a program file of 4 GiB or more ("This app can't run on your PC", ERROR_BAD_EXE_FORMAT), whatever is
# inside it: measured on Windows 11 (build 26200) with a small program padded to 4,294,967,295 bytes (starts) and 4,294,967,296
# bytes (refused). A Windows pack that would reach that size is split: the program keeps only the runner and ends with
# <data file name> <u32 name length> "PS2PACKS"; the payload goes into <name>.ps2pack beside it, with the same offsets (the
# reader accesses that file at offset - bundle_start).
WINDOWS_PROGRAM_LIMIT = (1 << 32) - 1
SPLIT_MAGIC = b"PS2PACKS"
DATA_SUFFIX = ".ps2pack"

# Disc files are copied in pieces of this size; a piece that is all zero bytes is left out of the pack (the runtime reads zeros
# where no span lies). Many discs carry big dummy files of zeros that push the game's data outward on the DVD.
ZERO_PIECE = 1 << 20
_ZEROS = bytes(ZERO_PIECE)


def data_file_path(output_path: str) -> str:
    """The data file of a split Windows pack: <output without .exe>.ps2pack, beside it."""
    stem = output_path[:-4] if output_path.lower().endswith(".exe") else output_path
    return stem + DATA_SUFFIX


def part_file_path(output_path: str) -> str:
    """Where a pack is written before it is known whether it is one file or two: <name>.ps2pack.part, renamed at the end."""
    return data_file_path(output_path) + ".part"


def pack_threads() -> int:
    """Threads that compress blocks: PS2_JOBS when it is set (as for builds), else the cores, at most 8."""
    try:
        jobs = int(os.environ.get("PS2_JOBS", "") or 0)
    except ValueError:
        jobs = 0
    return max(1, jobs or min(8, os.cpu_count() or 1))


def _pack_block(raw: bytes, level: int) -> Tuple[bytes, int, bytes, int]:
    """One block: (fingerprint, codec, stored bytes, raw length). zlib and blake2b let go of Python's lock while they work, so
    blocks compress on several threads at once."""
    digest = hashlib.blake2b(raw, digest_size=16).digest()
    c = zlib.compressobj(level, zlib.DEFLATED, -15)
    packed = c.compress(raw) + c.flush()
    if len(packed) * 100 > len(raw) * (100 - STORE_IF_SAVES_LESS):
        return digest, CODEC_STORED, raw, len(raw)
    return digest, CODEC_DEFLATE, packed, len(raw)


class _BlockStream:
    """The packed stream of a PS2PACK2 pack: written like a file (tell() is the position in the uncompressed stream), cut into
    blocks that a thread pool compresses; the stored bytes go to `out` in order, the index is kept in `blocks`."""

    def __init__(self, out, block_size: int = BLOCK_SIZE, threads: Optional[int] = None, level: int = DEFLATE_LEVEL) -> None:
        self.out = out
        self.block_size = block_size
        self.level = level
        self.pos = 0
        self.buf = bytearray()
        threads = threads or pack_threads()
        self.pool = concurrent.futures.ThreadPoolExecutor(max_workers=threads)
        self.pending: collections.deque = collections.deque()
        self.max_pending = threads * 4
        self.blocks: List[Tuple[int, int, int]] = []  # (offset, stored length, codec)
        self.seen: Dict[bytes, Tuple[int, int, int]] = {}
        self.stored_blocks = 0
        self.shared_blocks = 0
        self.stored_bytes = 0  # bytes written to the file

    def tell(self) -> int:
        return self.pos

    def write(self, data: bytes) -> int:
        self.buf += data
        self.pos += len(data)
        bs = self.block_size
        if len(self.buf) >= bs:
            view = memoryview(self.buf)
            whole = len(self.buf) // bs * bs
            for at in range(0, whole, bs):
                self._submit(bytes(view[at:at + bs]))
            view.release()
            del self.buf[:whole]
        return len(data)

    def _submit(self, raw: bytes) -> None:
        self.pending.append(self.pool.submit(_pack_block, raw, self.level))
        while len(self.pending) > self.max_pending:
            self._drain_one()

    def _drain_one(self) -> None:
        digest, codec, data, _raw_len = self.pending.popleft().result()
        entry = self.seen.get(digest)
        if entry is None:
            entry = (self.out.tell(), len(data), codec)
            self.out.write(data)
            self.seen[digest] = entry
            self.stored_bytes += len(data)
        else:
            self.shared_blocks += 1
        if codec == CODEC_STORED:
            self.stored_blocks += 1
        self.blocks.append(entry)

    def close(self) -> None:
        try:
            if self.buf:
                self._submit(bytes(self.buf))
                self.buf = bytearray()
            while self.pending:
                self._drain_one()
        finally:
            self.pool.shutdown(wait=True, cancel_futures=True)

    def index_bytes(self) -> bytes:
        head = BLOCK_INDEX_HEADER.pack(b"BLK1", self.block_size, len(self.blocks), 0)
        return head + b"".join(BLOCK_ENTRY.pack(off, n, codec) for off, n, codec in self.blocks)


class _Progress:
    """Prints how much of the disc's data is in the pack, about every 2 %, for the app's bar ("[ps2-bundler] packing ...")."""

    def __init__(self, total: int) -> None:
        self.total = max(1, total)
        self.done = 0
        self.shown = -1

    def __call__(self, n: int) -> None:
        self.done += n
        pct = min(100, self.done * 100 // self.total)
        if pct >= self.shown + 2 or (pct == 100 and self.shown != 100):
            self.shown = pct
            print(f"[ps2-bundler] packing the disc data: {pct} % ({self.done >> 20} of {self.total >> 20} MiB)", flush=True)


class _OffsetWriter:
    """A file whose tell() counts from `base`: the payload of a split pack keeps the offsets it would have after the runner."""

    def __init__(self, f, base: int) -> None:
        self.f = f
        self.base = base

    def tell(self) -> int:
        return self.base + self.f.tell()

    def write(self, data: bytes) -> int:
        return self.f.write(data)


def _copy_disc_file_into_bundle(src_path: str, dst_file, progress: Optional[Callable[[int], None]] = None) -> List[Tuple[int, int, int]]:
    """Copies one disc file, 2048-aligned, leaving out pieces of zeros. Returns its spans: (offset in the file, bundle offset, length)."""
    _align_up_file(dst_file, 2048)
    spans: List[Tuple[int, int, int]] = []
    file_off = 0
    run: Optional[List[int]] = None  # [file offset, bundle offset, length] of the span being written
    with open(src_path, "rb") as sf:
        while True:
            chunk = sf.read(ZERO_PIECE)
            if not chunk:
                break
            if progress:
                progress(len(chunk))
            if chunk == _ZEROS[: len(chunk)]:
                if run:
                    spans.append((run[0], run[1], run[2]))
                    run = None
            else:
                if run is None:
                    run = [file_off, dst_file.tell(), 0]
                dst_file.write(chunk)
                run[2] += len(chunk)
            file_off += len(chunk)
    if run:
        spans.append((run[0], run[1], run[2]))
    return spans


def _detect_binary_os(binary_path: str) -> str:
    """Detect target OS ('windows', 'linux', or 'macos') from executable header or extension."""
    try:
        with open(binary_path, "rb") as f:
            magic = f.read(4)
        if magic.startswith(b"MZ"):
            return "windows"
        if magic == b"\x7fELF":
            return "linux"
        if magic in (
            b"\xfe\xed\xfa\xce",
            b"\xfe\xed\xfa\xcf",
            b"\xce\xfa\xed\xfe",
            b"\xcf\xfa\xed\xfe",
        ):
            return "macos"
    except OSError:
        pass
    if binary_path.lower().endswith(".exe"):
        return "windows"
    return "linux"


def _align_up_file(f, align: int) -> int:
    pos = f.tell()
    rem = pos % align
    if rem != 0:
        pad = align - rem
        f.write(b"\x00" * pad)
        pos += pad
    return pos


def _copy_file_into_bundle(src_path: str, dst_file, align: int = 64) -> Tuple[int, int]:
    offset = _align_up_file(dst_file, align)
    size = 0
    with open(src_path, "rb") as sf:
        while True:
            chunk = sf.read(4 * 1024 * 1024)
            if not chunk:
                break
            dst_file.write(chunk)
            size += len(chunk)
    return offset, size


def _write_bytes_into_bundle(payload: bytes, dst_file, align: int = 64) -> Tuple[int, int]:
    offset = _align_up_file(dst_file, align)
    dst_file.write(payload)
    return offset, len(payload)


def _patch_iso9660_dir_record_in_meta(
    meta_buf: bytearray,
    iso_path: str,
    old_sec: int,
    old_size: int,
    new_sec: int,
    new_size: int,
) -> bool:
    """
    Locate and patch an ISO-9660 directory record inside `disc_meta.bin` (`meta_buf`)
    when an extracted file in `disc_files/layer0/` has been modified in size/LBA.
    """
    base_name = os.path.basename(iso_path).upper()
    needle = struct.pack("<I", old_sec) + struct.pack(">I", old_sec) + struct.pack(
        "<I", old_size
    ) + struct.pack(">I", old_size)
    replacement = struct.pack("<I", new_sec) + struct.pack(">I", new_sec) + struct.pack(
        "<I", new_size
    ) + struct.pack(">I", new_size)

    patched = False
    search_pos = 0
    while True:
        idx = meta_buf.find(needle, search_pos)
        if idx == -1:
            break
        rec_start = idx - 2
        if rec_start >= 0 and rec_start + 34 <= len(meta_buf):
            rec_len = meta_buf[rec_start]
            name_len = meta_buf[rec_start + 32]
            if rec_len >= 33 + name_len and rec_start + rec_len <= len(meta_buf):
                raw_name = bytes(
                    meta_buf[rec_start + 33 : rec_start + 33 + name_len]
                ).decode("latin1", errors="ignore").upper()
                clean_name = raw_name.split(";")[0]
                if clean_name == base_name:
                    meta_buf[idx : idx + 16] = replacement
                    patched = True
        search_pos = idx + 1
    return patched


def build_single_file_bundle(
    binary_path: str,
    disc_dir: str,
    output_path: str,
    elf_path: Optional[str] = None,
    translations_dir: Optional[str] = None,
    ee_live_dir: Optional[str] = None,
    vu1_live_dir: Optional[str] = None,
    game_id: Optional[str] = None,
    store: bool = False,
    threads: Optional[int] = None,
    block_size: int = BLOCK_SIZE,
) -> Dict[str, object]:
    """
    Create a self-contained single-file executable (`output_path`) by concatenating
    `binary_path` with a `PS2PACK2` payload (`PS2PACK1` with store=True) containing:
      - `boot.elf` and `boot_name.txt`
      - `translations/*.json` (optional)
      - `ee-live/*` and `vu1-live/*` pre-compiled cache libraries matching the binary's OS
      - `disc_meta.bin` and all virtual disc files from `disc_dir` (with automatic
        ISO-9660 size/LBA patching if any extracted file was modified on disk); in a
        PS2PACK2 pack the disc files are compressed in blocks (see BLOCK_SIZE)
    A Windows pack that comes out at 4 GiB or more is two files: `output_path` (the runner and the
    name of its data file) and `<name>.ps2pack`, which holds the whole pack.
    """
    t0 = time.time()
    if not os.path.isfile(binary_path):
        raise FileNotFoundError(f"Runner binary not found: {binary_path}")
    target_os = _detect_binary_os(binary_path)
    allowed_lib_exts = (
        (".dll", ".mark")
        if target_os == "windows"
        else ((".dylib", ".mark") if target_os == "macos" else (".so", ".mark"))
    )

    manifest_path = os.path.join(disc_dir, "disc_manifest.tsv")
    meta_path = os.path.join(disc_dir, "disc_meta.bin")
    info_path = os.path.join(disc_dir, "disc_info.json")
    if not os.path.isfile(manifest_path) or not os.path.isfile(meta_path):
        raise FileNotFoundError(
            f"Virtual disc folder is missing disc_manifest.tsv or disc_meta.bin: {disc_dir}"
        )

    disc_info: Dict[str, object] = {}
    if os.path.isfile(info_path):
        with open(info_path, "r", encoding="utf-8") as jf:
            disc_info = json.load(jf)

    boot_elf_rel = str(disc_info.get("boot_elf") or "")
    boot_raw = str(disc_info.get("boot_raw") or "")
    detected_game_id = str(game_id or disc_info.get("disc_id") or "ps2game")

    if not elf_path:
        if boot_elf_rel:
            candidate = os.path.join(disc_dir, "layer0", boot_elf_rel)
            if is_inside_directory(disc_dir, os.path.relpath(candidate, disc_dir)) and os.path.isfile(candidate):
                elf_path = candidate
    if not elf_path or not os.path.isfile(elf_path):
        raise FileNotFoundError(
            f"Could not locate guest boot ELF (pass --elf explicitly or ensure layer0/{boot_elf_rel} exists)"
        )
    if not boot_raw:
        boot_name = boot_elf_rel or os.path.basename(elf_path)
        boot_raw = f"cdrom0:\\{boot_name};1"

    os.makedirs(os.path.dirname(os.path.abspath(output_path)) or ".", exist_ok=True)

    # Tuple layout: (kind, disk_offset, bundle_offset, byte_length, vpath)
    toc_entries: List[Tuple[int, int, int, int, str]] = []

    total_sectors = 0
    layer1_start = 0
    meta_spans: List[Tuple[int, int, int]] = []
    file_rows: List[Tuple[int, int, int, str, str]] = []

    with open(manifest_path, "r", encoding="utf-8") as mf:
        for raw_line in mf:
            line = raw_line.strip()
            if not line or line.startswith("#"):
                continue
            parts = line.split("\t")
            if parts[0] == "TOTAL_SECTORS":
                total_sectors = int(parts[1])
                if len(parts) >= 4:
                    layer1_start = int(parts[3])
            elif parts[0] == "META":
                meta_spans.append((int(parts[1]), int(parts[2]), int(parts[3])))
            elif parts[0] == "FILE":
                file_rows.append(
                    (int(parts[1]), int(parts[2]), int(parts[3]), parts[4], parts[5])
                )

    with open(meta_path, "rb") as mf_bin:
        meta_buf = bytearray(mf_bin.read())

    # Check if any extracted file in disc_dir was modified in size by the user (modding)
    resolved_file_rows: List[Tuple[int, int, int, str, str]] = []
    modified_files_count = 0
    for layer_idx, sec, manifest_size, iso_path, local_rel in file_rows:
        if not is_inside_directory(disc_dir, local_rel):
            raise ValueError(f"Disc manifest path outside extracted directory: {local_rel}")
        src_file = os.path.join(disc_dir, local_rel)
        if not os.path.isfile(src_file):
            if manifest_size == 0:
                continue
            raise FileNotFoundError(
                f"Missing virtual disc file referenced by manifest: {src_file}"
            )
        actual_size = os.path.getsize(src_file)
        new_sec = sec
        if actual_size != manifest_size:
            modified_files_count += 1
            old_sectors = (manifest_size + 2047) // 2048
            new_sectors = (actual_size + 2047) // 2048
            if new_sectors > old_sectors:
                new_sec = total_sectors
                total_sectors += new_sectors
            _patch_iso9660_dir_record_in_meta(
                meta_buf, iso_path, sec, manifest_size, new_sec, actual_size
            )
        resolved_file_rows.append((layer_idx, new_sec, actual_size, iso_path, local_rel))

    exe_size = os.path.getsize(binary_path)
    bundle_start = (exe_size + 4095) // 4096 * 4096
    limit = WINDOWS_PROGRAM_LIMIT if target_os == "windows" else None
    data_path = data_file_path(output_path)
    part_path = part_file_path(output_path)

    # The pack is written as the runner with the payload appended, under a temporary name. At the end it is renamed: to the program
    # when it is small enough for one file (always on Linux), else to the data file <name>.ps2pack, and the program becomes the
    # runner plus the name of that file. So nothing is copied twice whichever way it ends; the data file of a two-file pack holds
    # the runner too (about 60 MB), which the runtime reads like a one-file pack.
    shutil.copyfile(binary_path, part_path)
    stream: Optional[_BlockStream] = None
    try:
        with open(part_path, "ab") as out_raw:
            out = _OffsetWriter(out_raw, 0)
            _align_up_file(out, 4096)
            assert out.tell() == bundle_start

            # 1. Embed boot.elf & boot_name.txt
            boot_off, boot_sz = _copy_file_into_bundle(elf_path, out, align=64)
            toc_entries.append((KIND_ASSET, 0, boot_off, boot_sz, "boot.elf"))

            boot_arg_off, boot_arg_sz = _write_bytes_into_bundle(
                boot_raw.encode("utf-8"), out, align=16
            )
            toc_entries.append((KIND_ASSET, 0, boot_arg_off, boot_arg_sz, "boot_name.txt"))

            # 2. Embed translation JSON dictionaries if provided
            trans_count = 0
            if translations_dir and os.path.isdir(translations_dir):
                for fname in sorted(os.listdir(translations_dir)):
                    if not fname.endswith(".json"):
                        continue
                    fpath = os.path.join(translations_dir, fname)
                    if not os.path.isfile(fpath):
                        continue
                    toff, tsz = _copy_file_into_bundle(fpath, out, align=16)
                    toc_entries.append(
                        (KIND_ASSET, 0, toff, tsz, f"translations/{fname}")
                    )
                    trans_count += 1

            # 3. Embed pre-compiled ee-live and vu1-live cache files matching the binary's target OS
            ee_live_count = 0
            if ee_live_dir and os.path.isdir(ee_live_dir):
                for fname in sorted(os.listdir(ee_live_dir)):
                    if not fname.endswith(allowed_lib_exts):
                        continue
                    fpath = os.path.join(ee_live_dir, fname)
                    if not os.path.isfile(fpath):
                        continue
                    loff, lsz = _copy_file_into_bundle(fpath, out, align=64)
                    toc_entries.append((KIND_ASSET, 0, loff, lsz, f"ee-live/{fname}"))
                    ee_live_count += 1

            vu1_live_count = 0
            if vu1_live_dir and os.path.isdir(vu1_live_dir):
                for fname in sorted(os.listdir(vu1_live_dir)):
                    if not fname.endswith(allowed_lib_exts[0]):
                        continue
                    fpath = os.path.join(vu1_live_dir, fname)
                    if not os.path.isfile(fpath):
                        continue
                    voff, vsz = _copy_file_into_bundle(fpath, out, align=64)
                    toc_entries.append((KIND_ASSET, 0, voff, vsz, f"vu1-live/{fname}"))
                    vu1_live_count += 1

            # 4. Embed disc_meta.bin (aligned to 2048-byte sector boundary, with any modded file patches)
            meta_bundle_off, _ = _write_bytes_into_bundle(bytes(meta_buf), out, align=2048)
            for sec, cnt, m_off in meta_spans:
                toc_entries.append(
                    (
                        KIND_DISC_SPAN,
                        sec * 2048,
                        meta_bundle_off + m_off,
                        cnt * 2048,
                        "__META__",
                    )
                )

            # 5. Embed all virtual disc files (sector-aligned to 2048 bytes; pieces of zeros left out): into the packed stream of
            #    compressed blocks, or (store=True) straight into the file as before
            unique_sizes: Dict[str, int] = {}
            for _layer, _sec, size_b, _iso, local_rel in resolved_file_rows:
                if size_b > 0:
                    unique_sizes[local_rel] = size_b
            progress = _Progress(sum(unique_sizes.values()))
            span_flags = 0
            dst = out
            if not store:
                _align_up_file(out, 64)
                stream = _BlockStream(out, block_size=block_size, threads=threads)
                dst = stream
                span_flags = FLAG_PACKED
            written_files: Dict[str, List[Tuple[int, int, int]]] = {}
            disc_file_count = 0
            zero_bytes_left_out = 0
            for layer_idx, sec, size_b, iso_path, local_rel in resolved_file_rows:
                if size_b <= 0:
                    continue
                if local_rel in written_files:
                    spans = written_files[local_rel]
                else:
                    src_file = os.path.join(disc_dir, local_rel)
                    spans = _copy_disc_file_into_bundle(src_file, dst, progress)
                    written_files[local_rel] = spans
                    zero_bytes_left_out += size_b - sum(sp[2] for sp in spans)
                for file_off, b_off, length in spans:
                    length = min(length, size_b - file_off)
                    if length > 0:
                        toc_entries.append(
                            (KIND_DISC_SPAN, sec * 2048 + file_off, b_off, length, iso_path, span_flags)
                        )
                disc_file_count += 1
            progress(0)

            stream_size = 0
            if stream is not None:
                stream_size = stream.tell()
                stream.close()
                index = stream.index_bytes()
                index_off, _ = _write_bytes_into_bundle(index, out, align=64)
                toc_entries.append((KIND_BLOCK_INDEX, stream_size, index_off, len(index), "__BLOCKS__"))

            # 6. Serialize TOC
            toc_offset = _align_up_file(out, 64)
            toc_chunks: List[bytes] = []
            for entry in toc_entries:
                kind, disk_off, b_off, byte_len, vpath = entry[:5]
                flags = entry[5] if len(entry) > 5 else 0
                vpath_bytes = vpath.encode("utf-8")
                hdr = TOC_ENTRY_STRUCT.pack(
                    kind,
                    flags,
                    0,
                    len(vpath_bytes),
                    disk_off,
                    b_off,
                    byte_len,
                )
                toc_chunks.append(hdr + vpath_bytes)
            toc_blob = b"".join(toc_chunks)
            out.write(toc_blob)
            toc_size = len(toc_blob)

            # 7. Write 64-byte Ps2BundleFooter
            game_id_bytes = detected_game_id.encode("ascii", errors="ignore")[:15].ljust(
                16, b"\x00"
            )
            footer = FOOTER_STRUCT.pack(
                BUNDLE_MAGIC if store else BUNDLE_MAGIC_V2,
                bundle_start,
                toc_offset,
                toc_size,
                total_sectors,
                layer1_start,
                len(toc_entries),
                game_id_bytes,
            )
            out.write(footer)
            final_size = out.tell()
    except BaseException:
        if stream is not None:
            stream.pool.shutdown(wait=False, cancel_futures=True)
        try:
            os.remove(part_path)
        except OSError:
            pass
        raise

    # One file or two, from the real size of the pack.
    split = limit is not None and final_size > limit
    if split:
        print("[ps2-bundler] the pack is 4 GiB or more, too big for one Windows program: writing it as two files", flush=True)
        os.replace(part_path, data_path)
        name_bytes = os.path.basename(data_path).encode("utf-8")
        shutil.copyfile(binary_path, output_path)
        with open(output_path, "ab") as prog:
            prog.write(name_bytes + struct.pack("<I", len(name_bytes)) + SPLIT_MAGIC)
    else:
        os.replace(part_path, output_path)
        if os.path.exists(data_path):
            os.remove(data_path)  # a data file of an earlier, bigger pack of the same name: this program does not use it
    program_size = os.path.getsize(output_path)
    data_size = os.path.getsize(data_path) if split else 0

    # Ensure executable permission bit is set on POSIX
    st = os.stat(output_path)
    os.chmod(output_path, st.st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)

    elapsed = time.time() - t0
    disc_bytes = sum(unique_sizes.values())
    summary = {
        "output_path": output_path,
        "target_os": target_os,
        "format": 1 if store else 2,
        "exe_size_bytes": exe_size,
        "final_size_bytes": final_size,
        "program_size_bytes": program_size,
        "data_path": data_path if split else None,
        "data_size_bytes": data_size,
        "zero_bytes_left_out": zero_bytes_left_out,
        "disc_bytes": disc_bytes,
        "stream_bytes": stream_size,
        "packed_bytes": stream.stored_bytes if stream else 0,
        "blocks": len(stream.blocks) if stream else 0,
        "stored_blocks": stream.stored_blocks if stream else 0,
        "shared_blocks": stream.shared_blocks if stream else 0,
        "game_id": detected_game_id,
        "boot_raw": boot_raw,
        "total_sectors": total_sectors,
        "toc_count": len(toc_entries),
        "disc_files": disc_file_count,
        "modified_disc_files": modified_files_count,
        "translation_files": trans_count,
        "ee_live_files": ee_live_count,
        "vu1_live_files": vu1_live_count,
        "elapsed_sec": elapsed,
    }
    mod_note = f" ({modified_files_count} modded size/LBA patched)" if modified_files_count else ""
    split_note = (
        f"  - Split       : too big for one Windows program file (4 GiB and more are refused), so the game is in\n"
        f"                  {data_path} ({data_size:,} bytes); keep it in the same folder as the program\n"
        if split else ""
    )
    pack_note = (
        f"  - Compressed  : disc files {stream_size / (1 << 20):,.0f} MiB -> {stream.stored_bytes / (1 << 20):,.0f} MiB "
        f"({100.0 * stream.stored_bytes / max(1, stream_size):.1f} %), {len(stream.blocks):,} blocks of {block_size >> 10} KiB, "
        f"{stream.stored_blocks:,} kept as they are, {stream.shared_blocks:,} repeats shared\n"
        if stream else "  - Compressed  : no (PS2PACK1)\n"
    )
    print(
        f"[ps2-bundler] Built single-file executable ({target_os}): {output_path}\n"
        f"  - Base runner : {exe_size / (1 << 20):.2f} MiB\n"
        f"  - Total size  : {(program_size + data_size) / (1 << 30):.2f} GiB ({program_size + data_size:,} bytes; "
        f"{zero_bytes_left_out / (1 << 20):.0f} MiB of zeros left out)\n"
        f"{pack_note}"
        f"{split_note}"
        f"  - Game ID     : {detected_game_id} ({boot_raw}, {total_sectors} sectors)\n"
        f"  - Embedded    : {disc_file_count} disc files{mod_note}, {trans_count} translation JSONs, "
        f"{ee_live_count} ee-live files, {vu1_live_count} vu1-live files\n"
        f"  - Completed in {elapsed:.1f}s",
        flush=True,
    )
    return summary
