#include "disc_test_image.h"
#include "ps2x/iop/ps2_disc_image.h"
#include "emulator/core/iop_cpu.h"
#include "emulator/core/iop_kernel.h"
#include "emulator/core/iop_memory.h"
#include "emulator/imports/iop_cdvd.h"
#include "emulator/imports/iop_imports.h"
#include "emulator/imports/iop_loadcore.h"
#include "emulator/imports/iop_sysmem.h"
#include "emulator/imports/iop_timrman.h"
#include "emulator/services/iop_rpc.h"
#include "ps2x/iop/iop_host.h"

#include <cstdint>
#include <chrono>
#include <cstring>
#include <iostream>
#include <fstream>
#include <filesystem>
#include <string>
#include <string_view>

namespace
{
    using namespace ps2x::iop;
    using namespace ps2x::iop::detail;

    constexpr uint32_t kExportMagic = 0x41C00000u;
    constexpr int32_t kLibraryNotFound = -213;
    constexpr int32_t kIllegalLibrary = -214;

    class NullHost : public IopHost
    {
    public:
        bool readGuest(uint32_t, void *, size_t) const override { return false; }
        bool writeGuest(uint32_t, const void *, size_t) override { return false; }
        bool zeroGuest(uint32_t, size_t) override { return false; }
        bool normalizeGuestAddress(uint32_t, uint32_t &) const override { return false; }
        uint32_t allocateIopHandle(IopHandleKind) override { return 1u; }
        uint32_t allocateGuest(uint32_t, uint32_t) override { return 0u; }
        void freeGuest(uint32_t) override {}
        void audioCommand(uint32_t, uint32_t, GuestBuffer, GuestBuffer) override {}
        std::string hostPath(HostPathKind) const override { return {}; }
        std::string translateGuestPath(std::string_view path) const override { return std::string(path); }
        uint64_t openHostFile(std::string_view) override { return 0u; }
        bool hostFileSize(uint64_t, uint64_t &) const override { return false; }
        bool readHostFile(uint64_t, uint64_t, void *, size_t, size_t &) override { return false; }
        void closeHostFile(uint64_t) override {}
        int32_t memoryCard(const MemoryCardRequest &) override { return 0; }
        bool hasGuestFunction(uint32_t) const override { return false; }
        bool invokeGuestFunction(uint64_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t *) override { return false; }
        void log(LogLevel, std::string_view) override {}
    };

    class CdRootHost final : public NullHost
    {
    public:
        explicit CdRootHost(std::filesystem::path rootPath)
            : root(std::move(rootPath))
        {
        }

        std::string hostPath(HostPathKind kind) const override
        {
            if (kind == HostPathKind::CdImage) return image;
            return kind == HostPathKind::CdRoot ? root.string() : std::string{};
        }

        std::shared_ptr<Ps2DiscImage> sharedDiscImage() const override { return shared; }
        std::string image;
        std::shared_ptr<Ps2DiscImage> shared;

    private:
        std::filesystem::path root;
    };

    class RecordingExecutor final : public IopGuestExecutor
    {
    public:
        uint32_t executeGuestFunction(uint32_t address,
                                      uint32_t a0,
                                      uint32_t,
                                      uint32_t,
                                      uint32_t,
                                      uint32_t gp) override
        {
            ++calls;
            lastAddress = address;
            lastArgument = a0;
            lastGp = gp;
            return callbackResult;
        }

        uint32_t callbackResult = 0u;
        uint32_t calls = 0u;
        uint32_t lastAddress = 0u;
        uint32_t lastArgument = 0u;
        uint32_t lastGp = 0u;
    };

    bool expect(bool condition, std::string_view message)
    {
        if (condition)
            return true;
        std::cerr << "FAIL: " << message << '\n';
        return false;
    }

