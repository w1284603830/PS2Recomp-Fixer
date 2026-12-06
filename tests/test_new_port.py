"""tools/new_port.py on synthetic disc images (no game data): python -m unittest discover -s tests -v."""
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parents[1] / "tools"
sys.path.insert(0, str(Path(__file__).resolve().parent))
from disc_fixtures import SECTOR, boot_image, cso_image, iso_image, mips_elf, raw_bin, write_chd


class NewPortTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.dir = Path(self.temp.name)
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


if __name__ == "__main__":
    unittest.main()
