#include "ps2x/iop/ps2_disc_image.h"
#include "disc_test_image.h"

#include <atomic>
#include <iostream>
#include <thread>

using namespace ps2x::iop;
using namespace disc_test;
namespace fs = std::filesystem;

namespace
{
    void check(bool ok, const std::string &why) { if (!ok) throw std::runtime_error(why); }

    void mount(Ps2DiscImage &d, const fs::path &p, size_t budget = Ps2DiscImage::kDefaultCacheBudgetBytes)
    {
        std::string error;
        if (!d.open(p, budget, &error)) throw std::runtime_error("mount failed: " + error);
        check(d.isOpen() && d.path() == p && error.empty(), "mount state");
    }

    void rejected(Ps2DiscImage &d, const fs::path &p, std::string_view reason = {})
    {
        std::string error;
        check(!d.open(p, 8192, &error) && !error.empty() && error.find(reason) != error.npos &&
              !d.isOpen() && d.path().empty() && d.fileCount() == 0, "expected clean mount failure: " + error);
    }

    Bytes load(const fs::path &p)
    {
        std::ifstream in(p, std::ios::binary);
        check(in.good(), "missing fixture");
        return {std::istreambuf_iterator<char>(in), {}};
    }

    void sameData(Ps2DiscImage &d, const Bytes &expected)
    {
        const auto count = static_cast<uint32_t>(expected.size() / sector);
        check(d.sectorCount() == count, "logical sector count");
        Bytes data(expected.size());
        check(d.readSectors(0, count, data.data()) && data == expected, "logical image differs");
        for (uint32_t i = count; i-- > 0;)
        {
            const auto n = std::min(count - i, 3u);
            check(d.readSectors(i, n, data.data()) &&
                  std::equal(data.begin(), data.begin() + n * sector, expected.begin() + i * sector), "random read");
        }
        check(!d.readSectors(count, 1, data.data()) && !d.readSectors(0, 1, nullptr), "sector bounds");
    }

    void entry(Ps2DiscImage &d, const char *key, int layer, uint32_t lba, uint32_t size, bool dir = false)
    {
        DiscFileEntry file;
        check(d.findFile(key, file, layer) && file.lbn == lba && file.size == size && file.isDirectory == dir, key);
    }

    void isoLayers()
    {
        Ps2DiscImage d;
        for (const uint32_t start : {0u, volume - 16, volume, volume + 47})
        {
            const auto bytes = iso(start);
            write("layers.iso", bytes);
            mount(d, "layers.iso");
            check(d.format() == DiscContainerFormat::Iso2048 && d.mediaType() == DiscMediaType::Ps2Dvd, "DVD");
            check(d.layer1Start() == start && d.fileCount() == (start ? 6u : 3u), "separate layer indexes");
            entry(d, " \tCdRoM0:\\dir\\same.bin;27 \n", 0, payload, 16);
            entry(d, "cdrom:/dir/same.bin;1", 1, start + payload, start ? 37 : 16);
            entry(d, "/Dir", 1, start + directory, sector, true);
            entry(d, "Dir", 0, directory, sector, true);
            entry(d, "only0", 1, payload + 1, 1);
            if (start) entry(d, "only1", 0, start + payload + 1, 1);
            sameData(d, bytes);
            d.close();
        }
        auto xa = iso();
        std::memcpy(xa.data() + 16 * sector + 1024, "CD-XA001", 8);
        write("xa.iso", xa);
        mount(d, "xa.iso");
        check(d.mediaType() == DiscMediaType::Ps2Cd, "cooked XA disc type");
        mount(d, "large.iso");
        constexpr uint32_t base = 1u << 21;
        DiscFileEntry e;
        std::array<uint8_t, sector> buf{};
        check(d.layer1Start() == base && d.findFile("BOOT.ELF", e, 1) && e.lbn > base &&
              d.readSectors(e.lbn, 1, buf.data()) && !std::memcmp(buf.data(), "\177ELF", 4), "DVD9 above 4 GiB");
    }

