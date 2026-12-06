// Adapted from exoteric33/ps2-native-recomp f6d3068 (MIT). See THIRD_PARTY.md.
// CHD v5 layout follows MAME/libchdr (BSD-3-Clause, docs/licenses/MAME-libchdr-BSD-3-Clause.txt).
// Write a DVD or the first CD data track as logical 2048-byte sectors.
#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <cerrno>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <set>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "codecs.hpp"

namespace fs = std::filesystem;

namespace {

constexpr size_t SECTOR = 2048, CD_RAW = 2352, CD_SUBCODE = 96, CD_FRAME = CD_RAW + CD_SUBCODE, CD_PAD = 4;
enum : uint8_t { T_NONE = 4, T_SELF = 5, T_PARENT = 6 };

FILE *open_file(const fs::path &p, const char *mode) {
#ifdef _WIN32
    return _wfopen(p.c_str(), std::wstring(mode, mode + std::strlen(mode)).c_str());
#else
    return std::fopen(p.c_str(), mode);
#endif
}

int seek64(FILE *f, uint64_t off) {
#ifdef _WIN32
    return _fseeki64(f, (long long)off, SEEK_SET);
#else
    return fseeko(f, (off_t)off, SEEK_SET);
#endif
}

struct File {
    FILE *f = nullptr;
    explicit File(const fs::path &p) {
        f = open_file(p, "rb");
        if (!f) throw ChdError("the file could not be opened");
    }
    ~File() {
        if (f) std::fclose(f);
    }
    File(const File &) = delete;
    File &operator=(const File &) = delete;
    size_t read_at(uint64_t off, void *dst, size_t n) {
        if (seek64(f, off) != 0) return 0;
        return std::fread(dst, 1, n, f);
    }
};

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

struct Chd {
    fs::path path;
    uint8_t codecs[4][4];
    uint64_t logical, map_offset, meta_offset, hunks, file_bytes;
    uint32_t hunk_bytes, unit_bytes;
    uint8_t raw_sha1[20];
    bool compressed;
    std::vector<Track> tracks;
    bool cd = false;
    size_t frames_per_hunk = 0;
    std::vector<uint8_t> types;
    std::vector<uint32_t> lengths;
    std::vector<uint16_t> checksums;
    std::vector<uint64_t> offsets;

    static bool known_codec(const uint8_t *c) {
        static const char *names[] = {"zlib", "lzma", "huff", "flac", "zstd", "cdzl", "cdlz", "cdfl", "cdzs"};
        for (const char *n : names)
            if (std::memcmp(c, n, 4) == 0) return true;
        return false;
    }
    bool codec_is(int t, const char *name) const { return std::memcmp(codecs[t], name, 4) == 0; }

    explicit Chd(const fs::path &p) : path(p) {
        File file(p);
        file_bytes = fs::file_size(p);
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
        if (hunks > UINT32_MAX || map_offset < 124 || map_offset > file_bytes) throw ChdError("the CHD hunk map is damaged");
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
        cd = !tracks.empty();
        if (cd) {
            if (unit_bytes != CD_FRAME) throw ChdError("the CD layout of this CHD file is not supported");
            frames_per_hunk = hunk_bytes / CD_FRAME;
        }
        read_map(file);
    }

    void read_tracks(File &file) {
        uint64_t off = meta_offset, start = 0;
        std::set<uint64_t> visited;
        while (off) {
            if (!visited.insert(off).second) throw ChdError("the CHD metadata contains a cycle");
            uint8_t h[16];
            if (file.read_at(off, h, 16) < 16) throw ChdError("the CHD metadata is cut off");
            const uint64_t len = be(h + 5, 3), nxt = be(h + 8, 8);
            std::vector<uint8_t> data(len);
            if (len && file.read_at(off + 16, data.data(), len) != len) throw ChdError("the CHD metadata is cut off");
            if (std::memcmp(h, "CHT2", 4) == 0 || std::memcmp(h, "CHTR", 4) == 0) {
                std::string text(data.begin(), data.end());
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
                tracks.push_back(t);
                start += (t.frames + CD_PAD - 1) / CD_PAD * CD_PAD;
            } else if (std::memcmp(h, "CHCD", 4) == 0 || std::memcmp(h, "CHGT", 4) == 0 || std::memcmp(h, "CHGD", 4) == 0) {
                throw ChdError("this CHD file has a track list of an old or GD-ROM kind that is not supported");
            }
            off = nxt;
        }
    }

    void read_map(File &file) {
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
            }
            return;
        }
        const uint64_t mapbytes = be(mh, 4), first = be(mh + 4, 6);
        const int length_bits = mh[12], self_bits = mh[13], parent_bits = mh[14];
        (void)parent_bits;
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

};

