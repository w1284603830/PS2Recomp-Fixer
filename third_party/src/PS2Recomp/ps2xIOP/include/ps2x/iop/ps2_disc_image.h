#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace ps2x::iop
{
    enum class DiscMediaType : uint32_t { Unknown = 0, Ps2Cd = 0x12u, Ps2Dvd = 0x14u };
    enum class DiscContainerFormat : uint32_t { None = 0, Iso2048, Bin2352, CueBin, Cso, Chd };

    struct DiscFileEntry
    {
        uint32_t lbn = 0;
        uint32_t size = 0;
        bool isDirectory = false;
        // [Fixer] From the disc's directory record, for sceCdlFILE: the identifier as stored (version suffix kept)
        // and the recording date (ECMA-119 9.1.5: years since 1900, month, day, hour, minute, second, GMT offset).
        std::string identifier;
        std::array<uint8_t, 7> recorded{};
    };

    // [Fixer] The sceCdlFILE that cdvdman's search fills for a disc file (ps2sdk iop/cdvd/cdvdman CD_cachefile):
    // u32 lsn, u32 size, char name[16] (the record's identifier, not case-folded, ";1" kept), u8 date[8] =
    // {flags, second, minute, hour, day, month, year low, year high} with the full year (1900 + the record's year).
    // date[0] is 2 for a directory and 0 for a file, as libcdvd-common.h documents ("iso file flags").
    std::array<uint8_t, 32> packCdlFile(const DiscFileEntry &entry);

    struct DiscCacheStats
    {
        uint64_t hits = 0;
        uint64_t misses = 0;
        uint64_t evictions = 0;
        size_t cachedBytes = 0;
        size_t cachedEntries = 0;
    };

    class Ps2DiscImage
    {
    public:
        static constexpr uint32_t kSectorSize = 2048u;
        static constexpr size_t kDefaultCacheBudgetBytes = 8u * 1024u * 1024u;

        Ps2DiscImage();
        ~Ps2DiscImage();
        Ps2DiscImage(const Ps2DiscImage &) = delete;
        Ps2DiscImage &operator=(const Ps2DiscImage &) = delete;

        bool open(const std::filesystem::path &path, size_t cacheBudgetBytes = kDefaultCacheBudgetBytes,
                  std::string *errorOut = nullptr);
        void close();
        bool isOpen() const;
        // The reference is valid until the next open/close. Synchronize its use across media changes.
        const std::filesystem::path &path() const;
        DiscContainerFormat format() const;
        DiscMediaType mediaType() const;
        uint64_t sectorCount() const;
        uint32_t layer1Start() const;
        size_t fileCount() const;
        DiscCacheStats cacheStats() const;
        bool readSectors(uint32_t lbn, uint32_t count, uint8_t *dst) const;
        bool findFile(std::string_view guestPath, DiscFileEntry &out, int layer = 0) const;

    private:
        struct Impl;
        mutable std::mutex mutex_;
        std::unique_ptr<Impl> image_;
    };
}
