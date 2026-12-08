// Optional HLE CDVDFSV RPC service (SIDs 0x80000592-0x8000059C), active once the game loads the module.
// Ported from exoteric33/ps2-native-recomp f6d3068 (MIT, docs/licenses/ps2-native-recomp-MIT.txt); RPC layouts
// follow ps2sdk libcdvd (AFL-2.0).
#include "../iop_service.h"
#include "../rpc_reply.h"
#include "ps2x/iop/ps2_cdvd.h"
#include "ps2x/iop/ps2_disc_image.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace ps2x::iop::detail
{
    namespace
    {
        // Standard Sony CDVDFSV SIF RPC service IDs (ps2sdk libcdvd-rpc.h, AFL-2.0;
        // HLE RPC semantics ported from exoteric33/ps2-native-recomp, MIT).
        constexpr uint32_t kSidInit = 0x80000592u;
        constexpr uint32_t kSidSCmd = 0x80000593u;
        constexpr uint32_t kSidNCmd = 0x80000595u;
        constexpr uint32_t kSidMisc = 0x80000596u;
        constexpr uint32_t kSidSearch = 0x80000597u;
        constexpr uint32_t kSidReadyA = 0x8000059Au;
        constexpr uint32_t kSidReadyC = 0x8000059Cu;

        constexpr uint32_t kSectorSize = Ps2DiscImage::kSectorSize;
        constexpr uint32_t kEeRamSize = 32u * 1024u * 1024u;
        constexpr uint32_t kEeScratchpadBase = 0x70000000u;
        constexpr uint32_t kEeScratchpadSize = 16u * 1024u;
        constexpr uint32_t kIopRamSize = 2u * 1024u * 1024u;
        constexpr uint32_t kStreamBufferDefault = 16u;
        constexpr uint32_t kCdStatusPause = 0x0Au;
        // libcdvd sceCdGetError codes (SCECdErNO / SCECdErNODISC / SCECdErREAD)
        constexpr uint32_t kCdErrNone = 0x00u;
        constexpr uint32_t kCdErrNoDisc = 0x12u;
        constexpr uint32_t kCdErrRead = 0x30u;

        class CdvdfsvService final : public IopService
        {
        public:
            explicit CdvdfsvService(IopHost &host) : m_host(host) {}

            [[nodiscard]] std::string_view name() const override { return "CDVDFSV"; }
            [[nodiscard]] std::span<const uint32_t> sids() const override { return m_sids; }
            [[nodiscard]] std::span<const std::string_view> moduleAliases() const override { return m_moduleAliases; }

            void reset() override
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_streaming = false;
                m_streamPos = 0u;
                m_streamBuffer = 0u;
                m_streamBanks = 0u;
                m_readsCompleted = 0u;
                m_searchesCompleted = 0u;
                m_lastError = kCdErrNone;
            }

            [[nodiscard]] RpcResult handleRpc(const RpcRequest &request) override
            {
                RpcResult response{};
                response.handled = true;
                response.resultAddress = request.receive.address;

                switch (request.sid)
                {
                case kSidInit:
                    handleInit(request);
                    break;
                case kSidSCmd:
                    handleSCmd(request);
                    break;
                case kSidNCmd:
                    handleNCmd(request);
                    break;
                case kSidMisc:
                    handleMisc(request);
                    break;
                case kSidSearch:
                    handleSearch(request);
                    break;
                case kSidReadyA:
                case kSidReadyC:
                    writeWord(request.receive, 0u, 2u);
                    break;
                default:
                    response.handled = false;
                    break;
                }
                return response;
            }

            void appendDebugMetrics(std::vector<DebugMetric> &metrics) const override
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                metrics.push_back({"reads_completed", m_readsCompleted, false});
                metrics.push_back({"searches_completed", m_searchesCompleted, false});
            }

        private:
            bool readGuestU32(uint32_t address, uint32_t &out) const
            {
                out = 0u;
                return address != 0u && m_host.readGuest(address, &out, sizeof(out));
            }

            bool writeGuestU32(uint32_t address, uint32_t value)
            {
                return address != 0u && m_host.writeGuest(address, &value, sizeof(value));
            }

            void writeWord(GuestBuffer receive, uint32_t byteOffset, uint32_t value)
            {
                if (receive.address == 0u || receive.size < byteOffset + sizeof(value))
                    return;
                (void)m_host.writeGuest(receive.address + byteOffset, &value, sizeof(value));
            }

            std::string readGuestCString(uint32_t address, size_t maxBytes) const
            {
                std::string result;
                if (address == 0u || maxBytes == 0u)
                    return result;
                const size_t limit = std::min<size_t>(maxBytes, 1024u);
                result.reserve(std::min<size_t>(limit, 128u));
                for (size_t i = 0u; i < limit; ++i)
                {
                    uint8_t byte = 0u;
                    if (!m_host.readGuest(address + static_cast<uint32_t>(i), &byte, 1u) || byte == 0u)
                        break;
                    result.push_back(static_cast<char>(byte));
                }
                return result;
            }

            uint32_t remainingEeBytes(uint32_t dst) const
            {
                if ((dst >= kEeScratchpadBase && dst < kEeScratchpadBase + kEeScratchpadSize) ||
                    (dst >= 0xF0000000u && dst < 0xF0000000u + kEeScratchpadSize))
                {
                    return kEeScratchpadSize - (dst & (kEeScratchpadSize - 1u));
                }
                uint32_t normalized = 0u;
                if (!m_host.normalizeGuestAddress(dst, normalized) || normalized >= kEeRamSize)
                    return 0u;
                return kEeRamSize - normalized;
            }

            uint32_t remainingIopBytes(uint32_t dst) const
            {
                uint32_t normalized = 0u;
                if (!m_host.normalizeIopAddress(dst, normalized) || normalized >= kIopRamSize)
                    return 0u;
                return kIopRamSize - normalized;
            }

            uint32_t streamFullLocked() const noexcept
            {
                if (m_streamBuffer == 0u)
                    return kStreamBufferDefault;
                if (m_streamBanks < 2u)
                    return m_streamBuffer;
                return (m_streamBanks - 1u) * (m_streamBuffer / m_streamBanks);
            }

            uint32_t readToEe(uint32_t sector, uint32_t count, uint32_t dst)
            {
                const uint32_t remaining = remainingEeBytes(dst);
                if (remaining == 0u || count == 0u)
                    return 0u;
                return readSectorsTo(sector, count, dst, remaining, false);
            }

            uint32_t readToIop(uint32_t sector, uint32_t count, uint32_t dst)
            {
                const uint32_t remaining = remainingIopBytes(dst);
                if (remaining == 0u || count == 0u)
                    return 0u;
                return readSectorsTo(sector, count, dst, remaining, true);
            }

            // [Fixer] A failed disc read used to hand the guest zero-filled sectors as if they had been read. Now the
            // readable leading sectors are delivered, the transfer stops at the first one that fails (nothing is
            // written for it), and sceCdGetError reports SCECdErREAD (SCECdErNODISC without a disc) until the next
            // N-command.
            uint32_t readSectorsTo(uint32_t sector, uint32_t count, uint32_t dst, uint32_t remaining, bool toIop)
            {
                const uint32_t maxSectors = (remaining + kSectorSize - 1u) / kSectorSize;
                const uint32_t clamped = std::min(count, maxSectors);
                constexpr uint32_t kChunkSectors = 32u;
                std::vector<uint8_t> chunk(static_cast<size_t>(std::min(clamped, kChunkSectors)) * kSectorSize, 0u);
                const auto disc = m_host.sharedDiscImage();
                if (!disc || !disc->isOpen())
                {
                    setLastError(kCdErrNoDisc);
                    return 0u;
                }
                uint32_t doneSectors = 0u;
                uint32_t bytesLeft = remaining;
                while (doneSectors < clamped && bytesLeft != 0u)
                {
                    const uint32_t batch = std::min<uint32_t>(clamped - doneSectors, kChunkSectors);
                    uint32_t got = batch;
                    if (!disc->readSectors(sector + doneSectors, batch, chunk.data()))
                    {
                        // Find how far the batch is readable, one sector at a time.
                        got = 0u;
                        while (got < batch &&
                               disc->readSectors(sector + doneSectors + got, 1u, chunk.data() + static_cast<size_t>(got) * kSectorSize))
                            ++got;
                    }
                    const size_t copyBytes = std::min<size_t>(static_cast<size_t>(got) * kSectorSize, bytesLeft);
                    if (copyBytes != 0u)
                    {
                        const uint32_t at = dst + doneSectors * kSectorSize;
                        const bool written = toIop ? m_host.writeIopMemory(at, chunk.data(), copyBytes)
                                                   : m_host.writeGuest(at, chunk.data(), copyBytes);
                        if (!written)
                            break;
                    }
                    bytesLeft -= static_cast<uint32_t>(copyBytes);
                    doneSectors += got;
                    if (got < batch)
                    {
                        setLastError(kCdErrRead);
                        break;
                    }
                }
                return doneSectors;
            }

            void setLastError(uint32_t error)
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_lastError = error;
            }

            void handleInit(const RpcRequest &request)
            {
                if (request.receive.size >= 16u)
                    writeWord(request.receive, 12u, 0xFFu);
            }

            void handleSCmd(const RpcRequest &request)
            {
                switch (request.function)
                {
                case 0x01u: // sceCdReadClock (UTC+9 JST BCD)
                {
                    uint8_t clock[8]{};
                    const bool ok = formatPs2ClockJst(static_cast<int64_t>(std::time(nullptr)), clock);
                    writeWord(request.receive, 0u, ok ? 1u : 0u);
                    if (ok && request.receive.address != 0u && request.receive.size >= 12u)
                        (void)m_host.writeGuest(request.receive.address + 4u, clock, sizeof(clock));
                    break;
                }
                case 0x03u: // sceCdGetDiskType
                {
                    const auto disc = m_host.sharedDiscImage();
                    const uint32_t media = (disc && disc->isOpen())
                                               ? static_cast<uint32_t>(disc->mediaType())
                                               : static_cast<uint32_t>(DiscMediaType::Ps2Dvd);
                    writeWord(request.receive, 0u, media);
                    break;
                }
                case 0x04u: // sceCdGetError
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    writeWord(request.receive, 0u, m_lastError);
                    break;
                }
                case 0x05u: // sceCdTrayReq
                    writeWord(request.receive, 0u, 1u);
                    writeWord(request.receive, 4u, 0u);
                    break;
                case 0x0Cu: // sceCdStatus
                    writeWord(request.receive, 0u, kCdStatusPause);
                    break;
                case 0x16u: // sceCdMmode
                case 0x22u: // sceCdChangeThreadPriority
                    writeWord(request.receive, 0u, 1u);
                    break;
                case 0x27u: // sceCdReadDvdDualInfo
                {
                    const auto disc = m_host.sharedDiscImage();
                    const uint32_t layer1 = (disc && disc->isOpen()) ? disc->layer1Start() : 0u;
                    writeWord(request.receive, 0u, 1u);
                    writeWord(request.receive, 4u, layer1 != 0u ? 1u : 0u);
                    writeWord(request.receive, 8u, layer1);
                    break;
                }
                default:
                    writeWord(request.receive, 0u, 1u);
                    break;
                }
            }

            void handleNCmd(const RpcRequest &request)
            {
                uint32_t sector = 0u;
                uint32_t count = 0u;
                uint32_t dst = 0u;
                if (request.send.address != 0u)
                {
                    if (request.send.size >= 4u)
                        (void)readGuestU32(request.send.address + 0u, sector);
                    if (request.send.size >= 8u)
                        (void)readGuestU32(request.send.address + 4u, count);
                    if (request.send.size >= 12u)
                        (void)readGuestU32(request.send.address + 8u, dst);
                }

                setLastError(kCdErrNone);
                switch (request.function)
                {
                case 0x01u: // sceCdRead (to EE)
                {
                    const uint32_t done = readToEe(sector, count, dst);
                    if (done != 0u)
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        ++m_readsCompleted;
                    }
                    writeWord(request.receive, 0u, 0u);
                    break;
                }
                case 0x04u: // sceCdSeek
                    writeWord(request.receive, 0u, 1u);
                    break;
                case 0x05u: // sceCdStandby
                case 0x08u: // sceCdPause
                    writeWord(request.receive, 0u, 1u);
                    break;
                case 0x09u: // stream commands (cdvdstm)
                {
                    uint32_t cmd = 0u;
                    if (request.send.address != 0u && request.send.size >= 16u)
                        (void)readGuestU32(request.send.address + 12u, cmd);
                    switch (cmd)
                    {
                    case 1u: // sceCdStStart
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        m_streamPos = sector;
                        m_streaming = true;
                        writeWord(request.receive, 0u, 1u);
                        break;
                    }
                    case 2u: // sceCdStRead
                    {
                        uint32_t pos = 0u;
                        {
                            std::lock_guard<std::mutex> lock(m_mutex);
                            pos = m_streamPos;
                        }
                        const uint32_t delivered = readToEe(pos, count, dst);
                        {
                            std::lock_guard<std::mutex> lock(m_mutex);
                            m_streamPos += delivered;
                            if (delivered != 0u)
                                ++m_readsCompleted;
                        }
                        writeWord(request.receive, 0u, delivered);
                        break;
                    }
                    case 3u: // sceCdStStop
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        m_streaming = false;
                        writeWord(request.receive, 0u, 1u);
                        break;
                    }
                    case 4u: // sceCdStSeek
                    case 9u: // sceCdStSeekF
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        m_streamPos = sector;
                        writeWord(request.receive, 0u, 1u);
                        break;
                    }
                    case 5u: // sceCdStInit
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        m_streamBuffer = sector;
                        m_streamBanks = count;
                        writeWord(request.receive, 0u, 1u);
                        break;
                    }
                    case 6u: // sceCdStStat
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        writeWord(request.receive, 0u, m_streaming ? streamFullLocked() : 0u);
                        break;
                    }
                    default:
                        writeWord(request.receive, 0u, 1u);
                        break;
                    }
                    break;
                }
                case 0x0Du: // sceCdReadIOPm (to IOP)
                {
                    const uint32_t done = readToIop(sector, count, dst);
                    if (done != 0u)
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        ++m_readsCompleted;
                    }
                    writeWord(request.receive, 0u, 0u);
                    break;
                }
                case 0x0Eu: // sceCdDiskReady
                    writeWord(request.receive, 0u, 2u);
                    break;
                default:
                    writeWord(request.receive, 0u, 1u);
                    break;
                }
            }

            void handleMisc(const RpcRequest &request)
            {
                if (request.receive.size >= 4u)
                    writeWord(request.receive, 0u, request.function == 0x01u ? 0u : 1u);
            }

            void handleSearch(const RpcRequest &request)
            {
                if (request.send.address == 0u || request.send.size <= 0x20u)
                {
                    writeWord(request.receive, 0u, 0u);
                    return;
                }
                // 0x124 packet: sceCdlFILE (0x20) + path[256] + eeAddr
                // 0x128 / 0x12C packet: sceCdlFILE (0x20) + attr (4) + path[256] + eeAddr [+ layer]
                const uint32_t pathOffset = request.send.size == 0x124u ? 0x20u : 0x24u;
                if (request.send.size <= pathOffset)
                {
                    writeWord(request.receive, 0u, 0u);
                    return;
                }
                const size_t maxPathBytes = std::min<size_t>(256u, request.send.size - pathOffset);
                const std::string path = readGuestCString(request.send.address + pathOffset, maxPathBytes);

                int layer = 0;
                if (request.send.size >= 0x12Cu)
                {
                    uint32_t rawLayer = 0u;
                    if (readGuestU32(request.send.address + 0x128u, rawLayer))
                        layer = static_cast<int>(rawLayer);
                }

                DiscFileEntry entry{};
                const auto disc = m_host.sharedDiscImage();
                const bool found = disc && disc->isOpen() && !path.empty() && disc->findFile(path, entry, layer);
                if (found)
                {
                    (void)writeGuestU32(request.send.address + 0u, entry.lbn);
                    (void)writeGuestU32(request.send.address + 4u, entry.size);
                    if (request.send.size >= 0x128u)
                    {
                        uint32_t eeFileAddr = 0u;
                        if (readGuestU32(request.send.address + 0x124u, eeFileAddr) && eeFileAddr != 0u)
                        {
                            (void)writeGuestU32(eeFileAddr + 0u, entry.lbn);
                            (void)writeGuestU32(eeFileAddr + 4u, entry.size);
                        }
                    }
                    std::lock_guard<std::mutex> lock(m_mutex);
                    ++m_searchesCompleted;
                }
                writeWord(request.receive, 0u, found ? 1u : 0u);
            }

            IopHost &m_host;
            mutable std::mutex m_mutex;
            bool m_streaming = false;
            uint32_t m_streamPos = 0u;
            uint32_t m_streamBuffer = 0u;
            uint32_t m_streamBanks = 0u;
            uint32_t m_lastError = kCdErrNone; // sceCdGetError: error of the last N-cmd
            uint64_t m_readsCompleted = 0u;
            uint64_t m_searchesCompleted = 0u;
            const std::array<uint32_t, 7> m_sids = {
                kSidInit, kSidSCmd, kSidNCmd, kSidMisc, kSidSearch, kSidReadyA, kSidReadyC};
            const std::array<std::string_view, 2> m_moduleAliases = {"cdvdfsv", "xcdvdfsv"};
        };
    }

    std::unique_ptr<IopService> createCdvdfsvService(IopHost &host)
    {
        return std::make_unique<CdvdfsvService>(host);
    }
}
