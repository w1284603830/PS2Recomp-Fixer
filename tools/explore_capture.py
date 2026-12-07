#!/usr/bin/env python3
"""Offline headless exploration, missing-PC aggregation, and RAM-window helper.

Pairs with PS2Recomp-Fixer's runtime diagnostics:
  - PS2_MISSES_FILE (or --misses)  : deduplicated missing recompiled target PCs
  - PS2_PAD_BOOT_SEQUENCE          : scripted button sequence during exploration
  - PS2_RAM_DUMP / PS2_RAM_DUMP_CALL / PS2_RAM_DUMP_RANGE : bounded RAM dumps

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
        pcs = sorted({r.target_pc for r in records})
        lines = ["entry_points = ["]
        for pc in pcs:
            lines.append(f"  0x{pc:08X},")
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
    return 0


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
    p_run.set_defaults(func=cmd_run)

    p_merge = sub.add_parser("merge-misses", help="Deduplicate and aggregate one or more PS2_MISSES_FILE logs.")
    p_merge.add_argument("files", nargs="+", help="Input misses files.")
    p_merge.add_argument("--module", help="Filter to a single module name ('-' for main ELF).")
    p_merge.add_argument("--format", choices=("text", "json", "toml"), default="text", help="Output format.")
    p_merge.add_argument("-o", "--output", help="Optional output path.")
    p_merge.set_defaults(func=cmd_merge_misses)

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
