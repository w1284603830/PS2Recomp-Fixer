#include "disc_test_image.h"
#include "iop_compat_test_support.h"
#include "ps2x/iop/ps2_cdvd.h"
#include "ps2x/iop/ps2_disc_image.h"
#include "ps2x/iop/ps2_romdir.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace
{
    using namespace iop_test;

    constexpr uint32_t kEeScratchpadBase = 0x70000000u;
    constexpr uint32_t kEeScratchpadSize = 0x4000u;

    class Phase4Host final : public IopHost
    {
    public:
        explicit Phase4Host(size_t guestBytes = 0x40000u)
            : guest(guestBytes, 0xCCu), scratchpad(kEeScratchpadSize, 0x55u), iopShadow(0x20000u, 0x77u)
        {
        }

        bool readGuest(uint32_t address, void *destination, size_t size) const override
        {
            if (size != 0u && !destination)
                return false;
            if (address >= kEeScratchpadBase && address < kEeScratchpadBase + kEeScratchpadSize)
            {
                const uint32_t offset = address - kEeScratchpadBase;
                if (size > kEeScratchpadSize - offset)
                    return false;
                if (size != 0u)
                    std::memcpy(destination, scratchpad.data() + offset, size);
                return true;
            }
            if (address > guest.size() || size > guest.size() - address)
                return false;
            if (size != 0u)
                std::memcpy(destination, guest.data() + address, size);
            return true;
        }

        bool writeGuest(uint32_t address, const void *source, size_t size) override
        {
            if (size != 0u && !source)
                return false;
            if (address >= kEeScratchpadBase && address < kEeScratchpadBase + kEeScratchpadSize)
            {
                const uint32_t offset = address - kEeScratchpadBase;
                if (size > kEeScratchpadSize - offset)
                    return false;
                if (size != 0u)
                    std::memcpy(scratchpad.data() + offset, source, size);
                return true;
            }
            if (address > guest.size() || size > guest.size() - address)
                return false;
            if (size != 0u)
                std::memcpy(guest.data() + address, source, size);
            return true;
        }

        bool zeroGuest(uint32_t address, size_t size) override
        {
            if (address >= kEeScratchpadBase && address < kEeScratchpadBase + kEeScratchpadSize)
            {
                const uint32_t offset = address - kEeScratchpadBase;
                if (size > kEeScratchpadSize - offset)
                    return false;
                std::fill_n(scratchpad.begin() + offset, size, uint8_t{0});
                return true;
            }
            if (address > guest.size() || size > guest.size() - address)
                return false;
            std::fill_n(guest.begin() + address, size, uint8_t{0});
            return true;
        }

        bool normalizeGuestAddress(uint32_t address, uint32_t &normalized) const override
        {
            if (address < guest.size())
            {
                normalized = address;
                return true;
            }
            normalized = 0u;
            return false;
        }

        bool writeIopMemory(uint32_t address, const void *source, size_t size) override
        {
            if ((size != 0u && !source) || address > iopShadow.size() || size > iopShadow.size() - address)
                return false;
            if (size != 0u)
                std::memcpy(iopShadow.data() + address, source, size);
            return true;
        }

        bool normalizeIopAddress(uint32_t address, uint32_t &normalized) const override
        {
            const uint32_t phys = address & 0x1FFFFFFFu;
            if (phys < iopShadow.size())
            {
                normalized = phys;
                return true;
            }
            normalized = 0u;
            return false;
        }

        uint32_t allocateIopHandle(IopHandleKind) override { return nextHandle += 0x80u; }
        uint32_t allocateGuest(uint32_t, uint32_t) override { return 0u; }
        void freeGuest(uint32_t) override {}
        void audioCommand(uint32_t, uint32_t, GuestBuffer, GuestBuffer) override {}
        std::shared_ptr<Ps2DiscImage> sharedDiscImage() const override { return disc; }
        std::string hostPath(HostPathKind) const override { return {}; }
        std::string translateGuestPath(std::string_view path) const override { return std::string(path); }
        uint64_t openHostFile(std::string_view) override { return 0u; }
        bool hostFileSize(uint64_t, uint64_t &) const override { return false; }
        bool readHostFile(uint64_t, uint64_t, void *, size_t, size_t &) override { return false; }
        void closeHostFile(uint64_t) override {}
        int32_t memoryCard(const MemoryCardRequest &) override { return 0; }
        bool hasGuestFunction(uint32_t) const override { return false; }
        bool invokeGuestFunction(uint64_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t *) override
        {
            return false;
        }

        bool lookupEeRpcServer(uint32_t sid, uint32_t &server, uint32_t &buff, uint32_t &cbuff) const override
        {
            if (eeServerRegistered && sid == eeServerSid)
            {
                server = eeServerAddr;
                buff = eeServerBuff;
                cbuff = eeServerCbuff;
                return true;
            }
            server = buff = cbuff = 0u;
            return false;
        }

        bool callEeRpcServer(uint32_t serverAddr,
                             uint32_t rpcNum,
                             const void *sendData,
                             size_t sendSize,
                             void *recvData,
                             size_t recvSize,
                             size_t &replySize) override
        {
            replySize = 0u;
            if (!eeServerRegistered || serverAddr != eeServerAddr)
                return false;
            ++eeRpcCalls;
            lastRpcNum = rpcNum;
            lastSend.assign(static_cast<const uint8_t *>(sendData),
                            static_cast<const uint8_t *>(sendData) + sendSize);
            if (recvData && recvSize != 0u)
            {
                const size_t n = std::min(recvSize, eeReply.size());
                std::memcpy(recvData, eeReply.data(), n);
                replySize = n;
            }
            return true;
        }

        // asyncEeRpc: take sceSifCallRpc through beginEeRpcCall, as a host whose EE runs on another thread does.
        // A call stays Pending until the test marks it ready; its reply is eeReply with the RPC number in byte 0.
        uint64_t beginEeRpcCall(uint32_t serverAddr,
                                uint32_t rpcNum,
                                const void *sendData,
                                size_t sendSize,
                                size_t recvSize) override
        {
            if (!asyncEeRpc || !eeServerRegistered || serverAddr != eeServerAddr)
                return 0u;
            AsyncCall call;
            call.rpcNum = rpcNum;
            if (sendData && sendSize != 0u)
                call.send.assign(static_cast<const uint8_t *>(sendData), static_cast<const uint8_t *>(sendData) + sendSize);
            call.recvSize = recvSize;
            const uint64_t token = nextAsyncToken++;
            asyncCalls.emplace(token, std::move(call));
            return token;
        }

        EeRpcPoll pollEeRpcCall(uint64_t token, bool &ok, std::vector<uint8_t> &reply) override
        {
            ok = false;
            reply.clear();
            const auto it = asyncCalls.find(token);
            if (it == asyncCalls.end())
                return EeRpcPoll::Unknown;
            if (!it->second.ready)
                return EeRpcPoll::Pending;
            ok = true;
            reply.assign(eeReply.begin(), eeReply.begin() + static_cast<std::ptrdiff_t>(
                                                                std::min(it->second.recvSize, eeReply.size())));
            if (!reply.empty())
                reply[0] = static_cast<uint8_t>(it->second.rpcNum);
            asyncCalls.erase(it);
            return EeRpcPoll::Done;
        }

        void forgetEeRpcCall(uint64_t token) override
        {
            forgottenTokens.push_back(token);
            asyncCalls.erase(token);
        }

        void log(LogLevel, std::string_view message) override { logs.emplace_back(message); }

        uint32_t guestWord(uint32_t address) const
        {
            uint32_t value = 0u;
            require(readGuest(address, &value, sizeof(value)), "cannot read guest word");
            return value;
        }

        void putGuestWord(uint32_t address, uint32_t value)
        {
            require(writeGuest(address, &value, sizeof(value)), "cannot write guest word");
        }

        std::vector<uint8_t> guest;
        std::vector<uint8_t> scratchpad;
        std::vector<uint8_t> iopShadow;
        std::shared_ptr<Ps2DiscImage> disc;
        std::vector<std::string> logs;
        uint32_t nextHandle = 0x1000u;

        bool eeServerRegistered = false;
        uint32_t eeServerSid = 0x77777779u;
        uint32_t eeServerAddr = 0x00123400u;
        uint32_t eeServerBuff = 0x00124000u;
        uint32_t eeServerCbuff = 0x00125000u;
        std::vector<uint8_t> eeReply{0xDEu, 0xADu, 0xBEu, 0xEFu, 0x11u, 0x22u, 0x33u, 0x44u};
        uint32_t eeRpcCalls = 0u;
        uint32_t lastRpcNum = 0u;
        std::vector<uint8_t> lastSend;

        struct AsyncCall
        {
            uint32_t rpcNum = 0u;
            std::vector<uint8_t> send;
            size_t recvSize = 0u;
            bool ready = false;
        };
        bool asyncEeRpc = false;
        std::map<uint64_t, AsyncCall> asyncCalls;
        uint64_t nextAsyncToken = 1u;
        std::vector<uint64_t> forgottenTokens;
    };

    uint32_t immOp(uint32_t op, uint32_t rs, uint32_t rt, uint16_t value)
    {
        return (op << 26u) | (rs << 21u) | (rt << 16u) | value;
    }

    class Emitter
    {
    public:
        Emitter(Irx &image, uint32_t offset) : image(image), cursor(offset) {}
        void emit(uint32_t insn) { image.words(cursor, {insn}); cursor += 4u; }
        void li(uint32_t rt, uint32_t value)
        {
            emit(immOp(15u, 0u, rt, static_cast<uint16_t>(value >> 16u)));
            emit(immOp(13u, rt, rt, static_cast<uint16_t>(value)));
        }
        void sw(uint32_t rt, uint32_t offset, uint32_t base = 25u)
        {
            emit(immOp(43u, base, rt, static_cast<uint16_t>(offset)));
        }
        void lw(uint32_t rt, uint32_t offset, uint32_t base = 25u)
        {
            emit(immOp(35u, base, rt, static_cast<uint16_t>(offset)));
            emit(0u);
        }
        void jal(uint32_t target)
        {
            emit(0x0C000000u | (target >> 2u));
            emit(0u);
        }
        Irx &image;
        uint32_t cursor;
    };

    uint32_t readIopU32(const IopSubsystem &iop, uint32_t addr)
    {
        uint32_t value = 0u;
        require(iop.readMemory(addr, &value, sizeof(value)), "cannot read IOP word");
        return value;
    }

    struct ScopedTempDir
    {
        std::filesystem::path path;
        explicit ScopedTempDir(const char *tag)
        {
            const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
            path = std::filesystem::temp_directory_path() / ("ps2iop_" + std::string(tag) + "_" + std::to_string(stamp));
            std::filesystem::remove_all(path);
            std::filesystem::create_directories(path);
        }
        ~ScopedTempDir()
        {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    };

    void testClockJstRollover()
    {
        uint8_t clock[8]{};
        // 2026-10-29 19:01:02 UTC -> 2026-10-30 04:01:02 JST
        require(formatPs2ClockJst(1793300462ll, clock), "UTC 19:01 failed");
        const uint8_t expDayRoll[8] = {0x00, 0x02, 0x01, 0x04, 0x00, 0x30, 0x10, 0x26};
        require(std::memcmp(clock, expDayRoll, 8u) == 0, "day rollover mismatch");

        // 2024-02-28 19:00:00 UTC -> 2024-02-29 04:00:00 JST (leap year)
        require(formatPs2ClockJst(1709146800ll, clock), "leap year Feb 28 failed");
        const uint8_t expLeap[8] = {0x00, 0x00, 0x00, 0x04, 0x00, 0x29, 0x02, 0x24};
        require(std::memcmp(clock, expLeap, 8u) == 0, "leap Feb 29 mismatch");

        // 2024-02-29 15:30:45 UTC -> 2024-03-01 00:30:45 JST (month rollover)
        require(formatPs2ClockJst(1709220645ll, clock), "leap month rollover failed");
        const uint8_t expMonth[8] = {0x00, 0x45, 0x30, 0x00, 0x00, 0x01, 0x03, 0x24};
        require(std::memcmp(clock, expMonth, 8u) == 0, "month rollover mismatch");

        // 2023-12-31 15:00:00 UTC -> 2024-01-01 00:00:00 JST (year rollover)
        require(formatPs2ClockJst(1704034800ll, clock), "year rollover failed");
        const uint8_t expYear[8] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x24};
        require(std::memcmp(clock, expYear, 8u) == 0, "year rollover mismatch");

        require(!formatPs2ClockJst(0ll, nullptr), "null output must fail");
    }

    void testIopSifCallRpcAndScratchpadDma()
    {
        constexpr uint32_t kBase = 0x10000u;
        constexpr uint32_t kBindImport = kBase + 0x414u;
        constexpr uint32_t kCallImport = kBase + 0x41Cu;
        constexpr uint32_t kDmaImport = kBase + 0x454u;
        constexpr uint32_t kCallback = kBase + 0x240u;
        constexpr uint32_t kClient = kBase + 0x500u;
        constexpr uint32_t kSend = kBase + 0x540u;
        constexpr uint32_t kRecv = kBase + 0x560u;
        constexpr uint32_t kDmaDesc = kBase + 0x580u;
        constexpr uint32_t kDmaBadDesc = kBase + 0x5A0u;
        constexpr uint32_t kResults = kBase + 0x600u;

        Irx image(kBase, 0x900u);
        Emitter e(image, 0u);
        e.emit(0x27BDFFC0u); // addiu sp, sp, -64
        e.sw(31u, 60u, 29u);
        e.li(25u, kResults);

        // 1. Bind while EE server is NOT registered -> cd->server == 0, stale buff/cbuff cleared.
        e.li(4u, kClient);
        e.li(5u, 0x77777779u);
        e.li(6u, 0u);
        e.jal(kBindImport);
        e.sw(2u, 0u);

        // 2. Call while unbound (server == 0) -> must fail with -1.
        e.li(4u, kClient);
        e.li(5u, 0x07u);
        e.li(6u, 1u); // NOWAIT
        e.li(7u, kSend);
        e.li(8u, 8u);
        e.sw(8u, 16u, 29u);
        e.li(8u, kRecv);
        e.sw(8u, 20u, 29u);
        e.li(8u, 8u);
        e.sw(8u, 24u, 29u);
        e.sw(0u, 28u, 29u);
        e.sw(0u, 32u, 29u);
        e.jal(kCallImport);
        e.sw(2u, 4u);

        // 3. DMA from IOP RAM into valid EE Scratchpad 0x70000100 -> must succeed.
        e.li(4u, kDmaDesc);
        e.li(5u, 1u);
        e.jal(kDmaImport);
        e.sw(2u, 8u);

        // 4. DMA crossing past end of EE Scratchpad 0x70003FFC + 8 -> must fail (return 0).
        e.li(4u, kDmaBadDesc);
        e.li(5u, 1u);
        e.jal(kDmaImport);
        e.sw(2u, 12u);

        e.lw(31u, 60u, 29u);
        e.li(2u, 0u);
        e.emit(0x03E00008u);
        e.emit(0x27BD0040u);

        // Callback at kCallback: writes a0 (endParam) to kResults + 32.
        Emitter cb(image, 0x240u);
        cb.li(25u, kResults);
        cb.sw(4u, 32u);
        cb.emit(0x03E00008u);
        cb.emit(0u);

        // sifcmd import table (bind=#15 at +0x14, call=#16 at +0x1C, terminated by 0,0)
        image.words(0x400u, {0x41E00000u, 0u, 0x0101u, 0x63666973u, 0x0000646Du,
                             0x03E00008u, 0x2400000Fu,
                             0x03E00008u, 0x24000010u, 0u, 0u});
        // sifman import table (sceSifSetDma=#7)
        image.words(0x440u, {0x41E00000u, 0u, 0x0101u, 0x6D666973u, 0x00006E61u,
                             0x03E00008u, 0x24000007u, 0u, 0u});

        // Seed stale client fields so we prove unbound bind clears buff/cbuff/server.
        image.words(0x514u, {0xAAAAAAAAu, 0xBBBBBBBBu});
        image.words(0x524u, {0xCCCCCCCCu});
        image.words(0x540u, {0x11223344u, 0x55667788u});
        image.words(0x580u, {kSend, kEeScratchpadBase + 0x100u, 8u, 0u});
        image.words(0x5A0u, {kSend, kEeScratchpadBase + 0x3FFCu, 8u, 0u});

        Phase4Host host;
        require(host.writeGuest(0x1000u, image.bytes.data(), image.bytes.size()), "install unbound IRX");
        IopSubsystem iop(host);
        auto loaded = iop.loadModuleBuffer(0x1000u);
        require(loaded.handled && loaded.moduleId > 0, "unbound IRX failed to load");
        require(readIopU32(iop, kResults + 0u) == 0u, "sceSifBindRpc should return 0");
        require(readIopU32(iop, kClient + 0x14u) == 0u && readIopU32(iop, kClient + 0x18u) == 0u &&
                    readIopU32(iop, kClient + 0x24u) == 0u,
                "unbound sceSifBindRpc must clear buff/cbuff/server");
        require(readIopU32(iop, kResults + 4u) == 0xFFFFFFFFu, "sceSifCallRpc with server==0 must return -1");
        require(readIopU32(iop, kResults + 8u) != 0u, "SIF DMA to valid EE Scratchpad must succeed");
        require(readIopU32(iop, kResults + 12u) == 0u, "SIF DMA past end of EE Scratchpad must fail");
        const uint32_t sp0 = host.guestWord(kEeScratchpadBase + 0x100u);
        const uint32_t sp1 = host.guestWord(kEeScratchpadBase + 0x104u);
        require(sp0 == 0x11223344u && sp1 == 0x55667788u, "Scratchpad DMA bytes mismatch");

        // Now register EE server and run second IRX that binds + calls with endFunc/endParam!
        host.eeServerRegistered = true;
        Irx image2(kBase + 0x2000u, 0x900u);
        const uint32_t b2 = kBase + 0x2000u;
        Emitter e2(image2, 0u);
        e2.emit(0x27BDFFC0u);
        e2.sw(31u, 60u, 29u);
        e2.li(25u, b2 + 0x600u);
        e2.li(4u, b2 + 0x500u);
        e2.li(5u, 0x77777779u);
        e2.li(6u, 0u);
        e2.jal(b2 + 0x414u); // sceSifBindRpc
        e2.sw(2u, 0u);

        e2.li(4u, b2 + 0x500u);
        e2.li(5u, 0x42u);
        e2.li(6u, 1u); // NOWAIT
        e2.li(7u, b2 + 0x540u);
        e2.li(8u, 8u);
        e2.sw(8u, 16u, 29u);
        e2.li(8u, b2 + 0x560u);
        e2.sw(8u, 20u, 29u);
        e2.li(8u, 8u);
        e2.sw(8u, 24u, 29u);
        e2.li(8u, b2 + 0x240u); // endFunc
        e2.sw(8u, 28u, 29u);
        e2.li(8u, 0xCAFEBABEu); // endParam
        e2.sw(8u, 32u, 29u);
        e2.jal(b2 + 0x41Cu); // sceSifCallRpc
        e2.sw(2u, 4u);

        e2.lw(31u, 60u, 29u);
        e2.li(2u, 0u);
        e2.emit(0x03E00008u);
        e2.emit(0x27BD0040u);

        Emitter cb2(image2, 0x240u);
        cb2.li(25u, b2 + 0x600u);
        cb2.sw(4u, 32u);
        cb2.emit(0x03E00008u);
        cb2.emit(0u);

        image2.words(0x400u, {0x41E00000u, 0u, 0x0101u, 0x63666973u, 0x0000646Du,
                              0x03E00008u, 0x2400000Fu,
                              0x03E00008u, 0x24000010u, 0u, 0u});
        image2.words(0x540u, {0x01020304u, 0x05060708u});

        require(host.writeGuest(0x4000u, image2.bytes.data(), image2.bytes.size()), "install bound IRX");
        loaded = iop.loadModuleBuffer(0x4000u);
        require(loaded.handled && loaded.moduleId > 0, "bound IRX failed to load");
        iop.runEeCycles(8u * 1024u);

        require(readIopU32(iop, b2 + 0x524u) == host.eeServerAddr, "bound server pointer mismatch");
        require(readIopU32(iop, b2 + 0x514u) == host.eeServerBuff, "bound buff pointer mismatch");
        require(readIopU32(iop, b2 + 0x604u) == 0u, "sceSifCallRpc to EE server should return 0");
        require(host.eeRpcCalls == 1u && host.lastRpcNum == 0x42u, "host callEeRpcServer was not invoked");
        require(host.lastSend.size() == 8u && host.lastSend[0] == 0x04u && host.lastSend[7] == 0x05u, "send payload mismatch");
        require(readIopU32(iop, b2 + 0x560u) == 0xEFBEADDEu && readIopU32(iop, b2 + 0x564u) == 0x44332211u,
                "recv payload was not copied back into IOP RAM");
        require(readIopU32(iop, b2 + 0x620u) == 0xCAFEBABEu, "sceSifCallRpc endFunc(endParam) did not run");
    }

    // [Fixer] sceSifCallRpc to an EE server on a host whose EE runs on another thread (IopHost::beginEeRpcCall): the
    // IOP does not block. A NOWAIT call returns at once and its reply and end function come when the EE answers; a
    // wait-mode caller sleeps until its own reply while the IOP goes on. An IOP reset gives the calls still out back.
    void testIopSifCallRpcWithoutBlocking()
    {
        constexpr uint32_t kBase = 0x10000u;
        constexpr uint32_t kThread = kBase + 0x100u;
        constexpr uint32_t kCallback = kBase + 0x240u;
        constexpr uint32_t kBindImport = kBase + 0x414u;
        constexpr uint32_t kCallImport = kBase + 0x41Cu;
        constexpr uint32_t kCreateThreadImport = kBase + 0x454u;
        constexpr uint32_t kStartThreadImport = kBase + 0x45Cu;
        constexpr uint32_t kClient = kBase + 0x500u;
        constexpr uint32_t kSend = kBase + 0x540u;
        constexpr uint32_t kRecv = kBase + 0x560u;
        constexpr uint32_t kRecvWait = kBase + 0x570u;
        constexpr uint32_t kThreadParam = kBase + 0x580u;
        constexpr uint32_t kResults = kBase + 0x600u;
        constexpr uint32_t kUnset = 0xFFFFFFFFu;

        Irx image(kBase, 0x900u);
        const auto callRpc = [&](Emitter &e, uint32_t rpcNum, uint32_t mode, uint32_t recv, uint32_t endFunc,
                                 uint32_t endParam)
        {
            e.li(4u, kClient);
            e.li(5u, rpcNum);
            e.li(6u, mode);
            e.li(7u, kSend);
            e.li(8u, 8u);
            e.sw(8u, 16u, 29u);
            e.li(8u, recv);
            e.sw(8u, 20u, 29u);
            e.li(8u, 8u);
            e.sw(8u, 24u, 29u);
            e.li(8u, endFunc);
            e.sw(8u, 28u, 29u);
            e.li(8u, endParam);
            e.sw(8u, 32u, 29u);
            e.jal(kCallImport);
        };

        // Module entry (no IOP thread): bind, a NOWAIT call with an end function, then start the waiting thread.
        Emitter entry(image, 0u);
        entry.emit(0x27BDFFC0u); // addiu sp, sp, -64
        entry.sw(31u, 60u, 29u);
        entry.li(4u, kClient);
        entry.li(5u, 0x77777779u);
        entry.li(6u, 0u);
        entry.jal(kBindImport);
        callRpc(entry, 0x42u, 1u, kRecv, kCallback, 0xCAFEBABEu);
        entry.li(25u, kResults);
        entry.sw(2u, 0u);
        entry.li(4u, kThreadParam);
        entry.jal(kCreateThreadImport);
        entry.li(25u, kResults);
        entry.sw(2u, 4u);
        entry.emit(0x00402021u); // move a0, v0
        entry.li(5u, 0u);
        entry.jal(kStartThreadImport);
        entry.lw(31u, 60u, 29u);
        entry.li(2u, 0u);
        entry.emit(0x03E00008u);
        entry.emit(0x27BD0040u);

        // The thread: a wait-mode call, then the first word of its receive buffer and a marker.
        Emitter thread(image, 0x100u);
        thread.emit(0x27BDFFC0u);
        thread.sw(31u, 60u, 29u);
        callRpc(thread, 0x43u, 0u, kRecvWait, 0u, 0u);
        thread.li(25u, kResults);
        thread.sw(2u, 8u);
        thread.li(25u, kRecvWait);
        thread.lw(8u, 0u);
        thread.li(25u, kResults);
        thread.sw(8u, 12u);
        thread.li(8u, 1u);
        thread.sw(8u, 16u);
        thread.lw(31u, 60u, 29u);
        thread.li(2u, 0u);
        thread.emit(0x03E00008u);
        thread.emit(0x27BD0040u);

        Emitter callback(image, 0x240u); // end function: results + 32 = its argument
        callback.li(25u, kResults);
        callback.sw(4u, 32u);
        callback.emit(0x03E00008u);
        callback.emit(0u);

        image.words(0x400u, {0x41E00000u, 0u, 0x0101u, 0x63666973u, 0x0000646Du, // "sifcmd"
                             0x03E00008u, 0x2400000Fu,                           // sceSifBindRpc
                             0x03E00008u, 0x24000010u, 0u, 0u});                 // sceSifCallRpc
        image.words(0x440u, {0x41E00000u, 0u, 0x0101u, 0x61626874u, 0x00006573u, // "thbase"
                             0x03E00008u, 0x24000004u,                           // CreateThread
                             0x03E00008u, 0x24000006u, 0u, 0u});                 // StartThread
        image.words(0x540u, {0x01020304u, 0x05060708u});
        image.words(0x580u, {0u, 0u, kThread, 0x800u, 20u});
        image.words(0x600u, {kUnset, kUnset, kUnset, kUnset, kUnset, kUnset, kUnset, kUnset, kUnset});

        const auto start = [&](Phase4Host &host, IopSubsystem &iop)
        {
            host.eeServerRegistered = true;
            host.asyncEeRpc = true;
            require(host.writeGuest(0x4000u, image.bytes.data(), image.bytes.size()), "install async RPC IRX");
            const auto loaded = iop.loadModuleBuffer(0x4000u);
            require(loaded.handled && loaded.moduleId > 0, "async RPC IRX failed to load");
            iop.runEeCycles(8u * 1024u);
            require(readIopU32(iop, kResults) == 0u, "NOWAIT sceSifCallRpc must return 0 at once");
            require(static_cast<int32_t>(readIopU32(iop, kResults + 4u)) > 0, "CreateThread failed");
            require(host.asyncCalls.size() == 2u && host.eeRpcCalls == 0u,
                    "both calls must go through beginEeRpcCall, none through the blocking callEeRpcServer");
            require(host.asyncCalls.begin()->second.rpcNum == 0x42u && host.asyncCalls.rbegin()->second.rpcNum == 0x43u,
                    "calls begun out of order");
            require(host.asyncCalls.begin()->second.send.size() == 8u && host.asyncCalls.begin()->second.send[0] == 0x04u,
                    "send payload mismatch");
            require(readIopU32(iop, kRecv) == 0u && readIopU32(iop, kResults + 32u) == kUnset,
                    "a NOWAIT call must not finish before the EE answers");
            require(readIopU32(iop, kResults + 16u) == kUnset, "the wait-mode caller must sleep until the EE answers");
        };

        {
            Phase4Host host;
            IopSubsystem iop(host);
            start(host, iop);

            // The NOWAIT reply comes first: reply written, end function run, the waiting thread still asleep.
            host.asyncCalls.begin()->second.ready = true;
            iop.runEeCycles(8u * 1024u);
            require(readIopU32(iop, kRecv) == 0xEFBEAD42u && readIopU32(iop, kRecv + 4u) == 0x44332211u,
                    "NOWAIT reply was not written into IOP RAM");
            require(readIopU32(iop, kResults + 32u) == 0xCAFEBABEu, "NOWAIT endFunc(endParam) did not run");
            require(readIopU32(iop, kResults + 16u) == kUnset, "the thread must sleep until its own reply");

            host.asyncCalls.begin()->second.ready = true;
            iop.runEeCycles(8u * 1024u);
            require(readIopU32(iop, kResults + 8u) == 0u, "wait-mode sceSifCallRpc must return 0");
            require(readIopU32(iop, kResults + 12u) == 0xEFBEAD43u, "the thread must find its reply when it wakes");
            require(readIopU32(iop, kResults + 16u) == 1u, "the waiting thread did not resume");
            require(host.asyncCalls.empty() && host.forgottenTokens.empty(), "no call may be left over");
        }
        {
            Phase4Host host;
            IopSubsystem iop(host);
            start(host, iop);
            iop.reset();
            require(host.forgottenTokens.size() == 2u && host.asyncCalls.empty(),
                    "an IOP reset must give back the calls in flight");
        }
    }

    void testCdvdmanOrdinalsAndStream()
    {
        ScopedTempDir tmp("cdvd_stream");
        const auto isoPath = tmp.path / "disc.iso";
        disc_test::write(isoPath, disc_test::iso());
        auto disc = std::make_shared<Ps2DiscImage>();
        require(disc->open(isoPath), "open test disc");

        Phase4Host host;
        host.disc = disc;
        IopSubsystem iop(host);

        constexpr uint32_t kBase = 0x10000u;
        constexpr uint32_t kRes = kBase + 0x600u;
        constexpr uint32_t kClock = kBase + 0x700u;
        constexpr uint32_t kModel = kBase + 0x720u;
        constexpr uint32_t kId = kBase + 0x740u;
        constexpr uint32_t kStatus = kBase + 0x760u;
        constexpr uint32_t kErr = kBase + 0x764u;
        constexpr uint32_t kStreamBuf = kBase + 0x800u;

        // Import table for cdvdman at offset 0x400: 12 entries (8-byte stride, single 0,0 terminator)!
        const uint16_t ordinals[] = {14u, 22u, 24u, 50u, 51u, 56u, 57u, 58u, 59u, 60u, 61u, 64u};
        const auto stubAddr = [&](size_t idx) -> uint32_t { return kBase + 0x414u + static_cast<uint32_t>(idx) * 8u; };

        Irx image(kBase, 0x1200u);
        Emitter e(image, 0u);
        e.emit(0x27BDFFC0u);
        e.sw(31u, 60u, 29u);
        e.li(25u, kRes);

        // sceCdTrayReq(0, &status)
        e.li(4u, 0u);
        e.li(5u, kStatus);
        e.jal(stubAddr(0));
        e.sw(2u, 0u);

        // sceCdRI(kId, kStatus)
        e.li(4u, kId);
        e.li(5u, kStatus);
        e.jal(stubAddr(1));
        e.sw(2u, 4u);

        // sceCdRM(kModel, kStatus)
        e.li(4u, kModel);
        e.li(5u, kStatus);
        e.jal(stubAddr(11));
        e.sw(2u, 8u);

        // sceCdReadClock(kClock) + sceCdRC(kClock + 8)
        e.li(4u, kClock);
        e.jal(stubAddr(2));
        e.sw(2u, 12u);
        e.li(4u, kClock + 8u);
        e.jal(stubAddr(4));
        e.sw(2u, 16u);

        // sceCdSC(-12, 0) -> 1, sceCdSC(-3, 0) -> 0
        e.li(4u, 0xFFFFFFF4u);
        e.li(5u, 0u);
        e.jal(stubAddr(3));
        e.sw(2u, 20u);
        e.li(4u, 0xFFFFFFFDu);
        e.li(5u, 0u);
        e.jal(stubAddr(3));
        e.sw(2u, 24u);

        // Stream: StInit(32, 4, buf), StStat (inactive -> 0), StStart(payload), StStat (32), StRead(1, buf, 0, &err)
        e.li(4u, 32u);
        e.li(5u, 4u);
        e.li(6u, kStreamBuf);
        e.jal(stubAddr(5));
        e.sw(2u, 28u);

        e.jal(stubAddr(9));
        e.sw(2u, 32u); // inactive stat == 0

        e.li(4u, disc_test::payload);
        e.jal(stubAddr(8)); // StStart
        e.sw(2u, 36u);

        e.jal(stubAddr(9));
        e.sw(2u, 40u); // active stat == 32

        e.li(4u, 1u);
        e.li(5u, kStreamBuf);
        e.li(6u, 0u);
        e.li(7u, kErr);
        e.jal(stubAddr(6)); // StRead 1 sector
        e.sw(2u, 44u);

        // Bad huge sector count (0x7FFFFFFF) clamps instead of OOMing!
        e.li(4u, 0x7FFFFFFFu);
        e.li(5u, kStreamBuf);
        e.li(6u, 0u);
        e.li(7u, kErr);
        e.jal(stubAddr(6)); // StRead clamped (fails ownsRamRange or succeeds bounded without OOM)
        e.sw(2u, 48u);

        // StStop -> StStat == 0
        e.jal(stubAddr(10));
        e.jal(stubAddr(9));
        e.sw(2u, 52u);

        e.lw(31u, 60u, 29u);
        e.li(2u, 0u);
        e.emit(0x03E00008u);
        e.emit(0x27BD0040u);

        // Build cdvdman import table header ("cdvdman\0")
        image.words(0x400u, {0x41E00000u, 0u, 0x0101u, 0x64766463u, 0x006E616Du});
        for (size_t i = 0; i < std::size(ordinals); ++i)
        {
            const uint32_t off = 0x414u + static_cast<uint32_t>(i) * 8u;
            image.words(off, {0x03E00008u, 0x24000000u | ordinals[i]});
        }
        image.words(0x414u + static_cast<uint32_t>(std::size(ordinals)) * 8u, {0u, 0u});

        require(host.writeGuest(0x1000u, image.bytes.data(), image.bytes.size()), "install cdvdman IRX");
        const auto loaded = iop.loadModuleBuffer(0x1000u);
        require(loaded.handled && loaded.moduleId > 0, "cdvdman IRX failed");
        require(readIopU32(iop, kRes + 0u) == 1u, "sceCdTrayReq failed");
        require(readIopU32(iop, kRes + 4u) == 1u, "sceCdRI failed");
        require(readIopU32(iop, kRes + 8u) == 1u, "sceCdRM failed");
        require(readIopU32(iop, kRes + 12u) == 1u && readIopU32(iop, kRes + 16u) == 1u, "clock ordinals failed");
        require(readIopU32(iop, kRes + 20u) == 1u && readIopU32(iop, kRes + 24u) == 0u, "sceCdSC codes failed");
        require(readIopU32(iop, kRes + 28u) == 1u && readIopU32(iop, kRes + 32u) == 0u, "StInit / inactive StStat failed");
        require(readIopU32(iop, kRes + 36u) == 1u && readIopU32(iop, kRes + 40u) == 32u, "StStart / active StStat failed");
        require(readIopU32(iop, kRes + 44u) == 1u, "StRead 1 sector failed");
        require(readIopU32(iop, kRes + 52u) == 0u, "StStop did not clear StStat");

        char model[16]{};
        require(iop.readMemory(kModel, model, sizeof(model)), "read model");
        require(std::memcmp(model, kCdModel, sizeof(kCdModel)) == 0, "sceCdRM model mismatch");
        uint8_t firstByte = 0u;
        require(iop.readMemory(kStreamBuf, &firstByte, 1u) && firstByte == 0xA1u, "StRead payload mismatch");
    }

    void testCdvdfsvHleRpc()
    {
        ScopedTempDir tmp("cdvdfsv_hle");
        const uint32_t layer1Start = disc_test::volume - 16u;
        const auto isoPath = tmp.path / "dvd9.iso";
        disc_test::write(isoPath, disc_test::iso(layer1Start));
        auto disc = std::make_shared<Ps2DiscImage>();
        require(disc->open(isoPath), "open DVD9 disc");

        Phase4Host host;
        host.disc = disc;
        IopSubsystem iop(host);

        // Dormant until CDVDFSV is loaded!
        require(!iop.canBindRpc(0x80000592u), "CDVDFSV should be dormant before module load");
        require(iop.loadModule("rom0:CDVDFSV").moduleId > 0, "load rom0:CDVDFSV");
        require(iop.canBindRpc(0x80000592u) && iop.canBindRpc(0x80000597u), "CDVDFSV SIDs should bind after load");

        constexpr uint32_t kSend = 0x1000u;
        constexpr uint32_t kRecv = 0x2000u;
        constexpr uint32_t kData = 0x4000u;

        auto call = [&](uint32_t sid, uint32_t fn, uint32_t sendSize, uint32_t recvSize)
        {
            RpcRequest req{};
            req.sid = sid;
            req.function = fn;
            req.send = {kSend, sendSize};
            req.receive = {kRecv, recvSize};
            const RpcResult res = iop.handleRpc(req);
            require(res.handled, "CDVDFSV RPC was not handled");
        };

        // 0x80000592 init
        call(0x80000592u, 0u, 0u, 16u);
        require(host.guestWord(kRecv + 12u) == 0xFFu, "CDVDFSV init marker mismatch");

        // 0x8000059A / 0x8000059C ready
        call(0x8000059Au, 0u, 0u, 4u);
        require(host.guestWord(kRecv) == 2u, "0x8000059A ready mismatch");
        call(0x8000059Cu, 0u, 0u, 4u);
        require(host.guestWord(kRecv) == 2u, "0x8000059C ready mismatch");

        // 0x80000593 S-cmd: clock (0x01), dual info (0x27)
        call(0x80000593u, 0x01u, 0u, 16u);
        require(host.guestWord(kRecv) == 1u, "CDVDFSV clock status mismatch");
        call(0x80000593u, 0x27u, 0u, 12u);
        require(host.guestWord(kRecv) == 1u && host.guestWord(kRecv + 4u) == 1u &&
                    host.guestWord(kRecv + 8u) == layer1Start,
                "CDVDFSV dual layer info mismatch");

        // 0x80000597 search (0x12C packet): layer 0 vs layer 1!
        std::vector<uint8_t> pkt(0x12Cu, 0u);
        const char path[] = "\\DIR\\SAME.BIN;1";
        std::memcpy(pkt.data() + 0x24u, path, sizeof(path));
        const uint32_t layer0 = 0u;
        std::memcpy(pkt.data() + 0x128u, &layer0, 4u);
        constexpr uint32_t kEeFile = 0x6000u; // the EE-side sceCdlFILE the packet's eeAddr points to
        const uint32_t eeFile = kEeFile;
        std::memcpy(pkt.data() + 0x124u, &eeFile, 4u);
        require(host.writeGuest(kSend, pkt.data(), pkt.size()), "write layer0 search packet");
        call(0x80000597u, 0u, 0x12Cu, 4u);
        require(host.guestWord(kRecv) == 1u, "layer 0 search failed");
        require(host.guestWord(kSend + 0u) == disc_test::payload && host.guestWord(kSend + 4u) == 16u,
                "layer 0 search lsn/size mismatch");
        // The whole sceCdlFILE: the record's identifier (";1" kept) and date {flags, s, min, h, day, month, year}.
        const uint8_t wantDate[8] = {0u, 30u, 45u, 13u, 8u, 12u, 0xEAu, 0x07u}; // 2026 = 0x07EA
        for (const uint32_t at : {kSend, kEeFile})
        {
            require(std::memcmp(host.guest.data() + at + 8u, "SAME.BIN;1\0", 11u) == 0,
                    "CDVDFSV search must return the record's file name");
            require(std::memcmp(host.guest.data() + at + 24u, wantDate, sizeof(wantDate)) == 0,
                    "CDVDFSV search must return the record's date");
        }
        require(host.guestWord(kEeFile + 0u) == disc_test::payload, "CDVDFSV search must copy the file to the EE");

        const uint32_t layer1 = 1u;
        std::memcpy(pkt.data() + 0x128u, &layer1, 4u);
        require(host.writeGuest(kSend, pkt.data(), pkt.size()), "write layer1 search packet");
        call(0x80000597u, 0u, 0x12Cu, 4u);
        require(host.guestWord(kRecv) == 1u, "layer 1 search failed");
        require(host.guestWord(kSend + 0u) == layer1Start + disc_test::payload && host.guestWord(kSend + 4u) == 37u,
                "layer 1 search lsn/size mismatch");

        // 0x80000595 N-cmd: stream init (64 sectors, 4 banks -> full = (4-1)*(64/4) = 48), start, stat, read!
        auto setNCmd = [&](uint32_t a, uint32_t b, uint32_t c, uint32_t d)
        {
            host.putGuestWord(kSend + 0u, a);
            host.putGuestWord(kSend + 4u, b);
            host.putGuestWord(kSend + 8u, c);
            host.putGuestWord(kSend + 12u, d);
        };
        setNCmd(64u, 4u, 0u, 5u); // StInit
        call(0x80000595u, 0x09u, 16u, 4u);
        setNCmd(0u, 0u, 0u, 6u); // StStat while stopped -> 0
        call(0x80000595u, 0x09u, 16u, 4u);
        require(host.guestWord(kRecv) == 0u, "stopped stream StStat must be 0");

        setNCmd(layer1Start + disc_test::payload, 0u, 0u, 1u); // StStart on layer 1 payload
        call(0x80000595u, 0x09u, 16u, 4u);
        setNCmd(0u, 0u, 0u, 6u); // StStat -> 48
        call(0x80000595u, 0x09u, 16u, 4u);
        require(host.guestWord(kRecv) == 48u, "CDVDFSV StStat must be (banks-1)*(buf/banks) = 48");

        setNCmd(0u, 1u, kData, 2u); // StRead 1 sector to kData
        call(0x80000595u, 0x09u, 16u, 4u);
        require(host.guestWord(kRecv) == 1u && host.guest[kData] == 0xB2u, "CDVDFSV StRead layer 1 bytes mismatch");

        // 0x80000595 N-cmd 0x0D (read to IOP RAM)
        setNCmd(disc_test::payload, 1u, 0x1000u, 0u);
        call(0x80000595u, 0x0Du, 16u, 4u);
        require(host.iopShadow[0x1000u] == 0xA1u, "CDVDFSV IOP read payload mismatch");

        // Huge bad count must clamp cleanly without OOM; the readable sectors arrive, the rest is a read error.
        setNCmd(disc_test::payload, 0x7FFFFFFFu, kData, 0u);
        call(0x80000595u, 0x01u, 16u, 4u);
        require(host.guest[kData] == 0xA1u, "CDVDFSV clamped EE read mismatch");
        call(0x80000593u, 0x04u, 0u, 4u);
        require(host.guestWord(kRecv) == 0x30u, "read past the end of the disc must report SCECdErREAD");

        // A read that fails outright writes nothing; the next good read clears the error.
        const uint32_t pastEnd = static_cast<uint32_t>(std::filesystem::file_size(isoPath) / disc_test::sector) + 8u;
        host.guest[kData + 0x10000u] = 0x5Cu;
        setNCmd(pastEnd, 1u, kData + 0x10000u, 0u);
        call(0x80000595u, 0x01u, 16u, 4u);
        require(host.guest[kData + 0x10000u] == 0x5Cu, "failed read must not write zero-filled data");
        call(0x80000593u, 0x04u, 0u, 4u);
        require(host.guestWord(kRecv) == 0x30u, "failed read must report SCECdErREAD");
        setNCmd(disc_test::payload, 1u, kData, 0u);
        call(0x80000595u, 0x01u, 16u, 4u);
        call(0x80000593u, 0x04u, 0u, 4u);
        require(host.guestWord(kRecv) == 0u, "a good read clears the error");
    }

    void testRomdirParser()
    {
        auto appendEntry = [](std::vector<uint8_t> &dir, std::string_view name, uint32_t size)
        {
            std::array<uint8_t, 16> entry{};
            std::memcpy(entry.data(), name.data(), std::min<size_t>(name.size(), 10u));
            entry[12] = static_cast<uint8_t>(size);
            entry[13] = static_cast<uint8_t>(size >> 8u);
            entry[14] = static_cast<uint8_t>(size >> 16u);
            entry[15] = static_cast<uint8_t>(size >> 24u);
            dir.insert(dir.end(), entry.begin(), entry.end());
        };
        auto pad16 = [](std::vector<uint8_t> &buf)
        {
            while ((buf.size() & 15u) != 0u)
                buf.push_back(0u);
        };

        const std::vector<uint8_t> fakeCdvd = {0x7Fu, 'E', 'L', 'F', 1, 1, 1, 0};
        const std::vector<uint8_t> fakeCustom = {0x7Fu, 'E', 'L', 'F', 2, 2, 2, 0};
        const std::string btconf = "# comment\n@0\n!addr\nCDVDMAN\nCUSTOMMOD\nMISSINGROM\n";

        // 5 entries + terminator = 6 * 16 = 96 bytes for ROMDIR itself.
        std::vector<uint8_t> image;
        appendEntry(image, "RESET", 0u);
        appendEntry(image, "ROMDIR", 96u);
        appendEntry(image, "CDVDMAN", static_cast<uint32_t>(fakeCdvd.size()));
        appendEntry(image, "CUSTOMMOD", static_cast<uint32_t>(fakeCustom.size()));
        appendEntry(image, "IOPBTCONF", static_cast<uint32_t>(btconf.size()));
        appendEntry(image, "", 0u);
        image.insert(image.end(), fakeCdvd.begin(), fakeCdvd.end());
        pad16(image);
        image.insert(image.end(), fakeCustom.begin(), fakeCustom.end());
        pad16(image);
        image.insert(image.end(), btconf.begin(), btconf.end());
        pad16(image);

        const romdir::Image parsed = romdir::parse(image.data(), image.size());
        require(parsed.ok, "valid IOPRP ROMDIR failed to parse");
        require(parsed.files.size() == 5u, "unexpected ROMDIR file count");
        require(parsed.files[2].module && romdir::stoodIn("CDVDMAN"), "CDVDMAN should be recognized as native");
        require(parsed.files[3].module && !romdir::stoodIn("CUSTOMMOD"), "CUSTOMMOD should not be native");
        require(parsed.hasBootList && parsed.boot.size() == 3u &&
                    parsed.boot[0] == "CDVDMAN" && parsed.boot[1] == "CUSTOMMOD" && parsed.boot[2] == "MISSINGROM",
                "IOPBTCONF boot list mismatch");

        const std::string desc = romdir::describe(parsed, "cdrom0:\\IOPRP300.IMG;1");
        require(desc.find("holds 2 modules") != std::string::npos, "describe count mismatch");
        require(desc.find("CUSTOMMOD*") != std::string::npos && desc.find("MISSINGROM?") != std::string::npos,
                "describe boot marks mismatch");

        // Malformed / truncated / overflow cases must be rejected cleanly.
        require(!romdir::parse(nullptr, 0u).ok, "null buffer must fail");
        require(!romdir::parse(image.data(), 16u).ok, "too short buffer must fail");
        require(!romdir::parse(image.data(), image.size() - 32u).ok, "truncated image must fail");

        std::vector<uint8_t> overflowImage = image;
        overflowImage[32u + 12u] = 0xFFu;
        overflowImage[32u + 13u] = 0xFFu;
        overflowImage[32u + 14u] = 0xFFu;
        overflowImage[32u + 15u] = 0x7Fu;
        require(!romdir::parse(overflowImage.data(), overflowImage.size()).ok, "overflow file size must fail");
    }
}

int main()
{
    const iop_test::Test tests[] = {
        {"formatPs2ClockJst handles day, leap-year, month, and year rollovers", testClockJstRollover},
        {"IOP sceSifCallRpc (ord 16), bind retry, and EE Scratchpad SIF DMA", testIopSifCallRpcAndScratchpadDma},
        {"IOP sceSifCallRpc to a threaded EE host does not block the IOP (NOWAIT, waiting thread, reset)",
         testIopSifCallRpcWithoutBlocking},
        {"IOP cdvdman stream, clock, model, console ID, and sceCdSC ordinals", testCdvdmanOrdinalsAndStream},
        {"CDVDFSV HLE RPC module (init/S/N/stream/DVD9 search/bounds)", testCdvdfsvHleRpc},
        {"IOPRP ROMDIR parser and diagnostic description", testRomdirParser},
    };
    return iop_test::run(tests);
}
