#!/usr/bin/env python3
"""Offline unit tests for tools/explore_capture.py."""

from __future__ import annotations

import json
import os
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import explore_capture  # noqa: E402


class ExploreCaptureTests(unittest.TestCase):
    def test_merge_misses_deduplicates_and_formats(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            p1 = Path(tmp) / "run1.txt"
            p2 = Path(tmp) / "run2.txt"
            p1.write_text(
                "# target_pc caller_ra source_pc module hits\n"
                "0x00123450 caller=0x00100008 source=0x00100000 module=- hits=3\n"
                "0x00400020 caller=0x00100018 source=0x00100010 module=ovl_a hits=1\n",
                encoding="utf-8",
            )
            p2.write_text(
                "0x00123450 caller=0x00100099 source=0x00100090 module=- hits=4\n"
                "0x00123400 caller=0x00100028 source=0x00100020 module=- hits=2\n",
                encoding="utf-8",
            )

            merged = explore_capture.merge_misses([p1, p2])
            self.assertEqual(len(merged), 3)
            self.assertEqual(merged[0].module, "-")
            self.assertEqual(merged[0].target_pc, 0x00123400)
            self.assertEqual(merged[1].target_pc, 0x00123450)
            self.assertEqual(merged[1].hits, 7)
            self.assertEqual(merged[1].caller_ra, 0x00100008)
            self.assertEqual(merged[2].module, "ovl_a")

            main_only = explore_capture.merge_misses([p1, p2], module_filter="-")
            self.assertEqual([r.target_pc for r in main_only], [0x00123400, 0x00123450])

            toml_out = explore_capture.format_misses(main_only, "toml")
            self.assertIn("entry_points = [", toml_out)
            self.assertIn('"0x00123400",', toml_out)
            self.assertIn('"0x00123450",', toml_out)

            json_out = json.loads(explore_capture.format_misses(merged, "json"))
            self.assertEqual(len(json_out), 3)
            self.assertEqual(json_out[1]["hits"], 7)

    def test_inspect_ram_infers_base_and_scans_mips_prologues(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            dump = Path(tmp) / "ram_00400000_00400080.bin"
            # 32 words: 4 zero words, header tag at 0x10, real prologue at 0x20,
            # stray addiu $sp without stack store at 0x40 (filtered by strict mode).
            words = [0] * 32
            words[4] = 0x314C564F  # "OVL1"
            words[5] = 0xAABBCCDD
            # 0x20: addiu $sp, $sp, -0x20; sw $ra, 0x10($sp); jr $ra; addiu $sp, $sp, 0x20
            words[8] = 0x27BDFFE0
            words[9] = 0xAFBF0010
            words[10] = 0x03E00008
            words[11] = 0x27BD0020
            # 0x40: addiu $sp, $sp, -0x10 followed only by nops (no save to $sp)
            words[16] = 0x27BDFFF0
            dump.write_bytes(struct.pack("<32I", *words))

            out_json = Path(tmp) / "meta.json"
            rc = explore_capture.main(
                [
                    "inspect-ram",
                    str(dump),
                    "--name",
                    "stage_demo",
                    "--sig-size",
                    "8",
                    "--scan-mips",
                    "--format",
                    "json",
                    "-o",
                    str(out_json),
                ]
            )
            self.assertEqual(rc, 0)
            meta = json.loads(out_json.read_text(encoding="utf-8"))
            self.assertEqual(meta["load_address"], "0x00400000")
            self.assertEqual(meta["signature_offset"], "0x10")
            self.assertEqual(meta["prologues"], ["0x00400020"])

            # Loose mode includes the save-less prologue at 0x40.
            loose = explore_capture.scan_mips_prologues(dump.read_bytes(), 0x00400000, strict=False)
            self.assertEqual(loose, [0x00400020, 0x00400040])

            out_toml = Path(tmp) / "overlay.toml"
            rc = explore_capture.main(
                [
                    "inspect-ram",
                    str(dump),
                    "--name",
                    "stage_demo",
                    "--sig-size",
                    "8",
                    "--scan-mips",
                    "--format",
                    "toml",
                    "-o",
                    str(out_toml),
                ]
            )
            self.assertEqual(rc, 0)
            toml_text = out_toml.read_text(encoding="utf-8")
            self.assertIn('[overlay]', toml_text)
            self.assertIn('name = "stage_demo"', toml_text)
            self.assertIn("load_address = 0x00400000", toml_text)
            self.assertIn("0x00400020,", toml_text)

    def test_run_subcommand_passes_env_and_collects_misses_and_ram_dumps(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            mock_runner = Path(tmp) / "mock_runner.py"
            mock_runner.write_text(
                "import os, pathlib, sys\n"
                "print('args:', ' '.join(sys.argv[1:]))\n"
                "print('boot:', os.environ.get('PS2_PAD_BOOT_SEQUENCE', ''))\n"
                "misses = pathlib.Path(os.environ['PS2_MISSES_FILE'])\n"
                "misses.write_text('# target_pc caller_ra source_pc module hits\\n'\n"
                "                  '0x00150000 caller=0x00100008 source=0x00100000 module=- hits=2\\n',\n"
                "                  encoding='utf-8')\n"
                "ram_dir = pathlib.Path(os.environ['PS2_RAM_DUMP'])\n"
                "(ram_dir / 'ram_00400000_00400040.bin').write_bytes(b'\\x00' * 64)\n",
                encoding="utf-8",
            )
            out_dir = Path(tmp) / "session"
            rc = explore_capture.main(
                [
                    "run",
                    "--runner",
                    sys.executable,
                    "--runner-arg",
                    str(mock_runner),
                    "--boot-sequence",
                    "start:10",
                    "--ram-dump-call",
                    "0x150000:1:1",
                    "--ram-dump-range",
                    "0x400000-0x400040",
                    "--out",
                    str(out_dir),
                    "--timeout",
                    "10",
                ]
            )
            self.assertEqual(rc, 0)
            summary = json.loads((out_dir / "summary.json").read_text(encoding="utf-8"))
            self.assertFalse(summary["timed_out"])
            self.assertEqual(summary["exit_code"], 0)
            self.assertEqual(summary["unique_misses"], 1)
            self.assertEqual(len(summary["ram_dumps"]), 1)
            log_text = (out_dir / "run.log").read_text(encoding="utf-8")
            self.assertIn("boot: start:10", log_text)

    def test_run_subcommand_handles_timeout_cleanly(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            sleeper = Path(tmp) / "sleeper.py"
            sleeper.write_text(
                "import os, pathlib, time\n"
                "pathlib.Path(os.environ['PS2_MISSES_FILE']).write_text(\n"
                "    '0x00200000 caller=0x00100004 source=0x00100000 module=- hits=1\\n', encoding='utf-8')\n"
                "time.sleep(30)\n",
                encoding="utf-8",
            )
            out_dir = Path(tmp) / "timeout_session"
            rc = explore_capture.main(
                [
                    "run",
                    "--runner",
                    sys.executable,
                    "--runner-arg",
                    str(sleeper),
                    "--out",
                    str(out_dir),
                    "--timeout",
                    "0.4",
                ]
            )
            self.assertEqual(rc, 0)
            summary = json.loads((out_dir / "summary.json").read_text(encoding="utf-8"))
            self.assertTrue(summary["timed_out"])
            self.assertEqual(summary["unique_misses"], 1)

            # --fail-on-misses turns recorded misses into exit code 3.
            rc_misses = explore_capture.main(
                ["run", "--runner", sys.executable, "--runner-arg", str(sleeper), "--out", str(out_dir),
                 "--timeout", "0.4", "--fail-on-misses"]
            )
            self.assertEqual(rc_misses, 3)

    def test_run_subcommand_reports_a_failed_runner(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            crasher = Path(tmp) / "crasher.py"
            crasher.write_text("import sys\nprint('[ee] fatal')\nsys.exit(5)\n", encoding="utf-8")
            out_dir = Path(tmp) / "crash_session"
            rc = explore_capture.main(
                ["run", "--runner", sys.executable, "--runner-arg", str(crasher), "--out", str(out_dir), "--timeout", "10"]
            )
            self.assertEqual(rc, 1)
            summary = json.loads((out_dir / "summary.json").read_text(encoding="utf-8"))
            self.assertTrue(summary["runner_failed"])
            self.assertEqual(summary["exit_code"], 5)

    def test_apply_misses_adds_main_elf_targets_to_recomp_toml(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            misses = Path(tmp) / "misses.txt"
            misses.write_text(
                "0x00123450 caller=0x00100008 source=0x00100000 module=- hits=3\n"
                "0x00123400 caller=0x00100028 source=0x00100020 module=- hits=2\n"
                "0x00100000 caller=0x00100028 source=0x00100020 module=- hits=1\n"
                "0x00400020 caller=0x00100018 source=0x00100010 module=ovl_a hits=1\n",
                encoding="utf-8",
            )
            config = Path(tmp) / "recomp.toml"
            original = (
                "# port config\r\n"
                "[general]\r\n"
                'input = "game.elf"\r\n'
                "entry_points = [\r\n"
                '  "main@0x00100000", # boot\r\n'
                '  "0x00200000"\r\n'
                "]\r\n"
                "\r\n"
                "[patches]\r\n"
                "entry_points = 1\r\n"
            )
            config.write_bytes(original.encode("utf-8"))

            rc_dry = explore_capture.main(["apply-misses", str(config), str(misses), "--dry-run"])
            self.assertEqual(rc_dry, 0)
            self.assertEqual(config.read_bytes(), original.encode("utf-8"), "dry run leaves the file alone")

            marker = Path(tmp) / "rebuilt.txt"
            rebuild = f'"{sys.executable}" -c "open(r\'{marker}\', \'w\').write(\'ok\')"'
            rc = explore_capture.main(["apply-misses", str(config), str(misses), "--rebuild-cmd", rebuild])
            self.assertEqual(rc, 0)
            self.assertTrue(marker.is_file(), "rebuild command ran")
            text = config.read_bytes().decode("utf-8")
            self.assertNotIn("\n", text.replace("\r\n", ""), "CRLF line endings kept")
            self.assertIn('"0x00123400",', text)
            self.assertIn('"0x00123450",', text)
            self.assertIn('"main@0x00100000", # boot', text, "existing items and comments kept")
            self.assertNotIn('"0x00100000"', text, "an address already named in entry_points is not added again")
            self.assertNotIn("0x00400020", text, "overlay misses are left to the overlay's config")
            self.assertIn("[patches]\r\nentry_points = 1", text, "other tables untouched")
            try:
                import tomllib
            except ImportError:
                tomllib = None
            if tomllib is not None:
                parsed = tomllib.loads(text)
                self.assertEqual(
                    sorted(parsed["general"]["entry_points"]),
                    sorted(["main@0x00100000", "0x00200000", "0x00123400", "0x00123450"]),
                )

            rc_again = explore_capture.main(["apply-misses", str(config), str(misses)])
            self.assertEqual(rc_again, 0)
            self.assertEqual(config.read_bytes().decode("utf-8"), text, "second apply adds nothing")

            # A [general] table without entry_points gets one; a failing rebuild command is reported.
            bare = Path(tmp) / "bare.toml"
            bare.write_text('[general]\ninput = "game.elf"\n', encoding="utf-8")
            rc_fail = explore_capture.main(
                ["apply-misses", str(bare), str(misses), "--rebuild-cmd", f'"{sys.executable}" -c "raise SystemExit(4)"']
            )
            self.assertEqual(rc_fail, 4)
            self.assertIn('entry_points = [', bare.read_text(encoding="utf-8"))
            self.assertIn('"0x00100000",', bare.read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()