    void malformed()
    {
        Ps2DiscImage d;
        auto data = iso();
        size_t pos = (root * sector);
        for (unsigned i = 0; i < 18; ++i) pos = record(data, pos, "CYCLE" + std::to_string(i), root, sector, true);
        pos = record(data, pos, "BIG", directory, 0x40000000u, true);
        const size_t bad = pos;
        pos = record(data, pos, "BAD", payload, 40, false);
        data[bad + 32] = 250;
        pos = record(data, pos, "HUGE;1", payload, UINT32_MAX, false);
        pos = record(data, pos, "GOOD;1", payload, 7, false);
        while (pos + 100 < (root + 1) * sector) pos = record(data, pos, "F", payload, 7, false);
        data[pos] = 128; // Extends past the first directory sector.
        record(data, (root + 1) * sector, "AFTER", payload, 9, false);
        both32(data.data() + 16 * sector + 166, 2 * sector);
        write("damaged.iso", data);
        mount(d, "damaged.iso");
        entry(d, "CYCLE17", 0, root, sector, true);
        entry(d, "HUGE", 0, payload, UINT32_MAX);
        entry(d, "GOOD", 0, payload, 7);
        entry(d, "AFTER", 0, payload, 9);
        DiscFileEntry found;
        check(!d.findFile("BAD", found) && !d.findFile("CYCLE0/CYCLE0", found), "damaged names and cycles");
        std::array<uint8_t, sector> buf{};
        check(!d.readSectors(payload, (uint64_t{UINT32_MAX} + sector - 1) / sector, buf.data()), "invalid file extent");
        d.close();
        both32(data.data() + 16 * sector + 166, 0xfffff900u);
        write("huge.iso", data);
        mount(d, "huge.iso");
        check(d.fileCount() == 0, "oversized root");
        data = iso();
        both32(data.data() + 16 * sector + 166, 0);
        write("self.iso", data);
        mount(d, "self.iso");
        entry(d, "DIR/SAME.BIN", 0, payload, 16);
    }

    void binCue()
    {
        const auto expected = iso();
        Ps2DiscImage d;
        for (unsigned mode : {1u, 2u})
        {
            auto raw = bin(expected, mode);
            raw.resize(raw.size() + 6 * 2352);
            const fs::path name = u8"data 日本.bin";
            write(name, raw);
            mount(d, name);
            check(d.format() == DiscContainerFormat::Bin2352 && d.mediaType() == DiscMediaType::Ps2Cd, "bare BIN");
            sameData(d, expected);
            d.close();
            raw.insert(raw.begin(), 2 * 2352, uint8_t{0});
            write(name, raw);
            text("track.cue", "\xef\xbb\xbf" "FiLe \"data 日本.bin\" binary\ntrack 01 mode" + std::to_string(mode) +
                 "/2352\nindex 00 00:00:00\nindex 01 00:00:02\ntrack 02 audio\nindex 00 00:00:50\nindex 01 00:00:52\n");
            mount(d, "track.cue");
            check(d.format() == DiscContainerFormat::CueBin && d.mediaType() == DiscMediaType::Ps2Cd, "CUE CD");
            sameData(d, expected);
            d.close();
        }
        write("cooked.bin", expected);
        mount(d, "cooked.bin");
        check(d.format() == DiscContainerFormat::Iso2048, "cooked BIN fallback");
        d.close();
        for (const std::string mode : {"MODE1/2048", "MODE2/2048"})
        {
            text("track.cue", "FILE audio.wav WAVE\nTRACK 01 AUDIO\nINDEX 01 00:00:00\n"
                 "FILE cooked.bin BINARY\nTRACK 02 " + mode + "\nINDEX 01 00:00:00\n");
            mount(d, "track.cue");
            sameData(d, expected);
        }
        d.close();
        text("invalid.cue", "FILE cooked.bin BINARY\nTRACK 01 MODE1/2048\nINDEX 01 00:00:00\n"
             "TRACK 02 AUDIO\nINDEX 01 00:02:00\n");
        rejected(d, "invalid.cue");
        auto partial = expected;
        partial.pop_back();
        write("cooked.bin", partial);
        rejected(d, "track.cue");
    }

    void cache(Ps2DiscImage &d, size_t budget)
    {
        std::array<uint8_t, sector> buf;
        for (uint32_t i = 0; i < d.sectorCount(); ++i) check(d.readSectors(i, 1, buf.data()), "cache eviction read");
        const auto before = d.cacheStats();
        check(before.evictions && before.misses && before.cachedBytes <= budget && before.cachedEntries, "LRU budget");
        check(d.readSectors(static_cast<uint32_t>(d.sectorCount() - 1), 1, buf.data()) &&
              d.cacheStats().hits == before.hits + 1, "LRU repeat hit");
    }

