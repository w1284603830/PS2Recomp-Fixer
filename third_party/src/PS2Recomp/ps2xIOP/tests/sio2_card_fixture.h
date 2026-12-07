#pragma once

#include "ps2x/iop/ps2_mc_card.h"
#include "ps2x/iop/ps2_mcfs.h"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace sio2_test
{
    namespace fs = std::filesystem;
    namespace mc = ps2x::iop::mc_card;
    namespace mcfs = ps2x::iop::mcfs;
    using Bytes = std::vector<uint8_t>;

    inline void check(bool condition, const char *what)
    {
        if (!condition) throw std::runtime_error(what);
    }

    struct TempDir
    {
        fs::path path;
        TempDir()
        {
            const auto id = std::chrono::steady_clock::now().time_since_epoch().count();
            for (unsigned n = 0; ; ++n)
            {
                path = fs::temp_directory_path() / ("sio2-test-" + std::to_string(id) + "-" + std::to_string(n));
                if (fs::create_directory(path)) break;
            }
        }
        ~TempDir() { std::error_code ec; fs::remove_all(path, ec); }
    };

    inline void setEnv(const char *key, const fs::path &value)
    {
#ifdef _WIN32
        check(_wputenv_s(fs::path(key).c_str(), value.c_str()) == 0, "set wide environment");
#else
        check((value.empty() ? unsetenv(key) : setenv(key, value.c_str(), 1)) == 0, "set environment");
#endif
    }

    inline void writeFile(const fs::path &p, const Bytes &data)
    {
        std::ofstream out(p, std::ios::binary);
        if (!data.empty()) out.write(reinterpret_cast<const char *>(data.data()), data.size());
        out.close();
        check(bool(out), "write fixture");
    }

    inline Bytes readFile(const fs::path &p)
    {
        std::ifstream in(p, std::ios::binary | std::ios::ate);
        check(bool(in), "open fixture");
        const auto size = in.tellg();
        check(size >= 0, "size fixture");
        Bytes bytes(static_cast<size_t>(size));
        in.seekg(0);
        if (!bytes.empty()) in.read(reinterpret_cast<char *>(bytes.data()), size);
        check(bool(in), "read fixture");
        return bytes;
    }

    inline void put32(Bytes &b, size_t at, uint32_t v)
    {
        for (int i = 0; i < 4; ++i) b.at(at + i) = static_cast<uint8_t>(v >> (8 * i));
    }

    inline constexpr size_t kCluster = 1024, kAlloc = 40, kFat = 2 * kCluster;
    inline constexpr size_t cluster(size_t n) { return (kAlloc + n) * kCluster; }

    inline void entry(Bytes &b, size_t at, const char *name, uint16_t mode, uint32_t length, uint32_t first)
    {
        std::fill_n(b.begin() + at, 512, uint8_t{0});
        put32(b, at, mode);
        put32(b, at + 4, length);
        put32(b, at + 16, first);
        std::memcpy(b.data() + at + 64, name, std::strlen(name));
    }

    inline Bytes payload()
    {
        Bytes bytes(2603);
        for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<uint8_t>(i * 37 + i / 251);
        return bytes;
    }

    inline Bytes rawImage()
    {
        Bytes b(mc::kPages * mc::kPageDataBytes, 0xFF);
        std::memcpy(b.data(), "Sony PS2 Memory Card Format ", 28);
        put32(b, 40, 0x00020200);
        put32(b, 44, 16);
        put32(b, 48, 8192);
        put32(b, 52, kAlloc);
        put32(b, 56, 8192 - kAlloc - 16);
        put32(b, 60, 0);
        put32(b, 80, 1); // first indirect FAT at absolute cluster 1
        for (unsigned i = 0; i < 32; ++i) put32(b, kCluster + i * 4, 2 + i);
        std::fill_n(b.begin() + kFat, 32 * kCluster, uint8_t{0});
        for (int i : {0, 1, 2, 3, 4, 5, 7, 8}) put32(b, kFat + 4 * i, 0xFFFFFFFF);
        put32(b, kFat, 0x80000005);
        put32(b, kFat + 4, 0x80000007);
        put32(b, kFat + 8, 0x80000008);
        put32(b, kFat + 32, 0x80000003);
        const uint16_t dir = mcfs::kModeExists | mcfs::kModeFolder;
        const uint16_t file = mcfs::kModeExists | mcfs::kModeFile;
        entry(b, cluster(0), ".", dir, 4, 0);
        entry(b, cluster(0) + 512, "..", dir, 0, 0);
        entry(b, cluster(5), "DIR", dir, 4, 1);
        entry(b, cluster(5) + 512, "TOP", file, 4, 4);
        entry(b, cluster(1), ".", dir, 0, 0);
        entry(b, cluster(1) + 512, "..", dir, 0, 0);
        entry(b, cluster(7), "SAVE", file, 2603, 2);
        entry(b, cluster(7) + 512, "deleted", 0, 0, 0);
        std::memcpy(b.data() + cluster(4), "top!", 4);
        const auto content = payload();
        size_t offset = 0;
        for (size_t n : {2, 8, 3})
        {
            const auto take = std::min(kCluster, content.size() - offset);
            std::copy_n(content.begin() + offset, take, b.begin() + cluster(n));
            offset += take;
        }
        return b;
    }

    inline Bytes withSpare(const Bytes &raw)
    {
        Bytes image(mc::kCardBytes, 0xFF);
        for (size_t i = 0; i < mc::kPages; ++i)
        {
            auto *p = image.data() + i * mc::kPageBytes;
            std::copy_n(raw.data() + i * 512, 512, p);
            if (!std::all_of(p, p + 512, [](uint8_t b) { return b == 0xFF; })) mc::pageEcc(p, p + 512);
        }
        return image;
    }
}
