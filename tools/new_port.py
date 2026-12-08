"""Start a new port: take a PS2 disc image (or boot ELF) you own and lay out a port folder outside this repository.

    python -I tools/new_port.py --iso D:\\games\\MyGame.iso --out D:\\ports\\mygame [--title "My Game"]
    python -I tools/new_port.py --elf D:\\dump\\BOOT.ELF --out D:\\ports\\mygame

What it does (read-only on the disc image; nothing is written inside this repository):
  1. reads SYSTEM.CNF from the ISO9660 image and copies the boot ELF it names (BOOT2) to <out>/game/,
     after checking that it is a 32-bit little-endian MIPS ELF;
  2. writes <out>/recomp.toml for ps2_recomp: with ps2_analyzer (found in build/ or given with --analyzer) the
     analyzer's full configuration, otherwise a minimal one to complete by hand;
  3. writes <out>/game.ini for examples/generic_runner, <out>/port.json (serial, ELF SHA-1) and
     <out>/PORT_STEPS.md with the exact commands for the remaining steps.

Game files stay in <out>, which must be outside this repository (game data must never be committed).
Use --pnach FILE and optionally --pnach-section NAME to patch the boot ELF offline before analysis.
Exit status: 0 done, 2 bad arguments or input, 3 output folder refused.
"""
import argparse
import datetime
from functools import lru_cache
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent


class PortError(Exception):
    def __init__(self, message, code=2):
        super().__init__(message)
        self.code = code


