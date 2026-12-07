# Adapted from exoteric33/ps2-native-recomp f6d3068 (MIT). See THIRD_PARTY.md.
"""Inspect PCSX2 PNACH files, patch an EE ELF, or export Fixer F2 checkboxes.

Only the explicit fetch command contacts a patch repository.
"""
import argparse
from bisect import bisect_right
from collections import Counter, defaultdict
from dataclasses import dataclass, field
from functools import lru_cache
import importlib.util
import json
import math
import os
from pathlib import Path
import re
import struct
import sys
import tempfile
from typing import Optional


RAM = 32 << 20
PAD = 16
MAX_ELF = 64 << 20
PH = struct.Struct("<8I")
SH = struct.Struct("<10I")
SIZES = {"byte": 1, "short": 2, "word": 4, "double": 8, "beshort": 2, "beword": 4, "bedouble": 8}
DEFAULT_REPO = "https://raw.githubusercontent.com/PCSX2/pcsx2_patches/main/patches/"
DEFAULT_TREE = "https://api.github.com/repos/PCSX2/pcsx2_patches/git/trees/main:patches"


class Problem(ValueError):
    """Invalid input or an unsuccessful operation."""


class Missing(Exception):
    """The patch repository has no matching file."""


def elf_crc(data):
    """PCSX2 XORs complete little-endian ELF words, ignoring the final partial word."""
    value = 0
    for (word,) in struct.iter_unpack("<I", memoryview(data)[:len(data) & ~3]):
        value ^= word
    return value


def physical(address):
    if 0x80000000 <= address < 0xC0000000:
        return address & 0x1FFFFFFF
    if address >> 28 in (2, 3):
        return address & 0x0FFFFFFF
    return address


