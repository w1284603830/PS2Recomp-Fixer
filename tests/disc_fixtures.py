# Synthetic fixture generators adapted from exoteric33/ps2-native-recomp f6d3068 (MIT).
"""Deterministic disc data and container wrappers shared by the offline tests."""
import base64
import math
from pathlib import Path
import random
import struct
import zlib

from chd_fixtures import FIXTURES, ISO_ZLIB

SECTOR = 2048
SYNC = b'\x00' + b'\xff' * 10 + b'\x00'


def mips_elf(entry=0x00100008, machine=8, cls=1, data=1):
    header = bytearray(52)
    header[:4] = b"\x7fELF"
    header[4], header[5], header[6] = cls, data, 1
    struct.pack_into("<HHIIIIIHHHHHH", header, 16, 2, machine, 1, entry, 0, 0, 0, 52, 32, 0, 40, 0, 0)
    return bytes(header) + b"\0" * 64


def loadable_elf(phentsize=32):
    """Small synthetic EE executable with file-backed code/data and separate BSS tails."""
    elf = bytearray(0x150)
    elf[:52] = mips_elf(entry=0x1000)[:52]
    struct.pack_into("<I", elf, 28, 52)
    struct.pack_into("<HH", elf, 42, phentsize, 2)
    for i, (offset, base, filesz, memsz, flags) in enumerate(((0x100, 0x1000, 32, 128, 5), (0x140, 0x2000, 16, 96, 6))):
        at = 52 + i * phentsize
        struct.pack_into("<8I", elf, at, 1, offset, base, base, filesz, memsz, flags, 16)
        elf[at + 32:at + phentsize] = b"X" * (phentsize - 32)
    struct.pack_into("<II", elf, 0x100, 0x03E00008, 0)
    elf[0x140:] = bytes(range(16))
    return bytes(elf)


def record(name, lba, size, directory=False):
    raw = name.encode("ascii")
    length = 33 + len(raw) + (1 - len(raw) % 2)
    rec = bytearray(length)
    rec[0] = length
    struct.pack_into("<I", rec, 2, lba)
    struct.pack_into(">I", rec, 6, lba)
    struct.pack_into("<I", rec, 10, size)
    struct.pack_into(">I", rec, 14, size)
    rec[25] = 0x02 if directory else 0
    rec[32] = len(raw)
    rec[33:33 + len(raw)] = raw
    return bytes(rec)


def iso_image(files, pvd=True):
    """files: {ISO name: bytes} in the root directory, each in its own extent from sector 21 on."""
    sectors = {}
    entries = [record("\x00", 20, SECTOR, True), record("\x01", 20, SECTOR, True)]
    lba = 21
    for name, content in files.items():
        entries.append(record(name, lba, len(content)))
        sectors[lba] = content
        lba += max(1, (len(content) + SECTOR - 1) // SECTOR)
    image = bytearray(lba * SECTOR)
    if pvd:
        struct.pack_into("<I", image, 16 * SECTOR + 80, lba)
        struct.pack_into(">I", image, 16 * SECTOR + 84, lba)
        image[16 * SECTOR] = 1
        image[16 * SECTOR + 1:16 * SECTOR + 6] = b"CD001"
        image[16 * SECTOR + 156:16 * SECTOR + 190] = record("\x00", 20, SECTOR, True)
    root = b"".join(entries)
    image[20 * SECTOR:20 * SECTOR + len(root)] = root
    for start, content in sectors.items():
        image[start * SECTOR:start * SECTOR + len(content)] = content
    return bytes(image)


def noise(rnd, n):
    return bytes(rnd.getrandbits(8) for _ in range(n))


def dvd_image(iso):
    """The disc, then more sectors: zeros, text, noise, one 4 KiB block four times (the file format shares those), 16-bit audio."""
    rnd = random.Random(11)
    words = [b'level', b'sound', b'disc', b'game']
    audio = bytearray()
    for i in range(1024):
        audio += struct.pack('<hh', int(9000 * math.sin(i * 0.05) + rnd.randint(-30, 30)), int(7000 * math.sin(i * 0.031) + rnd.randint(-30, 30)))
    block = noise(rnd, 2048)
    table = b''.join(struct.pack('<I', (i * 7) & 0xFFFF) for i in range(512))
    out = iso + bytes(2048) + b''.join(rnd.choice(words) + b' ' for _ in range(900))[:3072] + noise(rnd, 2048) + block * 4 + bytes(audio)[:4096] + table
    return out + bytes(-len(out) % 2048)


def zstd_text(rnd, n):
    words = [b'the', b'sector', b'of', b'a', b'disc', b'image', b'hunk', b'frame', b'table', b'is', b'and', b'zstandard',
             b'literal', b'match', b'offset', b'window', b'\n']
    out = bytearray()
    while len(out) < n:
        out += rnd.choice(words) + (b' ' if rnd.random() < 0.9 else b', ')
    return bytes(out[:n])


def boot_image():
    return iso_image({"SYSTEM.CNF;1": b"BOOT2 = cdrom0:\\BOOT.ELF;1\r\n", "BOOT.ELF;1": mips_elf(entry=0x00123450)})


def reference_image(name):
    if name.startswith("boot-"):
        return boot_image()
    if name == "dvd-zstd64k":
        return zstd_text(random.Random(1), 65536)
    iso = zlib.decompress(base64.b64decode(ISO_ZLIB))
    if name.startswith("dvd-"):
        return dvd_image(iso)
    mode = int(name[2])
    rnd = random.Random(17 + mode)
    return iso + noise(rnd, 4096) + bytes(8 * SECTOR) + b"".join(b"cd " + bytes([i % 7]) for i in range(1536))


def write_chd(folder, name):
    path = Path(folder) / (name + ".chd")
    path.write_bytes(base64.b64decode(FIXTURES[name][1], validate=True))
    return path


def raw_bin(image, mode):
    payload = 16 if mode == 1 else 24
    out = bytearray()
    for i in range(0, len(image), SECTOR):
        sector = bytearray(2352)
        sector[:12] = SYNC
        sector[15] = mode
        if mode == 2:
            sector[16:24] = bytes([0, 0, 8, 0]) * 2
        sector[payload:payload + SECTOR] = image[i:i + SECTOR]
        out.extend(sector)
    return bytes(out)


def cso_image(image, version=1, block=4096):
    # Alternate stored and compressed blocks. V2 also uses a valid LZ4 block for repeated zeros.
    count = (len(image) + block - 1) // block
    shift = 2
    header = struct.pack("<4sIQIBB2x", b"CISO", 24, len(image), block, version, shift)
    out = bytearray(header + bytes(4 * (count + 1)))
    for i in range(count):
        raw = image[i * block:(i + 1) * block].ljust(block, b"\0")
        flag = 0
        if version == 2 and i % 3 == 0 and raw == bytes(block):
            # One literal, a distance-one match, then five literal bytes (LZ4 end conditions).
            repeat = block - 6 - 19
            data = b"\x1f\0\x01\0" + b"\xff" * (repeat // 255) + bytes([repeat % 255, 0x50]) + bytes(5)
            flag = 1 << 31
        elif i % 2:
            data = raw
            flag = (1 << 31) if version == 1 else 0
        else:
            encoder = zlib.compressobj(wbits=-15)
            data = encoder.compress(raw) + encoder.flush()
        struct.pack_into("<I", out, 24 + 4 * i, (len(out) >> shift) | flag)
        out.extend(data)
        out.extend(bytes(-len(out) % (1 << shift)))
    struct.pack_into("<I", out, 24 + 4 * count, len(out) >> shift)
    return bytes(out)