    bool testLoadcoreRebootLibraryMode()
    {
        IopMemory memory;
        IopImportRegistry imports(memory);
        IopLoadcore loadcore(memory, imports);

        IopCpuState cpu{};
        cpu.gpr[4] = 0u;
        cpu.gpr[5] = 2u;
        if (!expect(loadcore.dispatchImport(27u, cpu), "loadcore:27 was not handled") ||
            !expect(static_cast<int32_t>(cpu.gpr[2]) == kIllegalLibrary,
                    "loadcore:27 did not reject a null export table"))
            return false;

        constexpr uint32_t table = 0x1000u;
        memory.write32(table, kExportMagic);
        memory.write16(table + 8u, 0x0101u);
        memory.write16(table + 10u, 0x1234u);
        const char name[8] = {'t', 'e', 's', 't', 'l', 'i', 'b', '\0'};
        (void)memory.writeRam(table + 12u, name, sizeof(name));
        memory.write32(table + 20u, 0u);

        cpu = {};
        cpu.gpr[4] = table;
        cpu.gpr[5] = 2u;
        if (!expect(loadcore.dispatchImport(27u, cpu), "loadcore:27 rejected a valid export table") ||
            !expect(cpu.gpr[2] == 0u, "loadcore:27 returned an error for a valid export table") ||
            !expect(memory.read16(table + 10u) == 0x1232u,
                    "loadcore:27 did not replace only export mode bits 1 and 2"))
            return false;

        constexpr uint32_t invalidTable = 0x1100u;
        memory.write32(invalidTable, 0xDEADBEEFu);
        cpu = {};
        cpu.gpr[4] = invalidTable;
        cpu.gpr[5] = 6u;
        if (!expect(loadcore.dispatchImport(27u, cpu), "loadcore:27 did not consume an invalid-table call") ||
            !expect(static_cast<int32_t>(cpu.gpr[2]) == kLibraryNotFound,
                    "loadcore:27 returned the wrong invalid-table error"))
            return false;

        if (!expect(imports.registerExportTable(table), "test export table did not register"))
            return false;
        memory.write32(table, 0u);
        cpu = {};
        cpu.gpr[4] = table;
        cpu.gpr[5] = 6u;
        return expect(loadcore.dispatchImport(27u, cpu), "loadcore:27 rejected a registered table") &&
               expect(cpu.gpr[2] == 0u, "loadcore:27 returned an error for a registered table") &&
               expect(memory.read16(table + 10u) == 0x1236u,
                      "loadcore:27 did not update a registered table's mode");
    }

    bool pollEvent(IopKernel &kernel, int eventId, uint32_t bits, uint32_t resultAddress, int32_t expected)
    {
        IopCpuState cpu{};
        cpu.gpr[4] = static_cast<uint32_t>(eventId);
        cpu.gpr[5] = bits;
        cpu.gpr[6] = 0u; // WEF_AND
        cpu.gpr[7] = resultAddress;
        return expect(kernel.dispatchEventImport(11u, cpu), "PollEventFlag was not handled") &&
               expect(static_cast<int32_t>(cpu.gpr[2]) == expected, "PollEventFlag returned an unexpected result");
    }

