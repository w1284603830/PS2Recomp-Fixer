#!/usr/bin/env python3
"""Offline unit tests for tools/run_ps2autotests.py (zero network access)."""

from __future__ import annotations

import json
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import run_ps2autotests as harness  # noqa: E402


def _write_synthetic_test(corpus: Path, rel_path: str, expected_text: str, layout: str = "tree") -> None:
    if layout == "tree":
        elf = corpus / "tests" / f"{rel_path}.elf"
        exp = corpus / "tests" / f"{rel_path}.expected"
        elf.parent.mkdir(parents=True, exist_ok=True)
        elf.write_bytes(b"\x7fELF" + b"\x00" * 60)
        exp.write_text(expected_text, encoding="latin-1", newline="\n")
    else:
        folder = corpus / rel_path.replace("/", "-")
        folder.mkdir(parents=True, exist_ok=True)
        (folder / "TEST.ELF").write_bytes(b"\x7fELF" + b"\x00" * 60)
        (folder / "expected").write_text(expected_text, encoding="latin-1", newline="\n")
        (folder / "SOURCE").write_text(
            f"unknownbrackets/ps2autotests tests/{rel_path} at {harness.DEFAULT_COMMIT}\n",
            encoding="utf-8",
        )


class Ps2AutotestsHarnessTests(unittest.TestCase):
    def test_extract_guest_output_strips_runtime_logs(self) -> None:
        lines = [
            "[run] booting ELF",
            "-- TEST BEGIN",
            "[ee] thread 1 started",
            "alu add: OK",
            "[iop] cdvd ready",
            "alu sub: OK",
            "-- TEST END",
            "[run] exiting loop",
        ]
        extracted, complete, dropped = harness.extract_guest_output(lines)
        self.assertTrue(complete)
        self.assertEqual(dropped, 2)
        self.assertEqual(extracted, ["-- TEST BEGIN", "alu add: OK", "alu sub: OK", "-- TEST END"])

    def test_discover_filter_and_run_pass_diff_hang_fail(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            corpus = Path(tmp) / "corpus"
            out = Path(tmp) / "results"
            _write_synthetic_test(
                corpus,
                "cpu/ee/pass_case",
                "-- TEST BEGIN\nvalue=1\n-- TEST END\n",
                layout="tree",
            )
            _write_synthetic_test(
                corpus,
                "cpu/ee/diff_case",
                "-- TEST BEGIN\nvalue=2\n-- TEST END\n",
                layout="flat",
            )
            _write_synthetic_test(
                corpus,
                "dma/hang_case",
                "-- TEST BEGIN\nstep=1\n-- TEST END\n",
                layout="tree",
            )
            _write_synthetic_test(
                corpus,
                "dma/fail_case",
                "-- TEST BEGIN\nok\n-- TEST END\n",
                layout="tree",
            )

            discovered = harness.discover_local_tests(corpus)
            self.assertEqual(
                [s.rel_path for s in discovered],
                ["cpu/ee/diff_case", "cpu/ee/pass_case", "dma/fail_case", "dma/hang_case"],
            )
            self.assertEqual([s.rel_path for s in harness.filter_tests(discovered, ["dma/*"])], ["dma/fail_case", "dma/hang_case"])

            mock_runner = Path(tmp) / "mock_ps2_runner.py"
            mock_runner.write_text(
                "import sys\n"
                "name = sys.argv[1]\n"
                "if name == 'cpu-ee-pass_case':\n"
                "    print('[run] starting')\n"
                "    print('-- TEST BEGIN')\n"
                "    print('[ee] ignored diagnostic')\n"
                "    print('value=1')\n"
                "    print('-- TEST END')\n"
                "elif name == 'cpu-ee-diff_case':\n"
                "    print('-- TEST BEGIN')\n"
                "    print('value=999')\n"
                "    print('-- TEST END')\n"
                "elif name == 'dma-hang_case':\n"
                "    print('-- TEST BEGIN')\n"
                "    print('step=1')\n"
                "else:\n"
                "    print('[ee] fatal crash before test start')\n"
                "    sys.exit(2)\n",
                encoding="utf-8",
            )

            rc = harness.main(
                [
                    "--dir",
                    str(corpus),
                    "--out",
                    str(out),
                    "--runner",
                    sys.executable,
                    "--runner-arg",
                    str(mock_runner),
                    "--runner-arg",
                    "{name}",
                    "--timeout",
                    "10",
                ]
            )
            self.assertEqual(rc, 1)

            statuses = {}
            for spec in discovered:
                rec = json.loads((out / spec.name / "result.json").read_text(encoding="utf-8"))
                statuses[spec.rel_path] = rec["status"]
            self.assertEqual(
                statuses,
                {
                    "cpu/ee/pass_case": "PASS",
                    "cpu/ee/diff_case": "DIFF",
                    "dma/hang_case": "HANG",
                    "dma/fail_case": "FAIL",
                },
            )
            self.assertTrue((out / "cpu-ee-diff_case" / "test.diff").is_file())
            summary_md = (out / "summary.md").read_text(encoding="utf-8")
            self.assertIn("**1 PASS**", summary_md)
            self.assertIn("**1 DIFF**", summary_md)
            self.assertIn("**1 HANG**", summary_md)
            self.assertIn("**1 FAIL**", summary_md)

            # Selecting only pass + known diff should exit 0.
            rc_known = harness.main(
                [
                    "--dir",
                    str(corpus),
                    "--out",
                    str(out),
                    "--summary",
                    "--known-diff",
                    "cpu/ee/diff_case",
                    "cpu/*",
                ]
            )
            self.assertEqual(rc_known, 0)

            # --reclassify updates saved results without re-running.
            (out / "cpu-ee-diff_case" / "run.log").write_text(
                "-- TEST BEGIN\nvalue=2\n-- TEST END\n", encoding="utf-8"
            )
            rc_reclass = harness.main(
                [
                    "--dir",
                    str(corpus),
                    "--out",
                    str(out),
                    "--reclassify",
                    "cpu/*",
                ]
            )
            self.assertEqual(rc_reclass, 0)
            updated = json.loads((out / "cpu-ee-diff_case" / "result.json").read_text(encoding="utf-8"))
            self.assertEqual(updated["status"], "PASS")

            # --no-fail overrides failing exit code.
            rc_nofail = harness.main(
                [
                    "--dir",
                    str(corpus),
                    "--out",
                    str(out),
                    "--summary",
                    "--no-fail",
                ]
            )
            self.assertEqual(rc_nofail, 0)

    def test_prepare_cmd_builds_each_test_before_running_it(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            corpus = Path(tmp) / "corpus"
            out = Path(tmp) / "results"
            _write_synthetic_test(corpus, "cpu/ee/built", "-- TEST BEGIN\nbuilt\n-- TEST END\n")
            _write_synthetic_test(corpus, "cpu/ee/broken", "-- TEST BEGIN\nbuilt\n-- TEST END\n")

            # "Recompiles" each ELF by writing a marker next to the per-test output; refuses the broken one.
            prepare = Path(tmp) / "prepare.py"
            prepare.write_text(
                "import pathlib, sys\n"
                "elf, out_dir, name = sys.argv[1:4]\n"
                "assert pathlib.Path(elf).is_file()\n"
                "if name.endswith('broken'):\n"
                "    print('recompile failed')\n"
                "    sys.exit(3)\n"
                "pathlib.Path(out_dir, 'runner.txt').write_text('built\\n')\n",
                encoding="utf-8",
            )
            runner = Path(tmp) / "runner.py"
            runner.write_text(
                "import pathlib, sys\n"
                "print('-- TEST BEGIN')\n"
                "print(pathlib.Path(sys.argv[1], 'runner.txt').read_text().strip())\n"
                "print('-- TEST END')\n",
                encoding="utf-8",
            )

            def quoted(path: Path) -> str:
                return f'"{path}"'

            rc = harness.main(
                [
                    "--dir", str(corpus),
                    "--out", str(out),
                    "--prepare-cmd", f"{quoted(Path(sys.executable))} {quoted(prepare)} {{elf}} {{out_dir}} {{name}}",
                    "--runner-cmd", f"{quoted(Path(sys.executable))} {quoted(runner)} {{out_dir}}",
                    "--timeout", "30",
                ]
            )
            self.assertEqual(rc, 1)
            built = json.loads((out / "cpu-ee-built" / "result.json").read_text(encoding="utf-8"))
            broken = json.loads((out / "cpu-ee-broken" / "result.json").read_text(encoding="utf-8"))
            self.assertEqual(built["status"], "PASS")
            self.assertEqual(broken["status"], "FAIL")
            self.assertIn("prepare command exited with code 3", broken["note"])
            self.assertIn("recompile failed", (out / "cpu-ee-broken" / "prepare.log").read_text(encoding="utf-8"))
            self.assertFalse((out / "cpu-ee-broken" / "run.log").exists(), "runner must not start after a failed prepare")


if __name__ == "__main__":
    unittest.main()
