// Adapted from exoteric33/ps2-native-recomp f6d3068 (MIT).
// CHD v5 layout follows MAME/libchdr (BSD-3-Clause).
// MIT License
//
// Copyright (c) 2026 Samir Nuri
// Copyright (c) 2026 exoteric33
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.
// BSD 3-Clause License
//
// Copyright (c) Aaron Giles, MAMEdev, and contributors. All rights reserved.
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are met:
//
// * Redistributions of source code must retain the above copyright notices,
//   this list of conditions and the following disclaimer.
//
// * Redistributions in binary form must reproduce the above copyright
//   notices, this list of conditions and the following disclaimer in the
//   documentation and/or other materials provided with the distribution.
//
// * Neither the name of the copyright holder nor the names of any
//   contributors may be used to endorse or promote products derived from this
//   software without specific prior written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
// AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
// IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
// ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE
// LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
// CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
// SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
// INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
// CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
// ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
// POSSIBILITY OF SUCH DAMAGE.
#include "chd_reader.h"
#include "chd_codecs.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <cstring>
#include <map>
#include <set>

namespace ps2x::iop::chd_detail {
using disc_detail::DiscFile;
namespace {
constexpr size_t SECTOR = 2048, CD_RAW = 2352, CD_SUBCODE = 96, CD_FRAME = CD_RAW + CD_SUBCODE, CD_PAD = 4;
enum : uint8_t { T_NONE = 4, T_SELF = 5, T_PARENT = 6 };

struct Track {
    uint64_t number, frames, pregap, start;
    std::string kind, pgtype;
    bool is_data() const { return kind != "AUDIO"; }
};

uint64_t be(const uint8_t *p, int n) {
    uint64_t v = 0;
    for (int i = 0; i < n; ++i) v = (v << 8) | p[i];
    return v;
}

bool all_zero(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (p[i]) return false;
    return true;
}

// CHD uses CRC-16/CCITT (initial value 0xffff) for its expanded map and compressed hunks.
uint16_t crc16(const uint8_t *data, size_t len, uint16_t crc = 0xffff) {
    static constexpr auto table = [] {
        std::array<uint16_t, 256> values{};
        for (unsigned i = 0; i < values.size(); ++i) {
            unsigned v = i << 8;
            for (int bit = 0; bit < 8; ++bit) v = (v << 1) ^ ((v & 0x8000) ? 0x1021u : 0u);
            values[i] = static_cast<uint16_t>(v);
        }
        return values;
    }();
    for (size_t i = 0; i < len; ++i)
        crc = static_cast<uint16_t>((crc << 8) ^ table[(crc >> 8) ^ data[i]]);
    return crc;
}

// Recreate the Yellow Book P and Q parity omitted by the CD codecs before checking the hunk CRC.
void restore_cd_ecc(uint8_t *sector) {
    static constexpr auto gf = [] {
        std::array<std::array<uint8_t, 256>, 2> tables{};
        for (unsigned i = 0; i < 256; ++i) {
            const auto doubled = static_cast<uint8_t>((i << 1) ^ ((i & 0x80) ? 0x11d : 0));
            tables[0][i] = doubled;
            tables[1][i ^ doubled] = static_cast<uint8_t>(i);
        }
        return tables;
    }();
    auto parity = [&](int offset, int rows, int cols, int stride, int step) {
        for (int row = 0; row < rows; ++row) {
            int index = (row / 2) * stride + (row % 2);
            uint8_t a = 0, b = 0;
            for (int col = 0; col < cols; ++col) {
                const uint8_t v = (sector[15] == 2 && index < 4) ? 0 : sector[12 + index];
                a = gf[0][a ^ v];
                b ^= v;
                index += step;
                if (index >= rows * cols) index -= rows * cols;
            }
            a = gf[1][gf[0][a] ^ b];
            sector[offset + row] = a;
            sector[offset + rows + row] = a ^ b;
        }
    };
    parity(2076, 86, 24, 2, 86);
    parity(2248, 52, 43, 86, 88);
}

bool known_codec(const uint8_t *c) {
    static constexpr const char *names[] = {"zlib", "lzma", "huff", "flac", "zstd", "cdzl", "cdlz", "cdfl", "cdzs"};
    for (const char *n : names)
        if (std::memcmp(c, n, 4) == 0) return true;
    return false;
}
size_t codec_decode(const uint8_t *tag, const uint8_t *in, size_t n, uint8_t *out, size_t size) {
    if (!std::memcmp(tag, "zlib", 4)) return inflate_raw(in, n, out, size);
    if (!std::memcmp(tag, "lzma", 4)) return lzma_raw(in, n, out, size);
    if (!std::memcmp(tag, "zstd", 4)) return zstd_decode(in, n, out, size);
    if (!std::memcmp(tag, "huff", 4)) {
        BitsMsb bits(in, n);
        HuffTree hf(256, 16);
        hf.import_huffman(bits);
        hf.decode_bytes(in, n, bits.pos, out, size);
        return size;
    }
    if (!std::memcmp(tag, "flac", 4)) {
        if (n == 0 || (in[0] != 'L' && in[0] != 'B')) throw ChdError("bad FLAC hunk");
        return flac_decode(in + 1, n - 1, size / 4, in[0] == 'B', out, size);
    }
    throw ChdError("codec not supported");
}
} // namespace

ChdReader::ChdReader(DiscFile &file) : file_(file) {
    file_bytes = file.size();
    uint8_t head[124];
    const size_t got = file.read_at(0, head, 124);
    if (got < 16 || std::memcmp(head, "MComprHD", 8) != 0) throw ChdError("this is not a CHD file");
    const uint64_t length = be(head + 8, 4), version = be(head + 12, 4);
    if (version != 5)
        throw ChdError("this CHD file is version " + std::to_string(version) + "; only version 5 is supported (convert it with chdman, or use an .iso)");
    if (length != 124 || got < 124) throw ChdError("the CHD header is damaged");
    for (int i = 0; i < 4; ++i) std::memcpy(codecs[i], head + 16 + 4 * i, 4);
    logical = be(head + 32, 8);
    map_offset = be(head + 40, 8);
    meta_offset = be(head + 48, 8);
    hunk_bytes = (uint32_t)be(head + 56, 4);
    unit_bytes = (uint32_t)be(head + 60, 4);
    std::memcpy(raw_sha1, head + 64, 20);
    if (!all_zero(head + 104, 20)) throw ChdError("this CHD file needs a parent CHD file (not supported)");
    if (!logical || !hunk_bytes || hunk_bytes > (128u << 20) || !unit_bytes || hunk_bytes % unit_bytes) throw ChdError("the CHD header is damaged");
    hunks = 1 + (logical - 1) / hunk_bytes;
    if (hunks > (16u << 20) || map_offset < 124 || map_offset > file_bytes) throw ChdError("the CHD hunk map is damaged");
    compressed = !all_zero(codecs[0], 4);
    for (int i = 0; i < 4; ++i) {
        if (!all_zero(codecs[i], 4) && !known_codec(codecs[i])) {
            std::string name(reinterpret_cast<const char *>(codecs[i]), 4);
            for (char &ch : name)
                if (ch < 32 || ch > 126) ch = '?';
            throw ChdError("this CHD file uses the codec \"" + name + "\", which is not supported");
        }
    }
    read_tracks(file);

    if (cd) {
        if (unit_bytes != CD_FRAME) throw ChdError("the CD layout of this CHD file is not supported");
        frames_per_hunk = hunk_bytes / CD_FRAME;
        if (!sectors_) throw ChdError("the CHD contains no data track");
    } else {
        if (logical % SECTOR) throw ChdError("invalid CHD DVD sector geometry");
        sectors_ = logical / SECTOR;
    }
    read_map(file);
}

void ChdReader::read_tracks(DiscFile &file) {
    uint64_t off = meta_offset, start = 0;
    std::set<uint64_t> visited;
    while (off) {
        if (!visited.insert(off).second) throw ChdError("the CHD metadata contains a cycle");
        uint8_t h[16];
        if (file.read_at(off, h, 16) < 16) throw ChdError("the CHD metadata is cut off");
        const uint64_t len = be(h + 5, 3), nxt = be(h + 8, 8);
        if (len > file_bytes - off - sizeof h) throw ChdError("the CHD metadata is cut off");
        if (std::memcmp(h, "CHT2", 4) == 0 || std::memcmp(h, "CHTR", 4) == 0) {
            std::string text(static_cast<size_t>(len), '\0');
            file.read(off + sizeof h, text.data(), text.size());
            while (!text.empty() && (text.back() == '\0' || text.back() == '.' || text.back() == ' ' || text.back() == '\n')) text.pop_back();
            std::map<std::string, std::string> fields;
            size_t i = 0;
            while (i < text.size()) {
                while (i < text.size() && std::isspace((unsigned char)text[i])) ++i;
                size_t j = i;
                while (j < text.size() && !std::isspace((unsigned char)text[j])) ++j;
                const std::string word = text.substr(i, j - i);
                const size_t colon = word.find(':');
                if (colon != std::string::npos) fields[word.substr(0, colon)] = word.substr(colon + 1);
                i = j;
            }
            auto num = [&](const char *key, bool optional) -> uint64_t {
                auto it = fields.find(key);
                if (it == fields.end() || it->second.empty()) {
                    if (optional) return 0;
                    throw ChdError("the track list of this CHD file is damaged");
                }
                uint64_t v = 0;
                const auto &value = it->second;
                const auto parsed = std::from_chars(value.data(), value.data() + value.size(), v);
                if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size()) throw ChdError("the track list of this CHD file is damaged");
                return v;
            };
            Track t;
            t.frames = num("FRAMES", false);
            t.number = num("TRACK", false);
            if (!fields.count("TYPE")) throw ChdError("the track list of this CHD file is damaged");
            t.kind = fields["TYPE"];
            t.pregap = num("PREGAP", true);
            t.pgtype = fields.count("PGTYPE") ? fields["PGTYPE"] : "";
            t.start = start;
            if (!t.frames || start > logical / CD_FRAME || t.frames > logical / CD_FRAME - start)
                throw ChdError("the track list of this CHD file is damaged");
            cd = true;
            if (!sectors_ && t.is_data()) {
                const uint64_t skip = t.pgtype.starts_with("V") ? t.pregap : 0;
                if (skip >= t.frames) throw ChdError("invalid CHD data track pregap");
                firstFrame_ = t.start + skip;
                sectors_ = t.frames - skip;
                trackType_ = t.kind;
            }
            start += (t.frames + CD_PAD - 1) / CD_PAD * CD_PAD;
        } else if (std::memcmp(h, "CHCD", 4) == 0 || std::memcmp(h, "CHGT", 4) == 0 || std::memcmp(h, "CHGD", 4) == 0) {
            throw ChdError("this CHD file has a track list of an old or GD-ROM kind that is not supported");
        }
        off = nxt;
    }
}

