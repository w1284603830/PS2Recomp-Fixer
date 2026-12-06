#pragma once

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
    };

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
