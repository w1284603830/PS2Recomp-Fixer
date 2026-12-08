"""The production in-game menu (ps2_host_menu.cpp): opt-in, Escape / START holds, pages, fallbacks and the test hook."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
sys.path.insert(0, str(Path(__file__).resolve().parent))
import cxx  # noqa: E402  g++ on Linux, clang-cl on Windows

ROOT = Path(__file__).resolve().parents[1]
RT = ROOT / "third_party/src/PS2Recomp/ps2xRuntime"
SCRIPT = ("0:esc_down;0.8:esc_up;0.9:page:display;1.0:window:1024x768;1.1:mode:borderless;1.2:scale:3;1.3:rumble:0;"
          "1.4:volume:55;1.5:overlay:1;1.6:export;1.7:swap;1.8:glyphs:xbox;1.9:p2:off;2.0:exit")


@unittest.skipUnless(cxx.available(), cxx.REASON)
class HostMenuTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temp.cleanup)
        cls.exe = Path(cls.temp.name) / "host_menu_tests"
        command = ["g++", "-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-pthread",
                   "-fsanitize=address,undefined,float-cast-overflow", "-fno-sanitize-recover=all",
                   "-I", str(ROOT / "tests/stubs/host_menu"), "-I", str(RT / "include"), "-I", str(RT / "src/lib"),
                   str(ROOT / "tests/host_menu_tests.cpp"), str(RT / "src/lib/ps2_host_menu.cpp")]
        if os.name == "nt":
            command.append("-luser32")  # the default exit posts WM_CLOSE
        result = cxx.run(command + ["-o", str(cls.exe)], capture_output=True, text=True)
        if result.returncode:
            raise RuntimeError(result.stderr)

    def run_case(self, mode, script=None):
        env = {k: v for k, v in os.environ.items() if k != "PS2_HOST_MENU_TEST"}
        env["ASAN_OPTIONS"] = "detect_leaks=0"
        if script:
            env["PS2_HOST_MENU_TEST"] = script
        result = subprocess.run([str(self.exe), mode], capture_output=True, text=True, encoding="utf-8",
                                errors="replace", timeout=30, env=env)
        self.assertEqual(result.returncode, 0, result.stderr)
        return result.stderr

    def test_off_until_the_runner_enables_it(self):
        self.run_case("neutral")

    def test_off_with_the_cpu_raster(self):
        self.run_case("cpu-raster")

    def test_escape_tap_reaches_the_game_and_a_hold_opens_the_menu(self):
        self.run_case("escape")

    def test_controller_start_tap_hold_back_and_close(self):
        self.run_case("start")

    def test_sidebar_pages_and_translations(self):
        self.run_case("sidebar")

    def test_older_table_gets_centered_panels(self):
        self.run_case("centered")

    def test_f2_and_f3_panels_take_the_slot(self):
        self.run_case("yield")

    def test_scripted_actions(self):
        log = self.run_case("script", SCRIPT)
        self.assertIn("[menu] open (Esc)", log)
        self.assertIn("[menu] exit", log)

    def test_hidden_window_keeps_its_display_mode(self):
        self.run_case("hidden")

    def test_exclusive_fullscreen_only_when_supported(self):
        self.run_case("exclusive")
        log = self.run_case("no-exclusive", "0:esc_down;0.8:esc_up;1.0:mode:exclusive")
        self.assertIn("test t=1.00 mode exclusive", log)


if __name__ == "__main__":
    unittest.main()