@lru_cache(maxsize=1)
def _extractor():
    path = Path(__file__).resolve().with_name("iso_extract.py")
    spec = importlib.util.spec_from_file_location("_ps2fixer_iso_extract", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def read_elf(path):
    path = Path(path)
    if not path.is_file():
        raise Problem(f"{path}: not a regular file")
    with path.open("rb") as stream:
        if os.fstat(stream.fileno()).st_size > MAX_ELF:
            raise Problem(f"{path}: boot ELF exceeds 64 MiB")
        data = stream.read(MAX_ELF + 1)
    if len(data) > MAX_ELF:
        raise Problem(f"{path}: boot ELF exceeds 64 MiB")
    return data


def read_program(path):
    """Return (serial or None, boot filename, ELF bytes) from an ELF or a supported disc."""
    path = Path(path)
    if not path.is_file():
        raise Problem(f"{path}: not a regular file")
    with path.open("rb") as stream:
        bare = stream.read(4) == b"\x7fELF"
    if bare:
        name, data = path.name, read_elf(path)
    else:
        name, data, _ = _extractor().read_disc_program(path)
    ElfLayout(data)
    match = re.fullmatch(r"([A-Z]{4})_(\d{3})\.(\d{2})", name.upper(), re.ASCII)
    serial = "{}-{}{}".format(*match.groups()) if match else None
    return serial, name, data


@dataclass
class Load:
    header: int
    offset: int
    vaddr: int
    filesz: int
    memsz: int
    flags: int
    align: int

    @property
    def base(self):
        return physical(self.vaddr)


class ElfLayout:
    """Validate table strides and file extents before following offsets or editing bytes."""

    def __init__(self, elf):
        if len(elf) < 52 or elf[:4] != b"\x7fELF":
            raise Problem("invalid or truncated ELF header")
        if elf[4:6] != b"\x01\x01" or struct.unpack_from("<H", elf, 18)[0] != 8:
            raise Problem("expected a 32-bit little-endian MIPS ELF")
        if elf[6] != 1 or struct.unpack_from("<I", elf, 20)[0] != 1:
            raise Problem("invalid ELF version")
        self.phoff, self.shoff = struct.unpack_from("<II", elf, 28)
        ehsize, self.phsize, self.phnum, self.shsize, self.shnum, self.shstr = struct.unpack_from("<6H", elf, 40)
        if not 52 <= ehsize <= len(elf):
            raise Problem("invalid ELF header size")
        for name, offset, stride, count, minimum in (
                ("program", self.phoff, self.phsize, self.phnum, PH.size),
                ("section", self.shoff, self.shsize, self.shnum, SH.size)):
            if count == 0 and offset == 0:
                continue
            if not count or offset < ehsize or stride < minimum or offset + count * stride > len(elf):
                raise Problem(f"invalid or truncated ELF {name} header table")
        if self.phnum == 0xFFFF or (self.shstr and self.shstr >= self.shnum):
            raise Problem("invalid or unsupported extended ELF table index")
        self.loads = []
        for i in range(self.phnum):
            at = self.phoff + i * self.phsize
            kind, offset, vaddr, _, filesz, memsz, flags, align = PH.unpack_from(elf, at)
            if (filesz or kind == 1) and offset + filesz > len(elf):
                raise Problem(f"ELF segment {i} extends beyond the file")
            if kind == 1:
                if filesz > memsz or vaddr + memsz > 1 << 32:
                    raise Problem(f"invalid ELF PT_LOAD {i} size")
                if align and align & (align - 1):
                    raise Problem(f"invalid ELF PT_LOAD {i} alignment")
                self.loads.append(Load(at, offset, vaddr, filesz, memsz, flags, align))
        self.data_sections = []
        for i in range(self.shnum):
            header = SH.unpack_from(elf, self.shoff + i * self.shsize)
            if header[1] not in (0, 8) and header[4] + header[5] > len(elf):
                raise Problem(f"ELF section {i} extends beyond the file")
            if header[1] == 1 and header[2] & 6 == 2:
                base = physical(header[3])
                self.data_sections.append((base, base + header[5]))

    def locate(self, write):
        """Classify the entire write against the original load map, before BSS growth."""
        a, end = write.address, write.address + write.size
        for seg in self.loads:
            if seg.base <= a and end <= seg.base + seg.filesz:
                data = not seg.flags & 1 or any(lo <= a and end <= hi for lo, hi in self.data_sections)
                return ("data" if data else "code"), seg
        for seg in self.loads:
            if seg.base + seg.filesz <= a and end <= seg.base + seg.memsz:
                return ("grow" if seg.flags & 1 else "ram"), seg
        if any(a < seg.base + seg.memsz and seg.base < end for seg in self.loads if seg.memsz):
            return "boundary", None
        return "cave", None


@dataclass(frozen=True)
class Write:
    place: int
    address: int
    size: int
    value: int
    source: Path
    section: Optional[str]
    line: int
    guards: tuple

    def data(self):
        return self.value.to_bytes(self.size, "little")


@dataclass
class Section:
    name: Optional[str]
    title: str = ""
    description: str = ""
    author: str = ""
    aspect: str = ""
    lines: int = 0
    problems: list = field(default_factory=list)  # (line number, category, reason)


@dataclass
class Pnach:
    path: Path
    sections: dict
    writes: list


def _uint_hex(text, bits):
    if not re.fullmatch(r"(?:0[xX])?[0-9a-fA-F]+", text):
        raise ValueError
    value = int(text, 16)
    if value.bit_length() > bits:
        raise ValueError
    return value


def parse_pnach(path):
    """Read all sections in source order. Each write retains its line and enclosing E-code tests."""
    path = Path(path)
    if not path.is_file():
        raise Problem(f"{path}: not a regular PNACH file")
    section = Section(None)
    doc = Pnach(path, {None: section}, [])
    guards = []
    skip = 0
    pointer = False
    with path.open(encoding="utf-8-sig") as stream:
        for number, raw in enumerate(stream, 1):
            line = raw.partition("//")[0].strip()
            if line.startswith("[") and line.endswith("]"):
                name = line[1:-1].strip()
                if not name:
                    raise Problem(f"{path}:{number}: empty section name")
                section = doc.sections.setdefault(name, Section(name))
                guards.clear()
                skip, pointer = 0, False
                continue
            key, eq, text = line.partition("=")
            key, text = key.strip().lower(), text.strip()
            if key != "patch":
                if eq and key in ("description", "comment") and not section.description:
                    section.description = text
                elif eq and key in ("title", "gametitle"):
                    section.title = text
                elif eq and key == "author":
                    section.author = text
                elif eq and key == "gsaspectratio":
                    section.aspect = text
                continue
            section.lines += 1
            guards = [(end, test) for end, test in guards if end >= section.lines]
            fields = [s.strip() for s in text.split(",")]
            if pointer or skip:
                # The first pointer descriptor gives the number of following address pairs.
                if pointer:
                    pointer = False
                    try:
                        skip = (_uint_hex(fields[2], 32) & 0xFFFF) // 2
                    except (ValueError, IndexError):
                        skip = sys.maxsize  # No trustworthy payload length until the next section.
                        section.problems.append((number, "malformed", "malformed pointer descriptor; skipping rest of section"))
                        continue
                else:
                    skip -= 1
                section.problems.append((number, "follower", "payload of an unsupported extended code"))
                continue
            try:
                place, cpu, address, kind, value = fields
                if not place.isascii() or not place.isdecimal():
                    raise ValueError
                place, address, kind = int(place), _uint_hex(address, 32), kind.lower()
                raw_bytes = bytes.fromhex(value) if kind == "bytes" else None
                if raw_bytes == b"":
                    raise ValueError
                if raw_bytes is None:
                    value = _uint_hex(value, 32 if kind == "extended" else 64)
            except ValueError:
                section.problems.append((number, "malformed", "malformed patch line"))
                continue
            if cpu.upper() != "EE":
                section.problems.append((number, "target", f"unsupported target {cpu}"))
                continue
            if kind == "extended":
                code, operand = address >> 28, address & 0x0FFFFFFF
                if code == 0xE and operand >> 24 == 0 and value >> 28 in (0, 1):
                    count = (operand >> 16) & 0xFF
                    variable = physical(value & 0x0FFFFFFF)
                    if variable + 2 > RAM:
                        skip = count
                        section.problems.append((number, "memory", "condition outside 32 MiB EE RAM"))
                    else:
                        guards.append((section.lines + count, (variable, value >> 28 == 0, operand & 0xFFFF)))
                    continue
                if code > 2:
                    if code == 6:
                        pointer = True
                    elif code in (4, 5) or (code == 3 and address >> 16 in (0x3040, 0x3050)):
                        skip = 1
                    elif code == 0xE:
                        skip = (operand >> 16) & 0xFF
                    elif code == 0xD:
                        skip = (value >> 24) & 0xFF or 1
                    section.problems.append((number, "extended", f"unsupported extended code {code:X}"))
                    continue
                size, address = 1 << code, operand
            elif kind == "bytes":
                size = len(raw_bytes)
            elif kind in SIZES:
                size = SIZES[kind]
            else:
                section.problems.append((number, "unsupported", f"unknown patch kind {kind}"))
                continue
            address = physical(address)
            if address + size > RAM:
                section.problems.append((number, "memory", "write outside 32 MiB EE RAM"))
                continue
            conditions = tuple(test for _, test in guards)
            if raw_bytes is not None:
                for i, byte in enumerate(raw_bytes):
                    doc.writes.append(Write(place, address + i, 1, byte, path, section.name, number, conditions))
            else:
                value &= (1 << (size * 8)) - 1
                if kind.startswith("be"):
                    value = int.from_bytes(value.to_bytes(size, "big"), "little")
                doc.writes.append(Write(place, address, size, value, path, section.name, number, conditions))
    return doc


def _constants(writes):
    return {w.address + i: byte for w in writes if not w.guards for i, byte in enumerate(w.data())}


def resolve(writes, constants=None, *, unresolved=None):
    """Resolve self-set halfwords and represent a two-word, single-variable switch as a runtime toggle."""
    if not any(w.guards for w in writes):
        return list(writes), [], []
    known = dict(constants or {})
    known.update(_constants(writes))
    base_words = {w.address: (i, w) for i, w in enumerate(writes) if not w.guards and w.size == 4}
    accepted = set()
    pending = defaultdict(list)
    warnings, toggles = [], []
    for i, w in enumerate(writes):
        unknown = []
        for address, equal, value in w.guards:
            if address not in known and address + 1 not in known:
                unknown.append((address, equal, value))
            elif ((known.get(address, 0) | known.get(address + 1, 0) << 8) == value) != equal:
                break
        else:
            if unknown:
                pending[w.address].append((i, w, unknown))
            else:
                accepted.add(i)
    for address, group in pending.items():
        simple = all(w.size == 4 and len(tests) == 1 for _, w, tests in group)
        if simple and len(group) == 1 and address in base_words:
            i, w, tests = group[0]
            base_i, base = base_words[address]
            if base_i > i or base.value == w.value:
                continue
            variable, equal, value = tests[0]
            # An unconditional word followed by one conditional override is also a two-word switch.
            if not equal:
                accepted.add(i)
            toggles.append((address, w.value if equal else base.value, variable, value))
            warnings.append(f"toggle at {address:08X} needs a runtime consumer of toggles.txt")
            continue
        if simple and len({tests[0][0] for _, _, tests in group}) == 1 and len({w.value for _, w, _ in group}) == 2:
            # The last word is the base word. A single equality selects the alternate.
            base = group[-1]
            alternate = [row for row in group if row[1].value != base[1].value]
            others = [row[2][0] for row in group if row[1].value == base[1].value]
            variable, equal, value = alternate[0][2][0]
            if (all(row[2][0] == (variable, equal, value) for row in alternate)
                    and all((test[1] == equal and equal and test[2] != value)
                            or (test[1] != equal and test[2] == value) for test in others)):
                chosen, switched = (base, alternate[0]) if equal else (alternate[0], base)
                accepted.add(chosen[0])
                toggles.append((address, switched[1].value, variable, value))
                warnings.append(f"toggle at {address:08X} needs a runtime consumer of toggles.txt")
                continue
        w = group[0][1]
        warnings.append(f"{w.source}:{w.line}: skipped {len(group)} unresolved conditional write(s) at {address:08X}")
        if unresolved is not None:
            unresolved.update(entry.line for _, entry, _ in group)
    return [w for i, w in enumerate(writes) if i in accepted], toggles, warnings


def _crc_warning(path, crc):
    match = re.search(r"(?:^|_)([0-9a-f]{1,8})\.pnach$", path.name, re.I)
    if match and crc is not None and int(match[1], 16) != crc:
        return f"{path.name}: filename CRC {int(match[1], 16):08X} differs from ELF CRC {crc:08X}"
    return ""


@dataclass
class Selection:
    documents: list
    writes: list
    toggles: list
    warnings: list


def _resolved_sections(doc, enabled):
    # Each F2 checkbox is independently selectable. A sibling checkbox cannot establish its constants.
    groups = defaultdict(list)
    for w in doc.writes:
        if w.section in enabled:
            groups[w.section].append(w)
    shared = _constants(groups[None]) if any(w.guards for group in groups.values() for w in group) else {}
    for name in doc.sections:
        if name in enabled:
            unresolved = set()
            writes, toggles, notes = resolve(groups[name], shared, unresolved=unresolved)
            yield name, writes, toggles, notes, unresolved


def select_patches(files, sections=None, *, all_sections=False, crc=None):
    wanted = set(sections or ())
    documents = [parse_pnach(path) for path in files]
    absent = wanted.difference(name for doc in documents for name in doc.sections)
    if absent:
        raise Problem("unknown PNACH section(s): " + ", ".join(sorted(absent)))
    warnings, writes, toggles = [], [], []
    for doc in documents:
        warning = _crc_warning(doc.path, crc)
        if warning:
            warnings.append(warning)
        enabled = doc.sections.keys() if all_sections and not wanted else wanted | {None}
        for name, section in doc.sections.items():
            if name in enabled:
                warnings.extend(f"{doc.path}:{line}: {reason}" for line, _, reason in section.problems)
        if all_sections:
            for _, group, switches, notes, _ in _resolved_sections(doc, enabled):
                writes.extend(group)
                toggles.extend(switches)
                warnings.extend(notes)
        else:
            writes.extend(w for w in doc.writes if w.section in enabled)
    if not all_sections:
        writes, toggles, notes = resolve(writes)
        warnings.extend(notes)
    return Selection(documents, writes, toggles, warnings)


def _append(elf, data, alignment=16):
    elf.extend(bytes(-len(elf) % alignment))
    offset = len(elf)
    elf.extend(data)
    return offset


def grow(elf, layout, located):
    """Relocate each affected executable PT_LOAD once. Return the original load and new file extent."""
    ends = {}
    for w, kind, seg in located:
        if kind == "grow":
            ends[seg.header] = max(ends.get(seg.header, 0), w.address + w.size)
    moved = {}
    for seg in layout.loads:
        if seg.header not in ends:
            continue
        size = ends[seg.header] - seg.base
        data = elf[seg.offset:seg.offset + seg.filesz]
        data.extend(bytes(size - seg.filesz))
        offset = _append(elf, data)
        struct.pack_into("<I", elf, seg.header + 4, offset)
        struct.pack_into("<I", elf, seg.header + 16, size)
        if seg.align > 1 and (offset - seg.vaddr) % seg.align:
            struct.pack_into("<I", elf, seg.header + 28, math.gcd(offset - seg.vaddr, seg.align))
        moved[seg.header] = (seg, offset, size)
    return moved


def caves(writes, loads):
    """Group outside writes across gaps of at most PAD, without bridging/padding over an existing load."""
    blocks = []
    ranges = sorted((s.base, s.base + s.memsz) for s in loads if s.memsz)
    for w in sorted(writes, key=lambda item: item.address):
        end = w.address + w.size
        if (blocks and w.address <= blocks[-1][1] + PAD
                and not any(lo < w.address and hi > blocks[-1][1] for lo, hi in ranges)):
            blocks[-1][1] = max(blocks[-1][1], end)
        else:
            blocks.append([w.address, end])
    result = []
    for start, end in blocks:
        limit = min((lo for lo, _ in ranges if lo >= end), default=RAM)
        result.append((start, min(end + PAD, limit, RAM) - start))
    return result


def add_segments(elf, layout, blocks, moved):
    """Append RWX loads, retaining the full stride and contents of existing program headers."""
    if not blocks:
        _update_sections(elf, layout, moved, [])
        return []
    table = elf[layout.phoff:layout.phoff + layout.phsize * layout.phnum]
    segments = []
    for start, size in blocks:
        offset = _append(elf, bytes(size))
        entry = PH.pack(1, offset, start, start, size, size, 7, math.gcd(start, PAD))
        table.extend(entry + bytes(layout.phsize - PH.size))
        segments.append((start, size, offset))

    _update_sections(elf, layout, moved, segments)
    # If the ELF describes its PHDR table as part of its memory image, keep the new table mapped too.
    phdrs = [at for at in range(0, len(table), layout.phsize) if struct.unpack_from("<I", table, at)[0] == 6]
    if phdrs:
        count = len(table) // layout.phsize + 1
        size = count * layout.phsize
        end = max([s.base + s.memsz for s in layout.loads if s.base < RAM] + [a + n for a, n in blocks])
        base = (end + 15) & ~15
        if base + size > RAM:
            raise Problem("no room in EE RAM for the relocated PT_PHDR")
        offset = (len(elf) + 15) & ~15
        for at in phdrs:
            PH.pack_into(table, at, 6, offset, base, base, size, size, 4, 4)
        table.extend(PH.pack(1, offset, base, base, size, size, 4, 16) + bytes(layout.phsize - PH.size))
    count = len(table) // layout.phsize
    if count >= 0xFFFF:
        raise Problem("too many ELF program headers")
    offset = _append(elf, table)
    struct.pack_into("<I", elf, 28, offset)
    struct.pack_into("<H", elf, 44, count)
    return segments


def _update_sections(elf, layout, moved, new_code):
    """Keep sections, including symbols and strings, when the recompiler uses section-based discovery."""
    if not layout.shnum or not (moved or new_code):
        return
    table = elf[layout.shoff:layout.shoff + layout.shsize * layout.shnum]
    additions = list(new_code)

    def add(header):
        table.extend(SH.pack(*header) + bytes(layout.shsize - SH.size))

    for seg, offset, size in moved.values():
        low, high = seg.vaddr + seg.filesz, seg.vaddr + size
        additions.append((low, high - low, offset + seg.filesz))
        for i in range(layout.shnum):
            at = i * layout.shsize
            h = list(SH.unpack_from(table, at))
            _, kind, flags, address, old_offset, length, *_ = h
            if not flags & 2 or not length:
                continue
            if (kind != 8 and old_offset - seg.offset == address - seg.vaddr
                    and seg.vaddr <= address and address + length <= low):
                h[4] = offset + address - seg.vaddr
            elif kind == 8 and address < high and low < address + length:
                # The materialised interval becomes executable PROGBITS. Retain the rest as BSS.
                finish = address + length
                if address < low and high < finish:
                    tail = h.copy()
                    tail[3:6] = [high, offset + size, finish - high]
                    add(tail)
                if address < low:
                    h[5] = low - address
                else:
                    h[3:6] = [min(finish, high), offset + size, max(0, finish - high)]
            else:
                continue
            SH.pack_into(table, at, *h)

    name = 0
    if layout.shstr:
        at = layout.shstr * layout.shsize
        strings = list(SH.unpack_from(table, at))
        if strings[1] != 3:
            raise Problem("invalid ELF section-name string table")
        names = elf[strings[4]:strings[4] + strings[5]]
        name = len(names)
        names.extend(b".pnach\0")
        strings[4:6] = [_append(elf, names, 1), len(names)]
        SH.pack_into(table, at, *strings)
    for address, size, offset in additions:
        add((name, 1, 7, address, offset, size, 0, 0, math.gcd(address, 4), 0))
    count = len(table) // layout.shsize
    if count >= 0xFF00:
        raise Problem("too many ELF section headers")
    struct.pack_into("<I", elf, 32, _append(elf, table, 4))
    struct.pack_into("<H", elf, 48, count)


@dataclass
class Applied:
    elf: bytes
    selection: Selection
    locations: list
    crc: int
    summary: dict


def apply_pnach_to_elf(elf, files, sections=None, *, crc=None):
    """Return patched bytes, resolved writes, their original locations and a JSON-ready summary."""
    layout = ElfLayout(elf)
    if not layout.loads:
        raise Problem("boot ELF has no PT_LOAD program segment")
    original_crc = elf_crc(elf)
    selection = select_patches(files, sections, crc=original_crc if crc is None else crc)
    located = [(w, *layout.locate(w)) for w in selection.writes]
    patched = bytearray(elf)
    moved = grow(patched, layout, located)
    blocks = caves([w for w, kind, _ in located if kind == "cave"], layout.loads)
    new_code = add_segments(patched, layout, blocks, moved)
    # Locate cave payloads by address while writing in PNACH order (later overlapping writes win).
    starts = [start for start, _, _ in new_code]
    ram_only = 0
    for w, kind, seg in located:
        if kind in ("ram", "boundary"):
            ram_only += 1
            if kind == "boundary":
                selection.warnings.append(f"{w.source}:{w.line}: write crosses a PT_LOAD boundary; runtime only")
            continue
        if kind == "cave":
            start, _, offset = new_code[bisect_right(starts, w.address) - 1]
            offset += w.address - start
        else:
            offset = moved[seg.header][1] if seg.header in moved else seg.offset
            offset += w.address - seg.base
        patched[offset:offset + w.size] = w.data()
    ElfLayout(patched)
    summary = dict(total_patches=len(located), in_elf=len(located) - ram_only, bss_grown=len(moved),
                   code_caves=len(new_code), ram_only=ram_only, warnings=selection.warnings)
    return Applied(bytes(patched), selection, [kind for _, kind, _ in located], original_crc, summary)


def scan_sections(path, elf=None):
    """Return JSON-ready section metadata, diagnostics and optional ELF destinations."""
    doc = parse_pnach(path)
    if elf is not None and not isinstance(elf, (bytes, bytearray)):
        elf = read_program(elf)[2]
    layout = ElfLayout(elf) if elf is not None else None
    warning = _crc_warning(doc.path, elf_crc(elf)) if layout else ""
    report = dict(status="ok", file=str(doc.path.resolve()), title=doc.sections[None].title,
                  always=None, sections=[], warning=warning)
    for name, writes, _, notes, unresolved in _resolved_sections(doc, doc.sections):
        section = doc.sections[name]
        if name is None and not section.lines and not section.description and not section.title:
            continue
        counts = Counter((kind, text) for _, kind, text in section.problems)
        if unresolved:
            counts["conditional", "unresolved conditional write"] = len(unresolved)
        record = dict(name=name or "", title=section.title or name or report["title"], author=section.author,
                      description=section.description, gsaspectratio=section.aspect, aspect=section.aspect,
                      widescreen=bool(re.search(r"16\s*[:/x]\s*9|widescreen", f"{name or ''} {section.aspect}", re.I)),
                      lines=section.lines, usable=section.lines - sum(counts.values()),
                      problems=[dict(kind=k, text=t, count=n) for (k, t), n in counts.items()])
        if notes:
            record["warnings"] = notes
        if layout:
            where = dict(file=0, bss=0, outside=0)
            for w in writes:
                kind, _ = layout.locate(w)
                dest = "outside" if kind == "cave" else "file" if kind in ("code", "data") else "bss"
                where[dest] += 1
            record["writes"] = where
        if name is None:
            report["always"] = record
        else:
            report["sections"].append(record)
    return report


F2_DATA = {"data", "ram", "boundary"}
MAX_ENTRIES = 512  # ps2_cheats.cpp counts section headings too.
MAX_WRITES = 64


def _ini_label(text):
    # The runtime treats the first ']' followed by a comment as the end of a header.
    return " ".join(text.splitlines()).replace("]", ")").replace("\x00", "").strip()


def render_cheats(selection, locations, crc, *, all_writes=False):
    """Render the complete INI in memory and enforce the panel limits before publishing anything."""
    groups = defaultdict(list)
    for w, kind in zip(selection.writes, locations):
        if all_writes or kind in F2_DATA:
            if not 0 <= w.address <= RAM - w.size:
                raise Problem(f"{w.source}:{w.line}: cheat write outside EE RAM")
            groups[w.source, w.section].append(w)
    sources = ", ".join(doc.path.name for doc in selection.documents)
    value = "unknown (no ELF supplied)" if crc is None else f"{crc:08X}"
    lines = [f"# Source PNACH: {_ini_label(sources)}", f"# ELF CRC: {value}",
             "# F2 cheat menu is opt-in (-DPS2X_ENABLE_CHEAT_MENU=ON). Enable checkboxes in a running port."]
    if all_writes:
        lines.append("# To change recompiled instructions, apply their patches to the ELF before recompilation.")
    entries = 0
    for doc in selection.documents:
        first = True
        for name, section in doc.sections.items():
            writes = groups.pop((doc.path, name), ())
            if not writes:
                continue
            if first:
                title = _ini_label(doc.sections[None].title or doc.path.stem)
                lines.extend(["", f"[section:{title}]"])
                entries += 1
                first = False
            label = _ini_label(name or "Always applied")
            if label.startswith("section:"):
                label = "Patch " + label
            parts = [[]]
            for w in writes:
                words = [(w.address, w.size, w.value)]
                if w.size == 8:
                    words = [(w.address, 4, w.value & 0xFFFFFFFF), (w.address + 4, 4, w.value >> 32)]
                if len(parts[-1]) + len(words) > MAX_WRITES:
                    parts.append([])
                for addr, size, data in words:
                    parts[-1].append(f"write=0x{addr:08X},u{size * 8},0x{data:0{2 * size}X}")
            entries += len(parts)
            if entries > MAX_ENTRIES:
                raise Problem(f"cheats.ini needs more than {MAX_ENTRIES} entries including headings; select fewer sections")
            for i, part in enumerate(parts, 1):
                suffix = f" (part {i})" if len(parts) > 1 else ""
                lines.extend(["", f"[{label}{suffix}]"])
                if section.description:
                    lines.append(f"help={section.description}")
                if section.author:
                    lines.append(f"note=Author: {section.author}")
                lines.extend(part)
    return "\n".join(lines) + "\n"


def write_output(path, data):
    """Publish a whole output in its destination directory or leave the prior file intact."""
    path = Path(path)
    if isinstance(data, str):
        data = data.encode("utf-8")
    tmp = None
    try:
        with tempfile.NamedTemporaryFile(dir=path.parent, suffix=".part", delete=False) as out:
            tmp = out.name
            out.write(data)
        os.replace(tmp, path)
        tmp = None
    finally:
        if tmp is not None:
            os.unlink(tmp)


def export_cheats_ini(files, *, out=None, elf=None, sections=None, all_writes=False):
    """Convert named selections (all checkboxes by default). Return (INI text, warnings)."""
    files = list(files)
    if out is not None:
        inputs = files + ([elf] if isinstance(elf, (str, Path)) else [])
        distinct_outputs(inputs, [out])
    if elf is not None and not isinstance(elf, (bytes, bytearray)):
        elf = read_program(elf)[2]
    layout = ElfLayout(elf) if elf is not None else None
    crc = elf_crc(elf) if layout else None
    selection = select_patches(files, sections, all_sections=True, crc=crc)
    locations = [layout.locate(w)[0] if layout else None for w in selection.writes]
    code = sum(kind not in F2_DATA for kind in locations)
    if layout and code:
        selection.warnings.append(f"{code} code write(s) need apply before recompilation to change instructions")
    text = render_cheats(selection, locations, crc, all_writes=all_writes or layout is None)
    if out is not None:
        write_output(out, text)
    return text, selection.warnings


def _http(url):
    import http.client
    import urllib.error
    import urllib.parse
    import urllib.request

    if urllib.parse.urlsplit(url).scheme not in ("http", "https"):
        raise Problem("patch repository and tree URLs must use HTTP or HTTPS")
    req = urllib.request.Request(url, headers={"User-Agent": "PS2Recomp-Fixer pnach.py"})
    try:
        with urllib.request.urlopen(req, timeout=30) as response:
            data = response.read((8 << 20) + 1)
            if len(data) > 8 << 20:
                raise Problem(f"{url}: response exceeds 8 MiB")
            return data
    except urllib.error.HTTPError as exc:
        if exc.code == 404:
            return None
        raise Problem(f"{url}: HTTP {exc.code}") from exc
    except (OSError, http.client.HTTPException) as exc:
        raise Problem(f"{url}: {exc}") from exc


def fetch_patch(path, out=None):
    serial, program, elf = read_program(path)
    if out is None:
        out = Path.cwd() / "pnach_patches"
        if out.resolve().is_relative_to(Path(__file__).resolve().parents[1]):
            raise Problem("default fetch directory is inside the Fixer repository; pass --out or run from a port folder")
    out = Path(out)
    crc = elf_crc(elf)
    repo = (os.environ.get("PS2_PNACH_REPO") or DEFAULT_REPO).rstrip("/") + "/"
    prefixes = [serial + "_", ""] if serial else [""]
    digits = dict.fromkeys([f"{crc:08X}", f"{crc:X}"])
    names = [prefix + value + ".pnach" for prefix in prefixes for value in digits]
    for name in names:
        payload = _http(repo + name)
        if payload is not None:
            break
    else:
        payload = None
        tree_url = os.environ.get("PS2_PNACH_TREE_URL") or (DEFAULT_TREE if repo == DEFAULT_REPO else None)
        if tree_url:
            data = _http(tree_url)
            if data is None:
                raise Problem(f"patch repository tree not found at {tree_url}")
            try:
                tree = json.loads(data)["tree"]
                if not isinstance(tree, list):
                    raise ValueError
                for item in tree:
                    if item["type"] != "blob":
                        continue
                    name = item["path"]
                    match = re.fullmatch(r"(?:[A-Za-z]{4}-[0-9]{5}_)?([0-9a-fA-F]{1,8})\.pnach", name)
                    if match and int(match[1], 16) == crc and name not in names:
                        payload = _http(repo + name)
                        if payload is not None:
                            break
            except (ValueError, KeyError, TypeError) as exc:
                if isinstance(exc, Problem):
                    raise
                raise Problem("invalid patch repository tree") from exc
        if payload is None:
            raise Missing(f"no patch for {program} (CRC {crc:08X})")
    out.mkdir(parents=True, exist_ok=True)
    target = out / name
    write_output(target, payload)
    return dict(status="ok", serial=serial or "", program=program, crc=f"{crc:08X}",
                name=name, file=str(target.resolve()), bytes=len(payload))


def distinct_outputs(inputs, outputs):
    paths = {Path(path).resolve() for path in inputs}
    for output in outputs:
        path = Path(output).resolve()
        if path in paths:
            raise Problem(f"output {path} would overwrite an input or another output")
        if path.exists() and not path.is_file():
            raise Problem(f"output {path} is not a regular file")
        paths.add(path)


def _apply_command(args):
    result = apply_pnach_to_elf(read_elf(args.elf), args.files, args.section, crc=args.crc)
    outputs = {args.patched: result.elf}
    paths = [args.patched]
    if args.cheats_ini:
        paths.append(args.cheats_ini)
        outputs[args.cheats_ini] = render_cheats(result.selection, result.locations, result.crc, all_writes=args.cheats_all)
    if args.runtime_list:
        paths.append(args.runtime_list)
        outputs[args.runtime_list] = "".join(f"{w.place} {w.address:08X} {w.size} {w.value:X}\n"
                                               for w in result.selection.writes)
        toggles = args.runtime_list.with_name("toggles.txt")
        stale = (toggles != args.runtime_list and args.runtime_list.is_file() and toggles.is_file()
                 and re.fullmatch(rb"(?:[0-9A-F]{8} [0-9A-F]{8} [0-9A-F]{8} [0-9A-F]{1,4}\r?\n)+", toggles.read_bytes()))
        if result.selection.toggles or stale:
            paths.append(toggles)
            outputs[toggles] = "".join(f"{address:08X} {word:08X} {var:08X} {value:X}\n"
                                       for address, word, var, value in result.selection.toggles)
    distinct_outputs([args.elf, *args.files], paths)
    for path in paths:
        if not path.parent.is_dir():
            raise Problem(f"output directory does not exist: {path.parent}")
    for path, data in outputs.items():
        write_output(path, data)
    for note in result.selection.warnings:
        print("warning:", note, file=sys.stderr)
    s = result.summary
    print(f"{s['total_patches']} writes, {s['in_elf']} in ELF, {s['bss_grown']} executable BSS segment(s) grown, "
          f"{s['code_caves']} code cave(s), {s['ram_only']} runtime only")


def _show_sections(report):
    if report["title"]:
        print(report["title"])
    if report["warning"]:
        print("warning:", report["warning"], file=sys.stderr)
    for row in [report["always"], *report["sections"]]:
        if row is None:
            continue
        name = row["name"] or "Always applied"
        print(f"[{name}]  {row['usable']}/{row['lines']} usable lines")
        for key in ("title", "author", "description", "gsaspectratio"):
            if row[key]:
                print(f"  {key}: {row[key]}")
        print(f"  widescreen: {row['widescreen']}")
        if "writes" in row:
            print("  writes:", ", ".join(f"{k}={n}" for k, n in row["writes"].items()))
        for issue in row["problems"]:
            print(f"  {issue['count']} x {issue['text']}")
        for warning in row.get("warnings", ()):
            print("  warning:", warning)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    crc = commands.add_parser("crc", help="print the PCSX2 ELF CRC")
    crc.add_argument("program", type=Path, metavar="disc-or-elf")
    sections = commands.add_parser("sections", help="inspect PNACH sections and their writes")
    sections.add_argument("pnach", type=Path)
    sections.add_argument("program", nargs="?", type=Path, metavar="disc-or-elf")
    sections.add_argument("--json", action="store_true")
    apply = commands.add_parser("apply", help="patch a copy of an ELF before static recompilation")
    apply.add_argument("elf", type=Path)
    apply.add_argument("patched", type=Path, metavar="patched-elf")
    apply.add_argument("--runtime-list", type=Path)
    apply.add_argument("--cheats-ini", type=Path)
    apply.add_argument("--cheats-all", action="store_true", help="include code writes in the F2 export")
    apply.add_argument("--section", action="append", help="enable a named section (repeatable); top-level lines always apply")
    apply.add_argument("--crc", type=lambda s: _uint_hex(s, 32), metavar="HEX", help="override CRC used for filename warnings")
    apply.add_argument("files", nargs="+", type=Path, metavar="pnach")
    export = commands.add_parser("export-cheats", help="convert PNACH sections to F2 menu entries")
    export.add_argument("files", nargs="+", type=Path, metavar="pnach")
    export.add_argument("--out", type=Path, required=True)
    export.add_argument("--elf", type=Path, metavar="disc-or-elf")
    export.add_argument("--section", action="append", help="include only selected sections and top-level writes")
    export.add_argument("--all", action="store_true", help="include code writes even when --elf is supplied")
    fetch = commands.add_parser("fetch", help="download a matching PNACH from the configured HTTP repository")
    fetch.add_argument("program", type=Path, metavar="disc-or-elf")
    fetch.add_argument("--out", type=Path, help="output directory (default: pnach_patches in the current directory)")
    fetch.add_argument("--json", action="store_true")
    args = parser.parse_args(argv)
    try:
        if args.command == "crc":
            print(f"{elf_crc(read_program(args.program)[2]):08X}")
        elif args.command == "sections":
            report = scan_sections(args.pnach, args.program)
            if args.json:
                print(json.dumps(report))
            else:
                _show_sections(report)
        elif args.command == "apply":
            _apply_command(args)
        elif args.command == "export-cheats":
            _, notes = export_cheats_ini(args.files, out=args.out, elf=args.elf, sections=args.section, all_writes=args.all)
            for note in notes:
                print("warning:", note, file=sys.stderr)
            print(args.out)
        elif args.command == "fetch":
            report = fetch_patch(args.program, args.out)
            print(json.dumps(report) if args.json else report["file"])
    except (Missing, OSError, ValueError) as exc:
        missing = isinstance(exc, Missing)
        kind = "Missing" if missing else "Problem"
        print(f"{kind}: {exc}", file=sys.stderr)
        if getattr(args, "json", False):
            print(json.dumps(dict(status="none" if missing else "error", kind=kind, message=str(exc))))
        return 1 if missing else 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