// What one worker thread owns: its own file handle and scratch memory.
class Hunker {
public:
    explicit Hunker(const Chd &c) : c_(c), file_(c.path) {}

    // Decodes hunks first..last-1 into dst (out_hunk_bytes each).
    void span(size_t first, size_t last, uint8_t *dst) {
        load_region(first, last);
        const size_t hs = c_.hunk_bytes;
        for (size_t h = first; h < last; ++h) {
            try {
                decode(h, dst + (h - first) * hs, dst, first, 0);
            } catch (const ChdError &e) {
                if (!std::strcmp(e.what(), "the CHD file is cut off")) throw;
                throw ChdError("hunk " + std::to_string(h) + " is damaged (" + e.what() + ")");
            }
        }
    }

private:
    const Chd &c_;
    File file_;
    std::vector<uint8_t> region_, comp_, tmp_;
    uint64_t reg_lo_ = 0, reg_hi_ = 0;

    void load_region(size_t first, size_t last) {
        uint64_t lo = UINT64_MAX, hi = 0;
        for (size_t h = first; h < last; ++h) {
            const uint8_t t = c_.types[h];
            if (t > T_NONE || (t == T_NONE && c_.offsets[h] == 0)) continue;
            lo = std::min(lo, c_.offsets[h]);
            hi = std::max(hi, c_.offsets[h] + c_.lengths[h]);
        }
        reg_lo_ = reg_hi_ = 0;
        if (lo == UINT64_MAX || hi - lo > (64u << 20)) return;
        region_.resize(hi - lo);
        const size_t got = file_.read_at(lo, region_.data(), region_.size());
        reg_lo_ = lo;
        reg_hi_ = lo + got;
    }

