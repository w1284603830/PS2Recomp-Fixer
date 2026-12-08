// The production IPU core (ps2_ipu.c, built as C) against a recording log: PS2_IPU_SEGMENT_HASH.
#include "ps2_ipu_compat.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace
{
    std::vector<std::string> g_log;
}

extern "C"
{
    void ps2x_ipu_log(const char *fmt, ...)
    {
        char line[512];
        va_list args;
        va_start(args, fmt);
        std::vsnprintf(line, sizeof(line), fmt, args);
        va_end(args);
        g_log.emplace_back(line);
    }

    void ps2x_ipu_fatal(const char *fmt, ...)
    {
        va_list args;
        va_start(args, fmt);
        std::vfprintf(stderr, fmt, args);
        va_end(args);
        std::abort();
    }

    void ps2_dump_trace(const char *) {}
    void ps2_gs_trx_history(void) {}
    void ps2_dmac_ipu_pull(void) {}
    void ps2_dmac_ipu_drain(void) {}
    void ps2_dmac_ipu_report(u32 *chcr, u32 *madr, u32 *qwc, u32 *tadr) { *chcr = *madr = *qwc = *tadr = 0u; }
    void ps2_dmac_ipu_history(void) {}
    void ps2_dmac_ipu_out_history(void) {}
}

#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition); return 1; } } while (false)

namespace
{
    constexpr u32 kCsc = 7u << 28;     // IPU command CSC, one macroblock, RGBA32 output (OFM = 0)
    constexpr u32 kReset = 1u << 30;   // IPU_CTRL.RST
    constexpr u32 kMacroblockQw = 24u; // 256 Y + 64 Cb + 64 Cr bytes
    constexpr u32 kRgbaQw = 64u;       // 16 x 16 x 4 bytes

    // One raw macroblock through CSC; returns the FNV-1a of the first readQw quadwords the game reads back.
    unsigned long long decodeAndRead(u32 readQw, unsigned seed)
    {
        unsigned char in[kMacroblockQw * 16u];
        for (unsigned i = 0; i < sizeof(in); ++i)
            in[i] = static_cast<unsigned char>((i * 7u + seed * 31u) & 0xFFu);
        ps2_ipu_dma_in(in, kMacroblockQw);
        ps2_ipu_write32(0x00u, kCsc | 1u);
        std::vector<unsigned char> out(readQw * 16u);
        ps2_ipu_dma_out(out.data(), readQw);
        unsigned long long hash = 1469598103934665603ull;
        for (unsigned char b : out)
            hash = (hash ^ b) * 1099511628211ull;
        return hash;
    }

    std::vector<std::string> segments()
    {
        std::vector<std::string> lines;
        for (const std::string &line : g_log)
            if (line.rfind("ipu-seg ", 0) == 0)
                lines.push_back(line);
        return lines;
    }

    std::string expected(unsigned index, unsigned bytes, unsigned long long hash)
    {
        char line[96];
        std::snprintf(line, sizeof(line), "ipu-seg %u bytes=%u hash=%016llX", index, bytes, hash);
        return line;
    }
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    const std::string mode = argv[1];
    ps2_ipu_init();
    CHECK(ps2_ipu_out_avail() == 0u);
    if (mode == "off")
    {
        decodeAndRead(kRgbaQw, 1u);
        ps2_ipu_write32(0x10u, kReset);
        CHECK(segments().empty()); // diagnostics only: nothing is logged unless asked for
        return 0;
    }
    CHECK(mode == "on");
    // Segment 0: one whole macroblock (1024 bytes) read, then a reset.
    const unsigned long long first = decodeAndRead(kRgbaQw, 1u);
    ps2_ipu_write32(0x10u, kReset);
    // Segment 1: half of it read; the reset drops the rest, which the game never received.
    const unsigned long long half = decodeAndRead(kRgbaQw / 2u, 2u);
    ps2_ipu_write32(0x10u, kReset);
    // Segment 2: nothing delivered, so no line; the index still advances.
    ps2_ipu_write32(0x10u, kReset);
    // Segment 3: the same input as segment 0 gives the same line, so two runs can be compared segment by segment.
    const unsigned long long again = decodeAndRead(kRgbaQw, 1u);
    ps2_ipu_write32(0x10u, kReset);
    std::vector<std::string> lines = segments();
    CHECK(lines.size() == 3u);
    CHECK(lines[0] == expected(0u, kRgbaQw * 16u, first));
    CHECK(lines[1] == expected(1u, kRgbaQw * 8u, half));
    CHECK(lines[2] == expected(3u, kRgbaQw * 16u, again));
    CHECK(first == again && first != half);

    // A new session (ps2_ipu_init) numbers its segments from 0 again and forgets bytes not yet logged.
    decodeAndRead(kRgbaQw, 3u);
    ps2_ipu_init();
    g_log.clear();
    const unsigned long long fresh = decodeAndRead(kRgbaQw, 1u);
    ps2_ipu_write32(0x10u, kReset);
    lines = segments();
    CHECK(lines.size() == 1u && lines[0] == expected(0u, kRgbaQw * 16u, fresh));
    return 0;
}
