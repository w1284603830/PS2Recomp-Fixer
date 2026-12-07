#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace ps2x::iop::mc_card
{
    inline constexpr uint32_t kPageDataBytes = 512, kPageSpareBytes = 16;
    inline constexpr uint32_t kPageBytes = kPageDataBytes + kPageSpareBytes, kPages = 0x4000, kBlockPages = 16;
    inline constexpr size_t kCardBytes = size_t{kPageBytes} * kPages;

    void chunkEcc(const uint8_t *chunk128, uint8_t *ecc3);
    void pageEcc(const uint8_t *page512, uint8_t *spare16);
    bool chunkReadable(const uint8_t *chunk128, const uint8_t *ecc3);
    std::string cardProblem(const uint8_t *data, size_t size);

    // Successful byte transfers and block erases since this mount.
    struct Usage
    {
        uint64_t reads = 0, writes = 0, erases = 0;
    };

    class RawMemoryCard
    {
    public:
        RawMemoryCard();
        ~RawMemoryCard();
        bool open(const std::filesystem::path &path);
        bool close(bool flushPending = true);
        bool present() const;
        bool flush(bool hurry = false);
        void tick();
        bool saveAfterCrash(std::filesystem::path *outPath = nullptr);

        // Byte addresses include the spare area. eraseBlock takes a page number.
        size_t readBytes(size_t address, uint8_t *out, size_t count);
        size_t writeBytes(size_t address, const uint8_t *data, size_t count);
        bool eraseBlock(uint32_t page);
        std::vector<uint8_t> snapshot() const;
        Usage usage() const;

    private:
        struct State;
        bool flushLocked();
        mutable std::mutex m_mutex;
        std::unique_ptr<State> m_state;
    };
}
