"""Stage deterministic container bytes for one native disc-image test."""
import base64
import binascii
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from disc_fixtures import FIXTURES, SECTOR, boot_image, cso_image, reference_image, write_chd


def mapped_chd(types, references, damage=False):
    """A compressed v5 map with stored hunks and explicit self/parent references."""
    first = 124
    payload = bytearray()
    entries = bytearray()
    bits = "0100" * 16 + "".join(f"{t:04b}" for t in types)
    for i, t in enumerate(types):
        length = checksum = 0
        if t == 4:
            data = bytes([i + 1]) * SECTOR
            offset = first + len(payload)
            length = len(data)
            checksum = binascii.crc_hqx(data, 0xffff) ^ int(damage and i == 1)
            payload.extend(data)
            bits += f"{checksum:016b}"
        else:
            offset = references[i]
            bits += f"{offset:08b}"
        entries.extend(bytes([t]) + length.to_bytes(3, "big") + offset.to_bytes(6, "big") +
                       checksum.to_bytes(2, "big"))
    bits += "0" * (-len(bits) % 8)
    blob = int(bits, 2).to_bytes(len(bits) // 8, "big")
    header = bytearray(124)
    struct.pack_into(">8sII4s", header, 0, b"MComprHD", 124, 5, b"zlib")
    struct.pack_into(">QQQII", header, 32, len(types) * SECTOR, 124 + len(payload), 0, SECTOR, SECTOR)
    mh = len(blob).to_bytes(4, "big") + first.to_bytes(6, "big")
    mh += struct.pack(">H4B", binascii.crc_hqx(entries, 0xffff), 12, 8, 8, 0)
    return header + payload + mh + blob


def cd_tracks(kind, pregap_type):
    frame_size, frames_per_hunk = 2448, 4
    logical = boot_image()
    stored_gap = pregap_type.startswith("V")
    count = len(logical) // SECTOR + int(stored_gap)
    # Three audio frames occupy four stored frames (CD_PAD).
    frames = bytearray((4 + count + (-count % 4)) * frame_size)
    for i in range(len(logical) // SECTOR):
        at = (4 + int(stored_gap) + i) * frame_size
        if kind.endswith("_RAW"):
            frames[at + 15] = 1 if kind == "MODE1_RAW" else 2
            at += 16 if kind == "MODE1_RAW" else 24
        elif kind in ("MODE2", "MODE2_FORM_MIX"):
            at += 8
        frames[at:at + SECTOR] = logical[i * SECTOR:(i + 1) * SECTOR]
    hunk = frames_per_hunk * frame_size
    header = bytearray(hunk)
    struct.pack_into(">8sII", header, 0, b"MComprHD", 124, 5)
    struct.pack_into(">QQQII", header, 32, len(frames), 124, 512, hunk, frame_size)
    for i in range(len(frames) // hunk):
        struct.pack_into(">I", header, 124 + 4 * i, i + 1)
    for at, tag, meta, nxt in [
            (512, b"CHTR", "TRACK:1 TYPE:AUDIO FRAMES:3", 640),
            (640, b"CHT2", f"TRACK:2 TYPE:{kind} FRAMES:{count} PREGAP:1 PGTYPE:{pregap_type}", 0)]:
        data = meta.encode("ascii") + b"\0"
        struct.pack_into(">4sIQ", header, at, tag, len(data), nxt)
        header[at + 16:at + 16 + len(data)] = data
    return header + frames


def prepare_chd(folder):
    for name in FIXTURES:
        write_chd(folder, name)
        (folder / (name + ".ref")).write_bytes(reference_image(name))
    for kind in ("MODE1_RAW", "MODE2_RAW", "MODE1", "MODE2_FORM1", "MODE2_FORM_MIX"):
        for gap in ("V", "VA", "NONE"):
            name = f"cd-{kind}-{gap}"
            (folder / (name + ".chd")).write_bytes(cd_tracks(kind, gap))
            (folder / (name + ".ref")).write_bytes(boot_image())

    raw = bytearray(base64.b64decode(FIXTURES["dvd-zlib"][1]))
    raw[104] = 1
    (folder / "bad-parent.chd").write_bytes(raw)
    raw[104] = 0
    raw[int.from_bytes(raw[40:48], "big") + 10] ^= 1
    (folder / "bad-map.chd").write_bytes(raw)

    bad_meta = cd_tracks("MODE1", "V")
    for tag in (b"CHCD", b"CHGT", b"CHGD"):
        bad_meta[512:516] = tag
        (folder / ("bad-" + tag.decode() + ".chd")).write_bytes(bad_meta)
    bad_meta[512:516] = b"CHTR"
    struct.pack_into(">Q", bad_meta, 512 + 8, 512)
    (folder / "bad-meta-cycle.chd").write_bytes(bad_meta)
    (folder / "bad-parent-map.chd").write_bytes(mapped_chd([6], {0: 0}))
    (folder / "bad-crc.chd").write_bytes(mapped_chd([4, 4], {}, damage=True))
    (folder / "cycle.chd").write_bytes(mapped_chd([5, 5], {0: 1, 1: 0}))
    (folder / "deep.chd").write_bytes(mapped_chd([5] * 68 + [4], {i: i + 1 for i in range(68)}))
    (folder / "shared.chd").write_bytes(mapped_chd([4, 5], {1: 0}))
    (folder / "shared.ref").write_bytes(bytes([1]) * 2 * SECTOR)


def large_iso(folder):
    # Put the second copy of the synthetic file system beyond the 4 GiB boundary.
    import os
    base = 1 << 21
    iso = bytearray(boot_image())
    with (folder / "large.iso").open("wb") as out:
        if os.name == "nt":
            import ctypes
            from ctypes import wintypes
            import msvcrt
            returned = wintypes.DWORD()
            if not ctypes.windll.kernel32.DeviceIoControl(
                    wintypes.HANDLE(msvcrt.get_osfhandle(out.fileno())), 0x900c4, None, 0,
                    None, 0, ctypes.byref(returned), None):  # FSCTL_SET_SPARSE
                raise ctypes.WinError()
        first = bytearray(iso)
        struct.pack_into("<I", first, 16 * SECTOR + 80, base)
        struct.pack_into(">I", first, 16 * SECTOR + 84, base)
        out.write(first)
        out.seek(base * SECTOR)
        out.write(iso)


def prepare_cso(folder):
    iso = boot_image()
    (folder / "cso.ref").write_bytes(iso)
    v1 = cso_image(iso)
    (folder / "v1.cso").write_bytes(v1)
    # Valid empty stored deflate chunks can make compressed data exceed its logical block.
    extended = bytearray(v1)
    padding = b"\x00\x00\x00\xff\xff" * 8192
    first = struct.unpack_from("<I", v1, 24)[0] << v1[21]
    extended[first:first] = padding
    for pos in range(28, first, 4):
        index = struct.unpack_from("<I", v1, pos)[0] + (len(padding) >> v1[21])
        struct.pack_into("<I", extended, pos, index)
    (folder / "extended.cso").write_bytes(extended)
    # Keep the same deflate and stored blocks, translate v1's flags to v2's size convention.
    v2 = bytearray(v1)
    v2[20] = 2
    for pos in range(24, 24 + 4 * ((len(iso) + 4095) // 4096), 4):
        v2[pos + 3] &= 0x7f
    (folder / "v2.cso").write_bytes(v2)
    (folder / "lz4.cso").write_bytes(cso_image(iso, version=2))
    for name, at, value in (("small", 16, 1024), ("odd", 16, 6144), ("huge", 16, 1 << 25),
                            ("empty", 8, 0), ("index", 24, 0x7fffffff)):
        bad = bytearray(v1)
        struct.pack_into("<I", bad, at, value)
        (folder / (name + ".cso")).write_bytes(bad)


if __name__ == "__main__":
    exe, case = sys.argv[1:]
    with tempfile.TemporaryDirectory(prefix="ps2-disc-") as temp:
        folder = Path(temp)
        if case == "iso-layers":
            large_iso(folder)
        elif case == "chd":
            prepare_chd(folder)
        elif case == "cso":
            prepare_cso(folder)
        # A relative test directory also works for Windows user profiles with non-ASCII names.
        raise SystemExit(subprocess.run([exe, case], cwd=folder).returncode)
