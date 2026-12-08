"""ps2xRuntime/cmake/ps2x_required_hooks.py: a port's hand-reviewed files must keep their recorded SHA-256."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
TOOL = ROOT / "third_party/src/PS2Recomp/ps2xRuntime/cmake/ps2x_required_hooks.py"
CMAKE = ROOT / "third_party/src/PS2Recomp/ps2xRuntime/CMakeLists.txt"


class RequiredHooksTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.dir = Path(temp.name).resolve()
        self.src = self.dir / "src"
        (self.src / "runner").mkdir(parents=True)
        self.hook = self.src / "runner" / "FUN_00100000_0x100000.cpp"
        self.hook.write_bytes(b"// generated\nhook();\n")
        self.stub = self.src / "lib.cpp"
        self.stub.write_bytes(b"int patched = 1;\n")
        self.manifest = self.dir / "cmake" / "hooks.json"
        self.manifest.parent.mkdir()

    def tool(self, *args):
        return subprocess.run([sys.executable, "-I", "-B", str(TOOL), *map(str, args)], capture_output=True,
                              text=True, timeout=30)

    def test_record_then_check(self):
        result = self.tool("record", self.manifest, "--root", "../src", self.hook, self.stub)
        self.assertEqual(result.returncode, 0, result.stderr)
        data = json.loads(self.manifest.read_text(encoding="utf-8"))
        self.assertEqual(data["root"], "../src")
        self.assertEqual(sorted(data["files"]), ["lib.cpp", "runner/FUN_00100000_0x100000.cpp"])
        result = self.tool("check", self.manifest)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("2 reviewed files match", result.stdout)

    def test_a_regenerated_file_stops_the_build(self):
        self.assertEqual(self.tool("record", self.manifest, "--root", "../src", self.hook, self.stub).returncode, 0)
        self.hook.write_bytes(b"// generated\n")  # the hook line is gone
        result = self.tool("check", self.manifest)
        self.assertEqual(result.returncode, 1)
        self.assertIn("changed: runner/FUN_00100000_0x100000.cpp", result.stderr)
        self.assertNotIn("lib.cpp", result.stderr)
        self.stub.unlink()
        result = self.tool("check", self.manifest)
        self.assertEqual(result.returncode, 1)
        self.assertIn("missing: lib.cpp", result.stderr)
        self.assertIn("2 of 2 reviewed files differ", result.stderr)

    def test_record_updates_an_entry_after_review(self):
        self.assertEqual(self.tool("record", self.manifest, "--root", "../src", self.hook).returncode, 0)
        self.hook.write_bytes(b"// generated\nhook(2);\n")
        self.assertEqual(self.tool("check", self.manifest).returncode, 1)
        self.assertEqual(self.tool("record", self.manifest, self.hook).returncode, 0)
        self.assertEqual(self.tool("check", self.manifest).returncode, 0)
        self.assertEqual(self.tool("record", self.manifest, "--root", ".", self.hook).returncode, 2)  # root is fixed

    def test_bad_manifests_are_errors_not_passes(self):
        cases = {
            "escape": {"root": ".", "files": {"../outside.cpp": "0" * 64}},
            "absolute": {"root": ".", "files": {"/etc/passwd": "0" * 64}},
            "backslash": {"root": ".", "files": {"runner\\a.cpp": "0" * 64}},
            "drive": {"root": ".", "files": {"C:/a.cpp": "0" * 64}},
            "digest": {"root": ".", "files": {"a.cpp": "XYZ"}},
            "empty": {"root": ".", "files": {}},
            "shape": {"files": ["a.cpp"]},
        }
        for name, data in cases.items():
            with self.subTest(name=name):
                self.manifest.write_text(json.dumps(data), encoding="utf-8")
                self.assertEqual(self.tool("check", self.manifest).returncode, 2)
        self.manifest.write_text("{not json", encoding="utf-8")
        self.assertEqual(self.tool("check", self.manifest).returncode, 2)
        self.assertEqual(self.tool("check", self.dir / "absent.json").returncode, 2)
        outside = self.dir / "outside.cpp"
        outside.write_text("x", encoding="utf-8")
        self.manifest.unlink()
        self.assertEqual(self.tool("record", self.manifest, "--root", "../src", outside).returncode, 2)

    def test_cmake_runs_the_check_only_when_a_manifest_is_given(self):
        text = CMAKE.read_text(encoding="utf-8")
        self.assertIn('set(PS2X_REQUIRED_HOOKS "" CACHE FILEPATH', text)
        self.assertIn("add_dependencies(ps2EntryRunner ps2x_required_hooks)", text)
        block = text[text.index("\nif(PS2X_REQUIRED_HOOKS)"):]
        block = block[:block.index("\nendif()")]  # the outer if's own endif, at the start of a line
        self.assertIn("add_dependencies(ps2EntryRunner ps2x_required_hooks)", block)


if __name__ == "__main__":
    unittest.main()