@lru_cache(maxsize=None)
def load_tool(name):
    # Isolated Python omits the script directory. Load only the requested sibling.
    spec = importlib.util.spec_from_file_location(f"ps2fixer_{name}", HERE / f"{name}.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def disc_toolkit():
    return load_tool("iso_extract").disc_toolkit()


def iso_files(iso):
    """Map each upper-case ISO path to its absolute (sector, size); layer 0 wins duplicates."""
    with disc_toolkit().open_disc_device(iso) as device:
        return load_tool("iso_extract").file_index(device)


def read_iso_file(iso, entry):
    with disc_toolkit().open_disc_device(iso) as device:
        return device.read_extent(*entry)


def boot_path(system_cnf):
    """Return the upper-case ISO path of the boot ELF."""
    try:
        return load_tool("iso_extract").boot_path(system_cnf, strict=False)
    except ValueError as error:
        raise PortError(str(error)) from error


def check_elf(data, name):
    if len(data) < 52 or data[:4] != b"\x7fELF":
        raise PortError(f"{name}: not an ELF file")
    if data[4] != 1 or data[5] != 1:
        raise PortError(f"{name}: not a 32-bit little-endian ELF (the EE's format)")
    machine = struct.unpack_from("<H", data, 18)[0]
    if machine != 8:
        raise PortError(f"{name}: ELF machine {machine}, not MIPS (8)")
    return struct.unpack_from("<I", data, 24)[0]  # entry point


def serial_of(elf_name):
    stem = Path(elf_name).name.upper()
    letters, _, digits = stem.partition("_")
    digits = digits.replace(".", "")
    if len(letters) == 4 and letters.isalpha() and digits.isdigit():
        return f"{letters}-{digits}"
    return stem


def inside(path, parent):
    try:
        path.resolve().relative_to(parent.resolve())
        return True
    except ValueError:
        return False


def find_analyzer(explicit):
    if explicit:
        path = Path(explicit)
        if not path.is_file():
            raise PortError(f"--analyzer {explicit}: no such file")
        return path
    for candidate in (ROOT / "build/clang/ps2recomp/ps2xAnalyzer/ps2_analyzer.exe",
                      ROOT / "build/ps2recomp/ps2xAnalyzer/Release/ps2_analyzer.exe",
                      ROOT / "build/ps2recomp/ps2xAnalyzer/ps2_analyzer",
                      ROOT / "build/ps2recomp/ps2xAnalyzer/Release/ps2_analyzer"):
        if candidate.is_file():
            return candidate
    found = shutil.which("ps2_analyzer")
    return Path(found) if found else None


def build_outputs(repo):
    """ps2_recomp, ps2_analyzer and the runner folder that build_all.ps1 produces: the clang-cl tree (the default)
    unless only a -Toolchain msvc tree exists (Visual Studio generator, Release subfolders)."""
    clang = repo / "build/clang/ps2recomp"
    msvc = repo / "build/ps2recomp"
    if msvc.is_dir() and not clang.is_dir():
        return (msvc / "ps2xRecomp/Release/ps2_recomp.exe", msvc / "ps2xAnalyzer/Release/ps2_analyzer.exe",
                msvc / "ps2xRuntime/Release")
    return clang / "ps2xRecomp/ps2_recomp.exe", clang / "ps2xAnalyzer/ps2_analyzer.exe", clang / "ps2xRuntime"


def toml_string(value):
    return json.dumps(str(value))  # a JSON string is a valid TOML basic string


MINIMAL_TOML = """# Minimal ps2_recomp configuration written by tools/new_port.py (ps2_analyzer was not available).
# Run ps2_analyzer on the ELF for a complete one: it finds the SDK functions to stub or skip from the ELF's own
# symbols and the embedded SCE symbol database.
[general]
input = {elf}
ghidra_output = ""
output = {output}
single_file_output = false
patch_syscalls = false
patch_cop0 = true
patch_cache = true
# Functions to leave out, replace with the runtime's HLE, or force back to recompiled guest code. Selectors are
# "name", "name@0xADDRESS" or "0xADDRESS". `native` takes address selectors only: it keeps a function whose name
# matches an SDK call (for example a game's own SetEventFlag) as recompiled code instead of binding it to the HLE.
skip = []
stubs = []
native = []
entry_points = []
"""

NATIVE_NOTE = """
# Added by tools/new_port.py: if a game function shares its name with an SDK call and is wrongly replaced by the
# runtime's HLE, list its address in [general] native = ["name@0xADDRESS"] to keep the original recompiled code.
"""


def write_steps(out, info, analyzer_used):
    repo = ROOT
    runtime = repo / "third_party/src/PS2Recomp/ps2xRuntime"
    recomp, analyzer, exe_dir = build_outputs(repo)
    lines = [
        f"# Port of {info['title']} ({info['serial']})",
        "",
        f"Boot ELF `{info['elf']}` (SHA-1 `{info['elf_sha1']}`, entry `0x{info['entry']:08X}`), created by "
        "`tools/new_port.py`. Game files stay in this folder; never copy them into the repository.",
        "",
        "## Steps",
        "",
        "1. Build the tools once (PowerShell, in the repository): `powershell -NoProfile -ExecutionPolicy Bypass -File "
        f"\"{repo / 'build_all.ps1'}\"` (in a fresh clone first `fetch_deps.ps1` and `python tools/fetch_llvm.py`, "
        "the LLVM of the default clang-cl build; `-Toolchain msvc` builds with Visual Studio instead). Add "
        "`-CheatMenu` / `-Trainer` only if this port wants the optional F2 cheat menu / F3 trainer (both off by "
        "default).",
    ]
    if not analyzer_used:
        lines.append(f"2. Generate the full configuration: `\"{analyzer}\" \"{out / 'game' / info['elf']}\" "
                     f"\"{out / 'recomp.toml'}\"` (this replaces the minimal recomp.toml).")
    else:
        lines.append("2. `recomp.toml` was generated by ps2_analyzer; review its `skip` / `stubs` lists.")
    lines += [
        f"3. Recompile: `\"{recomp}\" \"{out / 'recomp.toml'}\"` (output in `{out / 'generated'}`).",
        f"4. Copy the output into the runtime: `python -I \"{repo / 'tools/sync_generated.py'}\" \"{out / 'generated'}\" "
        f"\"{runtime}\"`.",
        f"5. Copy `{repo / 'examples/generic_runner/main.cpp'}` to `{runtime / 'src/runner/main.cpp'}` (once).",
        "6. Build again (step 1) and copy `game.ini` from this folder next to "
        f"`{exe_dir / 'ps2EntryRunner.exe'}`, then run it.",
        "7. Before a release: build with a profile trained on this game (instrumented build, scripted training runs, "
        f"optimised build, A/B): `{repo / 'docs/PGO.md'}`.",
        "",
        "## When something goes wrong",
        "",
        "- A game function bound to the HLE because its name matches an SDK call: add its address to `native` in "
        "`recomp.toml` (`\"name@0xADDRESS\"`) and repeat steps 3-6.",
        "- Missing functions or indirect-jump targets: add `entry_points` hints; see `docs/GAME_PORTING.md` and "
        "`docs/REGRESSION_TESTING.md` for the per-game values (GS options, IPU/MPEG/font profiles) and test workflow.",
        "",
    ]
    if "pnach" in info:
        summary = info["pnach"]
        lines += ["## Applied PNACH patches", "",
                  f"Original boot ELF `game/{info['elf']}.orig` has PCSX2 CRC `{info['elf_crc32']}` and SHA-1 "
                  f"`{info['elf_orig_sha1']}`. The analyzer and recompiler use `game/{info['elf']}`.",
                  "", *[f"- `{path}`" for path in info["pnach_files"]], "",
                  ("Enabled sections include " + ", ".join(info["pnach_sections"]) + " and the top-level writes."
                   if info["pnach_sections"] else "The top-level writes are enabled."),
                  f"{summary['in_elf']} writes baked into the ELF, {summary['ram_only']} runtime-only writes.", ""]
        if summary["cheats_ini"]:
            lines += ["Copy `cheats.ini` next to the runner. The F2 cheat menu is opt-in "
                      "(`-DPS2X_ENABLE_CHEAT_MENU=ON` or `build_all.ps1 -CheatMenu`). Enable the desired checkboxes in F2.", ""]
        if summary["warnings"]:
            lines += ["### Patch warnings", "", *[f"- {note}" for note in summary["warnings"]], ""]
    (out / "PORT_STEPS.md").write_text("\n".join(lines), encoding="utf-8")


def main(argv=None):
    parser = argparse.ArgumentParser(description="Lay out a new port folder from a disc image or boot ELF you own.")
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--iso", "--disc", dest="iso", help="disc image (.iso, .bin, .cue, .cso, .chd)")
    source.add_argument("--elf", help="boot ELF already copied from the disc")
    parser.add_argument("--out", required=True, help="new port folder (outside this repository)")
    parser.add_argument("--title", help="window title (default: the disc serial)")
    parser.add_argument("--analyzer", help="path to ps2_analyzer (default: build/ output, then PATH)")
    parser.add_argument("--no-analyzer", action="store_true", help="write the minimal recomp.toml only")
    parser.add_argument("--force", action="store_true", help="allow a non-empty output folder (files are replaced)")
    parser.add_argument("--pnach", action="append", type=Path, help="local PNACH file to apply before analysis (repeatable)")
    parser.add_argument("--pnach-section", action="append", help="enable a named PNACH section (repeatable)")
    parser.add_argument("--pnach-cheats", action="store_true", help="also export all selected writes to cheats.ini")
    args = parser.parse_args(argv)

    try:
        if (args.pnach_section or args.pnach_cheats) and not args.pnach:
            raise PortError("--pnach-section and --pnach-cheats require --pnach")
        files = [path.resolve() for path in args.pnach or ()]
        for path in files:
            if not path.is_file():
                raise PortError(f"--pnach {path}: not a regular file")
        out = Path(args.out)
        if inside(out, ROOT):
            raise PortError(f"--out {out} is inside this repository; game files must stay outside it", 3)
        if out.exists() and any(out.iterdir()) and not args.force:
            raise PortError(f"--out {out} is not empty (use --force to replace the files new_port writes)", 3)

        iso = None
        disc_format = None
        source_path = Path(args.iso or args.elf)
        if args.iso:
            iso = source_path.resolve()
            if not iso.is_file():
                raise PortError(f"--iso {args.iso}: no such file")
            elf_name, elf_data, disc_format = load_tool("iso_extract").read_disc_program(iso, bounded=bool(files))
        else:
            if not source_path.is_file():
                raise PortError(f"--elf {args.elf}: no such file")
            elf_data = load_tool("pnach").read_elf(source_path) if files else source_path.read_bytes()
            elf_name = source_path.name
        entry = check_elf(elf_data, elf_name)

        analyzer = None if args.no_analyzer else find_analyzer(args.analyzer)
        elf_out = out / "game" / elf_name
        patch_info = {}
        if files:
            tool = load_tool("pnach")
            original = elf_data
            applied = tool.apply_pnach_to_elf(original, files, args.pnach_section)
            elf_data = applied.elf
            entry = check_elf(elf_data, elf_name)
            make_cheats = args.pnach_cheats or any(kind in tool.F2_DATA for kind in applied.locations)
            cheats = (tool.render_cheats(applied.selection, applied.locations, applied.crc, all_writes=args.pnach_cheats)
                      if make_cheats else None)
            backup = elf_out.with_name(elf_name + ".orig")
            tool.distinct_outputs([source_path, *files],
                                  [backup, elf_out, out / "game.ini", out / "recomp.toml", out / "port.json",
                                   out / "PORT_STEPS.md"] + ([out / "cheats.ini"] if make_cheats else []))
            patch_info = dict(elf_crc32=f"{applied.crc:08X}", elf_orig_sha1=hashlib.sha1(original).hexdigest(),
                              pnach_files=[str(path) for path in files], pnach_sections=args.pnach_section or [],
                              pnach=dict(applied.summary, cheats_ini="cheats.ini" if make_cheats else None))
            elf_out.parent.mkdir(parents=True, exist_ok=True)
            tool.write_output(backup, original)
            tool.write_output(elf_out, elf_data)
            if make_cheats:
                tool.write_output(out / "cheats.ini", cheats)
                print(f"[new_port] wrote {out / 'cheats.ini'} for the opt-in F2 cheat menu")
            for warning in applied.selection.warnings:
                print(f"[new_port] warning: {warning}", file=sys.stderr)
        else:
            elf_out.parent.mkdir(parents=True, exist_ok=True)
            elf_out.write_bytes(elf_data)
        serial = serial_of(elf_name)
        info = {
            "serial": serial,
            "title": args.title or serial,
            "elf": elf_name,
            "elf_sha1": hashlib.sha1(elf_data).hexdigest(),
            "entry": entry,
            "iso": str(iso) if iso else None,
            "disc_format": disc_format,
            "created_utc": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
            "created_by": "PS2Recomp-Fixer tools/new_port.py",
            **patch_info,
        }

        toml = out / "recomp.toml"
        analyzer_used = False
        if analyzer:
            result = subprocess.run([str(analyzer), str(elf_out), str(toml)], capture_output=True, text=True,
                                    timeout=1800)
            analyzer_used = result.returncode == 0 and toml.is_file()
            if analyzer_used:
                text = toml.read_text(encoding="utf-8", errors="replace")
                if "native" not in text:
                    toml.write_text(text.rstrip("\n") + "\n" + NATIVE_NOTE, encoding="utf-8")
            else:
                print(f"[new_port] ps2_analyzer failed (exit {result.returncode}); writing the minimal recomp.toml",
                      file=sys.stderr)
                print(result.stderr[-2000:], file=sys.stderr)
        if not analyzer_used:
            toml.write_text(MINIMAL_TOML.format(elf=toml_string(elf_out.as_posix()),
                                                output=toml_string((out / "generated").as_posix())), encoding="utf-8")

        ini = [f"# examples/generic_runner settings for {serial}, written by tools/new_port.py",
               f"elf = {elf_out}"]
        if iso:
            ini.append(f"iso = {iso}")
        else:
            ini.append("# iso = <your disc image>   (required: the game reads its files from it)")
        ini += [f"title = {info['title']}", "# window = 1280x960", "# gs_options =   (see docs/GAME_PORTING.md)", ""]
        (out / "game.ini").write_text("\n".join(ini), encoding="utf-8")
        (out / "port.json").write_text(json.dumps(info, indent=2) + "\n", encoding="utf-8")
        write_steps(out.resolve(), info, analyzer_used)
    except PortError as error:
        print(f"[new_port] {error}", file=sys.stderr)
        return error.code
    except (OSError, ValueError) as error:
        print(f"[new_port] {error}", file=sys.stderr)
        return 2

    print(f"[new_port] {serial}: {elf_name} (entry 0x{entry:08X}) -> {out}")
    print(f"[new_port] recomp.toml from {'ps2_analyzer' if analyzer_used else 'the minimal template'}; "
          f"next steps in {out / 'PORT_STEPS.md'}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
