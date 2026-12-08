"""Offline sector, filesystem, and native CHD tests using synthetic data exclusively."""
import argparse
import base64
import hashlib
import io
import os
from pathlib import Path
import runpy
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(HERE))
from disc_fixtures import (FIXTURES, SECTOR, boot_image, cso_image, iso_image, raw_bin,
                           reference_image, write_chd)

extractor = runpy.run_path(str(ROOT / "tools/iso_extract.py"))
disc = extractor["disc_toolkit"]()
NATIVE = None


BUILD_HINT = ("Build chdunpack first: cmake -S tools/chdunpack -B build/chdunpack "
              "&& cmake --build build/chdunpack --config Release")


def find_native():
    if NATIVE:
        return NATIVE
    name = "chdunpack.exe" if os.name == "nt" else "chdunpack"
    for folder in ("build/boundaries/chdunpack", "build/chdunpack"):
        for config in ("Release", "", "RelWithDebInfo", "Debug"):
            path = ROOT / folder / config / name
            if path.is_file():
                return path
    return None


def native_executable():
    path = find_native()
    if path is None:
        raise AssertionError(BUILD_HINT)
    return path


def run_native(*args):
    return subprocess.run([native_executable(), *args], capture_output=True, timeout=60)


def run_python(script, *args):
    return subprocess.run([sys.executable, "-I", ROOT / "tools" / script, *args],
                          capture_output=True, text=True, timeout=60)


def two_layers(root_size=SECTOR, damage=None):
    one = iso_image({"SYSTEM.CNF;1": b"first", "L0.DAT;1": b"layer zero"})
    two = bytearray(iso_image({"SYSTEM.CNF;1": b"second", "L1.DAT;1": b"second layer" * 500}))
    struct.pack_into("<I", two, 16 * SECTOR + 166, root_size)
    if damage == "wrong dot":
        struct.pack_into("<I", two, 20 * SECTOR + 2, 21)
    elif damage == "short dot":
        two[20 * SECTOR] = 20
    elif damage == "huge dot":
        struct.pack_into("<I", two, 20 * SECTOR + 10, 0xffffffff)
    elif damage == "out of range":
        struct.pack_into("<I", two, 16 * SECTOR + 158, 0x7fffffff)
    elif damage == "cut off":
        del two[17 * SECTOR:]
    return one + two[16 * SECTOR:]


class TemporaryDiscTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.folder = Path(tmp.name)


