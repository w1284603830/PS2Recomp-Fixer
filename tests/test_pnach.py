"""Offline PNACH tests using synthetic ELF/disc bytes and a loopback HTTP fixture."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import importlib.util
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import threading
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(HERE))
from disc_fixtures import boot_image, cso_image, iso_image, loadable_elf, mips_elf, raw_bin, write_chd

SCRIPT = ROOT / "tools/pnach.py"
spec = importlib.util.spec_from_file_location("fixer_pnach_tests", SCRIPT)
pnach = importlib.util.module_from_spec(spec)
spec.loader.exec_module(pnach)


def program_headers(data):
    offset, = struct.unpack_from("<I", data, 28)
    stride, count = struct.unpack_from("<HH", data, 42)
    return [struct.unpack_from("<8I", data, offset + i * stride) for i in range(count)]


def read_address(data, address, size):
    for kind, offset, base, _, filesz, _, _, _ in program_headers(data):
        if kind == 1 and base <= address and address + size <= base + filesz:
            return data[offset + address - base:offset + address - base + size]
    raise AssertionError(f"no file bytes at {address:08X}")


def menu_entries(text):
    """Read the emitted subset of ps2_cheats.cpp, rejecting anything the runtime would drop."""
    entries, checkboxes, current = [], {}, None
    for raw in text.lstrip("\ufeff").splitlines():
        line = raw.strip()
        if not line or line.startswith(("#", ";")):
            continue
        if line.startswith("["):
            label, end, tail = line[1:].partition("]")
            assert end and (not tail.strip() or tail.strip().startswith(("#", ";")))
            entries.append(label)
            assert len(entries) <= 512
            current = None if label.startswith("section:") else {"writes": []}
            if current is not None:
                checkboxes[label] = current
            continue
        key, eq, val = line.partition("=")
        assert eq and current is not None
        if key in ("help", "note"):
            current[key] = val
        else:
            assert key == "write"
            match = re.fullmatch(r"(0x[0-9A-F]{8}),(u8|u16|u32),(0x[0-9A-F]+)", val)
            assert match, line
            address, size, value = int(match[1], 16), int(match[2][1:]) // 8, int(match[3], 16)
            assert address + size <= 32 << 20 and 0 <= value < 1 << (size * 8)
            current["writes"].append((address, size, value))
            assert len(current["writes"]) <= 64
    return entries, checkboxes


class PnachTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dir = Path(tmp.name).resolve()  # resolve(): on GitHub runners TEMP is an 8.3 short path (RUNNER~1); the tools print resolved paths
        self.elf = self.dir / "TEST_000.01"
        self.elf.write_bytes(loadable_elf())
        self.patched = self.dir / "patched.elf"
        self.ini = self.dir / "cheats.ini"

    def file(self, text, name="local.pnach"):
        path = self.dir / name
        path.write_text(text, encoding="utf-8")
        return path

    def cli(self, *args, code=0, env=None, cwd=None, isolated=True):
        cmd = [sys.executable] + (["-I"] if isolated else []) + [SCRIPT, *args]
        result = subprocess.run(cmd, capture_output=True, text=True, cwd=cwd or self.dir, env=env, timeout=20)
        self.assertEqual(result.returncode, code, (result.stdout, result.stderr))
        self.assertNotIn("Traceback", result.stderr)
        return result

    def test_crc_all_disc_formats_and_bare_elf(self):
        self.assertEqual(pnach.elf_crc(bytes.fromhex("01020304 11223344 FF")), 0x40302010)
        elf = mips_elf(entry=0x00123450)
        self.elf.write_bytes(elf)
        disc = boot_image()
        paths = [self.elf]
        for name, data in (("boot.iso", disc), ("track.bin", raw_bin(disc, 2)), ("boot.cso", cso_image(disc))):
            path = self.dir / name
            path.write_bytes(data)
            paths.append(path)
        paths.append(self.file('FILE "track.bin" BINARY\n TRACK 01 MODE2/2352\n INDEX 01 00:00:00\n', "track.cue"))
        paths.append(write_chd(self.dir, "boot-cdzl"))
        expected = 0
        for offset in range(0, len(elf) - 3, 4):
            expected ^= int.from_bytes(elf[offset:offset + 4], "little")
        for path in paths:
            with self.subTest(path=path.name):
                self.assertEqual(pnach.read_program(path)[2], elf)
                self.assertEqual(self.cli("crc", path).stdout, f"{expected:08X}\n")
        self.assertEqual(self.cli("crc", self.elf, isolated=False).stdout, f"{expected:08X}\n")

    def test_boot_path_and_extent_bounds(self):
        path = self.dir / "boot.iso"
        for boot in ("cdrom0:\\..\\BOOT.ELF;1", "cdrom0:\\A\\..\\BOOT.ELF;1",
                     "cdrom0:\\BOOT.ELF;1\\..\\BOOT.ELF", "C:\\BOOT.ELF"):
            path.write_bytes(iso_image({"SYSTEM.CNF;1": f"BOOT2={boot}".encode(), "BOOT.ELF;1": loadable_elf()}))
            self.cli("crc", path, code=2)
        path.write_bytes(iso_image({"SYSTEM.CNF;1": b" " * 65537}))
        self.assertIn("64 KiB", self.cli("crc", path, code=2).stderr)
        disc = bytearray(boot_image())
        entry = disc.index(b"BOOT.ELF;1") - 33
        struct.pack_into("<I", disc, entry + 10, (64 << 20) + 1)
        path.write_bytes(disc)
        self.assertIn("64 MiB", self.cli("crc", path, code=2).stderr)
        struct.pack_into("<I", disc, entry + 10, 4096)
        path.write_bytes(disc)
        self.assertIn("extent", self.cli("crc", path, code=2).stderr)
        with self.elf.open("wb") as out:
            out.write(mips_elf())
            out.truncate((64 << 20) + 1)
        self.assertIn("64 MiB", self.cli("crc", self.elf, code=2).stderr)

    def test_parse_types_mirrors_and_sections_json(self):
        patchfile = self.file("\ufeffgametitle=Synthetic fixture\npatch=0,EE,80001000,word,11223344 // comment\n"
                              "[Screen]\nauthor=A\ndescription=Keep # and ; here // comment\ngsaspectratio=16:9\n"
                              "patch=1,EE,A0001020,byte,80\npatch=1,EE,20002000,short,1234\n"
                              "patch=1,EE,30002010,double,0102030405060708\npatch=1,EE,2004,beshort,1234\n"
                              "patch=1,EE,2008,beword,11223344\npatch=1,EE,2018,bedouble,0102030405060708\n"
                              "patch=1,EE,3000,bytes,DE AD BE\npatch=1,EE,00003004,extended,FE\n"
                              "patch=1,EE,10003006,extended,1234\npatch=1,EE,20003008,extended,ABCDEF01\n"
                              "[Other widescreen]\npatch=1,EE,1010,word,0\n", "TEST-00001_DEADBEEF.pnach")
        doc = pnach.parse_pnach(patchfile)
        self.assertEqual([(w.address, w.size, w.value) for w in doc.writes], [
            (0x1000, 4, 0x11223344), (0x1020, 1, 0x80), (0x2000, 2, 0x1234),
            (0x2010, 8, 0x0102030405060708), (0x2004, 2, 0x3412), (0x2008, 4, 0x44332211),
            (0x2018, 8, 0x0807060504030201), (0x3000, 1, 0xDE), (0x3001, 1, 0xAD), (0x3002, 1, 0xBE),
            (0x3004, 1, 0xFE), (0x3006, 2, 0x1234), (0x3008, 4, 0xABCDEF01), (0x1010, 4, 0)])
        report = json.loads(self.cli("sections", patchfile, self.elf, "--json").stdout)
        self.assertIn("DEADBEEF", report["warning"])
        self.assertEqual(report["always"]["writes"], {"file": 1, "bss": 0, "outside": 0})
        screen, other = report["sections"]
        for key, value in dict(name="Screen", title="Screen", author="A", gsaspectratio="16:9", widescreen=True,
                               description="Keep # and ; here", lines=10, usable=10, problems=[],
                               writes={"file": 3, "bss": 3, "outside": 6}).items():
            self.assertEqual(screen[key], value, key)
        self.assertTrue(other["widescreen"])
        self.assertIn("10/10", self.cli("sections", patchfile).stdout)
        result = self.cli("apply", self.elf, self.patched, "--crc", "DEADBEEF", patchfile)
        self.assertNotIn("filename CRC", result.stderr)
        self.assertEqual(read_address(self.patched.read_bytes(), 0x1000, 4), bytes.fromhex("44332211"))
        self.assertEqual(len(program_headers(self.patched.read_bytes())), 2)

    def test_rejected_codes_consume_only_their_payloads(self):
        lines = ["patch=1,IOP,1000,word,7", "patch=1,EE,02000000,byte,1", "patch=1,EE,A1FFFFFF,short,1",
                 "patch=1,EE,31FFFFFF,bytes,1122", "patch=oops", "patch=1,EE,,word,z",
                 "patch=1,EE,1010,unknown,4", "patch=1,EE,30000000,extended,0"]
        payload = "patch=1,EE,20001234,extended,FFFFFFFF"
        for op in ("30400000", "30500000", "40000000", "50000000"):
            lines.extend([f"patch=1,EE,{op},extended,0", payload])
        lines.extend(["patch=1,EE,60000000,extended,0", "patch=1,EE,00000004,extended,0", payload, payload,
                      "patch=1,EE,E0010000,extended,01FFFFFF", payload, "patch=1,EE,1000,word,7"])
        patchfile = self.file("\n".join(lines))
        row = pnach.scan_sections(patchfile)["always"]
        self.assertEqual(row["lines"], len(lines))
        self.assertEqual(row["usable"], 1)
        counts = {k: sum(p["count"] for p in row["problems"] if p["kind"] == k)
                  for k in ("target", "memory", "malformed", "unsupported", "extended", "follower")}
        self.assertEqual(counts, dict(target=1, memory=4, malformed=2, unsupported=1, extended=6, follower=8))
        self.assertEqual([(w.address, w.value) for w in pnach.parse_pnach(patchfile).writes], [(0x1000, 7)])

    def test_nested_self_set_conditions_and_open_word_toggle(self):
        patchfile = self.file("patch=1,EE,E0030001,extended,00002010\n"  # three patch lines including the nested test
                              "patch=1,EE,E0010002,extended,10002010\npatch=1,EE,1000,word,FE\n"
                              "patch=1,EE,1004,word,01\npatch=1,EE,E0010001,extended,10002010\n"
                              "patch=1,EE,1008,word,DEADBEEF\npatch=1,EE,2010,byte,1\n"
                              "patch=1,EE,E0010007,extended,00002020\npatch=1,EE,100C,word,AAAAAAAA\n"
                              "patch=1,EE,E0010009,extended,00002020\npatch=1,EE,100C,word,BBBBBBBB\n"
                              "patch=1,EE,E0010005,extended,00002030\npatch=1,EE,1010,short,1234\n")
        runtime = self.dir / "writes.txt"
        result = self.cli("apply", self.elf, self.patched, "--runtime-list", runtime, patchfile)
        self.assertIn("unresolved conditional", result.stderr)
        self.assertEqual((self.dir / "toggles.txt").read_text(), "0000100C AAAAAAAA 00002020 7\n")
        self.assertEqual(runtime.read_text().splitlines(), ["1 00001000 4 FE", "1 00001004 4 1",
                                                           "1 00002010 1 1", "1 0000100C 4 BBBBBBBB"])
        self.assertEqual(read_address(self.patched.read_bytes(), 0x1008, 12),
                         struct.pack("<III", 0, 0xBBBBBBBB, 0))
        self.assertIn(dict(kind="conditional", text="unresolved conditional write", count=1),
                      pnach.scan_sections(patchfile)["always"]["problems"])

    def test_single_override_and_independent_checkbox_conditions(self):
        local = self.file("patch=0,EE,1000,word,11\npatch=1,EE,E0010008,extended,10002050\n"
                          "patch=1,EE,1000,word,22\n[Low]\npatch=1,EE,2020,short,1\n"
                          "patch=1,EE,E0010001,extended,00002020\npatch=1,EE,2024,word,AA\n"
                          "[High]\npatch=1,EE,2020,short,2\npatch=1,EE,E0010002,extended,00002020\n"
                          "patch=1,EE,2024,word,BB\n")
        result = pnach.apply_pnach_to_elf(loadable_elf(), [local])
        self.assertEqual(read_address(result.elf, 0x1000, 4), struct.pack("<I", 0x22))
        self.assertEqual(result.selection.toggles, [(0x1000, 0x11, 0x2050, 8)])
        _, boxes = menu_entries(pnach.export_cheats_ini([local], elf=self.elf)[0])
        self.assertEqual(boxes["Low"]["writes"], [(0x2020, 2, 1), (0x2024, 4, 0xAA)])
        self.assertEqual(boxes["High"]["writes"], [(0x2020, 2, 2), (0x2024, 4, 0xBB)])

    def test_growth_caves_bss_and_overlapping_patch_order(self):
        elf = loadable_elf(phentsize=40)
        self.elf.write_bytes(elf)
        first = self.file("patch=1,EE,1000,word,11223344\npatch=1,EE,1040,word,AABBCCDD\n"
                          "patch=1,EE,3000,word,01020304\npatch=1,EE,3014,word,DEADBEEF\n"
                          "patch=1,EE,3100,word,FFEE1122\npatch=1,EE,2010,word,5\n")
        second = self.file("patch=1,EE,1001,byte,EE\npatch=1,EE,3001,byte,AA\n", "second.pnach")
        result = pnach.apply_pnach_to_elf(elf, [first, second])
        self.assertEqual({k: v for k, v in result.summary.items() if k != "warnings"},
                         dict(total_patches=8, in_elf=7, bss_grown=1, code_caves=2, ram_only=1))
        self.cli("apply", self.elf, self.patched, "--cheats-ini", self.ini, first, second)
        new = self.patched.read_bytes()
        self.assertEqual(self.elf.read_bytes(), elf)
        self.assertEqual(result.elf, new)
        text, data, cave, far = program_headers(new)
        self.assertEqual(text[4:7], (0x44, 0x80, 5))
        self.assertGreaterEqual(text[1], len(elf))
        self.assertEqual(text[1] % 16, 0)
        self.assertEqual(data, program_headers(elf)[1])
        self.assertEqual(cave[2:4], (0x3000, 0x3000))
        self.assertEqual((cave[6], far[2], far[6]), (7, 0x3100, 7))
        phoff, = struct.unpack_from("<I", new, 28)
        self.assertEqual(phoff + 4 * 40, len(new))
        self.assertEqual(new[phoff + 32:phoff + 40], b"X" * 8)
        self.assertEqual(new[phoff + 80 + 32:phoff + 120], bytes(8))
        self.assertEqual(read_address(new, 0x1000, 4), bytes.fromhex("44EE2211"))
        self.assertEqual(read_address(new, 0x1020, 36), bytes(32) + bytes.fromhex("DDCCBBAA"))
        self.assertEqual(read_address(new, 0x3000, 24), bytes.fromhex("04AA0201") + bytes(16) + bytes.fromhex("EFBEADDE"))
        ini = self.ini.read_text()
        self.assertIn(first.name, ini)
        self.assertIn(second.name, ini)
        self.assertEqual(menu_entries(ini)[1]["Always applied"]["writes"], [(0x2010, 4, 5)])

    def test_cave_padding_and_partial_writes_respect_ram_and_load_boundaries(self):
        patchfile = self.file("patch=1,EE,0FFD,byte,AA\npatch=1,EE,1FFE,byte,BB\npatch=1,EE,205F,short,CCDD\n"
                              "patch=1,EE,01FFFFFE,short,EEFF\npatch=1,EE,A1FFFFFF,short,1122\n")
        applied = pnach.apply_pnach_to_elf(loadable_elf(), [patchfile])
        self.assertEqual(applied.locations, ["cave", "cave", "boundary", "cave"])
        self.assertTrue(any("boundary" in msg for msg in applied.selection.warnings))
        for _, offset, base, _, length, _, _, alignment in program_headers(applied.elf)[2:]:
            self.assertEqual(offset % alignment, base % alignment)
            self.assertEqual(base + length, {0xFFD: 0x1000, 0x1FFE: 0x2000, 0x1FFFFFE: 0x2000000}[base])

    def test_sectioned_elf_keeps_code_visible_and_preserves_data_and_names(self):
        elf = bytearray(loadable_elf())
        names = b"\0.text\0.bss\0.shstrtab\0"
        strings = len(elf)
        elf.extend(names)
        elf.extend(bytes(-len(elf) % 4))
        shoff = len(elf)
        struct.pack_into("<I", elf, 32, shoff)
        struct.pack_into("<HHH", elf, 46, 40, 4, 3)
        headers = [(0,) * 10, (1, 1, 6, 0x1000, 0x100, 32, 0, 0, 4, 0),
                   (7, 8, 3, 0x1020, 0x120, 96, 0, 0, 4, 0), (12, 3, 0, 0, strings, len(names), 0, 0, 1, 0)]
        for header in headers:
            elf.extend(struct.pack("<10I", *header))
        patchfile = self.file("patch=1,EE,1004,word,ABCDEF\npatch=1,EE,1040,word,1234\npatch=1,EE,3000,word,5678\n")
        output = pnach.apply_pnach_to_elf(elf, [patchfile]).elf
        offset, = struct.unpack_from("<I", output, 32)
        count, = struct.unpack_from("<H", output, 48)
        sections = [struct.unpack_from("<10I", output, offset + i * 40) for i in range(count)]
        self.assertEqual(sections[2][3:6:2], (0x1044, 0x3C))
        for address, value in ((0x1004, 0xABCDEF), (0x1040, 0x1234), (0x3000, 0x5678)):
            region, = [s for s in sections if s[1] == 1 and s[2] & 4 and s[3] <= address < s[3] + s[5]]
            self.assertEqual(struct.unpack_from("<I", output, region[4] + address - region[3])[0], value)
        name = sections[-1][0] + sections[3][4]
        self.assertEqual(output[name:name + 7], b".pnach\0")

    def test_relocated_phdr_remains_mapped_by_a_load(self):
        elf = bytearray(loadable_elf())
        struct.pack_into("<H", elf, 44, 3)
        headers = [(6, 52, 0x1034, 0x1034, 96, 96, 4, 4),
                   (1, 0, 0x1000, 0x1000, 0x120, 0x130, 5, 16), program_headers(loadable_elf())[1]]
        for i, ph in enumerate(headers):
            struct.pack_into("<8I", elf, 52 + 32 * i, *ph)
        local = self.file("patch=1,EE,3000,word,1\n")
        result = pnach.apply_pnach_to_elf(elf, [local]).elf
        table, original, data, cave, mapped = program_headers(result)
        offset, = struct.unpack_from("<I", result, 28)
        self.assertEqual(table[1:6], mapped[1:6])
        self.assertEqual((table[1], table[4]), (offset, 5 * 32))
        self.assertEqual(read_address(result, mapped[2], mapped[4]), result[offset:])

    def test_f2_format_filtering_and_double_byte_order(self):
        patchfile = self.file("gametitle=Demo\n[Option]\nauthor=Fixture\ndescription=Help #1; yes\n"
                              "patch=1,EE,1000,word,CAFE\npatch=1,EE,2000,byte,12\npatch=1,EE,2004,short,3456\n"
                              "patch=1,EE,2010,double,1122334455667788\npatch=1,EE,2018,bedouble,1122334455667788\n"
                              "patch=1,EE,01FFFFFF,word,DEADBEEF\n[Other]\npatch=1,EE,2000,word,0\n")
        result = self.cli("export-cheats", patchfile, "--out", self.ini, "--elf", self.elf, "--section", "Option")
        self.assertIn("need apply", result.stderr)
        ini = self.ini.read_text(encoding="utf-8")
        for needle in (patchfile.name, f"{pnach.elf_crc(self.elf.read_bytes()):08X}", "-DPS2X_ENABLE_CHEAT_MENU=ON"):
            self.assertIn(needle, ini)
        headings, entries = menu_entries(ini)
        self.assertEqual(headings, ["section:Demo", "Option"])
        self.assertEqual(entries["Option"], dict(help="Help #1; yes", note="Author: Fixture",
                         writes=[(0x2000, 1, 0x12), (0x2004, 2, 0x3456), (0x2010, 4, 0x55667788),
                                 (0x2014, 4, 0x11223344), (0x2018, 4, 0x44332211), (0x201C, 4, 0x88776655)]))
        self.cli("apply", self.elf, self.patched, "--cheats-ini", self.ini, "--cheats-all", "--section", "Option", patchfile)
        all_ini = self.ini.read_bytes()
        self.assertIn(b"write=0x00001000,u32,0x0000CAFE", all_ini)
        self.cli("export-cheats", patchfile, "--out", self.ini, "--elf", self.elf, "--all", "--section", "Option")
        self.assertEqual(self.ini.read_bytes(), all_ini)
        self.cli("export-cheats", patchfile, "--out", self.ini)
        self.assertEqual(menu_entries(self.ini.read_text())[0], ["section:Demo", "Option", "Other"])

    def test_f2_splits_on_write_limit_and_counts_headings(self):
        patchfile = self.file("[Many]\n" + "".join(f"patch=1,EE,{0x4000 + i:X},byte,FF\n" for i in range(63)) +
                              "patch=1,EE,4040,double,123456789ABCDEF0\n")
        _, entries = menu_entries(pnach.export_cheats_ini([patchfile])[0])
        self.assertEqual(list(entries), ["Many (part 1)", "Many (part 2)"])
        self.assertEqual([len(e["writes"]) for e in entries.values()], [63, 2])
        patchfile = self.file("".join(f"[Option {i}]\npatch=1,EE,1000,byte,7F\n" for i in range(511)))
        self.cli("export-cheats", patchfile, "--out", self.ini)
        self.assertEqual(len(menu_entries(self.ini.read_text())[0]), 512)
        before = self.ini.read_bytes()
        with patchfile.open("a") as stream:
            stream.write("[Overflow]\npatch=1,EE,1000,byte,80\n")
        self.assertIn("512", self.cli("export-cheats", patchfile, "--out", self.ini, code=2).stderr)
        self.assertEqual(self.ini.read_bytes(), before)

    def test_invalid_elf_returns_two_and_preserves_outputs(self):
        patchfile = self.file("patch=1,EE,1000,word,7F")
        original = loadable_elf()
        bad = [b"", original[:20], original[:110], mips_elf(), mips_elf(machine=62), mips_elf(cls=2), mips_elf(data=2)]
        for offset, fmt, value in ((40, "H", 1), (28, "I", 0xFFFFFFFF), (42, "H", 31), (44, "H", 0xFFFF),
                                   (56, "I", len(original) - 1), (68, "I", 0x90), (32, "I", 0xFFFFFFFF)):
            elf = bytearray(original)
            struct.pack_into("<" + fmt, elf, offset, value)
            bad.append(elf)
        self.patched.write_bytes(b"prior")
        for i, data in enumerate(bad):
            with self.subTest(case=i):
                self.elf.write_bytes(data)
                self.cli("apply", self.elf, self.patched, "--cheats-ini", self.ini, patchfile, code=2)
                self.assertEqual(self.patched.read_bytes(), b"prior")
                self.assertFalse(self.ini.exists())

    def server(self):
        routes, seen = {}, []

        class Handler(BaseHTTPRequestHandler):
            def do_GET(self):
                seen.append(self.path)
                code, body = routes.get(self.path, (404, b""))
                self.send_response(code)
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def log_message(self, *args):
                pass

        server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        worker = threading.Thread(target=server.serve_forever, daemon=True)
        worker.start()
        self.addCleanup(server.server_close)
        self.addCleanup(worker.join)
        self.addCleanup(server.shutdown)
        url = f"http://127.0.0.1:{server.server_port}"
        env = dict(os.environ, PS2_PNACH_REPO=url + "/patches", PS2_PNACH_TREE_URL="",
                   HTTP_PROXY=url, HTTPS_PROXY=url, ALL_PROXY=url, NO_PROXY="127.0.0.1")
        env.update({k.lower(): env[k] for k in ("HTTP_PROXY", "HTTPS_PROXY", "ALL_PROXY", "NO_PROXY")})
        return routes, seen, url, env

    def test_fetch_exact_short_and_crc_only_404_and_network_error(self):
        routes, seen, _, env = self.server()
        # Force leading zeros in a real XOR-32 checksum to exercise all four name candidates.
        elf = loadable_elf()
        elf += struct.pack("<I", pnach.elf_crc(elf) ^ 0xABCD)
        disc = self.dir / "serial.iso"
        disc.write_bytes(iso_image({"SYSTEM.CNF;1": b"BOOT2=cdrom0:\\TEST_000.01;1", "TEST_000.01;1": elf}))
        names = ["TEST-00001_0000ABCD", "TEST-00001_ABCD", "0000ABCD", "ABCD"]
        urls = ["/patches/" + name + ".pnach" for name in names]
        for i, url in enumerate(urls):
            with self.subTest(match=url):
                seen.clear()
                routes.clear()
                payload = b"patch=0,EE,1000,byte,0\n"
                routes[url] = (200, payload)
                result = self.cli("fetch", disc, "--json", env=env)
                report = json.loads(result.stdout)
                self.assertEqual(report["status"], "ok")
                self.assertEqual((report["serial"], report["crc"]), ("TEST-00001", "0000ABCD"))
                saved = Path(report["file"])
                self.assertEqual(saved, self.dir / "pnach_patches" / (names[i] + ".pnach"))
                self.assertEqual(saved.read_bytes(), payload)
                self.assertEqual(seen, urls[:i + 1])
        routes.clear()
        seen.clear()
        dest = self.dir / "missing"
        result = self.cli("fetch", disc, "--out", dest, "--json", code=1, env=env)
        self.assertEqual(json.loads(result.stdout)["kind"], "Missing")
        self.assertEqual(seen, urls)
        self.assertFalse(dest.exists())
        routes[urls[0]] = (503, b"")
        result = self.cli("fetch", disc, "--out", dest, "--json", code=2, env=env)
        self.assertIn("503", result.stderr)
        self.assertEqual(json.loads(result.stdout)["kind"], "Problem")

    def test_tree_override_uses_only_matching_crc_and_safe_filenames(self):
        routes, seen, url, env = self.server()
        env["PS2_PNACH_TREE_URL"] = url + "/tree"
        crc = f"{pnach.elf_crc(self.elf.read_bytes()):08X}"
        name = f"ABCD-12345_{crc}.pnach"
        paths = ["../" + name, "ABCD-12345_DEADBEEF.pnach", name]
        routes["/tree"] = (200, json.dumps({"tree": [dict(path=p, type="blob") for p in paths]}).encode())
        routes["/patches/" + name] = (200, b"patch=0,EE,1000,byte,0\n")
        result = self.cli("fetch", self.elf, "--out", self.dir / "tree-result", "--json", env=env)
        self.assertEqual(json.loads(result.stdout)["name"], name)
        self.assertEqual(seen[-2:], ["/tree", "/patches/" + name])
        routes["/tree"] = (200, b"{")
        self.assertIn("tree", self.cli("fetch", self.elf, "--json", code=2, env=env).stderr)

    def test_offline_commands_never_request_a_patch(self):
        _, seen, url, env = self.server()
        env["PS2_PNACH_TREE_URL"] = url + "/tree"
        local = self.file("patch=1,EE,1000,word,1\n")
        for args in (("crc", self.elf), ("sections", local, self.elf, "--json"), ("apply", self.elf, self.patched, local),
                     ("export-cheats", local, "--elf", self.elf, "--out", self.ini)):
            self.cli(*args, env=env)
        self.assertIn("default fetch directory", self.cli("fetch", self.elf, cwd=ROOT, env=env, code=2).stderr)
        self.assertEqual(seen, [])
        with patch("socket.socket.connect", side_effect=AssertionError("offline API opened a socket")):
            elf = pnach.read_program(self.elf)[2]
            pnach.scan_sections(local, elf)
            pnach.apply_pnach_to_elf(elf, [local])
            pnach.export_cheats_ini([local], elf=self.elf)

    def test_input_aliases_unknown_sections_and_stale_toggles(self):
        local = self.file("patch=1,EE,1000,word,1\n")
        before = self.elf.read_bytes()
        self.cli("apply", self.elf, self.elf, local, code=2)
        self.cli("apply", self.elf, self.patched, "--section", "Missing", local, code=2)
        self.cli("export-cheats", local, "--out", self.elf, "--elf", self.elf, code=2)
        self.assertEqual(self.elf.read_bytes(), before)
        self.assertFalse(self.patched.exists())
        runtime = self.file("1 0000100C 4 BBBBBBBB\n", "runtime.txt")
        toggles = self.file("0000100C AAAAAAAA 00002020 7\n", "toggles.txt")
        self.cli("apply", self.elf, self.patched, "--runtime-list", runtime, local)
        self.assertEqual(toggles.read_bytes(), b"")
        toggles.write_bytes(b"user notes")
        self.cli("apply", self.elf, self.patched, "--runtime-list", runtime, local)
        self.assertEqual(toggles.read_bytes(), b"user notes")


if __name__ == "__main__":
    unittest.main()