    bool testCdvdSpecialControl()
    {
        NullHost host;
        IopMemory memory;
        IopKernel kernel(memory);
        kernel.reset();
        IopCdvd cdvd(host, memory, kernel);
        cdvd.reset();

        constexpr uint32_t param = 0x2000u;
        constexpr uint32_t eventResult = 0x2010u;
        IopCpuState cpu{};
        cpu.gpr[4] = static_cast<uint32_t>(-11); // sceCdSC: return cdvdman interrupt event flag
        cpu.gpr[5] = param;
        if (!expect(cdvd.dispatchImport(50u, cpu), "cdvdman:50 was not handled") ||
            !expect(static_cast<int32_t>(cpu.gpr[2]) > 0, "sceCdSC(-11) did not return a valid event flag"))
            return false;
        const int eventId = static_cast<int>(cpu.gpr[2]);

        if (!pollEvent(kernel, eventId, 0x29u, eventResult, 0) ||
            !expect(memory.read32(eventResult) == 0x29u, "cdvdman event flag did not start with bits 0x29"))
            return false;

        IopCpuState clear{};
        clear.gpr[4] = static_cast<uint32_t>(eventId);
        clear.gpr[5] = ~0x29u;
        if (!expect(kernel.dispatchEventImport(8u, clear), "ClearEventFlag was not handled") ||
            !pollEvent(kernel, eventId, 0x29u, eventResult, -418))
            return false;

        cpu = {};
        cpu.gpr[4] = 0x12345u;
        if (!expect(cdvd.dispatchImport(7u, cpu), "sceCdSeek was not handled") ||
            !pollEvent(kernel, eventId, 0x29u, eventResult, 0))
            return false;

        memory.write8(param, 0x30u);
        cpu = {};
        cpu.gpr[4] = static_cast<uint32_t>(-2);
        cpu.gpr[5] = param;
        if (!expect(cdvd.dispatchImport(50u, cpu), "sceCdSC(-2) was not handled") ||
            !expect(cpu.gpr[2] == 0x30u, "sceCdSC(-2) did not store the low-byte error"))
            return false;

        memory.write32(param, 0u);
        cpu = {};
        cpu.gpr[4] = static_cast<uint32_t>(-1);
        cpu.gpr[5] = param;
        if (!expect(cdvd.dispatchImport(50u, cpu), "sceCdSC(-1) was not handled") ||
            !expect(cpu.gpr[2] == 0u, "sceCdSC(-1) returned the wrong initial stream state") ||
            !expect(memory.read32(param) == 0x30u, "sceCdSC(-1) did not publish the last error"))
            return false;

        cpu = {};
        cpu.gpr[4] = 2u;
        cpu.gpr[5] = param;
        if (!expect(cdvd.dispatchImport(50u, cpu), "sceCdSC(2) was not handled") ||
            !expect(cpu.gpr[2] == 2u, "sceCdSC(2) did not update the stream state"))
            return false;

        cpu = {};
        cpu.gpr[4] = static_cast<uint32_t>(-1);
        cpu.gpr[5] = param;
        return expect(cdvd.dispatchImport(50u, cpu), "second sceCdSC(-1) was not handled") &&
               expect(cpu.gpr[2] == 2u, "sceCdSC(-1) did not preserve the stream state");
    }