class DiscToolsTests(TemporaryDiscTests):
    def assert_boot_disc(self, path, fmt):
        expected = boot_image()
        with disc.open_disc_device(path) as dev:
            self.assertEqual(dev.format_name, fmt)
            self.assertEqual(dev.logical_size, len(expected))
            self.assertEqual(dev.read_sectors(0, dev.total_sectors + 10), expected)
            self.assertEqual(dev.read_sectors(dev.total_sectors, 1), b"")
            fs = disc.IsoFileSystem(dev)
            self.assertEqual(len(fs.layers), 1)
            self.assertEqual(fs.read_system_cnf().boot_elf, "BOOT.ELF")
            entry = fs.find_file("boot.elf")
            self.assertTrue(fs.read_file_bytes(entry).startswith(b"\x7fELF"))

    def test_cooked_iso_bin_and_legacy_walk(self):
        image = boot_image()
        for name in ("disc.iso", "disc.bin"):
            path = self.folder / name
            path.write_bytes(image)
            self.assert_boot_disc(path, "ISO-2048")
        out = []
        extractor["walk"](io.BytesIO(image), 20, SECTOR, "/", out)
        self.assertEqual([row[0] for row in out], ["/SYSTEM.CNF", "/BOOT.ELF"])

    def test_raw_bin_and_cue_tracks(self):
        image = boot_image()
        sectors = len(image) // SECTOR
        for mode in (1, 2):
            raw = raw_bin(image, mode)
            for filename, token in (("my disc.bin", '"my disc.bin"'), ("disc.bin", "disc.bin")):
                with self.subTest(mode=mode, token=token):
                    path = self.folder / filename
                    path.write_bytes(raw + bytes(range(256)) * 147)
                    self.assert_boot_disc(path, "BIN-2352")
                    # INDEX 01 skips the in-file pregap. The following INDEX 00 ends the data.
                    path.write_bytes(bytes(2352 * 2) + raw + bytes(2352 * 18))
                    cue = self.folder / "tracks.cue"
                    cue.write_text(f"FILE {token} BINARY\nTRACK 01 MODE{mode}/2352\nINDEX 00 00:00:00\n"
                                   f"INDEX 01 00:00:02\nTRACK 02 AUDIO\nINDEX 00 00:00:{sectors+2:02}\n"
                                   f"INDEX 01 00:00:{sectors+4:02}\n")
                    self.assert_boot_disc(cue, "BIN-2352")

    def test_cue_data_in_second_file(self):
        (self.folder / "audio.bin").write_bytes(bytes(2352 * 5))
        (self.folder / "cooked.bin").write_bytes(bytes(SECTOR) + boot_image())
        cue = self.folder / "two.cue"
        cue.write_text('FILE audio.bin BINARY\nTRACK 01 AUDIO\nINDEX 01 00:00:00\n'
                       'FILE cooked.bin BINARY\nTRACK 02 MODE1/2048\nINDEX 01 00:00:01\n')
        self.assert_boot_disc(cue, "ISO-2048")

    def test_ciso_versions_block_alignment_and_codecs(self):
        for version, fmt in ((1, "CSO-ZLIB"), (2, "CSO-v2")):
            for block in (2048, 4096, 8192):
                with self.subTest(version=version, block=block):
                    path = self.folder / "disc.cso"
                    path.write_bytes(cso_image(boot_image(), version, block))
                    self.assert_boot_disc(path, fmt)

    def test_cso_bad_index_and_missing_cue_bin(self):
        cso = self.folder / "bad.cso"
        data = bytearray(cso_image(boot_image()))
        struct.pack_into("<I", data, 24, 0x7ffffffe)
        cso.write_bytes(data)
        cue = self.folder / "missing.cue"
        cue.write_text('FILE "absent.bin" BINARY\nTRACK 01 MODE1/2352\nINDEX 01 00:00:00\n')
        for path, message in ((cue, "referenced BIN"), (cso, "CISO block offsets")):
            with self.subTest(path=path.name):
                dest = self.folder / "out"
                result = run_python("iso_extract.py", path, dest, "8192")
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(message, result.stderr)
                self.assertNotIn("Traceback", result.stderr)
                self.assertFalse(dest.exists())

    def test_dvd9_layers_and_damaged_optional_roots(self):
        path = self.folder / "two.iso"
        for size, damage, found in ((0, None, True), (10, None, True), (SECTOR, None, True),
                                    (0, "wrong dot", False), (0, "short dot", False), (0, "huge dot", False),
                                    (0, "out of range", False), (0, "cut off", False)):
            with self.subTest(size=size, damage=damage):
                path.write_bytes(two_layers(size, damage))
                with disc.open_disc_device(path) as dev:
                    fs = disc.IsoFileSystem(dev)
                    self.assertEqual(fs.read_file_bytes(fs.find_file("L0.DAT")), b"layer zero")
                    entries = [e for e in fs.list_files() if e.layer == 1]
                    self.assertEqual([e.path for e in entries], ["SYSTEM.CNF", "L1.DAT"] if found else [])
                    if found:
                        self.assertEqual(fs.read_file_bytes(entries[1]), b"second layer" * 500)
        path.write_bytes(two_layers(0))
        dest = self.folder / "extracted"
        result = run_python("iso_extract.py", path, dest, "10000")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((dest / "L1.DAT").read_bytes(), b"second layer" * 500)
        self.assertEqual((dest / "SYSTEM.CNF").read_bytes(), b"first")
        self.assertEqual((dest / "layer1/SYSTEM.CNF").read_bytes(), b"second")

    def test_copy_failure_preserves_previous_output(self):
        path = self.folder / "bad.iso"
        path.write_bytes(boot_image())
        with disc.open_disc_device(path) as dev:
            fs = disc.IsoFileSystem(dev)
            entry = disc.FileEntry("bad", 0, dev.total_sectors - 1, 2 * SECTOR)
            target = self.folder / "file"
            for existed in (False, True):
                if existed:
                    target.write_bytes(b"previous")
                with self.assertRaisesRegex(ValueError, "past the end"):
                    fs.copy_file_to_disk(entry, target, chunk_sectors=1)
                self.assertEqual(target.exists(), existed)
                if existed:
                    self.assertEqual(target.read_bytes(), b"previous")
                self.assertEqual(list(self.folder.glob("*.part")), [])

    def test_toolkit_inspect_extract_verify_and_bundle(self):
        source = self.folder / "source.cso"
        source.write_bytes(cso_image(boot_image(), 2))
        out = self.folder / "disc"
        runner = self.folder / "runner"
        runner.write_bytes(b"\x7fELF" + bytes(230))
        package = self.folder / "package"
        for args in (("inspect", source), ("extract", source, out), ("verify", source, out),
                     ("bundle", "--disc", out, "--binary", runner, "--out", package)):
            result = run_python("ps2_disc_toolkit/cli.py", *args)
            self.assertEqual(result.returncode, 0, result.stderr)
        data = package.read_bytes()
        self.assertTrue(data.startswith(runner.read_bytes()))
        self.assertEqual(data[-64:-56], b"PS2PACK2")

    def test_zstd_standard_library_free_fallback(self):
        with patch.object(disc.containers._chd, "_zstd", None):
            for name in ("dvd-zstd", "dvd-zstd64k", "cd1-cdzs", "cd2-cdzs"):
                with self.subTest(name=name), disc.open_disc_device(write_chd(self.folder, name)) as dev:
                    self.assertEqual(dev.read_sectors(0, dev.total_sectors), reference_image(name))


