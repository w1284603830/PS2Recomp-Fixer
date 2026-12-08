"""The production IPU core (ps2_ipu.c) with PS2_IPU_SEGMENT_HASH: per-reset output hashes for decoder A/B runs."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
import sys
sys.path.insert(0, str(Path(__file__).resolve().parent))
import cxx  # noqa: E402  g++ on Linux, clang-cl on Windows

ROOT = Path(__file__).resolve().parents[1]
IPU = ROOT / "third_party/src/PS2Recomp/ps2xRuntime/src/lib/ipu"


@unittest.skipUnless(cxx.available(), cxx.REASON)
class IpuSegmentHashTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temp.cleanup)
        directory = Path(cls.temp.name)
        cls.exe = directory / "ipu_segment_hash_tests"
        flags = ["-Wall", "-Wextra", "-fsanitize=undefined", "-fno-sanitize-recover=all", "-I", str(IPU)]
        core = directory / "ps2_ipu.o"
        for command in (["g++", "-x", "c", "-std=c11", *flags, "-c", str(IPU / "ps2_ipu.c"), "-o", str(core)],
                        ["g++", "-std=c++17", *flags, str(ROOT / "tests/ipu_segment_hash_tests.cpp"), str(core),
                         "-lm", "-o", str(cls.exe)]):
            result = cxx.run(command, capture_output=True, text=True)
            if result.returncode:
                raise RuntimeError(result.stderr)

    def run_case(self, mode, **env):
        clean = {k: v for k, v in os.environ.items() if k not in ("PS2_IPU_SEGMENT_HASH", "DOD_IPU_SEGMENT_HASH")}
        result = subprocess.run([str(self.exe), mode], capture_output=True, text=True, timeout=10,
                                env={**clean, **env})
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_off_by_default(self):
        self.run_case("off")

    def test_segments_hash_what_the_game_received(self):
        self.run_case("on", PS2_IPU_SEGMENT_HASH="1")

    def test_older_dod_name_still_works(self):
        self.run_case("on", DOD_IPU_SEGMENT_HASH="1")


if __name__ == "__main__":
    unittest.main()
