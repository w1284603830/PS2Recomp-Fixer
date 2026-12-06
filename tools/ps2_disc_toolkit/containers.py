# Adapted from exoteric33/ps2-native-recomp f6d3068 (MIT). See THIRD_PARTY.md.
# CHD v5 format layout and LZMA dictionary alignment in ChdDevice follow MAME
# (src/lib/util/chd.h, src/lib/util/chd.cpp) and libchdr, distributed under the
# BSD 3-Clause License:
#
# Copyright (c) Aaron Giles, MAMEdev, and contributors. All rights reserved.
#
# Redistribution and use in source and binary forms, with or without
# modification, are permitted provided that the following conditions are met:
#
# * Redistributions of source code must retain the above copyright notices,
#   this list of conditions and the following disclaimer.
#
# * Redistributions in binary form must reproduce the above copyright
#   notices, this list of conditions and the following disclaimer in the
#   documentation and/or other materials provided with the distribution.
#
# * Neither the name of the copyright holder nor the names of any
#   contributors may be used to endorse or promote products derived from this
#   software without specific prior written permission.
#
# THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
# AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
# IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
# ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE
# LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
# CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
# SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
# INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
# CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
# ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
# POSSIBILITY OF SUCH DAMAGE.
#
# Format provenance for the other container drivers in this file:
# - Iso2048Device (.iso): public ECMA-119 (ISO 9660) 2048-byte sector layout.
# - Bin2352Device (.bin/.cue): public ECMA-130 (Yellow Book Mode 1) and Sony/Philips
#   CD-ROM XA (Mode 2 Form 1/2) 2352-byte sector layout and standard .cue sheet syntax.
# - CsoDevice (.cso): public CISO v1/v2 header and block-index specification
#   (Booster 2006; Unknown Brackets maxcso, ISC License).

"""2048-byte logical sector access to cooked, raw CD, CISO and CHD v5 disc images."""

from collections import OrderedDict
from pathlib import Path
import os
import re
import struct
import zlib

from . import _chd

SECTOR_SIZE = 2048
RAW_CD_SECTOR_SIZE = 2352
CD_SYNC_PATTERN = _chd.CD_SYNC