    bool testCdvdSearchFile()
    {
        const auto suffix = std::to_string(
            static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
        const std::filesystem::path root =
            std::filesystem::temp_directory_path() / ("ps2x-iop-cdvd-search-" + suffix);
        const std::filesystem::path movieDirectory = root / "MOVIE";
        const std::filesystem::path moviePath = movieDirectory / "OPENING.PSS";
        std::error_code error;
        std::filesystem::create_directories(movieDirectory, error);
        if (!expect(!error, "could not create the temporary CD root"))
            return false;
        {
            std::ofstream movie(moviePath, std::ios::binary);
            movie.write("PSS!", 4);
        }

        CdRootHost host(root);
        IopMemory memory;
        IopKernel kernel(memory);
        kernel.reset();
        IopCdvd cdvd(host, memory, kernel);
        cdvd.reset();

        constexpr uint32_t resultAddress = 0x2400u;
        constexpr uint32_t pathAddress = 0x2480u;
        const char path[] = "cdrom0:\\movie\\opening.pss;1";
        (void)memory.writeRam(pathAddress, path, sizeof(path));

        IopCpuState cpu{};
        cpu.gpr[4] = resultAddress;
        cpu.gpr[5] = pathAddress;
        const bool handled = cdvd.dispatchImport(10u, cpu);
        const bool passed =
            expect(handled, "cdvdman:10 was not handled") &&
            expect(cpu.gpr[2] == 1u, "sceCdSearchFile did not find a case-insensitive ISO path") &&
            expect(memory.read32(resultAddress) >= 20u, "sceCdSearchFile returned an invalid LSN") &&
            expect(memory.read32(resultAddress + 4u) == 4u, "sceCdSearchFile returned the wrong size") &&
            expect(memory.readString(resultAddress + 8u, 16u) == "OPENING.PSS",
                   "sceCdSearchFile returned the wrong file name");

        std::filesystem::remove_all(root, error);
        return passed;
    }

    bool testCdvdDiscImages()
    {
        namespace fs = std::filesystem;
        using namespace disc_test;
        const auto folder = fs::temp_directory_path() / ("ps2-iop-disc-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directory(folder);
        struct Cleanup { fs::path p; ~Cleanup() { std::error_code ec; fs::remove_all(p, ec); } } cleanup{folder};
        write(folder / "dual.iso", iso(volume));
        write(folder / "data.bin", bin(iso(), 2));
        text(folder / "disc.cue", "FILE data.bin BINARY\nTRACK 01 MODE2/2352\nINDEX 01 00:00:00\n");
        text(folder / "loose.txt", "loose");

        CdRootHost host(folder);
        IopMemory memory;
        IopKernel kernel(memory);
        kernel.reset();
        IopCdvd cdvd(host, memory, kernel);
        const auto call = [&](uint16_t ordinal, uint32_t a0 = 0, uint32_t a1 = 0, uint32_t a2 = 0)
        {
            IopCpuState cpu{};
            cpu.gpr[4] = a0;
            cpu.gpr[5] = a1;
            cpu.gpr[6] = a2;
            return cdvd.dispatchImport(ordinal, cpu) ? cpu.gpr[2] : UINT32_MAX;
        };
        constexpr uint32_t result = 0x2400, path = 0x2480;
        const uint32_t buf = memory.allocate(sector);
        if (!expect(buf != 0, "allocate IOP transfer buffer")) return false;
        const auto search = [&](uint16_t ordinal, const char *name, unsigned layer = 0)
        {
            memory.writeRam(path, name, std::strlen(name) + 1);
            return call(ordinal, result, path, layer);
        };
        const auto setImage = [&](const char *name)
        {
            const auto bytes = (folder / name).u8string();
            host.image.assign(bytes.begin(), bytes.end());
        };
        setImage("dual.iso");
        if (!expect(call(12) == 0x14 && call(50, static_cast<uint32_t>(-22)) == 1, "DVD media and layer control") ||
            !expect(call(83, buf, buf + 4) == 1 && memory.read32(buf) == 1 && memory.read32(buf + 4) == volume, "DVD9 geometry") ||
            !expect(search(10, "cdrom0:\\Dir\\Same.bin;1") == 1 && memory.read32(result) == payload &&
                    memory.readString(result + 8, 16) == "SAME.BIN;1", "plain search selects layer zero") ||
            // cdvdman's sceCdlFILE date: {flags, second, minute, hour, day, month, year (u16)} from the record.
            !expect(memory.read8(result + 24) == 0 && memory.read8(result + 25) == 30 && memory.read8(result + 26) == 45 &&
                    memory.read8(result + 27) == 13 && memory.read8(result + 28) == 8 && memory.read8(result + 29) == 12 &&
                    memory.read8(result + 30) == 0xEA && memory.read8(result + 31) == 0x07, "record date") ||
            !expect(search(84, "dir/same.bin", 1) == 1 && memory.read32(result) == volume + payload &&
                    memory.read32(result + 4) == 37, "layer one duplicate") ||
            !expect(search(84, "dir/same.bin", 0) == 1 && memory.read32(result) == payload, "layer zero duplicate") ||
            !expect(search(84, "DIR", 1) == 1 && memory.read8(result + 24) == 2, "IOP directory flag") ||
            !expect(search(10, "loose.txt") == 0, "mounted image hides the loose root"))
            return false;

        cdvd.changeMedia();
        if (!expect(fs::remove(folder / "dual.iso"), "changeMedia releases the old image")) return false;
        setImage("disc.cue");
        if (!expect(call(12) == 0x12 && call(83, buf, buf + 4) == 1 &&
                    memory.read32(buf) == 0 && memory.read32(buf + 4) == 0, "CD media and geometry") ||
            !expect(call(6, payload, 1, buf) == 1 && memory.read8(buf) == 0xa1, "2352-byte BIN user data") ||
            !expect(call(6, volume, 1, buf) == 0, "image read failures do not use the loose root"))
            return false;
        cdvd.reset();
        if (!expect(fs::remove(folder / "data.bin"), "reset releases CUE backing file")) return false;
        host.shared = std::make_shared<Ps2DiscImage>();
        write(folder / "shared.chd", chd(iso()));
        if (!expect(host.shared->open(folder / "shared.chd"), "shared CHD")) return false;
        if (!expect(call(6, payload, 1, buf) == 1, "shared host image takes priority")) return false;
        const auto hits = host.shared->cacheStats().hits;
        return expect(call(6, payload, 1, buf) == 1 && host.shared->cacheStats().hits == hits + 1,
                      "cdvdman uses the host's hunk cache");
    }

    bool testTimrmanPeriodicCallback()
    {
        IopTimrman timrman;
        timrman.reset();
        IopCpuState cpu{};

        cpu.gpr[4] = 1u; // SYSCLK
        cpu.gpr[5] = 32u;
        cpu.gpr[6] = 1u;
        if (!expect(timrman.dispatchImport(4u, cpu, 100u), "AllocHardTimer was not handled") ||
            !expect(static_cast<int32_t>(cpu.gpr[2]) > 0, "AllocHardTimer did not allocate a 32-bit timer"))
            return false;
        const uint32_t timerId = cpu.gpr[2];

        cpu = {};
        cpu.gpr[4] = timerId;
        cpu.gpr[5] = 100u;
        cpu.gpr[6] = 0x12340u;
        cpu.gpr[7] = 0x45670u;
        cpu.gpr[28] = 0x89AB0u;
        if (!expect(timrman.dispatchImport(20u, cpu, 100u), "SetTimerHandler was not handled") ||
            !expect(cpu.gpr[2] == 0u, "SetTimerHandler failed"))
            return false;

        cpu = {};
        cpu.gpr[4] = timerId;
        cpu.gpr[5] = 1u;
        cpu.gpr[6] = 0u;
        cpu.gpr[7] = 1u;
        if (!expect(timrman.dispatchImport(22u, cpu, 100u), "SetupHardTimer was not handled") ||
            !expect(cpu.gpr[2] == 0u, "SetupHardTimer failed"))
            return false;

        cpu = {};
        cpu.gpr[4] = timerId;
        if (!expect(timrman.dispatchImport(23u, cpu, 100u), "StartHardTimer was not handled") ||
            !expect(cpu.gpr[2] == 0u, "StartHardTimer failed") ||
            !expect(timrman.nextEventCycle(1000u) == 200u, "timer compare was scheduled at the wrong cycle"))
            return false;

        RecordingExecutor executor;
        executor.callbackResult = 100u;
        timrman.serviceDue(199u, executor);
        if (!expect(executor.calls == 0u, "timer callback ran too early"))
            return false;
        timrman.serviceDue(200u, executor);
        return expect(executor.calls == 1u, "timer callback did not run") &&
               expect(executor.lastAddress == 0x12340u, "timer called the wrong handler") &&
               expect(executor.lastArgument == 0x45670u, "timer passed the wrong common argument") &&
               expect(executor.lastGp == 0x89AB0u, "timer callback lost the registering module GP") &&
               expect(timrman.nextEventCycle(1000u) == 300u, "timer callback return did not rearm compare");
    }

    bool testSysmemUnifiedPool()
    {
        NullHost host;
        IopMemory memory;
        IopSysmem sysmem(host, memory);
        const auto call = [&](uint16_t ordinal, uint32_t a0 = 0u, uint32_t a1 = 0u, uint32_t a2 = 0u) -> uint32_t
        {
            IopCpuState cpu{};
            cpu.gpr[4] = a0;
            cpu.gpr[5] = a1;
            cpu.gpr[6] = a2;
            if (!sysmem.dispatchImport(ordinal, cpu))
                return 0xDEAD0000u;
            return cpu.gpr[2];
        };

        constexpr uint32_t kArenaSize = IopMemory::HeapLimit - IopMemory::HeapBase;
        if (!expect(IopMemory::HeapBase == 0x00010000u && kArenaSize == 0x001E0000u,
                    "Unified IOP arena must span 0x00010000..0x001F0000 (1,920 KB)") ||
            !expect(call(7u) == kArenaSize && call(8u) == kArenaSize,
                    "Empty IOP sysmem reported wrong free memory"))
            return false;

        // ALLOC_FIRST starts at HeapBase (0x10000); ALLOC_LAST allocates from HeapLimit downward.
        const uint32_t low = call(4u, 0u, 0x10000u, 0u);
        const uint32_t high = call(4u, 1u, 0x20000u, 0u);
        if (!expect(low == IopMemory::HeapBase, "ALLOC_FIRST did not start at unified HeapBase") ||
            !expect(high == IopMemory::HeapLimit - 0x20000u, "ALLOC_LAST did not allocate from HeapLimit downward"))
            return false;

        // ALLOC_ADDR accepts KSEG0 addresses and rejects overlapping reservations.
        const uint32_t mid = call(4u, 2u, 0x10000u, 0x80080000u);
        const uint32_t overlap = call(4u, 2u, 0x1000u, 0x00084000u);
        if (!expect(mid == 0x00080000u && overlap == 0u, "ALLOC_ADDR KSEG0 normalization or overlap check failed"))
            return false;

        // QueryBlockTopAddress / QueryBlockSize normalize KSEG0 pointers.
        if (!expect(call(9u, 0x80081234u) == 0x00080000u && call(10u, 0x80081234u) == 0x10000u,
                    "QueryBlockTopAddress/Size did not normalize KSEG0 address"))
            return false;

        // Fragmented arena: total free exceeds max contiguous free (gap below 0x80000 is 0x60000; gap above is 0x140000).
        const uint32_t maxFree = call(7u);
        const uint32_t totalFree = call(8u);
        if (!expect(maxFree == 0x140000u && totalFree == 0x1A0000u,
                    "QueryMaxFreeMemSize vs QueryTotalFreeMemSize mismatch on fragmented pool"))
            return false;

        // Oversized and invalid-mode allocations must fail cleanly without uint32 wraparound.
        if (!expect(call(4u, 0u, 0xFFFFFFF0u, 0u) == 0u && call(4u, 3u, 0x100u, 0u) == 0u,
                    "Oversized or invalid-mode AllocSysMemory succeeded"))
            return false;

        // FreeSysMemory accepts KSEG0 addresses and restores full contiguous capacity.
        if (!expect(call(5u, mid | 0x80000000u) == 0u && call(5u, high) == 0u && call(5u, low) == 0u,
                    "FreeSysMemory failed on valid/KSEG0 allocations") ||
            !expect(call(7u) == kArenaSize && call(8u) == kArenaSize,
                    "FreeSysMemory did not restore full unified arena"))
            return false;

        // Large allocation > old 832 KB (0xD0000) wall must succeed cleanly.
        const uint32_t large = call(4u, 0u, 0x160000u, 0u);
        return expect(large == IopMemory::HeapBase, "Unified IOP pool could not satisfy >1.3 MB allocation") &&
               expect(call(5u, large) == 0u, "Could not free large unified IOP allocation");
    }
}

int main()
{
    if (!testLoadcoreRebootLibraryMode() || !testCdvdSpecialControl() || !testCdvdSearchFile() ||
        !testCdvdDiscImages() || !testTimrmanPeriodicCallback() || !testSysmemUnifiedPool())
        return 1;
    std::cout << "ps2xIOP import tests passed\n";
    return 0;
}