    void cso()
    {
        Ps2DiscImage d;
        const Bytes ref = load("cso.ref");
        for (const char *p : {"v1.cso", "v2.cso", "extended.cso"})
        {
            mount(d, p, 8192);
            check(d.format() == DiscContainerFormat::Cso && d.mediaType() == DiscMediaType::Ps2Dvd, "CISO media");
            sameData(d, ref);
            cache(d, 8192);
        }
        rejected(d, "lz4.cso", "LZ4");
        for (const char *p : {"small.cso", "odd.cso", "huge.cso", "empty.cso", "index.cso"}) rejected(d, p);
    }

    void chd()
    {
        Ps2DiscImage d;
        unsigned compared = 0;
        for (const auto &item : fs::directory_iterator("."))
        {
            auto path = item.path();
            if (path.extension() != ".ref") continue;
            const Bytes ref = load(path);
            const auto name = path.stem().string();
            mount(d, path.replace_extension(".chd"), 64 * 1024);
            const bool cd = name.starts_with("cd") || name == "boot-cdzl";
            check(d.format() == DiscContainerFormat::Chd &&
                  d.mediaType() == (cd ? DiscMediaType::Ps2Cd : DiscMediaType::Ps2Dvd), name);
            sameData(d, ref);
            ++compared;
        }
        check(compared >= 36, "missing CHD fixtures");
        mount(d, "dvd-zlib.chd", sector);
        cache(d, sector);
        mount(d, "dvd-zstd64k.chd", 1);
        std::array<uint8_t, sector> buf;
        check(d.readSectors(0, 1, buf.data()), "oversized cache entry");
        const auto before = d.cacheStats();
        check(before.cachedBytes == 65536 && before.cachedEntries == 1 && d.readSectors(1, 1, buf.data()) &&
              d.cacheStats().hits == before.hits + 1, "single hunk larger than budget");
        for (const char *p : {"bad-parent.chd", "bad-map.chd", "bad-parent-map.chd", "bad-meta-cycle.chd",
                              "bad-CHCD.chd", "bad-CHGD.chd", "bad-CHGT.chd"}) rejected(d, p);
        mount(d, "bad-crc.chd");
        check(d.readSectors(0, 1, buf.data()) && !d.readSectors(1, 1, buf.data()) &&
              !d.readSectors(1, 1, buf.data()), "on-demand hunk CRC and failed-read cache");
        for (const char *p : {"cycle.chd", "deep.chd"})
        {
            // A long chain may already be encountered by the PVD probe.
            if (d.open(p)) check(!d.readSectors(0, 1, buf.data()), "shared hunk cycle/depth");
        }
        mount(d, "dvd-zstd.chd", sector);
        const auto ref = load("dvd-zstd.ref");
        std::atomic<bool> ok{true};
        auto reader = [&](uint32_t start)
        {
            std::array<uint8_t, sector> data{};
            for (uint32_t i = 0; i < 100; ++i)
            {
                const uint32_t lba = (i * 7 + start) % static_cast<uint32_t>(ref.size() / sector);
                if (!d.readSectors(lba, 1, data.data()) || std::memcmp(data.data(), ref.data() + lba * sector, sector))
                    ok = false;
            }
        };
        std::thread ee(reader, 0), iop(reader, 3);
        ee.join();
        iop.join();
        check(ok && d.cacheStats().cachedBytes <= sector, "concurrent EE and IOP reads");
    }

    void unicodeSwap()
    {
        Ps2DiscImage d;
        const fs::path name = u8"日本語_é_測試.iso";
        write(name, iso(volume));
        mount(d, name);
        write("other.iso", iso());
        mount(d, "other.iso");
        check(fs::remove(name) && d.layer1Start() == 0, "reopen releases the previous file");
        d.close();
        check(fs::remove("other.iso") && !d.isOpen() && d.format() == DiscContainerFormat::None &&
              d.mediaType() == DiscMediaType::Unknown, "close releases the active file");
    }
}

int main(int argc, char **argv)
{
    try
    {
        if (argc != 2) return 2;
        const std::string_view test(argv[1]);
        if (test == "iso-layers") isoLayers();
        else if (test == "malformed") malformed();
        else if (test == "bin-cue") binCue();
        else if (test == "cso") cso();
        else if (test == "chd") chd();
        else if (test == "unicode-swap") unicodeSwap();
        else return 2;
        return 0;
    }
    catch (const std::exception &e) { std::cerr << e.what() << '\n'; return 1; }
}