void ChdReader::read_map(DiscFile &file) {
    const size_t n = (size_t)hunks;
    uint8_t mh[16]{};
    if (compressed) {
        if (file.read_at(map_offset, mh, sizeof mh) != sizeof mh) throw ChdError("the hunk map is cut off");
        const uint64_t bytes = be(mh, 4);
        // Each run-length code describes at most 274 hunks; even a one-bit code consumes map space.
        if (!bytes || bytes > file_bytes - map_offset - sizeof mh || hunks > bytes * 8 * 274 ||
            mh[12] > 24 || mh[13] > 32 || mh[14] > 48) throw ChdError("the CHD hunk map is damaged");
    } else if (hunks > (file_bytes - map_offset) / 4) {
        throw ChdError("the hunk map is cut off");
    }
    types.resize(n);
    lengths.resize(n);
    offsets.resize(n);
    if (!compressed) {
        std::vector<uint8_t> raw(4 * n);
        if (n && file.read_at(map_offset, raw.data(), raw.size()) < raw.size()) throw ChdError("the hunk map is cut off");
        for (size_t i = 0; i < n; ++i) {
            types[i] = T_NONE;
            lengths[i] = hunk_bytes;
            offsets[i] = be(raw.data() + 4 * i, 4) * hunk_bytes;
            if (offsets[i] && (offsets[i] > file_bytes || hunk_bytes > file_bytes - offsets[i]))
                throw ChdError("an uncompressed CHD hunk is cut off");
        }
        return;
    }
    const uint64_t mapbytes = be(mh, 4), first = be(mh + 4, 6);
    const int length_bits = mh[12], self_bits = mh[13];
    std::vector<uint8_t> blob(mapbytes);
    if (mapbytes && file.read_at(map_offset + 16, blob.data(), mapbytes) < mapbytes) throw ChdError("the hunk map is cut off");
    BitsMsb bits(blob.data(), blob.size());
    HuffTree tree(16, 8);
    tree.import_rle(bits);
    uint8_t lastcomp = 0;
    size_t rep = 0;
    for (size_t h = 0; h < n; ++h) {
        if (rep) {
            types[h] = lastcomp;
            --rep;
            continue;
        }
        const int v = tree.decode(bits);
        if (v == 7) {
            types[h] = lastcomp;
            rep = 2 + (size_t)tree.decode(bits);
        } else if (v == 8) {
            types[h] = lastcomp;
            rep = 2 + 16 + ((size_t)tree.decode(bits) << 4);
            rep += (size_t)tree.decode(bits);
        } else {
            types[h] = lastcomp = (uint8_t)v;
        }
    }
    uint64_t cur = first, last_self = 0;
    checksums.resize(n);
    uint16_t map_crc = 0xffff;
    for (size_t h = 0; h < n; ++h) {
        const uint8_t t = types[h];
        if (t <= 3) {
            const uint32_t ln = bits.read(length_bits);
            lengths[h] = ln;
            offsets[h] = cur;
            cur += ln;
            checksums[h] = static_cast<uint16_t>(bits.read(16));
        } else if (t == T_NONE) {
            lengths[h] = hunk_bytes;
            offsets[h] = cur;
            cur += hunk_bytes;
            checksums[h] = static_cast<uint16_t>(bits.read(16));
        } else if (t == T_SELF) {
            last_self = bits.read(self_bits);
            offsets[h] = last_self;
        } else if (t == T_PARENT) {
            throw ChdError("this CHD file needs a parent CHD file (not supported)");
        } else if (t == 9 || t == 10) {
            if (t == 10) ++last_self;
            types[h] = T_SELF;
            offsets[h] = last_self;
        } else {
            throw ChdError("this CHD file needs a parent CHD file (not supported)");
        }
        uint8_t entry[12]{types[h]};
        for (int i = 0; i < 3; ++i) entry[3 - i] = static_cast<uint8_t>(lengths[h] >> (8 * i));
        for (int i = 0; i < 6; ++i) entry[9 - i] = static_cast<uint8_t>(offsets[h] >> (8 * i));
        entry[10] = static_cast<uint8_t>(checksums[h] >> 8);
        entry[11] = static_cast<uint8_t>(checksums[h]);
        map_crc = crc16(entry, sizeof entry, map_crc);
    }
    const auto expected_crc = static_cast<uint16_t>(be(mh + 10, 2));
    if (bits.overflow() || rep || cur > file_bytes) throw ChdError("the hunk map is damaged");
    if (map_crc != expected_crc) {
        // chdman can zero the final partial byte of a one-hunk DVD map. Only
        // recover missing low checksum bits. The complete map CRC selects them,
        // and decoding independently verifies the hunk CRC and the DVD SHA-1.
        const unsigned tail_bits = static_cast<unsigned>(bits.pos % 8);
        if (n == 1 && !cd && types[0] <= T_NONE && !all_zero(raw_sha1, 20) && tail_bits &&
            blob.size() == (bits.pos + 7) / 8 && blob.back() == 0) {
            // Changing the last map byte by XOR with x changes its CRC by CRC(x, initial=0).
            for (unsigned tail = 1; tail < (1u << tail_bits); ++tail) {
                const auto delta = static_cast<uint8_t>(tail);
                if ((map_crc ^ crc16(&delta, 1, 0)) == expected_crc) {
                    checksums[0] ^= delta;
                    return;
                }
            }
        }
        throw ChdError("the hunk map is damaged");
    }
}

