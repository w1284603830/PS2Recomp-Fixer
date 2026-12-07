// Adapted from exoteric33/ps2-native-recomp f6d3068 (MIT).
// CHD v5 layout follows MAME/libchdr (BSD-3-Clause).
#pragma once

#include "disc_file.h"

#include <string>
#include <vector>

namespace ps2x::iop::chd_detail
{
    // All offsets refer to the same open file. A self reference shares its target's cache key.
    class ChdReader
    {
    public:
        explicit ChdReader(disc_detail::DiscFile &file);
        uint32_t resolveHunk(uint32_t hunk) const;
        void decodeHunk(uint32_t resolvedHunk, uint8_t *out) const;

        uint32_t hunkBytes() const { return hunk_bytes; }
        uint64_t sectorCount() const { return sectors_; }
        bool isCd() const { return cd; }
        uint64_t firstFrame() const { return firstFrame_; }
        const uint8_t *userData(const uint8_t *frame) const;

    private:
        disc_detail::DiscFile &file_;
        uint8_t codecs[4][4]{};
        uint64_t logical, map_offset, meta_offset, hunks, file_bytes;
        uint32_t hunk_bytes, unit_bytes;
        uint8_t raw_sha1[20]{};
        bool compressed;
        bool cd = false;
        size_t frames_per_hunk = 0;
        uint64_t sectors_ = 0, firstFrame_ = 0;
        std::string trackType_;
        std::vector<uint8_t> types;
        std::vector<uint32_t> lengths;
        std::vector<uint16_t> checksums;
        std::vector<uint64_t> offsets;

        void read_tracks(disc_detail::DiscFile &file);
        void read_map(disc_detail::DiscFile &file);
        void cd_decode(const uint8_t *tag, const uint8_t *raw, size_t n, uint8_t *out) const;
    };
}
