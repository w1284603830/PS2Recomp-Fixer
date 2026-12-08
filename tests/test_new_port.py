"""tools/new_port.py on synthetic disc images (no game data): python -m unittest discover -s tests -v."""
import hashlib
import importlib.util
import json
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

TOOLS = Path(__file__).resolve().parents[1] / "tools"
sys.path.insert(0, str(Path(__file__).resolve().parent))
from disc_fixtures import SECTOR, boot_image, cso_image, iso_image, loadable_elf, mips_elf, raw_bin, write_chd


class NewPortTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.dir = Path(self.temp.name).resolve()  # resolve(): on GitHub runners TEMP is an 8.3 short path (RUNNER~1); the tools print resolved paths
        # Keep the checkout under test and the synthetic port output in separate directories,
        # including when TMPDIR is inside the developer's working tree.
        self.repo = self.dir / "checkout"
        tools = self.repo / "tools"
        tools.mkdir(parents=True)
        for script in ("new_port.py", "iso_extract.py"):
            shutil.copyfile(TOOLS / script, tools / script)
        shutil.copytree(TOOLS / "ps2_disc_toolkit", tools / "ps2_disc_toolkit", ignore=shutil.ignore_patterns("__pycache__"))

    def run_tool(self, *args):
        return subprocess.run([sys.executable, "-I", str(self.repo / "tools/new_port.py"), "--no-analyzer", *args], capture_output=True,
                              text=True, timeout=60)

    def write_iso(self, files, **kwargs):
        iso = self.dir / "disc.iso"
        iso.write_bytes(iso_image(files, **kwargs))
        return iso

    def test_disc_image_to_port_folder(self):
        elf = mips_elf(entry=0x00123450)
        iso = self.write_iso({"SYSTEM.CNF;1": b"BOOT2 = cdrom0:\\SLUS_123.45;1\r\nVER = 1.00\r\nVMODE = NTSC\r\n",
                              "SLUS_123.45;1": elf})
        out = self.dir / "port"
        result = self.run_tool("--iso", str(iso), "--out", str(out), "--title", "Test Game")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((out / "game/SLUS_123.45").read_bytes(), elf)
        info = json.loads((out / "port.json").read_text(encoding="utf-8"))
        self.assertEqual(info["serial"], "SLUS-12345")
        self.assertEqual(info["entry"], 0x00123450)
        self.assertEqual(info["title"], "Test Game")
        toml = (out / "recomp.toml").read_text(encoding="utf-8")
        self.assertIn("native = []", toml)
        self.assertIn((out / "game/SLUS_123.45").as_posix(), toml)
        ini = (out / "game.ini").read_text(encoding="utf-8")
        self.assertIn(f"iso = {iso.resolve()}", ini)
        self.assertIn("title = Test Game", ini)
        steps = (out / "PORT_STEPS.md").read_text(encoding="utf-8")
        for needle in ("ps2_analyzer", "ps2_recomp", "sync_generated.py", "generic_runner", "native"):
            self.assertIn(needle, steps)

    def test_boot_elf_given_directly(self):
        source = self.dir / "SLES_501.23"
        source.write_bytes(mips_elf())
        out = self.dir / "port"
        result = self.run_tool("--elf", str(source), "--out", str(out))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("# iso =", (out / "game.ini").read_text(encoding="utf-8"))
        self.assertEqual(json.loads((out / "port.json").read_text(encoding="utf-8"))["serial"], "SLES-50123")

    def test_container_inputs_and_isolated_extractor(self):
        image = boot_image()
        elf = mips_elf(entry=0x00123450)
        paths = []
        plain = self.dir / "boot.iso"
        plain.write_bytes(image)
        paths.append((plain, "ISO-2048"))
        for mode in (1, 2):
            binary = self.dir / f"boot{mode}.bin"
            binary.write_bytes(raw_bin(image, mode))
            cue = self.dir / f"boot{mode}.cue"
            name = f'"{binary.name}"' if mode == 1 else binary.name
            cue.write_text(f"FILE {name} BINARY\n  TRACK 01 MODE{mode}/2352\n    INDEX 01 00:00:00\n")
            paths.extend(((binary, "BIN-2352"), (cue, "BIN-2352")))
        for version, fmt in ((1, "CSO-ZLIB"), (2, "CSO-v2")):
            cso = self.dir / f"v{version}.cso"
            cso.write_bytes(cso_image(image, version))
            paths.append((cso, fmt))
        for codec in ("zlib", "lzma", "cdzl"):
            paths.append((write_chd(self.dir, f"boot-{codec}"), f"CHD-v5({codec})"))

        for index, (path, fmt) in enumerate(paths):
            with self.subTest(container=path.name):
                out = self.dir / f"port-{index}"
                result = self.run_tool("--iso", path, "--out", out)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual((out / "game/BOOT.ELF").read_bytes(), elf)
                info = json.loads((out / "port.json").read_text(encoding="utf-8"))
                self.assertEqual(info["disc_format"], fmt)
                self.assertEqual(info["iso"], str(path))
                self.assertEqual(info["serial"], "BOOT.ELF")
                self.assertEqual(info["elf_sha1"], hashlib.sha1(elf).hexdigest())
                self.assertEqual(info["entry"], 0x00123450)
                self.assertIn((out / "game/BOOT.ELF").as_posix(), (out / "recomp.toml").read_text(encoding="utf-8"))
                self.assertIn(f"iso = {path}", (out / "game.ini").read_text(encoding="utf-8"))
                extracted = self.dir / f"extracted-{index}"
                result = subprocess.run([sys.executable, "-I", self.repo / "tools/iso_extract.py",
                                         path, extracted, str(len(elf)), "/boot"], capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout, f"/BOOT.ELF\tlba=22\tsize={len(elf)}\n")
                self.assertEqual([f.name for f in extracted.iterdir()], ["BOOT.ELF"])
                self.assertEqual((extracted / "BOOT.ELF").read_bytes(), elf)
        out = self.dir / "alias"
        result = self.run_tool("--disc", self.dir / "boot2.cue", "--out", out)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((out / "game/BOOT.ELF").read_bytes(), elf)

    def test_dvd9_boot_extent_on_second_layer(self):
        elf = mips_elf()
        first = iso_image({"SYSTEM.CNF;1": b"BOOT2=cdrom0:\\SECOND.ELF;1\r\n"})
        second = iso_image({"SYSTEM.CNF;1": b"unused second-layer configuration", "SECOND.ELF;1": elf})
        path = self.dir / "two.iso"
        path.write_bytes(first + second[16 * SECTOR:])
        out = self.dir / "layered-port"
        result = self.run_tool("--disc", path, "--out", out)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((out / "game/SECOND.ELF").read_bytes(), elf)

    def test_invalid_inputs_are_rejected(self):
        cases = {
            "no pvd": ({"SYSTEM.CNF;1": b"BOOT2 = cdrom0:\\A.ELF;1\n", "A.ELF;1": mips_elf()}, {"pvd": False}, "ISO9660"),
            "no system.cnf": ({"A.ELF;1": mips_elf()}, {}, "SYSTEM.CNF"),
            "ps1 disc": ({"SYSTEM.CNF;1": b"BOOT = cdrom:\\SLUS_000.01;1\n"}, {}, "BOOT2"),
            "missing elf": ({"SYSTEM.CNF;1": b"BOOT2 = cdrom0:\\GONE.ELF;1\n"}, {}, "not on the disc"),
            "traversal": ({"SYSTEM.CNF;1": b"BOOT2 = cdrom0:\\..\\X.ELF;1\n"}, {}, "usable path"),
            "not mips": ({"SYSTEM.CNF;1": b"BOOT2 = cdrom0:\\A.ELF;1\n", "A.ELF;1": mips_elf(machine=62)}, {}, "not MIPS"),
            "64-bit": ({"SYSTEM.CNF;1": b"BOOT2 = cdrom0:\\A.ELF;1\n", "A.ELF;1": mips_elf(cls=2)}, {}, "32-bit"),
            "not elf": ({"SYSTEM.CNF;1": b"BOOT2 = cdrom0:\\A.ELF;1\n", "A.ELF;1": b"MZ" + b"\0" * 80}, {}, "not an ELF"),
        }
        for name, (files, kwargs, message) in cases.items():
            with self.subTest(name):
                iso = self.write_iso(files, **kwargs)
                out = self.dir / ("out-" + name.replace(" ", "-"))
                result = self.run_tool("--iso", str(iso), "--out", str(out))
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertIn(message, result.stderr)
                self.assertFalse((out / "game").exists(), "nothing is written for a rejected input")

    def test_output_inside_repository_or_non_empty_is_refused(self):
        source = self.dir / "SLUS_123.45"
        source.write_bytes(mips_elf())
        inside_repo = self.repo / "build/new-port-test"
        result = self.run_tool("--elf", str(source), "--out", str(inside_repo))
        self.assertEqual(result.returncode, 3)
        self.assertIn("inside this repository", result.stderr)
        self.assertFalse(inside_repo.exists())
        out = self.dir / "used"
        out.mkdir()
        (out / "keep.txt").write_text("user file", encoding="utf-8")
        result = self.run_tool("--elf", str(source), "--out", str(out))
        self.assertEqual(result.returncode, 3)
        self.assertEqual(sorted(p.name for p in out.iterdir()), ["keep.txt"])
        result = self.run_tool("--elf", str(source), "--out", str(out), "--force")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((out / "keep.txt").read_text(encoding="utf-8"), "user file")

    def pnach(self, text, name="fixture.pnach"):
        shutil.copyfile(TOOLS / "pnach.py", self.repo / "tools/pnach.py")
        path = self.dir / name
        path.write_text(text, encoding="utf-8")
        return path

    def test_iso_pnach_backup_metadata_and_automatic_ram_cheats(self):
        elf = loadable_elf()
        iso = self.write_iso({"SYSTEM.CNF;1": b"BOOT2=cdrom0:\\TEST_000.01;1", "TEST_000.01;1": elf})
        first = self.pnach("patch=0,EE,1000,word,55AA\n[Selected]\ndescription=Hold value\n"
                           "patch=1,EE,2010,short,CAFE\n[Other]\npatch=1,EE,1008,word,1234\n")
        second = self.pnach("patch=0,EE,1040,word,12345678\npatch=0,EE,3000,word,FF\n", "more.pnach")
        out = self.dir / "port"
        result = self.run_tool("--iso", iso, "--pnach", first, "--pnach", second, "--pnach-section", "Selected", "--out", out)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("cheats.ini", result.stdout)
        path = out / "game/TEST_000.01"
        self.assertEqual((path.parent / "TEST_000.01.orig").read_bytes(), elf)
        patched = path.read_bytes()
        phoff, = struct.unpack_from("<I", patched, 28)
        offset, = struct.unpack_from("<I", patched, phoff + 4)
        self.assertEqual(struct.unpack_from("<I", patched, offset)[0], 0x55AA)
        self.assertEqual(patched[offset + 8:offset + 12], bytes(4))
        self.assertEqual(struct.unpack_from("<I", patched, offset + 0x40)[0], 0x12345678)
        info = json.loads((out / "port.json").read_text(encoding="utf-8"))
        crc = 0
        for (word,) in struct.iter_unpack("<I", elf):
            crc ^= word
        self.assertEqual(info["elf_crc32"], f"{crc:08X}")
        self.assertEqual(info["elf_orig_sha1"], hashlib.sha1(elf).hexdigest())
        self.assertEqual(info["elf_sha1"], hashlib.sha1(patched).hexdigest())
        self.assertEqual(info["pnach_files"], [str(first.resolve()), str(second.resolve())])
        self.assertEqual(info["pnach_sections"], ["Selected"])
        self.assertEqual(info["pnach"], dict(total_patches=4, in_elf=3, bss_grown=1, code_caves=1,
                                           ram_only=1, cheats_ini="cheats.ini", warnings=[]))
        self.assertIn(path.as_posix(), (out / "recomp.toml").read_text(encoding="utf-8"))
        self.assertIn(f"elf = {path}", (out / "game.ini").read_text(encoding="utf-8"))
        ini = (out / "cheats.ini").read_text(encoding="utf-8")
        self.assertIn("[Selected]", ini)
        self.assertIn("help=Hold value", ini)
        self.assertEqual([s for s in ini.splitlines() if s.startswith("write=")], ["write=0x00002010,u16,0xCAFE"])
        steps = (out / "PORT_STEPS.md").read_text(encoding="utf-8")
        for text in (first.name, second.name, "TEST_000.01.orig", "cheats.ini", "-DPS2X_ENABLE_CHEAT_MENU=ON"):
            self.assertIn(text, steps)

    def test_elf_pnach_cheats_and_static_only_default(self):
        source = self.dir / "boot.elf"
        original = loadable_elf()
        source.write_bytes(original)
        local = self.pnach("patch=0,EE,1000,word,11223344\n")
        for extra in ([], ["--pnach-cheats"]):
            out = self.dir / ("with-menu" if extra else "static-only")
            result = self.run_tool("--elf", source, "--out", out, "--pnach", local, *extra)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual((out / "game/boot.elf.orig").read_bytes(), original)
            self.assertEqual((out / "game/boot.elf").read_bytes()[0x100:0x104], bytes.fromhex("44332211"))
            ini = out / "cheats.ini"
            self.assertEqual(ini.exists(), bool(extra))
            if extra:
                self.assertIn("write=0x00001000,u32,0x11223344", ini.read_text(encoding="utf-8"))
        self.assertEqual(source.read_bytes(), original)

    def test_pnach_input_errors_leave_port_uncreated(self):
        source = self.dir / "boot.elf"
        source.write_bytes(loadable_elf())
        out = self.dir / "bad-port"
        local = self.pnach("patch=0,EE,1000,byte,FF\n")
        for args in (["--pnach-section", "Name"], ["--pnach", self.dir / "missing.pnach"],
                     ["--pnach", self.dir], ["--pnach", local, "--pnach-section", "Missing"]):
            result = self.run_tool("--elf", source, "--out", out, *args)
            self.assertEqual(result.returncode, 2, result.stderr)
            self.assertFalse(out.exists())
        source.write_bytes(loadable_elf()[:120])
        result = self.run_tool("--elf", source, "--pnach", local, "--out", out)
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertFalse(out.exists())

    def test_no_pnach_preserves_the_legacy_boot_line_and_metadata(self):
        elf = mips_elf()
        iso = self.write_iso({"SYSTEM.CNF;1": b"BOOT2=cdrom0:\\BOOT.ELF;1 # comment\r\n", "BOOT.ELF;1": elf})
        out = self.dir / "legacy"
        result = self.run_tool("--iso", iso, "--out", out)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((out / "game/BOOT.ELF").read_bytes(), elf)
        self.assertFalse((out / "game/BOOT.ELF.orig").exists())
        self.assertNotIn("pnach", json.loads((out / "port.json").read_text(encoding="utf-8")))

    def test_analyzer_receives_patched_file(self):
        local = self.pnach("patch=0,EE,1000,word,11223344\n")
        source = self.dir / "boot.elf"
        source.write_bytes(loadable_elf())
        out = self.dir / "analyzed"
        spec = importlib.util.spec_from_file_location("new_port_test", self.repo / "tools/new_port.py")
        port = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(port)

        def analyzer(command, **kwargs):
            self.assertEqual(Path(command[1]), out / "game/boot.elf")
            self.assertEqual(Path(command[1]).read_bytes()[0x100:0x104], bytes.fromhex("44332211"))
            self.assertEqual((out / "game/boot.elf.orig").read_bytes(), source.read_bytes())
            Path(command[2]).write_text("[general]\nnative = []\n", encoding="utf-8")
            return subprocess.CompletedProcess(command, 0, "", "")

        with patch.object(port.subprocess, "run", side_effect=analyzer) as run:
            self.assertEqual(port.main(["--elf", str(source), "--out", str(out), "--pnach", str(local),
                                        "--analyzer", sys.executable]), 0)
            run.assert_called_once()
        self.assertIn("generated by ps2_analyzer", (out / "PORT_STEPS.md").read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()