void ChdReader::cd_decode(const uint8_t *tag, const uint8_t *raw, size_t n, uint8_t *out) const {
    const size_t frames = frames_per_hunk, size = frames * CD_RAW;
    std::vector<uint8_t> scratch(hunk_bytes);
    const bool flac = std::memcmp(tag, "cdfl", 4) == 0;
    const bool zstd = std::memcmp(tag, "cdzs", 4) == 0;
    size_t subcode_start = 0;
    if (flac) {
        flac_decode(raw, n, size / 4, true, scratch.data(), size, &subcode_start);
    } else {
        const size_t flags = (frames + 7) / 8, len_bytes = hunk_bytes < 65536 ? 2 : 3;
        if (n < flags + len_bytes) throw ChdError("a CD hunk is cut off");
        const size_t base_len = static_cast<size_t>(be(raw + flags, static_cast<int>(len_bytes)));
        if (base_len > n - flags - len_bytes) throw ChdError("a CD hunk is cut off");
        const char *name = zstd ? "zstd" : std::memcmp(tag, "cdlz", 4) == 0 ? "lzma" : "zlib";
        const uint8_t *base = raw + flags + len_bytes;
        if (codec_decode(reinterpret_cast<const uint8_t *>(name), base, base_len, scratch.data(), size) != size)
            throw ChdError("a CD hunk came out with the wrong size");
        subcode_start = flags + len_bytes + base_len;
    }
    const auto *sub_tag = reinterpret_cast<const uint8_t *>(zstd ? "zstd" : "zlib");
    if (codec_decode(sub_tag, raw + subcode_start, n - subcode_start, scratch.data() + size, frames * CD_SUBCODE)
        != frames * CD_SUBCODE) throw ChdError("invalid CD subchannel size");
    static constexpr uint8_t sync[12] = {0, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 0};
    for (size_t f = 0; f < frames; ++f) {
        uint8_t *sector = out + f * CD_FRAME;
        std::memcpy(sector, scratch.data() + f * CD_RAW, CD_RAW);
        std::memcpy(sector + CD_RAW, scratch.data() + size + f * CD_SUBCODE, CD_SUBCODE);
        if (!flac && (raw[f / 8] & (1u << (f % 8)))) {
            std::memcpy(sector, sync, sizeof sync);
            restore_cd_ecc(sector);
        }
    }
}