class NativeDiscTests(TemporaryDiscTests):
    # A source-only checkout (the Linux headless CI job builds nothing) has no chdunpack binary. Jobs that build it set
    # PS2_REQUIRE_CHDUNPACK=1 so a missing binary fails there instead of silently dropping the native coverage.
    def setUp(self):
        super().setUp()
        if find_native() is None:
            if os.environ.get("PS2_REQUIRE_CHDUNPACK") == "1":
                self.fail(BUILD_HINT)
            self.skipTest("native chdunpack is not built (" + BUILD_HINT + ")")

    def test_damaged_cd_subchannel_and_single_hunk_checksums(self):
        source = write_chd(self.folder, "cd1-cdzl")
        raw = bytearray(source.read_bytes())
        with disc.open_disc_device(source) as dev:
            chd = dev.image.chd
            h = next(i for i, t in enumerate(chd.types) if t == 0)
            start = chd.offsets[h]
            length_at = start + (chd.frames_per_hunk + 7) // 8
            subcode = length_at + 2 + int.from_bytes(raw[length_at:length_at + 2], "big")
        raw[subcode] = 7  # reserved deflate block type in the subchannel
        source.write_bytes(raw)
        single = write_chd(self.folder, "dvd-zstd64k")
        data = bytearray(single.read_bytes())
        data[64] ^= 1  # recovering the final map bits must still verify the decoded SHA-1
        single.write_bytes(data)
        for path in (source, single):
            with self.subTest(name=path.name):
                with self.assertRaises(ValueError), disc.open_disc_device(path) as dev:
                    dev.read_sectors(0, dev.total_sectors)
                out = self.folder / "out.iso"
                self.assertEqual(run_native(path, out).returncode, 1)
                self.assertFalse(out.exists())
                self.assertFalse(out.with_suffix(".iso.part").exists())

    def test_invalid_cli(self):
        self.assertEqual(run_native().returncode, 2)
        self.assertEqual(run_native("--jobs", "invalid", "a", "b").returncode, 2)
        raw = base64.b64decode(FIXTURES["dvd-zlib"][1])
        map_offset = int.from_bytes(raw[40:48], "big")
        def flip(offset):
            return raw[:offset] + bytes([raw[offset] ^ 1]) + raw[offset + 1:]
        damaged = {
            "invalid": b"not a CHD",
            "old": raw[:12] + struct.pack(">I", 4) + raw[16:],
            "codec": raw[:16] + b"nope" + raw[20:],
            "parent": flip(104),
            "map": flip(map_offset + 10),
            "truncated": raw[:len(raw) // 2],
            "checksum": flip(64),
        }
        for name, content in damaged.items():
            with self.subTest(name=name):
                path = self.folder / "bad.chd"
                path.write_bytes(content)
                dest = self.folder / "bad.iso"
                result = run_native(path, dest)
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn(b"chdunpack:", result.stderr)
                self.assertFalse(dest.exists())
                self.assertFalse(dest.with_suffix(".iso.part").exists())
                if name != "checksum":  # whole-image SHA-1 is checked during complete DVD export
                    with self.assertRaises(ValueError):
                        with disc.open_disc_device(path) as dev:
                            dev.read_sectors(0, dev.total_sectors)
        dest.write_bytes(b"previous output")
        self.assertEqual(run_native(path, dest).returncode, 1)
        self.assertEqual(dest.read_bytes(), b"previous output")
        self.assertFalse(dest.with_suffix(".iso.part").exists())

    def test_concurrent_spans_and_output_collisions(self):
        # A sparse (uncompressed) CHD larger than two worker spans; the last hunk is partial.
        hunk = 8192
        size = 5 * 1024 * 1024 + SECTOR
        count = (size + hunk - 1) // hunk
        block = bytes(range(256)) * 32
        expected = (block * count)[:size]
        head = bytearray(124)
        struct.pack_into(">8sII", head, 0, b"MComprHD", 124, 5)
        struct.pack_into(">QQQII", head, 32, size, 124, 0, hunk, SECTOR)
        head[64:84] = hashlib.sha1(expected).digest()
        path = self.folder / "multi.chd"
        original = (head + struct.pack(">I", 1) * count).ljust(hunk, b"\0") + block
        path.write_bytes(original)
        out = self.folder / "multi.iso"
        out.write_bytes(b"old")
        result = run_native("--jobs", "3", path, out)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(out.read_bytes(), expected)
        self.assertEqual(run_native(path, path).returncode, 1)
        self.assertEqual(path.read_bytes(), original)
        part = out.with_suffix(".iso.part")
        part.write_bytes(b"another writer")
        self.assertEqual(run_native(path, out).returncode, 1)
        self.assertEqual(part.read_bytes(), b"another writer")
        self.assertEqual(out.read_bytes(), expected)


def fixture_test(name):
    def test(self):
        expected = reference_image(name)
        self.assertEqual(hashlib.sha1(expected).hexdigest(), FIXTURES[name][0])
        source = write_chd(self.folder, name)
        unicode_path = self.folder / "光碟-Δ-🌕.chd"
        source.rename(unicode_path)
        with disc.open_disc_device(unicode_path) as dev:
            chd = dev.image.chd
            if name.startswith(("cd1-", "cd2-")):
                self.assertTrue(any(t.kind == "AUDIO" for t in chd.tracks))
            codec = name.partition("-")[2]
            if codec == "none":
                self.assertFalse(chd.compressed)
            elif codec != "default":
                tag = ("zstd" if codec == "zstd64k" else codec).encode("ascii")
                hunks = chd.types
                if chd.cd:
                    first = dev.image.first_frame
                    end = first + dev.total_sectors
                    hunks = hunks[first // chd.frames_per_hunk:(end - 1) // chd.frames_per_hunk + 1]
                self.assertIn(tag, {chd.codecs[t] for t in hunks if t < 4})
            self.assertEqual(dev.read_sectors(0, dev.total_sectors), expected)
            for sector in range(dev.total_sectors - 1, -1, -3):
                self.assertEqual(dev.read_sectors(sector, 5), expected[sector * SECTOR:(sector + 5) * SECTOR])
            if name != "dvd-zstd64k":  # this codec regression fixture contains only synthetic text
                fs = disc.IsoFileSystem(dev)
                self.assertTrue(fs.find_file(fs.read_system_cnf().boot_elf))
        dest = self.folder / "展開-Ω-🌕.iso"
        for jobs in ("1", "3"):
            result = run_native("--jobs", jobs, unicode_path, dest)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(b"100 %", result.stdout)
            self.assertEqual(dest.read_bytes(), expected)
            self.assertFalse(dest.with_suffix(".iso.part").exists())
    return test


for fixture in FIXTURES:
    setattr(NativeDiscTests, "test_native_" + fixture.replace("-", "_"), fixture_test(fixture))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--chdunpack", type=Path)
    args, remaining = parser.parse_known_args()
    NATIVE = args.chdunpack
    unittest.main(argv=[sys.argv[0], *remaining])