    const uint8_t *fetch(uint64_t off, size_t len, std::vector<uint8_t> &scratch) {
        if (off >= reg_lo_ && off + len <= reg_hi_) return region_.data() + (off - reg_lo_);
        scratch.resize(len);
        if (len && file_.read_at(off, scratch.data(), len) < len) throw ChdError("the CHD file is cut off");
        return scratch.data();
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

    void cd_decode(const uint8_t *tag, const uint8_t *raw, size_t n, uint8_t *out) {
        const size_t frames = c_.frames_per_hunk, size = frames * CD_RAW;
        tmp_.resize(c_.hunk_bytes);
        const bool flac = std::memcmp(tag, "cdfl", 4) == 0;
        const bool zstd = std::memcmp(tag, "cdzs", 4) == 0;
        size_t subcode_start = 0;
        if (flac) {
            flac_decode(raw, n, size / 4, true, tmp_.data(), size, &subcode_start);
        } else {
            const size_t flags = (frames + 7) / 8, len_bytes = c_.hunk_bytes < 65536 ? 2 : 3;
            if (n < flags + len_bytes) throw ChdError("a CD hunk is cut off");
            const size_t base_len = static_cast<size_t>(be(raw + flags, static_cast<int>(len_bytes)));
            if (base_len > n - flags - len_bytes) throw ChdError("a CD hunk is cut off");
            const char *name = zstd ? "zstd" : std::memcmp(tag, "cdlz", 4) == 0 ? "lzma" : "zlib";
            const uint8_t *base = raw + flags + len_bytes;
            if (codec_decode(reinterpret_cast<const uint8_t *>(name), base, base_len, tmp_.data(), size) != size)
                throw ChdError("a CD hunk came out with the wrong size");
            subcode_start = flags + len_bytes + base_len;
        }
        const auto *sub_tag = reinterpret_cast<const uint8_t *>(zstd ? "zstd" : "zlib");
        if (codec_decode(sub_tag, raw + subcode_start, n - subcode_start, tmp_.data() + size, frames * CD_SUBCODE)
            != frames * CD_SUBCODE) throw ChdError("invalid CD subchannel size");
        static constexpr uint8_t sync[12] = {0, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 0};
        for (size_t f = 0; f < frames; ++f) {
            uint8_t *sector = out + f * CD_FRAME;
            std::memcpy(sector, tmp_.data() + f * CD_RAW, CD_RAW);
            std::memcpy(sector + CD_RAW, tmp_.data() + size + f * CD_SUBCODE, CD_SUBCODE);
            if (!flac && (raw[f / 8] & (1u << (f % 8)))) {
                std::memcpy(sector, sync, sizeof sync);
                restore_cd_ecc(sector);
            }
        }
    }

    // out gets out_hunk_bytes of hunk h. span_base/span_first: the hunks of this span already decoded (a shared hunk usually is one).
    void decode(size_t h, uint8_t *out, const uint8_t *span_base, size_t span_first, int depth) {
        const size_t hs = c_.hunk_bytes;
        uint8_t t = c_.types[h];
        if (t == T_SELF) {
            size_t target = (size_t)c_.offsets[h];
            for (int hops = 0;; ++hops) {
                if (target >= c_.hunks || hops > 64) throw ChdError("a shared hunk points nowhere");
                if (c_.types[target] != T_SELF) break;
                target = (size_t)c_.offsets[target];
            }
            if (target >= span_first && target < h) std::memcpy(out, span_base + (target - span_first) * hs, hs);
            else if (depth > 2) throw ChdError("shared hunks nest too deep");
            else decode(target, out, span_base, span_first, depth + 1);
            return;
        }
        if (t == T_NONE) {
            if (c_.offsets[h] == 0) std::memset(out, 0, hs);
            else std::memcpy(out, fetch(c_.offsets[h], hs, comp_), hs);
        } else {
            if (t > 3) throw ChdError("unsupported hunk type");
            const uint8_t *tag = c_.codecs[t];
            const size_t len = c_.lengths[h];
            const uint8_t *raw = fetch(c_.offsets[h], len, comp_);
            if (std::memcmp(tag, "cd", 2) == 0) {
                if (!c_.cd) throw ChdError("CD codec used for a DVD");
                cd_decode(tag, raw, len, out);
            } else if (codec_decode(tag, raw, len, out, hs) != hs) {
                throw ChdError("a hunk came out with the wrong size");
            }
        }
        if (c_.compressed && crc16(out, hs) != c_.checksums[h]) throw ChdError("hunk checksum mismatch");
    }
};

// The 2048 bytes of a data sector, cut out of the stored form.
const uint8_t *user_data(const uint8_t *sector, const std::string &kind) {
    if (kind == "MODE1" || kind == "MODE2_FORM1") return sector;
    if (kind == "MODE2" || kind == "MODE2_FORM_MIX") return sector + 8;
    return sector[15] == 1 ? sector + 16 : sector + 24;
}

int job_count() {
    for (const char *name : {"PS2_CHD_JOBS", "PS2_JOBS"}) {
        if (const char *v = std::getenv(name)) {
            char *endp = nullptr;
            const long n = std::strtol(v, &endp, 10);
            if (endp != v && !*endp && n >= 1) return (int)std::min<long>(n, 64);
        }
    }
    const unsigned hw = std::thread::hardware_concurrency();
    return (int)std::max(1u, std::min(hw ? hw : 1u, 8u));
}

struct Progress {
    int last = -1;
    void report(uint64_t done, uint64_t total) {
        const int pct = total ? (int)(done * 100 / total) : 100;
        if (pct >= last + 5 || (pct == 100 && last != 100)) {
            last = pct;
            std::printf("Unpacking the .chd disc image: %d %%\n", pct);
            std::fflush(stdout);
        }
    }
};

uint64_t convert(const fs::path &in_path, const fs::path &out_path, int jobs) {
    Chd chd(in_path);
    fs::path part = out_path;
    part += ".part";
    // what is to be written, and which hunks it needs
    size_t first_h = 0, last_h = (size_t)chd.hunks;
    uint64_t total = chd.logical;
    const Track *tr = nullptr;
    uint64_t first_frame = 0, end_frame = 0;
    if (chd.cd) {
        for (const Track &t : chd.tracks)
            if (t.is_data()) {
                tr = &t;
                break;
            }
        if (!tr) throw ChdError("this CHD file holds an audio CD, no game disc");
        const uint64_t skipped = tr->pgtype.starts_with("V") ? tr->pregap : 0;
        if (skipped >= tr->frames) throw ChdError("invalid data track pregap");
        first_frame = tr->start + skipped;
        end_frame = tr->start + tr->frames;
        const size_t fph = chd.frames_per_hunk;
        first_h = (size_t)(first_frame / fph);
        last_h = (size_t)((end_frame - 1) / fph + 1);
        total = (end_frame - first_frame) * SECTOR;
        if (tr->frames == 0 || last_h > chd.hunks) throw ChdError("the track list of this CHD file is damaged");
    }
    const size_t hs = chd.hunk_bytes;
    const size_t per_span = std::max<size_t>(1, ((size_t)2 << 20) / hs);
    const size_t nspans = last_h > first_h ? (last_h - first_h + per_span - 1) / per_span : 0;
    jobs = (int)std::max<size_t>(1, std::min<size_t>((size_t)jobs, std::max<size_t>(nspans, 1)));

    struct PartialOutput {
        fs::path path;
        FILE *file;
        ~PartialOutput() {
            if (file) std::fclose(file);
            std::error_code ignored;
            if (!path.empty()) fs::remove(path, ignored);
        }
    };
    std::error_code same_file_error;
    if (fs::equivalent(in_path, out_path, same_file_error)) throw ChdError("input and output are the same file");
    FILE *out = open_file(part, "wbx");
    if (!out) throw ChdError("cannot create the temporary output (" + std::string(std::strerror(errno)) + ")");
    PartialOutput partial{std::move(part), out};

    std::mutex mu;
    std::condition_variable cv_done, cv_space;
    std::map<size_t, std::vector<uint8_t>> done;
    size_t next_claim = 0, next_write = 0;
    bool abort = false;
    std::string error;
    const size_t window = (size_t)jobs * 3 + 1;

    auto worker = [&]() {
        try {
            Hunker hunker(chd);
            std::vector<uint8_t> raw;
            for (;;) {
                size_t i;
                {
                    std::unique_lock<std::mutex> lk(mu);
                    cv_space.wait(lk, [&] { return abort || next_claim >= nspans || next_claim < next_write + window; });
                    if (abort || next_claim >= nspans) return;
                    i = next_claim++;
                }
                const size_t a = first_h + i * per_span, b = std::min(last_h, a + per_span);
                raw.resize((b - a) * hs);
                hunker.span(a, b, raw.data());
                std::vector<uint8_t> res;
                if (!chd.cd) {
                    const uint64_t end = std::min<uint64_t>((uint64_t)b * chd.hunk_bytes, chd.logical);
                    raw.resize((size_t)(end - (uint64_t)a * chd.hunk_bytes));
                    res.swap(raw);
                } else {
                    const size_t fph = chd.frames_per_hunk;
                    res.reserve((b - a) * fph * SECTOR);
                    for (size_t h = a; h < b; ++h)
                        for (size_t k = 0; k < fph; ++k) {
                            const uint64_t frame = (uint64_t)h * fph + k;
                            if (frame >= first_frame && frame < end_frame) {
                                const uint8_t *u = user_data(raw.data() + (h - a) * hs + k * CD_FRAME, tr->kind);
                                res.insert(res.end(), u, u + SECTOR);
                            }
                        }
                }
                std::lock_guard<std::mutex> lk(mu);
                done.emplace(i, std::move(res));
                cv_done.notify_all();
            }
        } catch (const std::exception &e) {
            std::lock_guard<std::mutex> lk(mu);
            if (!abort) error = e.what();
            abort = true;
            cv_done.notify_all();
            cv_space.notify_all();
        }
    };

    std::vector<std::thread> threads;
    Sha1 sha;
    Progress progress;
    uint64_t written = 0;
    try {
        for (int i = 0; i < jobs; ++i) threads.emplace_back(worker);
        for (size_t i = 0; i < nspans; ++i) {
            std::vector<uint8_t> buf;
            {
                std::unique_lock<std::mutex> lk(mu);
                cv_done.wait(lk, [&] { return abort || done.count(i); });
                if (abort) throw ChdError(error);
                buf = std::move(done.at(i));
                done.erase(i);
                next_write = i + 1;
                cv_space.notify_all();
            }
            if (!chd.cd) sha.update(buf.data(), buf.size());
            if (std::fwrite(buf.data(), 1, buf.size(), out) != buf.size())
                throw ChdError("the disc image could not be written");
            written += buf.size();
            progress.report(written, total);
        }
    } catch (...) {
        {
            std::lock_guard<std::mutex> lk(mu);
            abort = true;
        }
        cv_space.notify_all();
        for (auto &t : threads) t.join();
        throw;
    }
    for (auto &t : threads) t.join();
    partial.file = nullptr;
    if (std::fclose(out) != 0 || written != total) throw ChdError("the disc image could not be written");
    if (!chd.cd && !all_zero(chd.raw_sha1, 20)) {
        uint8_t digest[20];
        sha.finish(digest);
        if (std::memcmp(digest, chd.raw_sha1, 20) != 0) throw ChdError("CHD data checksum mismatch");
    }
    fs::rename(partial.path, out_path);
    partial.path.clear();  // another process may now claim the staging name
    return written;
}

}  // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t **argv) {
#else
int main(int argc, char **argv) {
#endif
    int jobs = job_count();
    int first = 1;
    if (argc >= 3 && fs::path(argv[1]) == "--jobs") {
        const auto value = fs::path(argv[2]).u8string();
        const std::string digits(value.begin(), value.end());
        const auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), jobs);
        if (parsed.ec != std::errc{} || parsed.ptr != digits.data() + digits.size() || jobs < 1 || jobs > 64) {
            std::fputs("chdunpack: --jobs must be between 1 and 64\n", stderr);
            return 2;
        }
        first = 3;
    }
    if (argc - first != 2) {
        std::fputs("usage: chdunpack [--jobs N] in.chd out.iso\n", stderr);
        return 2;
    }
    try {
        const uint64_t n = convert(fs::path(argv[first]), fs::path(argv[first + 1]), jobs);
        std::printf("wrote %llu bytes\n", static_cast<unsigned long long>(n));
        return 0;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "chdunpack: %s\n", e.what());
        return 1;
    }
}
