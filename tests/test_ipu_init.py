"""Compile the production IPU initializer and generic runner against recording host stubs."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
import sys
sys.path.insert(0, str(Path(__file__).resolve().parent))
import cxx  # noqa: E402  g++ on Linux, clang-cl on Windows

ROOT = Path(__file__).resolve().parents[1]
STUBS = ROOT / "tests/stubs/ipu"
LIB = ROOT / "third_party/src/PS2Recomp/ps2xRuntime/src/lib"


@unittest.skipUnless(cxx.available(), cxx.REASON)
class IpuInitTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temp.cleanup)
        cls.directory = Path(cls.temp.name)
        ipu = cls.directory / "lib/Kernel/Stubs"
        runner = cls.directory / "runner"
        gs = cls.directory / "lib/gs"
        for path in (ipu, runner, gs):
            path.mkdir(parents=True)
        for name in ("IPU.cpp", "IPU.h", "GuestAddress.h"):
            shutil.copyfile(LIB / "Kernel/Stubs" / name, ipu / name)
        shutil.copyfile(LIB / "gs/dod_pcsx2_gs.h", gs / "dod_pcsx2_gs.h")
        shutil.copyfile(ROOT / "examples/generic_runner/main.cpp", runner / "main.cpp")
        cls.exe = cls.directory / "ipu_tests"
        cls.runner = cls.directory / "runner_tests"
        common = ["g++", "-std=c++20", "-Wall", "-Wextra", "-fsanitize=undefined",
                  "-fno-sanitize-recover=all", "-I", str(STUBS), "-I", str(ipu), "-I", str(LIB.parents[1] / "include")]
        for files, output in (([ROOT / "tests/ipu_init_tests.cpp"], cls.exe),
                              ([runner / "main.cpp", ipu / "IPU.cpp", LIB / "ps2_pgo.cpp",  # the runner flushes PGO profiles before exiting
                               ROOT / "tests/generic_runner_stubs.cpp"], cls.runner)):
            result = cxx.run([*common, *map(str, files), "-o", str(output)], capture_output=True, text=True)
            if result.returncode:
                raise RuntimeError(result.stderr)

    def run_case(self, mode):
        result = subprocess.run([str(self.exe), mode], capture_output=True, text=True, timeout=5)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_no_game_specific_defaults(self):
        self.run_case("unconfigured")

    def test_bad_table_ranges_and_alignment_do_not_touch_guest_state(self):
        for mode in ("invalid-iq", "invalid-vq", "unaligned-iq", "unaligned-vq", "invalid-helper", "unaligned-helper", "invalid-segment"):
            with self.subTest(mode=mode):
                self.run_case(mode)

    def test_reloading_clears_the_previous_game_config(self):
        self.run_case("reset")

    def test_direct_dma_initialization(self):
        self.run_case("direct")

    def test_missing_guest_helper_falls_back_to_direct_dma(self):
        self.run_case("missing-helper")

    def test_guest_helper_completes_initialization_once(self):
        self.run_case("helper")

    def test_last_valid_ram_ranges(self):
        self.run_case("last-byte")

    def test_mirrored_ram_addresses(self):
        self.run_case("mirrors")

    def test_initialization_failures_do_not_load_tables(self):
        for mode in ("memory-failure", "sync-failure", "null-runtime"):
            with self.subTest(mode=mode):
                self.run_case(mode)

    def run_runner(self, *args):
        return subprocess.run([str(self.runner), *args], capture_output=True, text=True, timeout=5)

    def test_runner_rejects_unknown_and_missing_options(self):
        for args in (("--iso",), ("--ipu_iq",), ("--typo", "1"), ("--", "1")):
            with self.subTest(args=args):
                result = self.run_runner(*args)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertNotIn("[test-runtime] initialize", result.stderr)

    def test_runner_validates_ipu_config_before_initializing_host(self):
        with tempfile.TemporaryDirectory() as directory:
            elf, iso = (Path(directory) / name for name in ("boot.elf", "game.iso"))
            elf.touch()
            iso.touch()
            base = ("--elf", str(elf), "--iso", str(iso))
            for args in (("--ipu_iq", "4096"), ("--ipu_vq", "8192"),
                         ("--ipu_iq", "-1", "--ipu_vq", "8192"),
                         ("--ipu_iq", "4294967296", "--ipu_vq", "8192"),
                         ("--ipu_iq", "4096junk", "--ipu_vq", "8192"),
                         ("--ipu_iq", "4097", "--ipu_vq", "8192"),
                         ("--ipu_iq", "0x1ffffc0", "--ipu_vq", "8192"),
                         ("--ipu_iq", "4096", "--ipu_vq", "8192", "--ipu_d4_chcr", "0x3001"),
                         ("--gparam", "0x100000000"), ("--gparam", "0x10002010"),
                         ("--gparam", "0x1fffff8"), ("--gparam", "0x1001")):
                with self.subTest(args=args):
                    result = self.run_runner(*base, *args)
                    self.assertEqual(result.returncode, 2, result.stderr)
                    self.assertNotIn("[test-runtime] initialize", result.stderr)
            result = self.run_runner(*base, "--ipu_iq", "0x1000", "--ipu_vq", "0008192", "--ipu_d4_chcr", "0")
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("[test-runtime] initialize", result.stderr)
            self.assertIn("[test-runtime] ipu=1", result.stderr)
            result = self.run_runner(*base)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("[test-runtime] ipu=0", result.stderr)

    def test_runner_menu_is_opt_in_and_saves_into_game_ini(self):
        settings = self.directory / "game.ini"  # the runner reads game.ini next to its executable
        self.addCleanup(settings.unlink, missing_ok=True)
        with tempfile.TemporaryDirectory() as directory:
            elf, iso = (Path(directory) / name for name in ("boot.elf", "game.iso"))
            elf.touch()
            iso.touch()
            base = ("--elf", str(elf), "--iso", str(iso))
            result = self.run_runner(*base)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertNotIn("[test-menu]", result.stderr)  # off by default
            self.assertNotIn("[test-report]", result.stderr)  # unset: PS2_PERF_OVERLAY keeps deciding

            original = (b"\xef\xbb\xbf# my settings\r\nwindow = 640x480\r\n; keep this\r\n"
                        b"rumble=0\r\nwindow=320x240\r\nperf_overlay = 1\r\n")
            settings.write_bytes(original)
            result = self.run_runner(*base, "--host_menu", "1", "--title", "Sample")
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("[test-report] overlay=1", result.stderr)
            # No audio device in the stub raylib, so the volume hook stays empty; rumble always has one.
            self.assertIn("[test-menu] enable display=0 volume=100 rumble=0 settings=game.ini title=Sample "
                          "setVolume=0 setRumble=1", result.stderr)
            # Every window line is rewritten in place (the last one is the one readIni keeps); the BOM, comments,
            # other keys and CRLF endings stay; volume is appended.
            self.assertEqual(settings.read_bytes(),
                             b"\xef\xbb\xbf# my settings\r\nwindow = 800x600\r\n; keep this\r\n"
                             b"rumble=0\r\nwindow = 800x600\r\nperf_overlay = 1\r\nvolume = 40\r\n")
            self.assertFalse(settings.with_name("game.ini.tmp").exists())
            result = self.run_runner(*base, "--host_menu", "1")
            self.assertIn("[test-menu] enable display=0 volume=40 rumble=0", result.stderr)