uint32_t ChdReader::resolveHunk(uint32_t hunk) const {
    // Iteration bounds both reference cycles and stack usage.
    for (unsigned hops = 0; hops <= 64; ++hops) {
        if (hunk >= hunks) throw ChdError("invalid shared hunk reference");
        if (types[hunk] != T_SELF) return hunk;
        if (offsets[hunk] >= hunks) throw ChdError("invalid shared hunk reference");
        hunk = static_cast<uint32_t>(offsets[hunk]);
    }
    throw ChdError("cyclic or excessive shared hunk references");
}

void ChdReader::decodeHunk(uint32_t hunk, uint8_t *out) const {
    const uint8_t type = types[hunk];
    if (type == T_NONE) {
        if (!compressed && offsets[hunk] == 0)
            std::memset(out, 0, hunk_bytes);
        else
            file_.read(offsets[hunk], out, hunk_bytes);
    } else {
        if (type >= 4) throw ChdError("invalid CHD compression type");
        const uint8_t *tag = codecs[type];
        std::vector<uint8_t> input(lengths[hunk]);
        file_.read(offsets[hunk], input.data(), input.size());
        if (!std::memcmp(tag, "cd", 2)) {
            if (!cd) throw ChdError("CD codec used for a DVD");
            cd_decode(tag, input.data(), input.size(), out);
        } else if (codec_decode(tag, input.data(), input.size(), out, hunk_bytes) != hunk_bytes) {
            throw ChdError("a hunk came out with the wrong size");
        }
    }
    if (compressed && crc16(out, hunk_bytes) != checksums[hunk]) throw ChdError("hunk checksum mismatch");
    // A single hunk contains the whole DVD. This also independently validates the map-tail repair.
    if (hunks == 1 && !cd && !all_zero(raw_sha1, sizeof raw_sha1)) {
        Sha1 sha;
        uint8_t digest[20];
        sha.update(out, static_cast<size_t>(logical));
        sha.finish(digest);
        if (std::memcmp(digest, raw_sha1, sizeof digest)) throw ChdError("DVD SHA-1 mismatch");
    }
}

const uint8_t *ChdReader::userData(const uint8_t *frame) const {
    if (trackType_ == "MODE1" || trackType_ == "MODE2_FORM1") return frame;
    if (trackType_ == "MODE2" || trackType_ == "MODE2_FORM_MIX") return frame + 8;
    return frame + (frame[15] == 1 ? 16 : 24);
}
} // namespace ps2x::iop::chd_detail
