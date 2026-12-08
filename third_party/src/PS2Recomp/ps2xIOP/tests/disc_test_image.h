#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace disc_test
{
    using Bytes = std::vector<uint8_t>;
    constexpr uint32_t sector = 2048, volume = 48, root = 20, directory = 21, payload = 26;
    // Every directory record's recording date (ECMA-119 9.1.5): 2026-12-08 13:45:30, GMT+9.
    constexpr uint8_t recorded[7] = {126, 12, 8, 13, 45, 30, 36};

    inline void be32(uint8_t *p, uint32_t value)
    {
        for (unsigned i = 0; i < 4; ++i) p[3 - i] = static_cast<uint8_t>(value >> (i * 8));
    }

    inline void both32(uint8_t *p, uint32_t value)
    {
        be32(p + 4, value);
        std::reverse_copy(p + 4, p + 8, p);
    }

    inline size_t record(Bytes &image, size_t pos, std::string_view name, uint32_t lbn, uint32_t size, bool dir)
    {
        const size_t length = (34 + name.size()) & ~size_t{1};
        uint8_t *p = image.data() + pos;
        std::fill_n(p, length, uint8_t{0});
        p[0] = static_cast<uint8_t>(length);
        both32(p + 2, lbn);
        both32(p + 10, size);
        std::copy_n(recorded, 7, p + 18);
        p[25] = dir ? 2 : 0;
        p[32] = static_cast<uint8_t>(name.size());
        std::memcpy(p + 33, name.data(), name.size());
        return pos + length;
    }

    inline void layer(Bytes &image, uint32_t base)
    {
        const size_t pvd = (base + 16) * sector;
        std::memcpy(image.data() + pvd, "\1CD001\1", 7);
        both32(image.data() + pvd + 80, volume);
        record(image, pvd + 156, std::string_view("\0", 1), root, sector, true);
        size_t pos = record(image, (base + root) * sector, std::string_view("\0", 1), root, sector, true);
        pos = record(image, pos, "DIR", directory, sector, true);
        record(image, pos, base ? "ONLY1;1" : "ONLY0;1", payload + 1, 1, false);
        record(image, (base + directory) * sector, "SAME.BIN;1", payload, base ? 37 : 16, false);
        std::fill_n(image.data() + (base + payload) * sector, sector, static_cast<uint8_t>(base ? 0xb2 : 0xa1));
        image[(base + payload + 1) * sector] = base ? 1 : 0;
    }

    inline Bytes iso(uint32_t layer1 = 0)
    {
        Bytes image((layer1 + volume) * sector);
        layer(image, 0);
        if (layer1) layer(image, layer1);
        return image;
    }

    inline Bytes bin(const Bytes &iso, unsigned mode)
    {
        Bytes raw(iso.size() / sector * 2352);
        for (size_t i = 0; i < iso.size() / sector; ++i)
        {
            auto *frame = raw.data() + i * 2352;
            std::fill_n(frame + 1, 10, uint8_t{0xff});
            frame[15] = static_cast<uint8_t>(mode);
            std::copy_n(iso.data() + i * sector, sector, frame + (mode == 1 ? 16 : 24));
        }
        return raw;
    }

    inline Bytes chd(const Bytes &iso)
    {
        // Uncompressed CHD v5, two DVD sectors per hunk. Block zero holds the header and map.
        constexpr uint32_t hunk = 2 * sector;
        const uint32_t count = static_cast<uint32_t>((iso.size() + hunk - 1) / hunk);
        Bytes image((count + 1) * hunk);
        std::memcpy(image.data(), "MComprHD", 8);
        be32(image.data() + 8, 124);
        be32(image.data() + 12, 5);
        be32(image.data() + 36, static_cast<uint32_t>(iso.size()));
        be32(image.data() + 44, 124);
        be32(image.data() + 56, hunk);
        be32(image.data() + 60, sector);
        for (uint32_t i = 0; i < count; ++i) be32(image.data() + 124 + i * 4, i + 1);
        std::copy(iso.begin(), iso.end(), image.begin() + hunk);
        return image;
    }

    inline void write(const std::filesystem::path &path, const Bytes &bytes)
    {
        std::ofstream out(path, std::ios::binary);
        out.exceptions(std::ios::failbit | std::ios::badbit);
        out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        out.close();
    }

    inline void text(const std::filesystem::path &path, std::string_view value)
    {
        write(path, Bytes(value.begin(), value.end()));
    }
}
