#!/usr/bin/env python3
"""Offline headless exploration, missing-PC aggregation, and RAM-window helper.

Pairs with PS2Recomp-Fixer's runtime diagnostics:
  - PS2_MISSES_FILE (or --misses)  : deduplicated missing recompiled target PCs
  - PS2_PAD_BOOT_SEQUENCE          : scripted button sequence during exploration
  - PS2_RAM_DUMP / PS2_RAM_DUMP_CALL / PS2_RAM_DUMP_RANGE : bounded RAM dumps

The exploration loop is: ``run`` (headless, collects misses) -> ``apply-misses``
(adds the main ELF's missing targets to ``entry_points`` in the port's
recomp.toml, optionally running a rebuild command) -> ``run`` again, until a run
records no new misses.

All operations are game-neutral and stdlib-only.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import struct
import subprocess
import sys
import time
from dataclasses import asdict, dataclass
from pathlib import Path
from typing import Dict, Iterable, List, Optional, Sequence, Tuple


MISS_LINE_RE = re.compile(
    r"^\s*(0x[0-9a-fA-F]+)\s+"
    r"caller=(0x[0-9a-fA-F]+)\s+"
    r"source=(0x[0-9a-fA-F]+)\s+"
    r"module=(\S+)\s+"
    r"hits=(\d+)\s*$"
)

RAM_NAME_RE = re.compile(r"([0-9a-fA-F]{6,8})[_-]([0-9a-fA-F]{6,8})\.bin$", re.IGNORECASE)


@dataclass
class MissRecord:
    target_pc: int
    caller_ra: int
    source_pc: int
    module: str
    hits: int


def parse_hex_or_int(value: str) -> int:
    return int(value.strip(), 0)


def parse_misses_text(text: str) -> List[MissRecord]:
    records: List[MissRecord] = []
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        match = MISS_LINE_RE.match(line)
        if not match:
            continue
        records.append(
            MissRecord(
                target_pc=int(match.group(1), 16),
                caller_ra=int(match.group(2), 16),
                source_pc=int(match.group(3), 16),
                module=match.group(4),
                hits=int(match.group(5), 10),
            )
        )
    return records


def merge_misses(paths: Sequence[Path], module_filter: Optional[str] = None) -> List[MissRecord]:
    merged: Dict[Tuple[str, int], MissRecord] = {}
    for path in paths:
        if not path.is_file():
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        for rec in parse_misses_text(text):
            if module_filter is not None and rec.module != module_filter:
                continue
            key = (rec.module, rec.target_pc)
            if key in merged:
                merged[key].hits += rec.hits
            else:
                merged[key] = MissRecord(
                    target_pc=rec.target_pc,
                    caller_ra=rec.caller_ra,
                    source_pc=rec.source_pc,
                    module=rec.module,
                    hits=rec.hits,
                )
    return sorted(merged.values(), key=lambda r: (r.module, r.target_pc))


def format_misses(records: Sequence[MissRecord], fmt: str) -> str:
    if fmt == "json":
        payload = [
            {
                "target_pc": f"0x{r.target_pc:08X}",
                "caller_ra": f"0x{r.caller_ra:08X}",
                "source_pc": f"0x{r.source_pc:08X}",
                "module": r.module,
                "hits": r.hits,
            }
            for r in records
        ]
        return json.dumps(payload, indent=2) + "\n"
    if fmt == "toml":
        # ps2_recomp reads entry_points as an array of strings ("0xADDR" or "name@0xADDR").
        pcs = sorted({r.target_pc for r in records})
        lines = ["entry_points = ["]
        for pc in pcs:
            lines.append(f'  "0x{pc:08X}",')
        lines.append("]")
        return "\n".join(lines) + "\n"
    lines = ["# target_pc caller_ra source_pc module hits"]
    for r in records:
        lines.append(
            f"0x{r.target_pc:08X} caller=0x{r.caller_ra:08X} "
            f"source=0x{r.source_pc:08X} module={r.module} hits={r.hits}"
        )
    return "\n".join(lines) + "\n"


def scan_mips_prologues(data: bytes, base_addr: int, strict: bool = True) -> List[int]:
    """Scan aligned 32-bit little-endian MIPS words for stack-allocating function prologues.

    Looks for ``addiu $sp, $sp, -N`` (0x27BDxxxx with negative 16-bit immediate).
    When ``strict`` is True, requires a frame/register save (``sd``, ``sw``, or ``sq`` off ``$sp``)
    within the following 6 instructions to filter random data words.
    """
    n_words = len(data) // 4
    if n_words == 0:
        return []
    words = struct.unpack(f"<{n_words}I", data[: n_words * 4])
    found: List[int] = []
    for i, w in enumerate(words):
        if (w & 0xFFFF0000) != 0x27BD0000:
            continue
        imm = w & 0xFFFF
        if imm < 0x8000 or imm == 0xFFFF:
            continue
        frame_size = 0x10000 - imm
        if (frame_size & 0x7) != 0 or frame_size > 0x4000:
            continue
        if strict:
            has_save = False
            limit = min(n_words, i + 7)
            for j in range(i + 1, limit):
                nw = words[j]
                opcode = (nw >> 26) & 0x3F
                rs = (nw >> 21) & 0x1F
                # sw (0x2B), sd (0x3F), sq (0x1F) with base == $sp (29)
                if rs == 29 and opcode in (0x1F, 0x2B, 0x3F):
                    has_save = True
                    break
            if not has_save:
                continue
        found.append(base_addr + i * 4)
    return found


def pick_signature_offset(data: bytes, sig_size: int) -> int:
    """Pick the first 4-byte aligned window of length sig_size starting on non-zero bytes."""
    if sig_size <= 0 or len(data) < sig_size:
        return 0
    for offset in range(0, len(data) - sig_size + 1, 4):
        if any(data[offset : offset + min(4, sig_size)]):
            return offset
    for offset in range(0, len(data) - sig_size + 1, 4):
        if any(data[offset : offset + sig_size]):
            return offset
    return 0


def infer_base_from_filename(path: Path) -> Optional[int]:
    match = RAM_NAME_RE.search(path.name)
    if not match:
        return None
    return int(match.group(1), 16)


def cmd_run(args: argparse.Namespace) -> int:
    out_dir = Path(args.out).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    misses_path = out_dir / "misses.txt"
    log_path = out_dir / "run.log"

    cmd: List[str] = [args.runner]
    if args.elf:
        cmd.extend(["--elf", args.elf])
    if args.iso:
        cmd.extend(["--iso", args.iso])
    if args.pass_misses_flag:
        cmd.extend(["--misses", str(misses_path)])
    if args.runner_arg:
        cmd.extend(args.runner_arg)

    env = os.environ.copy()
    env["PS2_MISSES_FILE"] = str(misses_path)
    if args.boot_sequence:
        env["PS2_PAD_BOOT_SEQUENCE"] = args.boot_sequence
    if args.ram_dump_call:
        ram_dir = out_dir / "ram_dumps"
        ram_dir.mkdir(parents=True, exist_ok=True)
        env["PS2_RAM_DUMP"] = str(ram_dir)
        env["PS2_RAM_DUMP_CALL"] = args.ram_dump_call
        if args.ram_dump_range:
            env["PS2_RAM_DUMP_RANGE"] = args.ram_dump_range
    for item in args.env or []:
        if "=" not in item:
            raise ValueError(f"invalid --env entry (expected KEY=VALUE): {item}")
        key, val = item.split("=", 1)
        env[key] = val

    start = time.monotonic()
    timed_out = False
    exit_code: Optional[int] = None
    with log_path.open("wb") as log_file:
        proc = subprocess.Popen(
            cmd,
            stdout=log_file,
            stderr=subprocess.STDOUT,
            env=env,
        )
        try:
            exit_code = proc.wait(timeout=args.timeout)
        except subprocess.TimeoutExpired:
            timed_out = True
            proc.terminate()
            try:
                exit_code = proc.wait(timeout=3.0)
            except subprocess.TimeoutExpired:
                proc.kill()
                exit_code = proc.wait()

    elapsed = round(time.monotonic() - start, 3)
    records = merge_misses([misses_path])
    # A timeout is the normal end of an exploration run; exiting on its own with a non-zero code is a failure.
    runner_failed = not timed_out and exit_code not in (0, None)
    ram_dumps = sorted(
        str(p) for p in (out_dir / "ram_dumps").glob("*.bin")
    ) if (out_dir / "ram_dumps").is_dir() else []

    summary = {
        "command": cmd,
        "out_dir": str(out_dir),
        "log_file": str(log_path),
        "misses_file": str(misses_path),
        "elapsed_seconds": elapsed,
        "timed_out": timed_out,
        "exit_code": exit_code,
        "unique_misses": len(records),
        "runner_failed": runner_failed,
        "ram_dumps": ram_dumps,
    }
    (out_dir / "summary.json").write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    if args.json:
        print(json.dumps(summary, indent=2))
    else:
        status = "TIMEOUT" if timed_out else f"EXIT {exit_code}"
        print(
            f"[explore] {status} in {elapsed:.3f}s | misses={len(records)} | "
            f"ram_dumps={len(ram_dumps)} | out={out_dir}"
        )
    if args.fail_on_misses and records:
        return 3
    return 1 if runner_failed else 0


def cmd_merge_misses(args: argparse.Namespace) -> int:
    paths = [Path(p) for p in args.files]
    records = merge_misses(paths, module_filter=args.module)
    text = format_misses(records, args.format)
    if args.output:
        out_path = Path(args.output)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(text, encoding="utf-8")
    else:
        sys.stdout.write(text)
    return 0


GENERAL_HEADER_RE = re.compile(r"^[ \t]*\[general\][ \t]*(?:#.*)?$", re.MULTILINE)
TABLE_HEADER_RE = re.compile(r"^[ \t]*\[", re.MULTILINE)
ENTRY_POINTS_RE = re.compile(r"^[ \t]*entry_points[ \t]*=[ \t]*\[", re.MULTILINE)
TOML_STRING_RE = re.compile(r'"((?:[^"\\]|\\.)*)"|\'([^\']*)\'')


def selector_address(selector: str) -> Optional[int]:
    """Address of an entry_points selector ("0xADDR", "ADDR" or "name@0xADDR"), as ps2_recomp parses it."""
    text = selector.strip()
    if "@" in text:
        text = text.rsplit("@", 1)[1].strip()
    try:
        return int(text, 0) & 0xFFFFFFFF
    except ValueError:
        return None


def _array_end(text: str, open_index: int) -> int:
    """Index of the ']' closing the TOML array whose '[' is at open_index (strings and comments skipped)."""
    depth = 0
    i = open_index
    while i < len(text):
        ch = text[i]
        if ch in "\"'":
            end = text.find(ch, i + 1)
            while ch == '"' and end != -1 and text[end - 1] == "\\":
                end = text.find(ch, end + 1)
            if end == -1:
                break
            i = end
        elif ch == "#":
            newline = text.find("\n", i)
            i = len(text) if newline == -1 else newline
            continue
        elif ch == "[":
            depth += 1
        elif ch == "]":
            depth -= 1
            if depth == 0:
                return i
        i += 1
    raise ValueError("unterminated entry_points array in recomp.toml")


def add_entry_points(toml_text: str, addresses: Sequence[int], note: str) -> Tuple[str, List[int]]:
    """Adds the addresses missing from [general] entry_points; returns (new text, added addresses).

    Text-level edit so comments and layout survive: new items go right after the array's '[' (each with a
    trailing comma, so the existing items need no change), or a new entry_points line goes under [general].
    """
    header = GENERAL_HEADER_RE.search(toml_text)
    if not header:
        raise ValueError("recomp.toml has no [general] table")
    section_start = header.end()
    next_table = TABLE_HEADER_RE.search(toml_text, section_start)
    section_end = next_table.start() if next_table else len(toml_text)

    existing: set = set()
    key = ENTRY_POINTS_RE.search(toml_text, section_start, section_end)
    if key:
        open_index = key.end() - 1
        close_index = _array_end(toml_text, open_index)
        for match in TOML_STRING_RE.finditer(toml_text[open_index:close_index]):
            value = match.group(1) if match.group(1) is not None else match.group(2)
            address = selector_address(value)
            if address is not None:
                existing.add(address)

    added = sorted({a & 0xFFFFFFFF for a in addresses} - existing)
    if not added:
        return toml_text, []
    items = "".join(f'\n  "0x{a:08X}",' for a in added)
    comment = f"\n  # {note}" if note else ""
    if key:
        insert_at = key.end()
        new_text = toml_text[:insert_at] + comment + items + toml_text[insert_at:]
    else:
        line_end = toml_text.find("\n", header.start())
        insert_at = len(toml_text) if line_end == -1 else line_end + 1
        block = "entry_points = [" + comment + items + "\n]\n"
        if line_end == -1:
            block = "\n" + block
        new_text = toml_text[:insert_at] + block + toml_text[insert_at:]
    return new_text, added


def _check_toml(text: str, added: Sequence[int]) -> None:
    try:
        import tomllib  # Python 3.11+
    except ImportError:  # older Python: the text edit is still self-consistent, just unchecked
        return
    data = tomllib.loads(text)
    values = data.get("general", {}).get("entry_points", [])
    if not isinstance(values, list) or not all(isinstance(v, str) for v in values):
        raise ValueError("[general] entry_points must be an array of strings after the edit")
    present = {selector_address(v) for v in values}
    missing = [a for a in added if a not in present]
    if missing:
        raise ValueError("edit did not land in [general] entry_points: " + ", ".join(f"0x{a:08X}" for a in missing))


def cmd_apply_misses(args: argparse.Namespace) -> int:
    config_path = Path(args.config)
    if not config_path.is_file():
        raise ValueError(f"recomp.toml not found: {config_path}")
    records = merge_misses([Path(p) for p in args.files], module_filter=args.module)
    raw = config_path.read_bytes()
    text = raw.decode("utf-8")
    newline = "\r\n" if "\r\n" in text else "\n"
    normalized = text.replace("\r\n", "\n")
    note = f"explore_capture apply-misses: {len({r.target_pc for r in records})} missing target(s)"
    new_text, added = add_entry_points(normalized, [r.target_pc for r in records], note)
    if not added:
        print(f"[apply-misses] nothing to add: {len(records)} miss(es), all already in entry_points")
        return 0
    _check_toml(new_text, added)
    listing = ", ".join(f"0x{a:08X}" for a in added)
    if args.dry_run:
        print(f"[apply-misses] would add {len(added)} entry point(s) to {config_path}: {listing}")
        return 0
    tmp_path = config_path.with_name(config_path.name + ".tmp")
    tmp_path.write_bytes(new_text.replace("\n", newline).encode("utf-8"))
    os.replace(tmp_path, config_path)
    print(f"[apply-misses] added {len(added)} entry point(s) to {config_path}: {listing}")
    if args.rebuild_cmd:
        print(f"[apply-misses] rebuilding: {args.rebuild_cmd}")
        result = subprocess.run(args.rebuild_cmd, shell=True)
        if result.returncode != 0:
            print(f"[apply-misses] rebuild command exited with code {result.returncode}", file=sys.stderr)
            return result.returncode
    return 0


def cmd_inspect_ram(args: argparse.Namespace) -> int:
    dump_path = Path(args.dump).resolve()
    data = dump_path.read_bytes()
    if args.base is not None:
        base_addr = parse_hex_or_int(args.base)
    else:
        inferred = infer_base_from_filename(dump_path)
        if inferred is None:
            raise ValueError("could not infer load address from filename; pass --base <hex>")
        base_addr = inferred

    sig_size = min(args.sig_size, len(data))
    sig_offset = (
        parse_hex_or_int(args.sig_offset)
        if args.sig_offset is not None
        else pick_signature_offset(data, sig_size)
    )
    if sig_offset < 0 or sig_offset + sig_size > len(data):
        raise ValueError("signature window exceeds dump length")

    sig_bytes = data[sig_offset : sig_offset + sig_size]
    sha256 = hashlib.sha256(data).hexdigest()
    prologues = scan_mips_prologues(data, base_addr, strict=not args.loose_prologue) if args.scan_mips else []

    if args.format == "json":
        payload = {
            "path": str(dump_path),
            "name": args.name,
            "load_address": f"0x{base_addr:08X}",
            "image_size": f"0x{len(data):X}",
            "sha256": sha256,
            "signature_offset": f"0x{sig_offset:X}",
            "signature_size": sig_size,
            "signature_hex": sig_bytes.hex(),
            "prologues": [f"0x{pc:08X}" for pc in prologues],
        }
        text = json.dumps(payload, indent=2) + "\n"
    else:
        lines = [
            f"# sha256 = {sha256}",
            f"# signature_hex = {sig_bytes.hex()}",
            "[overlay]",
            f'name = "{args.name}"',
            f"load_address = 0x{base_addr:08X}",
            f"image_size = 0x{len(data):X}",
            f"signature_offset = 0x{sig_offset:X}",
            f"signature_size = {sig_size}",
            'input_format = "raw"',
        ]
        if prologues:
            lines.append("entry_points = [")
            for pc in prologues:
                lines.append(f"  0x{pc:08X},")
            lines.append("]")
        text = "\n".join(lines) + "\n"

    if args.output:
        out_path = Path(args.output)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(text, encoding="utf-8")
    else:
        sys.stdout.write(text)
    return 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="PS2Recomp-Fixer offline exploration, misses aggregation, and RAM-window capture helper."
    )
    sub = parser.add_subparsers(dest="command", required=True)

    p_run = sub.add_parser("run", help="Launch a runner with timeout, PS2_MISSES_FILE, and optional RAM capture.")
    p_run.add_argument("--runner", required=True, help="Path to runner executable.")
    p_run.add_argument("--elf", help="Optional --elf value passed to runner.")
    p_run.add_argument("--iso", help="Optional --iso value passed to runner.")
    p_run.add_argument("--out", default="explore_out", help="Output directory for run.log, misses.txt, summary.json.")
    p_run.add_argument("--timeout", type=float, default=30.0, help="Timeout in seconds (default: 30).")
    p_run.add_argument("--boot-sequence", help="Sets PS2_PAD_BOOT_SEQUENCE.")
    p_run.add_argument("--ram-dump-call", help="Sets PS2_RAM_DUMP_CALL (e.g. 0x123456:1:1).")
    p_run.add_argument("--ram-dump-range", help="Sets PS2_RAM_DUMP_RANGE (e.g. 0x400000-0x500000).")
    p_run.add_argument("--pass-misses-flag", action="store_true", help="Also pass --misses <path> on CLI.")
    p_run.add_argument("--runner-arg", action="append", default=[], help="Extra argument forwarded to runner.")
    p_run.add_argument("--env", action="append", default=[], help="Extra KEY=VALUE env override.")
    p_run.add_argument("--json", action="store_true", help="Print JSON summary to stdout.")
    p_run.add_argument(
        "--fail-on-misses",
        action="store_true",
        help="Exit 3 when the run recorded missing targets (for scripted explore/apply/rebuild loops).",
    )
    p_run.set_defaults(func=cmd_run)

    p_merge = sub.add_parser("merge-misses", help="Deduplicate and aggregate one or more PS2_MISSES_FILE logs.")
    p_merge.add_argument("files", nargs="+", help="Input misses files.")
    p_merge.add_argument("--module", help="Filter to a single module name ('-' for main ELF).")
    p_merge.add_argument("--format", choices=("text", "json", "toml"), default="text", help="Output format.")
    p_merge.add_argument("-o", "--output", help="Optional output path.")
    p_merge.set_defaults(func=cmd_merge_misses)

    p_apply = sub.add_parser(
        "apply-misses",
        help="Add the main ELF's missing targets to [general] entry_points in recomp.toml (optionally rebuild).",
    )
    p_apply.add_argument("config", help="The port's recomp.toml (edited in place; comments and layout are kept).")
    p_apply.add_argument("files", nargs="+", help="Input misses files.")
    p_apply.add_argument(
        "--module",
        default="-",
        help="Module whose misses to add (default '-': the main ELF; overlay misses belong in the overlay's config).",
    )
    p_apply.add_argument("--dry-run", action="store_true", help="Only report what would be added.")
    p_apply.add_argument(
        "--rebuild-cmd",
        help="Shell command run after the file changes (e.g. the port's recompile + build); its exit code is returned.",
    )
    p_apply.set_defaults(func=cmd_apply_misses)

    p_ram = sub.add_parser("inspect-ram", help="Inspect a captured RAM dump and emit an [overlay] skeleton.")
    p_ram.add_argument("dump", help="Path to captured binary RAM window.")
    p_ram.add_argument("--base", help="Load address (hex or decimal). Inferred from filename if omitted.")
    p_ram.add_argument("--name", default="overlay_0", help="Overlay name for generated metadata.")
    p_ram.add_argument("--sig-offset", help="Explicit signature offset (hex or decimal).")
    p_ram.add_argument("--sig-size", type=int, default=32, help="Signature size in bytes (default: 32).")
    p_ram.add_argument("--scan-mips", action="store_true", help="Scan for MIPS addiu $sp prologues.")
    p_ram.add_argument("--loose-prologue", action="store_true", help="Do not require a nearby $sp store.")
    p_ram.add_argument("--format", choices=("toml", "json"), default="toml", help="Output format.")
    p_ram.add_argument("-o", "--output", help="Optional output path.")
    p_ram.set_defaults(func=cmd_inspect_ram)

    return parser


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        return args.func(args)
    except Exception as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