class SectorDevice:
    """Reads up to count sectors, clamping a request at the end of the data track."""

    raw_sector_size = SECTOR_SIZE

    def __init__(self, path, total_sectors):
        self.path = Path(path)
        self.total_sectors = total_sectors

    @property
    def logical_size(self):
        return self.total_sectors * SECTOR_SIZE

    def _count(self, sector, count):
        if sector < 0 or count < 0:
            raise ValueError("negative disc sector or sector count")
        return max(0, min(count, self.total_sectors - sector))

    def read_sectors(self, sector, count):
        raise NotImplementedError

    def read_extent(self, sector, size):
        if size < 0 or sector < 0 or size > self.logical_size - sector * SECTOR_SIZE:
            raise ValueError(f"{self.path}: file extent past the end of the image")
        data = self.read_sectors(sector, (size + SECTOR_SIZE - 1) // SECTOR_SIZE)
        if len(data) < size:
            raise ValueError(f"{self.path}: truncated file extent at sector {sector}")
        return data[:size]

    def close(self):
        self._fp.close()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()


class Iso2048Device(SectorDevice):
    """A cooked image, optionally a single track from a BIN/CUE."""

    format_name = 'ISO-2048'

    def __init__(self, path, first=0, end=None):
        total = os.path.getsize(path) // self.raw_sector_size
        end = total if end is None else end
        if not 0 <= first <= end <= total:
            raise ValueError(f'{path}: CUE track indexes outside the BIN')
        super().__init__(path, end - first)
        self.first = first
        self._fp = open(path, 'rb')

    def read_sectors(self, sector, count):
        count = self._count(sector, count)
        if not count:
            return b''
        self._fp.seek((self.first + sector) * self.raw_sector_size)
        data = self._fp.read(count * self.raw_sector_size)
        if len(data) != count * self.raw_sector_size:
            raise ValueError(f'{self.path}: truncated sector {sector}')
        return data


class Bin2352Device(Iso2048Device):
    """A Mode 1 or Mode 2 XA data track, with physical headers removed."""

    format_name = 'BIN-2352'
    raw_sector_size = RAW_CD_SECTOR_SIZE

    def __init__(self, path, first=0, end=None, mode=None):
        super().__init__(path, first, end)
        try:
            # Some BIN writers leave the system area's sector headers blank. Sector 16
            # still identifies the user-data offset of this data track.
            self._fp.seek((first + 16) * RAW_CD_SECTOR_SIZE)
            header = self._fp.read(30)
            self.mode = mode or (1 if header[16:22] == b'\x01CD001' else 2)
            if end is None and self.total_sectors > 17 and self._is_data(16) and not self._is_data(self.total_sectors - 1):
                # A direct BIN has no cue boundary. Locate trailing audio without reading the whole CD.
                lo, hi = 17, self.total_sectors
                while lo < hi:
                    mid = (lo + hi) // 2
                    if self._is_data(mid):
                        lo = mid + 1
                    else:
                        hi = mid
                self.total_sectors = lo
        except BaseException:
            self.close()
            raise

    def _is_data(self, sector):
        self._fp.seek((self.first + sector) * RAW_CD_SECTOR_SIZE)
        header = self._fp.read(16)
        return header[:12] == CD_SYNC_PATTERN and header[15:16] in (b'\x01', b'\x02')

    def read_sectors(self, sector, count):
        raw = super().read_sectors(sector, count)
        out = bytearray()
        for pos in range(0, len(raw), RAW_CD_SECTOR_SIZE):
            mode = raw[pos + 15] if raw[pos:pos + 12] == CD_SYNC_PATTERN else self.mode
            start = pos + (16 if mode == 1 else 24)
            out.extend(raw[start:start + SECTOR_SIZE])
        return bytes(out)


def _lz4_block(raw, size, wanted, alignment):
    """Decode one headerless LZ4 block, stopping before CISO index-shift padding."""
    pos = 0
    out = bytearray()

    def length(value):
        nonlocal pos
        if value == 15:
            while pos < len(raw):
                extra = raw[pos]
                pos += 1
                value += extra
                if extra < 255:
                    return value
            raise ValueError('truncated LZ4 length')
        return value

    while pos < len(raw):
        token = raw[pos]
        pos += 1
        literals = length(token >> 4)
        if literals > len(raw) - pos or literals > size - len(out):
            break
        out.extend(raw[pos:pos + literals])
        pos += literals
        if len(out) == size or (len(out) == wanted and len(raw) - pos < alignment):
            return bytes(out)
        if pos + 2 > len(raw):
            break
        offset = int.from_bytes(raw[pos:pos + 2], 'little')
        pos += 2
        match = 4 + length(token & 15)
        if not 0 < offset <= len(out) or match > size - len(out):
            break
        pattern = out[-offset:][:match]
        out.extend((pattern * ((match + len(pattern) - 1) // len(pattern)))[:match])
    raise ValueError('invalid CISO LZ4 block')


class CsoDevice(SectorDevice):
    """CISO v1 and v2 (stored, raw deflate, and v2 LZ4 blocks)."""

    def __init__(self, path):
        self._fp = open(path, 'rb')
        try:
            self._read_index(path)
        except BaseException:
            self.close()
            raise

    def _read_index(self, path):
        header = self._fp.read(24)
        if len(header) != 24:
            raise ValueError(f'{path}: truncated CISO header')
        magic, header_len, size, block, version, shift, reserved = struct.unpack('<4sIQIBBH', header)
        if magic != b'CISO' or version not in (0, 1, 2) or (version == 2 and (header_len != 24 or reserved)):
            raise ValueError(f'{path}: unsupported CISO header/version {version}')
        if block == 0 or block % SECTOR_SIZE or size % SECTOR_SIZE or shift > 31:
            raise ValueError(f'{path}: invalid CISO sector geometry')
        super().__init__(path, size // SECTOR_SIZE)
        self.block_size = block
        self.version = version
        self.format_name = 'CSO-v2' if version == 2 else 'CSO-ZLIB'
        self.shift = shift
        self._cache = OrderedDict()
        count = (size + block - 1) // block + 1
        file_size = os.fstat(self._fp.fileno()).st_size
        if count * 4 > file_size - 24:
            raise ValueError(f'{path}: truncated CISO index')
        self.index = struct.unpack(f'<{count}I', self._fp.read(count * 4))
        if (self._offset(0) < 24 + count * 4 or self._offset(-1) > file_size
                or (version == 2 and self.index[-1] >> 31)
                or any(self._offset(i) >= self._offset(i + 1) for i in range(count - 1))):
            raise ValueError(f'{path}: invalid CISO block offsets')

    def _offset(self, i):
        return (self.index[i] & 0x7fffffff) << self.shift

    def _block(self, i):
        if i in self._cache:
            self._cache.move_to_end(i)
            return self._cache[i]
        offset = self._offset(i)
        length = self._offset(i + 1) - offset
        wanted = min(self.block_size, self.logical_size - i * self.block_size)
        self._fp.seek(offset)
        flagged = bool(self.index[i] >> 31)
        stored = length >= self.block_size if self.version == 2 else flagged
        if stored:
            data = self._fp.read(min(wanted, length))
        else:
            raw = self._fp.read(length)
            if self.version == 2 and flagged:
                data = _lz4_block(raw, self.block_size, wanted, 1 << self.shift)
            else:
                try:
                    decoder = zlib.decompressobj(-15)
                    data = decoder.decompress(raw, self.block_size + 1)
                except zlib.error:
                    # Also accept the zlib wrapper used by some CISO writers.
                    decoder = zlib.decompressobj()
                    try:
                        data = decoder.decompress(raw, self.block_size + 1)
                    except zlib.error as error:
                        raise ValueError(f'{self.path}: invalid CISO deflate block {i}: {error}') from error
                if not decoder.eof or len(data) > self.block_size:
                    raise ValueError(f'{self.path}: invalid CISO block length at {i}')
        if len(data) < wanted:
            raise ValueError(f'{self.path}: truncated CISO block {i}')
        self._cache[i] = data[:wanted]
        if len(self._cache) > 64:
            self._cache.popitem(last=False)
        return self._cache[i]

    def read_sectors(self, sector, count):
        remaining = self._count(sector, count) * SECTOR_SIZE
        pos = sector * SECTOR_SIZE
        out = bytearray()
        while remaining:
            block, start = divmod(pos, self.block_size)
            n = min(remaining, self.block_size - start)
            out.extend(self._block(block)[start:start + n])
            pos += n
            remaining -= n
        return bytes(out)


class ChdDevice(SectorDevice):
    """Random access to a CHD v5 DVD or the first CD data track."""

    def __init__(self, path):
        self.image = _chd.ChdImage(path)
        super().__init__(path, self.image.total_sectors)
        chd = self.image.chd
        self.raw_sector_size = chd.unit_bytes
        codecs = '+'.join(c.decode('ascii') for c in chd.codecs if c != bytes(4))
        self.format_name = f'CHD-v5({codecs or "RAW"})'

    def read_sectors(self, sector, count):
        return self.image.read_sectors(sector, self._count(sector, count))

    def close(self):
        self.image.close()


def _cue_track(path):
    """Return the first data track and its INDEX 01 range within its FILE."""
    tracks = []
    current_file = None
    file_type = None
    with open(path, encoding='utf-8-sig') as fp:
        for line in fp:
            line = line.strip()
            file = re.fullmatch(r'FILE\s+(?:"([^"]+)"|(.+?))\s+(\S+)', line, re.I)
            if file:
                current_file = Path(path).parent / (file[1] or file[2])
                file_type = file[3].upper()
                continue
            track = re.fullmatch(r'TRACK\s+\d+\s+(\S+)', line, re.I)
            if track:
                tracks.append((current_file, file_type, track[1].upper(), {}))
                continue
            index = re.fullmatch(r'INDEX\s+(00|01)\s+(\d+):(\d+):(\d+)', line, re.I)
            if index and tracks:
                minutes, seconds, frames = map(int, index.groups()[1:])
                if seconds >= 60 or frames >= 75:
                    raise ValueError(f'{path}: invalid CUE time {line}')
                tracks[-1][3][index[1]] = (minutes * 60 + seconds) * 75 + frames
    for i, (filename, kind, mode, indexes) in enumerate(tracks):
        if mode == 'AUDIO':
            continue
        if kind != 'BINARY' or mode not in ('MODE1/2352', 'MODE2/2352', 'MODE1/2048', 'MODE2/2048'):
            raise ValueError(f'{path}: unsupported CUE data track {kind} {mode}')
        if not filename or not filename.is_file():
            raise FileNotFoundError(f'{path}: referenced BIN not found: {filename}')
        if '01' not in indexes:
            raise ValueError(f'{path}: CUE data track has no INDEX 01')
        end = None
        if i + 1 < len(tracks) and tracks[i + 1][0] == filename:
            following = tracks[i + 1][3]
            end = following.get('00', following.get('01'))
            if end is None:
                raise ValueError(f'{path}: missing index for the following CUE track')
        return filename, mode, indexes['01'], end
    if current_file and not current_file.is_file():
        raise FileNotFoundError(f'{path}: referenced BIN not found: {current_file}')
    raise ValueError(f'{path}: no data track in the CUE sheet')


def parse_cue_sheet(cue_path):
    path, mode, _, _ = _cue_track(cue_path)
    return str(path), int(mode.split('/')[1])


def open_disc_device(path):
    path = Path(path)
    suffix = path.suffix.lower()
    if suffix == '.cue':
        filename, mode, first, end = _cue_track(path)
        if mode.endswith('/2048'):
            return Iso2048Device(filename, first, end)
        return Bin2352Device(filename, first, end, int(mode[4]))

    with path.open('rb') as probe:
        head = probe.read(16)
        if head.startswith(b'MComprHD') or suffix == '.chd':
            return ChdDevice(path)
        if head.startswith(b'CISO') or suffix == '.cso':
            return CsoDevice(path)
        probe.seek(16 * SECTOR_SIZE)
        if probe.read(6) == b'\x01CD001':
            return Iso2048Device(path)
        probe.seek(16 * RAW_CD_SECTOR_SIZE)
        raw = probe.read(30)
        if raw[16:22] == b'\x01CD001' or raw[24:30] == b'\x01CD001':
            return Bin2352Device(path)
    raise ValueError(f'{path}: no ISO9660 primary volume descriptor at sector 16 (2048 or 2352 bytes)')


open_container = open_disc_device
