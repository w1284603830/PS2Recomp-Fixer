// Adapted from exoteric33/ps2-native-recomp f6d3068 (MIT). See THIRD_PARTY.md.
// With IN OUT, decode the upstream test-record format: u32 size, u32 capacity, frame.
// Each result has an 8-bit status, a 32-bit byte length and the payload or error.
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <vector>

#include "codecs.hpp"
#include "inflate.hpp"

static bool read_all(const char *path, std::vector<uint8_t> &out) {
    FILE *f = std::fopen(path, "rb");
    if (!f) return false;
    uint8_t buf[1 << 16];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.insert(out.end(), buf, buf + n);
    const bool complete = !std::ferror(f);
    std::fclose(f);
    return complete;
}

static uint32_t u32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

static void put32(FILE *f, uint32_t v) {
    const uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
    std::fwrite(b, 1, 4, f);
}

// A compressed block from libzstd, raw and RLE blocks, and a skippable frame.
static bool zstd_test() {
    const std::vector<uint8_t> compressed{0x28, 0xb5, 0x2f, 0xfd, 0x60, 0x00, 0x2b, 0x9d, 0x00, 0x00, 0x58, 0x66, 0x72, 0x61, 0x6d, 0x65, 0x20, 0x74, 0x65, 0x73, 0x74, 0x20, 0x01, 0x00, 0xf2, 0xcb, 0x7c, 0xf1, 0x02};
    std::vector<uint8_t> stream{0x28, 0xb5, 0x2f, 0xfd, 0x20, 3, 25, 0, 0, 'a', 'b', 'c',
                                0x53, 0x2a, 0x4d, 0x18, 2, 0, 0, 0, 'x', 'y',
                                0x28, 0xb5, 0x2f, 0xfd, 0x20, 4, 35, 0, 0, '!'};
    stream.insert(stream.end(), compressed.begin(), compressed.end());
    std::string expected = "abc!!!!";
    for (int i = 0; i < 1024; ++i) expected += "frame test ";
    std::vector<uint8_t> decoded(expected.size());
    if (zstd_decode(stream.data(), stream.size(), decoded.data(), decoded.size()) != expected.size() ||
        !std::equal(decoded.begin(), decoded.end(), expected.begin())) return false;
    auto rejected = [&](size_t length, size_t capacity) {
        try {
            zstd_decode(stream.data(), length, decoded.data(), capacity);
        } catch (const ChdError &) {
            return true;
        }
        return false;
    };
    if (!rejected(stream.size() - 1, decoded.size()) || !rejected(stream.size(), decoded.size() - 1)) return false;
    stream[0] = 0;
    return rejected(stream.size(), decoded.size());
}

static bool inflate_test() {
    const std::array<uint8_t, 8> input{1, 3, 0, 0xfc, 0xff, 'a', 'b', 'c'};
    std::array<uint8_t, 4> output{};
    size_t produced = 0;
    const char *reason = nullptr;
    auto decode = [&](const auto &data, size_t length, size_t capacity) {
        return ps2::inflate_raw(data.data(), length, output.data(), capacity, &produced, &reason);
    };
    if (!decode(input, input.size(), 3) || produced != 3 || std::memcmp(output.data(), "abc", 3)) return false;
    if (decode(input, input.size() - 1, 3) || !reason) return false;
    auto corrupt = input;
    corrupt[3] ^= 1;
    if (decode(corrupt, corrupt.size(), 3) || !reason) return false;
    output.fill(0x7d);
    return !decode(input, input.size(), 2) && reason && output[2] == 0x7d && output[3] == 0x7d;
}

int main(int argc, char **argv) {
    if (argc == 2 && !std::strcmp(argv[1], "--selftest")) return zstd_test() ? 0 : 1;
    if (argc == 2 && !std::strcmp(argv[1], "--inflate")) return inflate_test() ? 0 : 1;
    if (argc != 3) {
        std::fprintf(stderr, "usage: zstd_frames IN OUT\n");
        return 2;
    }
    std::vector<uint8_t> in;
    if (!read_all(argv[1], in)) {
        std::fprintf(stderr, "cannot read %s\n", argv[1]);
        return 2;
    }
    FILE *out = std::fopen(argv[2], "wb");
    if (!out) return 2;
    std::vector<uint8_t> dst;
    size_t pos = 0;
    while (pos + 8 <= in.size()) {
        const uint32_t len = u32(&in[pos]), cap = u32(&in[pos + 4]);
        pos += 8;
        if (len > in.size() - pos) {
            std::fprintf(stderr, "record cut off\n");
            std::fclose(out);
            return 2;
        }
        // the frame alone in its own buffer, so a read past its end would be a read past the allocation
        const std::vector<uint8_t> frame(in.begin() + (ptrdiff_t)pos, in.begin() + (ptrdiff_t)(pos + len));
        pos += len;
        dst.assign(cap, 0);
        try {
            const size_t n = zstd_decode(frame.data(), frame.size(), dst.data(), dst.size());
            std::fputc(0, out);
            put32(out, (uint32_t)n);
            std::fwrite(dst.data(), 1, n, out);
        } catch (const std::exception &e) {
            const size_t n = std::strlen(e.what());
            std::fputc(1, out);
            put32(out, (uint32_t)n);
            std::fwrite(e.what(), 1, n, out);
        }
    }
    return std::fclose(out) == 0 && pos == in.size() ? 0 : 2;
}
