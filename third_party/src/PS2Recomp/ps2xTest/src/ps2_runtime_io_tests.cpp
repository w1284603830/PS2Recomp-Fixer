#include "MiniTest.h"
#include "ps2_disc.h"
#include "ps2_iop_host.h"
#include "Kernel/Stubs/CD.h"
#include "../../ps2xIOP/tests/disc_test_image.h"
#include "ps2_runtime.h"
#include "ps2_syscalls.h"
#include "ps2_stubs.h"
#include "ps2_host_os.h"
#include "ps2_exit_after.h"
#include "ps2_pgo.h"
#include "ps2x/iop/ps2_cdvd.h"
#include "ps2x/iop/iop_subsystem.h"
#include "runtime/ee_scheduler.h"

#include <atomic>
#include <thread>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>
#include <cstring>
#include <chrono>
#include <cstdlib>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <set>
#include <stdexcept>

using namespace ps2_syscalls;

namespace
{
    // Guest memory address ranges for test data
    constexpr uint32_t GUEST_STRING_AREA_START = 0x1000;
    constexpr uint32_t GUEST_BUFFER_AREA_START = 0x2000;
    constexpr uint32_t GUEST_STACK_AREA_START = 0x6000;
    constexpr uint32_t GUEST_MC_SYNC_CMD_ADDR = GUEST_BUFFER_AREA_START + 0x1C00;
    constexpr uint32_t GUEST_MC_SYNC_RESULT_ADDR = GUEST_BUFFER_AREA_START + 0x1C04;
    constexpr uint32_t GUEST_MC_TABLE_ADDR = GUEST_BUFFER_AREA_START + 0x2000;
    
    // Common file I/O flag combinations
    constexpr uint32_t PS2_FIO_WRITE_CREATE_TRUNC = 
        PS2_FIO_O_WRONLY | PS2_FIO_O_CREAT | PS2_FIO_O_TRUNC;

    struct SceMcStDateTime
    {
        uint8_t resv2;
        uint8_t sec;
        uint8_t min;
        uint8_t hour;
        uint8_t day;
        uint8_t month;
        uint16_t year;
    };

    struct SceMcTblGetDir
    {
        SceMcStDateTime create;
        SceMcStDateTime modify;
        uint32_t fileSizeByte;
        uint16_t attrFile;
        uint16_t reserve1;
        uint32_t reserve2;
        uint32_t pdaAplNo;
        char entryName[32];
    };

    static_assert(sizeof(SceMcTblGetDir) == 64, "sceMcTblGetDir size mismatch");

    struct GuestIoStat
    {
        uint32_t mode;
        uint32_t attr;
        uint32_t size;
        uint8_t ctime[8];
        uint8_t atime[8];
        uint8_t mtime[8];
        uint32_t hisize;
    };

    static_assert(sizeof(GuestIoStat) == 40u);

    void setRegU32(R5900Context &ctx, int reg, uint32_t value)
    {
        ctx.r[reg] = _mm_set_epi64x(0, static_cast<int64_t>(value));
    }

    int32_t getRegS32(const R5900Context *ctx, int reg)
    {
        return static_cast<int32_t>(::getRegU32(ctx, reg));
    }

    void writeGuestString(uint8_t *rdram, uint32_t addr, const std::string &value)
    {
        std::memcpy(rdram + addr, value.c_str(), value.size() + 1);
    }

    void writeGuestU32(uint8_t *rdram, uint32_t addr, uint32_t value)
    {
        std::memcpy(rdram + addr, &value, sizeof(value));
    }

    int32_t readGuestS32(const uint8_t *rdram, uint32_t addr)
    {
        int32_t value = 0;
        std::memcpy(&value, rdram + addr, sizeof(value));
        return value;
    }

    uint32_t readGuestU32(const uint8_t *rdram, uint32_t addr)
    {
        uint32_t value = 0;
        std::memcpy(&value, rdram + addr, sizeof(value));
        return value;
    }

    void clearContext(R5900Context &ctx)
    {
        std::memset(&ctx, 0, sizeof(ctx));
    }

    int32_t syncMc(std::vector<uint8_t> &rdram, int32_t *cmdOut = nullptr)
    {
        R5900Context syncCtx{};
        setRegU32(syncCtx, 4, 0u);
        setRegU32(syncCtx, 5, GUEST_MC_SYNC_CMD_ADDR);
        setRegU32(syncCtx, 6, GUEST_MC_SYNC_RESULT_ADDR);
        ps2_stubs::sceMcSync(rdram.data(), &syncCtx, nullptr);

        if (cmdOut)
        {
            *cmdOut = readGuestS32(rdram.data(), GUEST_MC_SYNC_CMD_ADDR);
        }
        return readGuestS32(rdram.data(), GUEST_MC_SYNC_RESULT_ADDR);
    }

    struct TempPaths
    {
        std::filesystem::path base;
        std::filesystem::path mcRoot;
        std::filesystem::path cdRoot;

        ~TempPaths()
        {
            std::error_code ec;
            std::filesystem::remove_all(base, ec);
        }
    };

    TempPaths makeTempPaths()
    {
        TempPaths paths;
        const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        paths.base = std::filesystem::temp_directory_path()
                   / ("ps2recomp-mc0-" + std::to_string(now));
        paths.mcRoot = paths.base / "mcroot";
        paths.cdRoot = paths.base / "cdroot";
        std::filesystem::create_directories(paths.mcRoot);
        std::filesystem::create_directories(paths.cdRoot);
        return paths;
    }

    struct TestContext
    {
        TempPaths paths;
        std::vector<uint8_t> rdram;
        R5900Context ctx;
        PS2Runtime runtime;

        TestContext() : paths(makeTempPaths()), rdram(PS2_RAM_SIZE, 0)
        {
            PS2Runtime::IoPaths ioPaths;
            ioPaths.elfDirectory = paths.cdRoot;
            ioPaths.hostRoot = paths.cdRoot;
            ioPaths.cdRoot = paths.cdRoot;
            ioPaths.mcRoot = paths.mcRoot;
            PS2Runtime::setIoPaths(ioPaths);
        }
        ~TestContext() { ps2_stubs::sceMcEnd(rdram.data(), &ctx, nullptr); }
    };

    namespace fs = std::filesystem;

    struct ScopedTestEnv
    {
        const char *name;
        std::optional<std::string> before;
        ScopedTestEnv(const char *key, const char *value) : name(key)
        {
            if (const char *old = std::getenv(key))
                before = old;
            set(value);
        }
        void set(const char *value)
        {
#ifdef _WIN32
            _putenv_s(name, value ? value : "");
#else
            if (value)
                setenv(name, value, 1);
            else
                unsetenv(name);
#endif
        }
        ~ScopedTestEnv() { set(before ? before->c_str() : nullptr); }
    };

    std::string mcContents(const fs::path &path)
    {
        std::ifstream input(path, std::ios::binary);
        if (!input)
            throw std::runtime_error("could not open expected memory card file");
        return {std::istreambuf_iterator<char>(input), {}};
    }

    struct McTest : TestContext
    {
        ScopedTestEnv locking{"PS2_MC_LOCK", "1"};
        ScopedTestEnv cut{"PS2_TEST_CUT_BEFORE_RENAME", "0"};
        static constexpr int pathAddr = GUEST_STRING_AREA_START;
        static constexpr int dataAddr = GUEST_BUFFER_AREA_START;
        using Command = decltype(&ps2_stubs::sceMcOpen);

        McTest() { ps2_stubs::sceMcInit(rdram.data(), &ctx, nullptr); }

        void bind(const fs::path &root)
        {
            auto io = PS2Runtime::getIoPaths();
            paths.mcRoot = root;
            io.mcRoot = root;
            PS2Runtime::setIoPaths(io);
            ps2_stubs::sceMcInit(rdram.data(), &ctx, nullptr);
        }

        int call(Command command, std::initializer_list<int> args)
        {
            clearContext(ctx);
            int reg = 4;
            for (int arg : args)
                setRegU32(ctx, reg++, static_cast<uint32_t>(arg));
            command(rdram.data(), &ctx, nullptr);
            writeGuestU32(rdram.data(), GUEST_MC_SYNC_RESULT_ADDR, 0x7fffffff);
            return syncMc(rdram);
        }

        int open(const std::string &name, int flags, int port = 0)
        {
            writeGuestString(rdram.data(), pathAddr, name);
            return call(ps2_stubs::sceMcOpen, {port, 0, pathAddr, flags});
        }

        int write(int fd, std::string_view bytes)
        {
            std::memcpy(rdram.data() + dataAddr, bytes.data(), bytes.size());
            return call(ps2_stubs::sceMcWrite, {fd, dataAddr, static_cast<int>(bytes.size())});
        }

        int close(int fd) { return call(ps2_stubs::sceMcClose, {fd}); }

        void save(TestCase &t, const std::string &name, const std::string &bytes)
        {
            const int fd = open(name, PS2_FIO_WRITE_CREATE_TRUNC);
            t.IsTrue(fd >= 0, "open for overwrite");
            t.Equals(write(fd, bytes), static_cast<int>(bytes.size()), "write all save bytes");
            t.Equals(close(fd), 0, "publish the save on close");
        }
    };

    constexpr uint32_t kDraw = 0x100000, kAfterDraw = kDraw + 4, kClock = kDraw + 8, kInterruptDraw = kDraw + 12;
    constexpr uint32_t kDisplay1 = 0x12000070, kDisplay2 = 0x12000090;
    enum class PaceGame { Flip, Copy, Film, Interrupt, Off };
    struct PaceTrace
    {
        PaceGame mode{};
        std::vector<uint64_t> pictures, heldAt;
        bool registersPreserved = true, statusHidden = true, workFiltered = true;
    };
    PaceTrace paceTrace;

    void flipDisplay(PS2Memory &memory)
    {
        // Alternate between 64-bit writes to DISPFB1 and high-dword writes to DISPFB2.
        if (paceTrace.pictures.size() % 2)
            memory.write64(kDisplay1, memory.read64(kDisplay1) ^ 0x40u);
        else
            memory.write32(kDisplay2 + 4, memory.read32(kDisplay2 + 4) ^ 1u);
    }

    void submitCopy(PS2Runtime &runtime)
    {
        auto &memory = runtime.memory();
        auto &ee = runtime.eeScheduler();
        const auto before = ee.picturePaceCounters().pictures;
        const auto send = [&](GifPathId path, const uint64_t *words, uint32_t bytes) {
            memory.submitGifPacket(path, reinterpret_cast<const uint8_t *>(words), bytes);
        };
        const uint64_t ad = 1ull << 60 | 1ull << 15 | 1;
        const uint64_t work[] = {ad, 0xE, 0x70, 0x4C};
        // IMAGE pixels and REGLIST values deliberately look like a FRAME write.
        const uint64_t image[] = {2ull << 58 | 2, 0, ad, 0xE, 0x46, 0x4C};
        const uint64_t reglist[] = {ad | 1ull << 58, 0xE, 0x46, 0x4D};
        send(GifPathId::Path3, image, 16);
        send(GifPathId::Path3, image + 2, 32);
        send(GifPathId::Path1, reglist, sizeof(reglist));
        send(GifPathId::Path2, work, sizeof(work));
        // Zero NREG encodes 16. Only the second of these PACKED descriptors is A+D.
        uint64_t mixed[34] = {1ull << 15 | 1, 0xE0, 0x46, 0x4C, 0x46, 0x4D};
        send(GifPathId::Path2, mixed, 32);
        send(GifPathId::Path1, work, sizeof(work));
        paceTrace.workFiltered &= before == ee.picturePaceCounters().pictures;
        send(GifPathId::Path2, mixed + 4, sizeof(mixed) - 32);
        const uint64_t front[] = {ad, 0xE, 0x46, 0x4C};
        send(GifPathId::Path3, front, sizeof(front));
    }

    void paceDraw(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        auto &ee = runtime->eeScheduler();
        auto &memory = runtime->memory();
        paceTrace.pictures.push_back(ee.currentVSyncTick());
        setRegU32(*ctx, 2, 0x23456789u); // a pacing hold has no guest syscall return value
        ctx->pc = kAfterDraw;
        if (paceTrace.mode == PaceGame::Interrupt)
        {
            GuestInvocation irq;
            irq.context.pc = kInterruptDraw;
            ee.invokeCurrent(std::move(irq));
        }
        const auto count = ee.picturePaceCounters().pictures;
        memory.write64(kDisplay1, memory.read64(kDisplay1));
        memory.write32(kDisplay2 + 4, memory.read32(kDisplay2 + 4));
        paceTrace.workFiltered &= ee.picturePaceCounters().pictures == count;
        if (paceTrace.mode == PaceGame::Copy)
            submitCopy(*runtime);
        else
            flipDisplay(memory);
    }

    void afterPaceDraw(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        auto &ee = runtime->eeScheduler();
        const uint64_t tick = ee.currentVSyncTick();
        paceTrace.registersPreserved &= ::getRegU32(ctx, 2) == 0x23456789u;
        if (paceTrace.mode == PaceGame::Film)
        {
            if (tick == 4) ee.noteIpuDecoderWork();
            // Refresh the film window via actual IPU_CMD MMIO before it expires.
            if (tick == 7 || tick == 10 || tick == 13 || tick == 16)
            {
                const uint32_t commands[] = {7, 3, 2, 1}; // CSC, VDEC, BDEC, IDEC
                runtime->memory().write32(0x10002000u, commands[(tick - 7) / 3] << 28);
            }
        }
        if (paceTrace.pictures.size() >= 26) { ee.requestStop(); return; }
        ctx->pc = kDraw;
        // A flip happens at VBlank. A copy finishes in the preceding refresh.
        if (paceTrace.mode != PaceGame::Copy || tick == paceTrace.pictures.back())
            ee.waitVSync(tick);
    }

    void paceClock(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        auto &ee = runtime->eeScheduler();
        const GuestThread *main = ee.thread(EeScheduler::kMainThreadId);
        if (main->wait.reason == EeWaitReason::Pace)
        {
            paceTrace.heldAt.push_back(ee.currentVSyncTick());
            const auto visibleAs = [&](int status) {
                setRegU32(*ctx, 4, main->id);
                setRegU32(*ctx, 5, GUEST_BUFFER_AREA_START);
                return dispatchNumericSyscall(0x30, rdram, ctx, runtime) && getRegS32(ctx, 2) == 0 &&
                       readGuestS32(rdram, GUEST_BUFFER_AREA_START) == status &&
                       readGuestU32(rdram, GUEST_BUFFER_AREA_START + 0x24) == 0 &&
                       readGuestU32(rdram, GUEST_BUFFER_AREA_START + 0x28) == 0;
            };
            paceTrace.statusHidden &= main->invocations.empty() && visibleAs(0x02);
            ee.suspendThread(main->id, true);
            paceTrace.statusHidden &= visibleAs(0x08);
            ee.resumeThread(main->id, true);
        }
        if (main->status == EeThreadStatus::Waiting)
            ee.postEvent({EeEventType::VBlankStart});
        ee.transferIfRequested(false);
    }

    void runPaceGame(TestCase &test, PaceGame mode)
    {
        ScopedTestEnv fallback("DOD_PACE", nullptr);
        ScopedTestEnv setting("PS2_PACE", mode == PaceGame::Off ? nullptr : mode == PaceGame::Copy ? "30 copy" : "30");
        PS2Runtime runtime;
        auto &memory = runtime.memory();
        test.IsTrue(memory.initialize(), "allocate EE memory");
        auto &ee = runtime.eeScheduler();
        R5900Context ctx{};
        ctx.pc = kDraw;
        ee.configurePicturePace({1, ps2pace::Sign::Flip});
        memory.write64(0x12000000u, 1);
        memory.write64(kDisplay1, 0x46);
        memory.write64(kDisplay2, 0x70);
        // The normal session reset reads the environment and starts counting guest draws.
        ee.reset(memory.getRDRAM(), ctx);
        runtime.registerFunction(kDraw, paceDraw);
        runtime.registerFunction(kAfterDraw, afterPaceDraw);
        runtime.registerFunction(kInterruptDraw, [](uint8_t *, R5900Context *irq, PS2Runtime *rt) {
            flipDisplay(rt->memory());
            irq->pc = 0;
        });
        runtime.registerFunction(kClock, paceClock);
        const int clock = ee.createThread(EeThreadCreateParams{0, kClock, 0x20000, 0x400, 0, 50, 0});
        test.Equals(ee.startThread(clock, 0, ctx, true), 0, "start VBlank driver");
        paceTrace = {};
        paceTrace.mode = mode;
        ee.run();
        const auto counts = ee.picturePaceCounters();
        test.IsTrue(paceTrace.registersPreserved && paceTrace.statusHidden, "guest registers and ReferThreadStatus ABI");
        test.IsTrue(paceTrace.workFiltered, "unchanged DISPFB, work buffers, other GIF formats and descriptors are ignored");
        test.Equals(paceTrace.pictures.size(), size_t{26}, "guest completed every picture");
        if (mode == PaceGame::Off)
        {
            test.Equals(counts.holds, uint64_t{0}, "unset pace never holds");
            test.Equals(counts.pictures, uint64_t{0}, "off installs no watchers");
        }
        else
        {
            test.Equals(counts.pictures, uint64_t{26}, "one sign counted per guest picture");
            test.IsTrue(counts.holds > 0 && !paceTrace.heldAt.empty(), "observed a real pending scheduler wait");
        }
        bool recovered = false;
        for (size_t i = 2; i < paceTrace.pictures.size(); ++i)
        {
            const uint64_t tick = paceTrace.pictures[i];
            const uint64_t gap = tick - paceTrace.pictures[i - 1];
            if (mode == PaceGame::Film && tick >= 5 && tick <= 21)
            {
                if (tick > 5) test.Equals(gap, uint64_t{1}, "IPU film advances on consecutive fields");
            }
            else
            {
                test.Equals(gap, uint64_t{mode == PaceGame::Off ? 1u : 2u}, "guest picture cadence in VBlanks");
                recovered |= tick > 21;
            }
        }
        if (mode == PaceGame::Film)
        {
            for (auto tick : paceTrace.heldAt)
                test.IsTrue(tick < 5 || tick >= 21, "no hold inside the decoder window");
            test.IsTrue(recovered, "holds resume after decoder stops");
        }
        setting.set(nullptr);
        ee.reset(memory.getRDRAM(), ctx);
        flipDisplay(memory);
        test.Equals(ee.picturePaceCounters().pictures, uint64_t{0}, "reset clears counters and rereads environment");
    }
}

void register_ps2_runtime_io_tests()
{
    MiniTest::Case("PS2RuntimeIO", [](TestCase &tc)
    {
        tc.Run("picture pace flip cadence and guest-ready status", [](TestCase &t) { runPaceGame(t, PaceGame::Flip); });
        tc.Run("picture pace PACKED copies into shown buffer", [](TestCase &t) { runPaceGame(t, PaceGame::Copy); });
        tc.Run("picture pace IPU film bypass and recovery", [](TestCase &t) { runPaceGame(t, PaceGame::Film); });
        tc.Run("picture pace defers interrupt-originated holds", [](TestCase &t) { runPaceGame(t, PaceGame::Interrupt); });
        tc.Run("picture pace defaults off", [](TestCase &t) { runPaceGame(t, PaceGame::Off); });

        tc.Run("exit-after limits parse strictly and stop at the first limit reached", [](TestCase &t)
        {
            using ps2x::ExitAfter;
            ScopedTestEnv seconds("PS2_EXIT_AFTER_SECONDS", nullptr), fields("PS2_EXIT_AFTER_FIELDS", nullptr);
            ScopedTestEnv dodSeconds("DOD_EXIT_AFTER_SECONDS", nullptr), dodFields("DOD_EXIT_AFTER_FIELDS", nullptr);
            t.IsFalse(ExitAfter::fromEnvironment().enabled(), "unset: no limit");

            for (const char *bad : {"", "0", "-5", "abc", "12x", "inf", "nan"})
            {
                seconds.set(bad);
                fields.set(bad);
                t.IsFalse(ExitAfter::fromEnvironment().enabled(), std::string("malformed or non-positive '") + bad + "' is off");
            }
            fields.set("-1");
            t.Equals(ExitAfter::fromEnvironment().fields, uint64_t{0}, "a negative field count is off, not a huge one");

            seconds.set("95.5");
            fields.set(nullptr);
            ExitAfter bySeconds = ExitAfter::fromEnvironment();
            t.IsTrue(bySeconds.enabled() && bySeconds.seconds == 95.5 && bySeconds.fields == 0, "seconds only");
            t.IsTrue(bySeconds.reached(95.4, 1000000).empty(), "fields do not count when only seconds is set");
            t.Equals(bySeconds.reached(95.5, 0), std::string("95.5 s"), "seconds limit reached");

            seconds.set(nullptr);
            dodFields.set("5700");
            ExitAfter byFields = ExitAfter::fromEnvironment();
            t.IsTrue(byFields.seconds == 0.0 && byFields.fields == 5700u, "the DOD_ name works as for every PS2_ switch");
            t.IsTrue(byFields.reached(1.0e6, 5699).empty(), "seconds do not count when only fields is set");
            t.Equals(byFields.reached(0.0, 5700), std::string("5700 fields"), "field limit reached");

            fields.set("600");
            seconds.set("30");
            ExitAfter both = ExitAfter::fromEnvironment();
            t.Equals(both.fields, uint64_t{600}, "the PS2_ name wins over the DOD_ one");
            t.IsTrue(both.reached(29.9, 599).empty(), "neither limit reached");
            t.Equals(both.reached(12.0, 600), std::string("600 fields"), "fields first");
            t.Equals(both.reached(30.0, 10), std::string("30.0 s"), "seconds first");
        });

        tc.Run("PGO flush writes a profile only in an instrumented build", [](TestCase &t)
        {
            // Non-instrumented builds: a no-op. PS2X_PGO=GENERATE builds: writes the .profraw (LLVM_PROFILE_FILE).
            t.Equals(ps2x::pgoFlush(), ps2x::pgoInstrumented(), "pgoFlush succeeds exactly when the build is instrumented");
        });

        tc.Run("ROM0 ROMVER is exposed as the 14-byte firmware pseudo-file", [](TestCase &t)
        {
            TestContext test;
            constexpr uint32_t kPathAddr = GUEST_STRING_AREA_START;
            constexpr uint32_t kBufferAddr = GUEST_BUFFER_AREA_START;
            constexpr char kExpectedRomVersion[] = "0200AC20040614";
            static_assert(sizeof(kExpectedRomVersion) - 1u == 14u);

            writeGuestString(test.rdram.data(), kPathAddr, "rom0:ROMVER");
            std::memset(test.rdram.data() + kBufferAddr, 0xA5, 16u);
            setRegU32(test.ctx, 4, kPathAddr);
            setRegU32(test.ctx, 5, PS2_FIO_O_RDONLY);
            fioOpen(test.rdram.data(), &test.ctx, &test.runtime);
            const int32_t fd = getRegS32(&test.ctx, 2);
            t.IsTrue(fd >= 0, "fioOpen should recognize rom0:ROMVER without a host file");

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, kBufferAddr);
            setRegU32(test.ctx, 6, 14u);
            fioRead(test.rdram.data(), &test.ctx, &test.runtime);
            t.Equals(getRegS32(&test.ctx, 2), 14, "fioRead should return the complete ROMVER payload");
            t.IsTrue(std::memcmp(test.rdram.data() + kBufferAddr,
                                 kExpectedRomVersion,
                                 sizeof(kExpectedRomVersion) - 1u) == 0,
                     "ROMVER should use the normal consumer-console format");
            t.Equals(static_cast<uint32_t>(test.rdram[kBufferAddr + 14u]), 0xA5u,
                     "ROMVER reads must not append a terminator");

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            fioClose(test.rdram.data(), &test.ctx, &test.runtime);
            t.Equals(getRegS32(&test.ctx, 2), 0, "fioClose should release the ROMVER descriptor");
        });

        tc.Run("ROM0 profiles can extend and override files without a BIOS", [](TestCase &t)
        {
            PS2RomProfile profile;
            profile.id = "runtime-io-test";
            profile.provider = "test-extension";
            profile.matcher.elfName = "rom_profile_test.elf";
            profile.files["CONFIG"] = {'p', 'r', 'o', 'f', 'i', 'l', 'e'};
            profile.files["ROMVER"] = {'9', '9', '9', '9', 'T', '2', '0', '2', '6', '0', '8', '2', '4', 'X'};
            PS2RomDevice::registerProfile(std::move(profile));

            TestContext test;
            std::string error;
            t.IsTrue(test.runtime.romDevice().configure({"rom_profile_test.elf", 0u, 0u}, &error),
                     "a uniquely matched ROM0 profile should configure");
            t.Equals(std::string(test.runtime.romDevice().activeProvider()), std::string("test-extension"),
                     "the selected ROM0 profile should expose its provider");

            constexpr uint32_t kPathAddr = GUEST_STRING_AREA_START;
            constexpr uint32_t kBufferAddr = GUEST_BUFFER_AREA_START;
            writeGuestString(test.rdram.data(), kPathAddr, "rom0:CONFIG");
            setRegU32(test.ctx, 4, kPathAddr);
            setRegU32(test.ctx, 5, PS2_FIO_O_RDONLY);
            fioOpen(test.rdram.data(), &test.ctx, &test.runtime);
            const int32_t fd = getRegS32(&test.ctx, 2);
            t.IsTrue(fd >= 0, "a profile-provided ROM0 file should open through normal FileIO");

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, kBufferAddr);
            setRegU32(test.ctx, 6, 7u);
            fioRead(test.rdram.data(), &test.ctx, &test.runtime);
            t.Equals(getRegS32(&test.ctx, 2), 7, "profile-provided ROM0 bytes should be readable");
            t.IsTrue(std::memcmp(test.rdram.data() + kBufferAddr, "profile", 7u) == 0,
                     "ROM0 profile contents should reach the guest unchanged");

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            fioClose(test.rdram.data(), &test.ctx, &test.runtime);
        });

        tc.Run("ROM0 uses VFS stat and per-runtime descriptors", [](TestCase &t)
        {
            TestContext owner;
            TestContext other;
            constexpr uint32_t kPathAddr = GUEST_STRING_AREA_START;
            constexpr uint32_t kBufferAddr = GUEST_BUFFER_AREA_START;
            constexpr uint32_t kStatAddr = GUEST_BUFFER_AREA_START + 0x100u;
            writeGuestString(owner.rdram.data(), kPathAddr, "rom0:ROMVER");

            setRegU32(owner.ctx, 4, kPathAddr);
            setRegU32(owner.ctx, 5, PS2_FIO_O_RDONLY);
            fioOpen(owner.rdram.data(), &owner.ctx, &owner.runtime);
            const int32_t fd = getRegS32(&owner.ctx, 2);
            t.IsTrue(fd >= 3, "ROM0 should return a normal VFS descriptor");

            setRegU32(owner.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(owner.ctx, 5, kBufferAddr);
            setRegU32(owner.ctx, 6, 4u);
            fioRead(owner.rdram.data(), &owner.ctx, &other.runtime);
            t.Equals(getRegS32(&owner.ctx, 2), -1,
                     "a descriptor must not leak into a different runtime instance");

            setRegU32(owner.ctx, 4, kPathAddr);
            setRegU32(owner.ctx, 5, kStatAddr);
            fioGetstat(owner.rdram.data(), &owner.ctx, &owner.runtime);
            t.Equals(getRegS32(&owner.ctx, 2), 0, "fioGetstat should see ROM0 virtual files");
            GuestIoStat stat{};
            std::memcpy(&stat, owner.rdram.data() + kStatAddr, sizeof(stat));
            t.Equals(stat.size, 14u, "ROMVER stat should report its exact payload size");
            t.Equals(stat.mode & 0x38u, 0x10u, "ROMVER should be reported as an ioman regular file");

            setRegU32(owner.ctx, 4, static_cast<uint32_t>(fd));
            fioClose(owner.rdram.data(), &owner.ctx, &owner.runtime);
        });

        tc.Run("mc0 directory creation", [](TestCase &t)
        {
            TestContext test;

            const std::string dirPath = "mc0:/SAVEDATA";
            const uint32_t dirAddr = GUEST_STRING_AREA_START;
            writeGuestString(test.rdram.data(), dirAddr, dirPath);

            setRegU32(test.ctx, 4, dirAddr);
            fioMkdir(test.rdram.data(), &test.ctx, &test.runtime);
            
            const int32_t result = getRegS32(&test.ctx, 2);
            t.IsTrue(result >= 0, "fioMkdir should succeed for mc0: directory");

            const std::filesystem::path expected = test.paths.mcRoot / "SAVEDATA";
            t.IsTrue(std::filesystem::exists(expected), 
                "Directory should exist under mcRoot");
            t.IsTrue(std::filesystem::is_directory(expected), 
                "Created path should be a directory");
        });

        tc.Run("mc0 file write operations", [](TestCase &t)
        {
            TestContext test;

            // Setup: create directory first
            const std::string dirPath = "mc0:/SAVEDATA";
            const uint32_t dirAddr = GUEST_STRING_AREA_START;
            writeGuestString(test.rdram.data(), dirAddr, dirPath);
            setRegU32(test.ctx, 4, dirAddr);
            fioMkdir(test.rdram.data(), &test.ctx, &test.runtime);

            // Test: open file for writing
            const std::string filePath = "mc0:/SAVEDATA/test.txt";
            const uint32_t fileAddr = GUEST_STRING_AREA_START + 0x100;
            writeGuestString(test.rdram.data(), fileAddr, filePath);

            setRegU32(test.ctx, 4, fileAddr);
            setRegU32(test.ctx, 5, PS2_FIO_WRITE_CREATE_TRUNC);
            fioOpen(test.rdram.data(), &test.ctx, &test.runtime);
            
            const int32_t fd = getRegS32(&test.ctx, 2);
            t.IsTrue(fd >= 0, "fioOpen should return valid file descriptor");

            // Write payload
            const std::string payload = "hello mc0";
            const uint32_t bufAddr = GUEST_BUFFER_AREA_START;
            std::memcpy(test.rdram.data() + bufAddr, payload.data(), payload.size());

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, bufAddr);
            setRegU32(test.ctx, 6, static_cast<uint32_t>(payload.size()));
            fioWrite(test.rdram.data(), &test.ctx, &test.runtime);
            
            const int32_t bytesWritten = getRegS32(&test.ctx, 2);
            t.Equals(bytesWritten, static_cast<int32_t>(payload.size()), 
                "fioWrite should write all bytes");

            // Close file
            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            fioClose(test.rdram.data(), &test.ctx, &test.runtime);
            
            const int32_t closeResult = getRegS32(&test.ctx, 2);
            t.IsTrue(closeResult >= 0, "fioClose should succeed");

            // Verify on host filesystem
            const std::filesystem::path expectedPath = 
                test.paths.mcRoot / "SAVEDATA" / "test.txt";
            t.IsTrue(std::filesystem::exists(expectedPath), 
                "File should exist under mcRoot");

            std::ifstream in(expectedPath, std::ios::binary);
            std::string readback(
                (std::istreambuf_iterator<char>(in)), 
                std::istreambuf_iterator<char>());
            t.Equals(readback, payload, "File content should match written payload");
        });

        tc.Run("mc0 file read operations", [](TestCase &t)
        {
            TestContext test;

            // Setup: create directory and write file
            const std::string dirPath = "mc0:/SAVEDATA";
            const uint32_t dirAddr = GUEST_STRING_AREA_START;
            writeGuestString(test.rdram.data(), dirAddr, dirPath);
            setRegU32(test.ctx, 4, dirAddr);
            fioMkdir(test.rdram.data(), &test.ctx, &test.runtime);

            const std::string filePath = "mc0:/SAVEDATA/test.txt";
            const uint32_t fileAddr = GUEST_STRING_AREA_START + 0x100;
            writeGuestString(test.rdram.data(), fileAddr, filePath);

            // Write data
            const std::string payload = "hello mc0 read test";
            const uint32_t writeBufAddr = GUEST_BUFFER_AREA_START;
            std::memcpy(test.rdram.data() + writeBufAddr, payload.data(), payload.size());

            setRegU32(test.ctx, 4, fileAddr);
            setRegU32(test.ctx, 5, PS2_FIO_WRITE_CREATE_TRUNC);
            fioOpen(test.rdram.data(), &test.ctx, &test.runtime);
            int32_t fd = getRegS32(&test.ctx, 2);

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, writeBufAddr);
            setRegU32(test.ctx, 6, static_cast<uint32_t>(payload.size()));
            fioWrite(test.rdram.data(), &test.ctx, &test.runtime);

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            fioClose(test.rdram.data(), &test.ctx, &test.runtime);

            // Test: read back via fioRead
            setRegU32(test.ctx, 4, fileAddr);
            setRegU32(test.ctx, 5, PS2_FIO_O_RDONLY);
            fioOpen(test.rdram.data(), &test.ctx, &test.runtime);
            fd = getRegS32(&test.ctx, 2);
            t.IsTrue(fd >= 0, "fioOpen for reading should succeed");

            // Read into different buffer area
            const uint32_t readBufAddr = GUEST_BUFFER_AREA_START + 0x1000;
            std::memset(test.rdram.data() + readBufAddr, 0, payload.size());

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, readBufAddr);
            setRegU32(test.ctx, 6, static_cast<uint32_t>(payload.size()));
            fioRead(test.rdram.data(), &test.ctx, &test.runtime);

            const int32_t bytesRead = getRegS32(&test.ctx, 2);
            t.Equals(bytesRead, static_cast<int32_t>(payload.size()), 
                "fioRead should read all bytes");

            std::string readback(
                reinterpret_cast<const char*>(test.rdram.data() + readBufAddr),
                payload.size()
            );
            t.Equals(readback, payload, "fioRead content should match original");

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            fioClose(test.rdram.data(), &test.ctx, &test.runtime);
        });

        tc.Run("mc0 paths isolated from cdRoot", [](TestCase &t)
        {
            TestContext test;

            const std::string dirPath = "mc0:/ISOLATED";
            const std::string filePath = "mc0:/ISOLATED/test.txt";
            const uint32_t dirAddr = GUEST_STRING_AREA_START;
            const uint32_t fileAddr = GUEST_STRING_AREA_START + 0x100;
            
            writeGuestString(test.rdram.data(), dirAddr, dirPath);
            writeGuestString(test.rdram.data(), fileAddr, filePath);

            // Create directory and file on mc0:
            setRegU32(test.ctx, 4, dirAddr);
            fioMkdir(test.rdram.data(), &test.ctx, &test.runtime);

            setRegU32(test.ctx, 4, fileAddr);
            setRegU32(test.ctx, 5, PS2_FIO_WRITE_CREATE_TRUNC);
            fioOpen(test.rdram.data(), &test.ctx, &test.runtime);
            const int32_t fd = getRegS32(&test.ctx, 2);

            const std::string payload = "isolation test";
            const uint32_t bufAddr = GUEST_BUFFER_AREA_START;
            std::memcpy(test.rdram.data() + bufAddr, payload.data(), payload.size());

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, bufAddr);
            setRegU32(test.ctx, 6, static_cast<uint32_t>(payload.size()));
            fioWrite(test.rdram.data(), &test.ctx, &test.runtime);

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            fioClose(test.rdram.data(), &test.ctx, &test.runtime);

            // Verify isolation
            const std::filesystem::path expectedMc = 
                test.paths.mcRoot / "ISOLATED" / "test.txt";
            const std::filesystem::path unexpectedCd = 
                test.paths.cdRoot / "ISOLATED" / "test.txt";

            t.IsTrue(std::filesystem::exists(expectedMc), 
                "mc0: file should exist under mcRoot");
            t.IsFalse(std::filesystem::exists(unexpectedCd), 
                "mc0: file should NOT exist under cdRoot");

            // Verify mcRoot directory structure
            t.IsTrue(std::filesystem::exists(test.paths.mcRoot / "ISOLATED"), 
                "mc0: directory should exist under mcRoot");
            t.IsFalse(std::filesystem::exists(test.paths.cdRoot / "ISOLATED"), 
                "mc0: directory should NOT exist under cdRoot");
        });

        tc.Run("sceMc open write read and close roundtrip through sync", [](TestCase &t)
        {
            TestContext test;
            clearContext(test.ctx);
            ps2_stubs::sceMcInit(test.rdram.data(), &test.ctx, nullptr);

            const uint32_t dirAddr = GUEST_STRING_AREA_START + 0x400;
            const uint32_t fileAddr = GUEST_STRING_AREA_START + 0x500;
            const uint32_t writeBufAddr = GUEST_BUFFER_AREA_START + 0x300;
            const uint32_t readBufAddr = GUEST_BUFFER_AREA_START + 0x500;
            const std::string payload = "libmc roundtrip";

            writeGuestString(test.rdram.data(), dirAddr, "/SAVEDATA");
            writeGuestString(test.rdram.data(), fileAddr, "/SAVEDATA/test.bin");
            std::memcpy(test.rdram.data() + writeBufAddr, payload.data(), payload.size());

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, dirAddr);
            ps2_stubs::sceMcMkdir(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(getRegS32(&test.ctx, 2), 0, "sceMcMkdir should dispatch successfully");

            int32_t cmd = 0;
            t.Equals(syncMc(test.rdram, &cmd), 0, "sceMcMkdir should finish successfully");
            t.Equals(cmd, 0x0B, "sceMcSync should report MKDIR as the last command");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, fileAddr);
            setRegU32(test.ctx, 7, PS2_FIO_O_RDWR | PS2_FIO_O_CREAT | PS2_FIO_O_TRUNC);
            ps2_stubs::sceMcOpen(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(getRegS32(&test.ctx, 2), 0, "sceMcOpen should dispatch successfully");

            const int32_t fd = syncMc(test.rdram, &cmd);
            t.Equals(fd, 0, "sceMcOpen should allocate descriptor zero first, as MCMAN does");
            t.Equals(cmd, 0x02, "sceMcSync should report OPEN as the last command");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, writeBufAddr);
            setRegU32(test.ctx, 6, static_cast<uint32_t>(payload.size()));
            ps2_stubs::sceMcWrite(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(syncMc(test.rdram, &cmd), static_cast<int32_t>(payload.size()),
                     "sceMcWrite should report the full byte count via sceMcSync");
            t.Equals(cmd, 0x06, "sceMcSync should report WRITE as the last command");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, PS2_FIO_SEEK_SET);
            ps2_stubs::sceMcSeek(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(syncMc(test.rdram, &cmd), 0, "sceMcSeek should rewind to offset zero");
            t.Equals(cmd, 0x04, "sceMcSync should report SEEK as the last command");

            std::memset(test.rdram.data() + readBufAddr, 0, payload.size());
            clearContext(test.ctx);
            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, readBufAddr);
            setRegU32(test.ctx, 6, static_cast<uint32_t>(payload.size()));
            ps2_stubs::sceMcRead(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(syncMc(test.rdram, &cmd), static_cast<int32_t>(payload.size()),
                     "sceMcRead should report the full byte count via sceMcSync");
            t.Equals(cmd, 0x05, "sceMcSync should report READ as the last command");

            std::string readback(reinterpret_cast<const char *>(test.rdram.data() + readBufAddr), payload.size());
            t.Equals(readback, payload, "sceMcRead should fill the guest buffer with the written payload");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            ps2_stubs::sceMcClose(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(syncMc(test.rdram, &cmd), 0, "sceMcClose should finish successfully");
            t.Equals(cmd, 0x03, "sceMcSync should report CLOSE as the last command");

            const std::filesystem::path hostPath = test.paths.mcRoot / "SAVEDATA" / "test.bin";
            t.IsTrue(std::filesystem::exists(hostPath), "sceMcOpen/sceMcWrite should create the host file under mcRoot");

            auto reopen = [&]()
            {
                clearContext(test.ctx);
                setRegU32(test.ctx, 6, fileAddr);
                setRegU32(test.ctx, 7, PS2_FIO_O_RDONLY);
                ps2_stubs::sceMcOpen(test.rdram.data(), &test.ctx, nullptr);
                return syncMc(test.rdram);
            };
            auto close = [&](int32_t handle)
            {
                clearContext(test.ctx);
                setRegU32(test.ctx, 4, static_cast<uint32_t>(handle));
                ps2_stubs::sceMcClose(test.rdram.data(), &test.ctx, nullptr);
                t.Equals(syncMc(test.rdram), 0, "closing an allocated handle should succeed");
            };
            const int32_t first = reopen();
            const int32_t second = reopen();
            t.Equals(first, 0, "closed descriptor zero should be reused");
            t.Equals(second, 1, "simultaneously open files need distinct handles");
            close(first);
            const int32_t reused = reopen();
            t.Equals(reused, 0, "allocation should select the lowest free slot with another file still open");
            for (int32_t handle : {second, reused})
            {
                std::memset(test.rdram.data() + readBufAddr, 0, payload.size());
                clearContext(test.ctx);
                setRegU32(test.ctx, 4, static_cast<uint32_t>(handle));
                setRegU32(test.ctx, 5, readBufAddr);
                setRegU32(test.ctx, 6, static_cast<uint32_t>(payload.size()));
                ps2_stubs::sceMcRead(test.rdram.data(), &test.ctx, nullptr);
                t.Equals(syncMc(test.rdram), static_cast<int32_t>(payload.size()),
                         "reopened descriptors should have independent read positions");
                t.Equals(std::string(reinterpret_cast<const char *>(test.rdram.data() + readBufAddr), payload.size()),
                         payload, "reopened handle should read the saved bytes");
                close(handle);
            }
        });

        tc.Run("sceMc Unicode host path open flush close roundtrip", [](TestCase &t)
        {
            McTest card;
            const auto root = card.paths.base / u8"測試_中文_存档🌱";
            card.bind(root / "");
            const std::string guest = "/\xe8\xa8\x98\xe9\x8c\x84.bin";
            const auto file = root / u8"記錄.bin";
            const int fd = card.open(guest, PS2_FIO_O_CREAT | PS2_FIO_O_RDWR);
            t.Equals(fd, 0, "open Unicode card and guest filename");
            const std::string payload("a\0b", 3);
            t.Equals(card.write(fd, payload), 3, "write binary payload");
            t.Equals(card.call(ps2_stubs::sceMcFlush, {fd}), 0, "publish without closing");
            t.Equals(card.call(ps2_stubs::sceMcSeek, {fd, 0, PS2_FIO_SEEK_SET}), 0, "rewind stage");
            t.Equals(card.call(ps2_stubs::sceMcRead, {fd, card.dataAddr, 3}), 3, "read from staged stream");
            t.Equals(std::string(reinterpret_cast<char *>(card.rdram.data() + card.dataAddr), 3), payload, "readback bytes");

            const int other = card.open("/empty", PS2_FIO_O_CREAT);
            t.IsTrue(other >= 0 && !fs::exists(root / "empty"), "create-only open is staged");
            std::ofstream(root / "orphan.tmp").put('x');
            writeGuestString(card.rdram.data(), card.pathAddr, "/*");
            const int count = card.call(ps2_stubs::sceMcGetDir, {0, 0, card.pathAddr, 0, 10, GUEST_MC_TABLE_ADDR});
            t.Equals(count, 3, "only dot entries and the committed file are visible");
            const auto *entries = reinterpret_cast<const SceMcTblGetDir *>(card.rdram.data() + GUEST_MC_TABLE_ADDR);
            t.Equals(std::string(entries[2].entryName), guest.substr(1), "Unicode name survives sorting/listing");
            t.Equals(card.close(other), 0, "closing create-only publishes the empty file");
            t.Equals(fs::file_size(root / "empty"), uintmax_t{0}, "empty file size");
            const int existingEmpty = card.open("/empty", PS2_FIO_O_WRONLY);
            t.Equals(card.write(existingEmpty, "x"), 1, "seed a stage from an existing zero-byte file");
            t.Equals(card.close(existingEmpty), 0, "publish overwrite of empty file");
            t.Equals(mcContents(root / "empty"), std::string("x"), "empty file overwrite bytes");
            t.Equals(card.close(fd), 0, "close clean flushed stage");
            t.Equals(mcContents(file), payload, "committed Unicode path");
            for (const auto &entry : fs::directory_iterator(root))
                t.IsTrue(entry.path().filename().u8string().find(u8".ps2mc_tmp") == std::u8string::npos, "clean up all stages");
            const int second = card.open("/slot.bin", PS2_FIO_O_CREAT, 1);
            t.Equals(card.close(second), 0, "write on second Unicode port");
            auto slot = root;
            slot += "_slot1";
            t.IsTrue(fs::exists(slot / "slot.bin"), "second port uses a sibling of the Unicode root");
        });

        tc.Run("sceMc atomic flush keeps existing file intact until flush or close", [](TestCase &t)
        {
            McTest card;
            const auto save = card.paths.mcRoot / "save";
            std::ofstream(save, std::ios::binary) << "OLD_SAVE_V1";
            const int fd = card.open("/save", PS2_FIO_O_WRONLY | PS2_FIO_O_TRUNC);
            t.Equals(card.write(fd, "NEW_PARTIAL"), 11, "stage truncated save");
            t.Equals(mcContents(save), std::string("OLD_SAVE_V1"), "old bytes survive open and write");
            const auto temp = card.paths.mcRoot / "save.tmp";
            fs::create_directory(temp);
            t.Equals(card.call(ps2_stubs::sceMcFlush, {fd}), -5, "report blocked atomic replacement");
            t.Equals(mcContents(save), std::string("OLD_SAVE_V1"), "failed flush preserves old bytes");
            fs::remove(temp);
            t.Equals(card.call(ps2_stubs::sceMcFlush, {fd}), 0, "retry dirty flush");
            t.Equals(mcContents(save), std::string("NEW_PARTIAL"), "flush publishes the complete stage");
            t.Equals(card.write(fd, "_END"), 4, "flush preserves stream position");
            t.Equals(card.close(fd), 0, "close publishes remaining changes");
            t.Equals(mcContents(save), std::string("NEW_PARTIAL_END"), "complete final payload");

            const int partial = card.open("/save", PS2_FIO_O_WRONLY);
            t.Equals(card.call(ps2_stubs::sceMcSeek, {partial, 4, PS2_FIO_SEEK_SET}), 4, "seek into existing save");
            t.Equals(card.write(partial, "OK"), 2, "overwrite selected bytes");
            ps2_stubs::sceMcInit(card.rdram.data(), &card.ctx, nullptr);
            t.Equals(mcContents(save), std::string("NEW_OKRTIAL_END"), "init commits partial overwrite, retaining the tail");
            const int append = card.open("/save", PS2_FIO_O_WRONLY | PS2_FIO_O_APPEND);
            t.Equals(card.call(ps2_stubs::sceMcSeek, {append, 0, PS2_FIO_SEEK_SET}), 0, "seek append stream");
            t.Equals(card.write(append, "!"), 1, "append after seek");
            ps2_stubs::sceMcEnd(card.rdram.data(), &card.ctx, nullptr);
            t.Equals(mcContents(save), std::string("NEW_OKRTIAL_END!"), "end commits the append at EOF");
        });

        tc.Run("sceMc backup rotation deduplication pruning and disable switch", [](TestCase &t)
        {
            ScopedTestEnv backup("PS2_MC_BACKUP", "1"), interval("PS2_MC_BACKUP_INTERVAL_SEC", "0");
            McTest card;
            const auto root = card.paths.mcRoot;
            auto dir = root;
            dir += ".backups";
            fs::create_directories(root / "sub" / "empty");
            fs::create_directories(dir / "mc_2099-01-01_00-00-00.tmp");
            std::ofstream(root / "sub" / "bytes", std::ios::binary).write("a\0b", 3);
            std::ofstream(root / "save", std::ios::binary) << "state0";
            std::ofstream(root / "old.ps2mc_tmp.1") << "discarded";
            auto snapshots = [&] {
                std::vector<fs::path> paths;
                for (const auto &entry : fs::directory_iterator(dir))
                    if (!entry.path().filename().u8string().ends_with(u8".tmp"))
                        paths.push_back(entry.path());
                return paths;
            };
            card.save(t, "/save", "state1");
            auto copies = snapshots();
            t.Equals(copies.size(), size_t{1}, "one snapshot for first overwrite");
            if (copies.empty())
                return;
            t.Equals(mcContents(copies.front() / "save"), std::string("state0"), "snapshot contains pre-overwrite bytes");
            t.Equals(mcContents(copies.front() / "sub" / "bytes"), std::string("a\0b", 3), "binary subtree snapshot");
            t.IsTrue(fs::is_directory(copies.front() / "sub" / "empty"), "preserve empty directories");
            t.IsFalse(fs::exists(copies.front() / "old.ps2mc_tmp.1"), "skip abandoned stages");
            std::ofstream(root / "save", std::ios::binary) << "state0";
            card.save(t, "/save", "state1");
            t.Equals(snapshots().size(), size_t{1}, "deduplicate the identical pre-state");
            interval.set("900");
            card.save(t, "/save", "state2");
            t.Equals(snapshots().size(), size_t{1}, "default cadence suppresses immediate second snapshot");
            interval.set("0");
            for (int i = 3; i <= 15; ++i)
                card.save(t, "/save", "state" + std::to_string(i));
            copies = snapshots();
            t.Equals(copies.size(), size_t{10}, "prune to ten completed snapshots");
            std::set<std::string> states;
            for (const auto &path : copies)
                states.insert(mcContents(path / "save"));
            for (int i = 5; i <= 14; ++i)
                t.IsTrue(states.count("state" + std::to_string(i)) == 1, "retain each of the ten newest pre-states");
            t.IsTrue(fs::exists(dir / "mc_2099-01-01_00-00-00.tmp"), "ignore unrelated partial snapshots");

            backup.set("0");
            const auto other = card.paths.base / "other-card";
            card.bind(other);
            std::ofstream(other / "save") << "old";
            card.save(t, "/save", "new");
            auto disabledDir = other;
            disabledDir += ".backups";
            t.IsFalse(fs::exists(disabledDir), "disabled backups create no directory");
            backup.set("1");
            interval.set("900");
            int dirty = card.open("/save", PS2_FIO_WRITE_CREATE_TRUNC);
            t.Equals(card.write(dirty, "unpublished"), 11, "prepare dirty file for format");
            t.Equals(card.call(ps2_stubs::sceMcFormat, {0, 0}), 0, "format discards open stages under a sibling lock");
            t.IsTrue(fs::is_empty(other), "format leaves an empty card");
            const fs::directory_iterator formatted(disabledDir);
            t.IsTrue(formatted != fs::directory_iterator{}, "format created a pre-wipe snapshot");
            if (formatted != fs::directory_iterator{})
                t.Equals(mcContents(formatted->path() / "save"), std::string("new"), "format snapshots committed bytes");
            card.save(t, "/save", "later");
            dirty = card.open("/save", PS2_FIO_WRITE_CREATE_TRUNC);
            t.Equals(card.call(ps2_stubs::sceMcUnformat, {0, 0}), 0, "unformat discards open stages");
            t.IsTrue(fs::is_empty(other), "unformat clears the card");
            t.Equals(card.close(dirty), -4, "unformat invalidates old descriptor");

            const auto fresh = card.paths.base / "fresh";
            card.bind(fresh);
            interval.set("0");
            auto freshDir = fresh;
            freshDir += ".backups";
            card.save(t, "/a", "source");
            t.IsFalse(fs::exists(freshDir), "first create on an empty card ignores its own stage");
            std::ofstream(fresh / "b") << "destination";
            writeGuestString(card.rdram.data(), card.pathAddr, "/a");
            writeGuestString(card.rdram.data(), card.pathAddr + 64, "/b");
            t.Equals(card.call(ps2_stubs::sceMcRename, {0, 0, card.pathAddr, card.pathAddr + 64}), 0, "replace existing save by rename");
            t.Equals(mcContents(fresh / "b"), std::string("source"), "renamed file bytes");
            t.Equals(card.call(ps2_stubs::sceMcDelete, {0, 0, card.pathAddr + 64}), 0, "delete the renamed save");
            bool sawRename = false, sawDelete = false;
            for (const auto &snapshot : fs::directory_iterator(freshDir))
            {
                const auto a = snapshot.path() / "a", b = snapshot.path() / "b";
                if (fs::exists(a))
                    sawRename |= mcContents(a) == "source" && mcContents(b) == "destination";
                else
                    sawDelete |= mcContents(b) == "source";
            }
            t.IsTrue(sawRename && sawDelete, "rename and delete each preserve the complete pre-mutation tree");
        });

        tc.Run("sceMc held external lock blocks writes without altering existing saves", [](TestCase &t)
        {
            McTest card;
            const auto root = card.paths.mcRoot;
            const auto save = root / "save";
            std::ofstream(save, std::ios::binary) << "original";
            auto lockPath = root;
            lockPath += ".lock";
            ps2host::FileLock external;
            bool busy = false;
            std::string why;
            t.IsTrue(external.take(lockPath, busy, why), "external writer holds sibling lock");
            t.Equals(card.open("/save", PS2_FIO_O_CREAT | PS2_FIO_O_WRONLY), -5, "deny writable open");
            t.Equals(card.open("/save", PS2_FIO_O_TRUNC | PS2_FIO_O_RDONLY), -5, "deny truncate flag");
            const int reader = card.open("/save", PS2_FIO_O_RDONLY);
            t.IsTrue(reader >= 0, "allow existing saves to be read");
            t.Equals(card.call(ps2_stubs::sceMcFlush, {reader}), 0, "flushing a read-only handle succeeds");
            t.Equals(card.close(reader), 0, "close reader");
            writeGuestString(card.rdram.data(), card.pathAddr + 64, "/renamed");
            t.Equals(card.call(ps2_stubs::sceMcRename, {0, 0, card.pathAddr, card.pathAddr + 64}), -5, "deny rename");
            t.Equals(card.call(ps2_stubs::sceMcDelete, {0, 0, card.pathAddr}), -5, "deny delete");
            t.Equals(card.call(ps2_stubs::sceMcMkdir, {0, 0, card.pathAddr + 64}), -5, "deny mkdir");
            t.Equals(card.call(ps2_stubs::sceMcFormat, {0, 0}), -5, "deny format");
            t.Equals(card.call(ps2_stubs::sceMcUnformat, {0, 0}), -5, "deny unformat");
            t.Equals(mcContents(save), std::string("original"), "locked mutations leave bytes untouched");
            t.IsFalse(fs::exists(root / "renamed"), "locked operations create no entries");

            card.locking.set("0");
            const int dirty = card.open("/save", PS2_FIO_O_WRONLY | PS2_FIO_O_TRUNC);
            t.Equals(card.write(dirty, "allowed"), 7, "explicit lock opt-out");
            card.locking.set("1");
            t.Equals(card.write(dirty, "!"), -5, "re-enabled lock blocks already open writer");
            t.Equals(card.call(ps2_stubs::sceMcFlush, {dirty}), -5, "locked stage cannot flush");
            t.Equals(card.close(dirty), -5, "locked stage cannot commit on close");
            t.Equals(mcContents(save), std::string("original"), "old save survives denied staged close");

            external.release();
            card.save(t, "/save", "unlocked");
            t.Equals(mcContents(save), std::string("unlocked"), "retry succeeds after external release");
            const int pending = card.open("/save", PS2_FIO_O_WRONLY | PS2_FIO_O_APPEND);
            t.Equals(card.write(pending, "!"), 1, "stage append before root change");
            auto io = PS2Runtime::getIoPaths();
            io.mcRoot = card.paths.base / "next";
            PS2Runtime::setIoPaths(io);
            t.Equals(mcContents(save), std::string("unlocked!"), "root change commits old file while owning its lock");
            t.IsTrue(external.take(lockPath, busy, why), "old root is available immediately after rebind");
        });

        tc.Run("sceMcGetDir includes dot entries and file metadata", [](TestCase &t)
        {
            TestContext test;

            std::filesystem::create_directories(test.paths.mcRoot / "SAVEDATA");
            const std::string hostPayload = "abc123";
            {
                std::ofstream out(test.paths.mcRoot / "SAVEDATA" / "game.dat", std::ios::binary);
                out.write(hostPayload.data(), static_cast<std::streamsize>(hostPayload.size()));
            }

            const uint32_t patternAddr = GUEST_STRING_AREA_START + 0x700;
            writeGuestString(test.rdram.data(), patternAddr, "/SAVEDATA/*");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, patternAddr);
            setRegU32(test.ctx, 7, 0u);
            // EE n32 ABI: arguments 5 and 6 travel in $t0/$t1
            setRegU32(test.ctx, 8, 8u);
            setRegU32(test.ctx, 9, GUEST_MC_TABLE_ADDR);

            ps2_stubs::sceMcGetDir(test.rdram.data(), &test.ctx, nullptr);

            int32_t cmd = 0;
            const int32_t entryCount = syncMc(test.rdram, &cmd);
            t.Equals(cmd, 0x0D, "sceMcSync should report GETDIR as the last command");
            t.Equals(entryCount, 3, "sceMcGetDir should return '.', '..', and the matching file");

            const auto *entries = reinterpret_cast<const SceMcTblGetDir *>(test.rdram.data() + GUEST_MC_TABLE_ADDR);
            t.Equals(std::string(entries[0].entryName), std::string("."), "sceMcGetDir should return '.' first");
            t.Equals(std::string(entries[1].entryName), std::string(".."), "sceMcGetDir should return '..' second");
            t.Equals(std::string(entries[2].entryName), std::string("game.dat"), "sceMcGetDir should include the matching file entry");
            t.Equals(entries[2].fileSizeByte, static_cast<uint32_t>(hostPayload.size()),
                     "sceMcGetDir should report the host file size");
            t.IsTrue((entries[2].attrFile & 0x0080u) != 0u,
                     "sceMcGetDir file entries should carry the closed-file attribute");
        });

        tc.Run("sceMcGetInfo reports formatted and unformatted states", [](TestCase &t)
        {
            TestContext test;

            constexpr uint32_t typeAddr = GUEST_BUFFER_AREA_START + 0x900;
            constexpr uint32_t freeAddr = GUEST_BUFFER_AREA_START + 0x904;
            constexpr uint32_t formatAddr = GUEST_BUFFER_AREA_START + 0x908;

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, typeAddr);
            setRegU32(test.ctx, 7, freeAddr);
            // EE n32 ABI: the fifth argument travels in $t0
            setRegU32(test.ctx, 8, formatAddr);
            ps2_stubs::sceMcGetInfo(test.rdram.data(), &test.ctx, nullptr);

            int32_t cmd = 0;
            t.Equals(syncMc(test.rdram, &cmd), 0, "formatted cards should report success through sceMcSync");
            t.Equals(cmd, 0x01, "sceMcSync should report GETINFO as the last command");
            t.Equals(readGuestS32(test.rdram.data(), typeAddr), 2, "sceMcGetInfo should report a PS2 memory card");
            t.Equals(readGuestS32(test.rdram.data(), formatAddr), 1, "sceMcGetInfo should report a formatted card");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            ps2_stubs::sceMcUnformat(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(syncMc(test.rdram, &cmd), 0, "sceMcUnformat should complete successfully");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, typeAddr);
            setRegU32(test.ctx, 7, freeAddr);
            setRegU32(test.ctx, 8, formatAddr);
            ps2_stubs::sceMcGetInfo(test.rdram.data(), &test.ctx, nullptr);

            t.Equals(syncMc(test.rdram, &cmd), -2, "unformatted cards should report sceMcResNoFormat through sceMcSync");
            t.Equals(readGuestS32(test.rdram.data(), formatAddr), 0, "sceMcGetInfo should report an unformatted card after sceMcUnformat");
        });

        tc.Run("sceMcEnd resets libmc state so sync reports no active command", [](TestCase &t)
        {
            TestContext test;

            constexpr uint32_t dirAddr = GUEST_STRING_AREA_START + 0xB00;

            clearContext(test.ctx);
            ps2_stubs::sceMcInit(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(getRegS32(&test.ctx, 2), 0, "sceMcInit should succeed");

            writeGuestString(test.rdram.data(), dirAddr, "/SAVEDATA");
            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, dirAddr);
            ps2_stubs::sceMcMkdir(test.rdram.data(), &test.ctx, nullptr);
            int32_t cmd = 0;
            t.Equals(syncMc(test.rdram, &cmd), 0, "sceMcMkdir should complete before teardown");
            t.Equals(cmd, 0x0B, "sceMcSync should report MKDIR before teardown");

            clearContext(test.ctx);
            ps2_stubs::sceMcEnd(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(getRegS32(&test.ctx, 2), 0, "sceMcEnd should succeed");

            // libmc semantics: with no async command pending, sceMcSync returns -1
            // and leaves the cmd/result out-parameters untouched.
            R5900Context syncCtx{};
            setRegU32(syncCtx, 4, 0u);
            setRegU32(syncCtx, 5, GUEST_MC_SYNC_CMD_ADDR);
            setRegU32(syncCtx, 6, GUEST_MC_SYNC_RESULT_ADDR);
            ps2_stubs::sceMcSync(test.rdram.data(), &syncCtx, nullptr);
            t.Equals(getRegS32(&syncCtx, 2), -1,
                     "sceMcSync after sceMcEnd should report that no command is active");
        });

        tc.Run("sceIoctl cmd1 updates wait flag state", [](TestCase &t)
        {
            TestContext test;

            constexpr uint32_t statusAddr = GUEST_BUFFER_AREA_START + 0x1800;
            const uint32_t busy = 1u;
            std::memcpy(test.rdram.data() + statusAddr, &busy, sizeof(busy));

            setRegU32(test.ctx, 4, 3u);          // fd
            setRegU32(test.ctx, 5, 1u);          // cmd
            setRegU32(test.ctx, 6, statusAddr);  // arg

            ps2_stubs::sceIoctl(test.rdram.data(), &test.ctx, nullptr);

            t.Equals(getRegS32(&test.ctx, 2), 0, "sceIoctl cmd1 should return success");

            uint32_t state = 0xFFFFFFFFu;
            std::memcpy(&state, test.rdram.data() + statusAddr, sizeof(state));
            t.Equals(state, 0u, "sceIoctl cmd1 should clear wait state from busy to ready");
        });

        tc.Run("sceCdSearchFile resolves movie filenames with zero-padded host leaf", [](TestCase &t)
        {
            TestContext test;

            std::filesystem::create_directories(test.paths.cdRoot / "movie");
            {
                std::ofstream out(test.paths.cdRoot / "movie" / "mv_016.pss", std::ios::binary);
                const std::string payload = "pss";
                out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
            }

            constexpr uint32_t fileAddr = GUEST_BUFFER_AREA_START + 0x1A00;
            constexpr uint32_t pathAddr = GUEST_STRING_AREA_START + 0xA00;
            writeGuestString(test.rdram.data(), pathAddr, "\\MOVIE\\MV_16.PSS;1");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, fileAddr);
            setRegU32(test.ctx, 5, pathAddr);
            ps2_stubs::sceCdSearchFile(test.rdram.data(), &test.ctx, nullptr);

            t.Equals(getRegS32(&test.ctx, 2), 1, "sceCdSearchFile should resolve the extracted movie file");
            t.Equals(readGuestU32(test.rdram.data(), fileAddr + 4), 3u,
                     "sceCdSearchFile should report the host file size");
            t.IsTrue(readGuestU32(test.rdram.data(), fileAddr + 0) >= 0x00100000u,
                     "sceCdSearchFile should assign a pseudo LSN for the resolved host file");
        });

        tc.Run("EE and IOP share mounted media, DVD9 layers and the CHD cache", [](TestCase &t)
        {
            using namespace disc_test;
            TestContext test;
            PS2IopHostAdapter host(test.runtime);
            const fs::path dvd = test.paths.base / u8"光碟.iso", cd = test.paths.base / "data.bin";
            const fs::path packed = test.paths.base / "data.chd";
            write(dvd, iso(volume));
            write(cd, bin(iso(), 1));
            write(packed, chd(iso(volume - 16)));
            text(test.paths.cdRoot / "loose.dat", "loose");
            constexpr uint32_t name = 0x1000, file = 0x2200, buf = 0x3000;
            const auto call = [&](auto fn, uint32_t a0 = 0, uint32_t a1 = 0, uint32_t a2 = 0)
            {
                clearContext(test.ctx);
                setRegU32(test.ctx, 4, a0);
                setRegU32(test.ctx, 5, a1);
                setRegU32(test.ctx, 6, a2);
                fn(test.rdram.data(), &test.ctx, nullptr);
                return getRegS32(&test.ctx, 2);
            };
            const auto search = [&](const char *key, int layer = -1)
            {
                writeGuestString(test.rdram.data(), name, key);
                return layer < 0 ? call(ps2_stubs::sceCdSearchFile, file, name) :
                                   call(ps2_stubs::sceCdLayerSearchFile, file, name, layer);
            };
            t.Equals(search("loose.dat"), 1, "loose file registered before mounting");
            auto paths = PS2Runtime::getIoPaths();
            paths.cdImage = dvd;
            PS2Runtime::setIoPaths(paths);
            auto old = host.sharedDiscImage();
            t.IsTrue(old && old == ps2GetSharedDiscImage(), "adapter and EE share the mount");
            t.Equals(call(ps2_stubs::sceCdGetDiskType), 0x14, "DVD type");
            t.Equals(call(ps2_stubs::sceCdReadDvdDualInfo, buf, buf + 4), 1, "DVD dual info");
            t.Equals(readGuestU32(test.rdram.data(), buf), 1u, "dual flag");
            t.Equals(readGuestU32(test.rdram.data(), buf + 4), volume, "standard DVD9");
            t.Equals(search("cdrom0:\\dir\\same.bin;1"), 1, "plain search");
            t.Equals(readGuestU32(test.rdram.data(), file), payload, "layer zero LBN");
            t.Equals(search("dir/same.bin", 1), 1, "same path on layer one");
            t.Equals(readGuestU32(test.rdram.data(), file), volume + payload, "layer one LBN");
            t.Equals(readGuestU32(test.rdram.data(), file + 4), 37u, "layer one size");
            t.Equals(std::memcmp(test.rdram.data() + file + 8, "SAME.BIN;1", 11), 0, "the record's file name");
            const uint8_t recordDate[8] = {0, 30, 45, 13, 8, 12, 0xEA, 0x07}; // flags, s, min, h, day, month, year
            t.Equals(std::memcmp(test.rdram.data() + file + 24, recordDate, 8), 0, "the record's date");
            t.Equals(call(ps2_stubs::sceCdRead, volume + payload, 1, buf), 1, "layer one read");
            t.Equals(test.rdram[buf], uint8_t{0xb2}, "layer one bytes");
            t.Equals(search("dir/same.bin", 0), 1, "layer zero after layer one");
            t.Equals(readGuestU32(test.rdram.data(), file), payload, "distinct cache keys");
            t.Equals(search("DIR", 1), 1, "directory search");
            t.Equals(test.rdram[file + 24], uint8_t{2}, "directory flag");
            t.Equals(search("loose.dat"), 0, "mounted disc hides registered loose file");
            t.Equals(call(ps2_stubs::sceCdGetError), 0, "file absent on current disc");

            ps2ChangeCdImage(cd);
            t.IsTrue(old && !old->isOpen() && fs::remove(dvd), "swapping closes outstanding handles");
            t.Equals(call(ps2_stubs::sceCdGetDiskType), 0x12, "raw CD type");
            t.Equals(call(ps2_stubs::sceCdReadDvdDualInfo, buf, buf + 4), 1, "CD dual info");
            t.Equals(readGuestU32(test.rdram.data(), buf), 0u, "CD dual flag");
            t.Equals(readGuestU32(test.rdram.data(), buf + 4), 0u, "CD layer start");
            t.Equals(call(ps2_stubs::sceCdRead, payload, 1, PS2_RAM_SIZE - 19), 1, "RAM-end read");
            t.Equals(test.rdram.back(), uint8_t{0xa1}, "last valid guest byte");

            paths.cdImage = packed;
            PS2Runtime::setIoPaths(paths);
            t.IsTrue(fs::remove(cd), "setIoPaths releases the BIN");
            auto shared = host.sharedDiscImage();
            t.IsTrue(shared && shared == ps2GetSharedDiscImage(), "CHD mount shared with IOP");
            t.Equals(call(ps2_stubs::sceCdGetDiskType), 0x14, "CHD media");
            t.Equals(call(ps2_stubs::sceCdReadDvdDualInfo, buf, buf + 4), 1, "CHD dual info");
            t.Equals(readGuestU32(test.rdram.data(), buf + 4), volume - 16, "merged DVD9 in CHD");
            t.Equals(search("dir/same.bin", 1), 1, "new disc directory");
            const auto lba = readGuestU32(test.rdram.data(), file);
            t.Equals(lba, volume - 16 + payload, "new disc LBN");
            t.Equals(call(ps2_stubs::sceCdRead, lba, 1, buf), 1, "CHD read");
            const auto stats = shared ? shared->cacheStats() : ps2x::iop::DiscCacheStats{};
            t.Equals(call(ps2_stubs::sceCdRead, lba, 1, buf), 1, "repeated CHD read");
            t.IsTrue(shared && shared->cacheStats().hits == stats.hits + 1, "EE read hits shared cache");
            t.Equals(test.rdram[buf], uint8_t{0xb2}, "CHD payload");
            const auto snap = ps2_stubs::getCdDebugSnapshot();
            t.IsTrue(snap.imageSizeValid && snap.imageSizeBytes == uint64_t{2 * volume - 16} * sector,
                     "debug size is the logical disc size");

            paths.cdImage.clear();
            PS2Runtime::setIoPaths(paths);
            t.IsTrue(shared && !shared->isOpen() && !host.sharedDiscImage() && fs::remove(packed), "eject closes CHD");
            t.Equals(search("loose.dat"), 1, "loose namespace after eject");
            t.Equals(call(ps2_stubs::sceCdRead, readGuestU32(test.rdram.data(), file), 1, buf), 1, "loose read");
            t.Equals(std::memcmp(test.rdram.data() + buf, "loose", 5), 0, "loose bytes");
        });

        tc.Run("sceCdRead reads from explicit cdImage path", [](TestCase &t)
        {
            TestContext test;

            constexpr uint32_t kSectorSize = 2048u;
            constexpr uint32_t bufAddr = GUEST_BUFFER_AREA_START + 0x1C80;
            const std::filesystem::path imagePath = test.paths.base / "disc.iso";
            {
                std::vector<uint8_t> sector(kSectorSize, 0);
                const char payload[] = "cd-image";
                std::memcpy(sector.data(), payload, sizeof(payload) - 1);

                std::ofstream out(imagePath, std::ios::binary);
                out.write(reinterpret_cast<const char *>(sector.data()),
                          static_cast<std::streamsize>(sector.size()));
            }

            PS2Runtime::IoPaths ioPaths;
            ioPaths.elfDirectory = test.paths.cdRoot;
            ioPaths.hostRoot = test.paths.cdRoot;
            ioPaths.cdRoot = test.paths.cdRoot;
            ioPaths.mcRoot = test.paths.mcRoot;
            ioPaths.cdImage = imagePath;
            PS2Runtime::setIoPaths(ioPaths);

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 1u);
            setRegU32(test.ctx, 6, bufAddr);
            ps2_stubs::sceCdRead(test.rdram.data(), &test.ctx, nullptr);

            t.Equals(getRegS32(&test.ctx, 2), 1, "sceCdRead should succeed when cdImage is configured");
            t.Equals(std::memcmp(test.rdram.data() + bufAddr, "cd-image", 8), 0,
                     "sceCdRead should copy sector data from the configured image");
            ps2ChangeCdImage({});
        });

        tc.Run("PS2RomDevice derives ROMVER region from disc boot identity and honors explicit profiles", [](TestCase &t)
        {
            t.Equals(PS2RomDevice::deriveRegionFromBootName("SLUS_211.80"), 'A', "SLUS maps to A");
            t.Equals(PS2RomDevice::deriveRegionFromBootName("SCUS_971.29"), 'A', "SCUS maps to A");
            t.Equals(PS2RomDevice::deriveRegionFromBootName("SLES_541.23"), 'E', "SLES maps to E");
            t.Equals(PS2RomDevice::deriveRegionFromBootName("SLPS_256.01"), 'J', "SLPS maps to J");
            t.Equals(PS2RomDevice::deriveRegionFromBootName("SLPM_662.75"), 'J', "SLPM maps to J");
            t.Equals(PS2RomDevice::deriveRegionFromBootName("SLKA_250.01"), 'H', "SLKA maps to the Asia zone H (no ROMVER K)");
            t.Equals(PS2RomDevice::deriveRegionFromBootName("SLAJ_250.01"), 'H', "SLAJ maps to H");
            t.Equals(PS2RomDevice::deriveRegionFromBootName("cdrom0:\\SLPM_662.75;1"), 'J', "cdrom0 prefix stripped");
            t.Equals(PS2RomDevice::deriveRegionFromBootName("unknown.elf"), 'A', "unknown prefix defaults to A");

            PS2RomDevice rom;
            std::vector<uint8_t> romver;
            t.IsTrue(rom.configure({"SLES_500.01", 0u, 0u}), "configure SLES");
            t.IsTrue(rom.readFile("rom0:ROMVER", romver) && romver.size() == 14u, "read SLES ROMVER");
            t.Equals(static_cast<char>(romver[4]), 'E', "SLES updates ROMVER region byte to E");

            t.IsTrue(rom.configure({"SLPM_600.01", 0u, 0u}), "configure SLPM");
            t.IsTrue(rom.readFile("rom0:ROMVER", romver) && romver.size() == 14u, "read SLPM ROMVER");
            t.Equals(static_cast<char>(romver[4]), 'J', "SLPM updates ROMVER region byte to J");

            // Fallback boot name from SYSTEM.CNF applies when elfName has no standard prefix.
            t.IsTrue(rom.configure({"boot.elf", 0u, 0u}, nullptr, "cdrom0:\\SLKA_250.01;1"), "configure fallback boot name");
            t.IsTrue(rom.readFile("rom0:ROMVER", romver) && romver.size() == 14u, "read fallback ROMVER");
            t.Equals(static_cast<char>(romver[4]), 'H', "fallback disc boot name sets ROMVER region H");

            // Explicit profile must still win over derived region!
            PS2RomProfile explicitProfile;
            explicitProfile.id = "region-override-test";
            explicitProfile.provider = "test-extension";
            explicitProfile.matcher.elfName = "SLES_999.99";
            explicitProfile.files["ROMVER"] = {'0', '2', '2', '0', 'J', 'C', '2', '0', '0', '6', '0', '2', '1', '0'};
            PS2RomDevice::registerProfile(std::move(explicitProfile));
            t.IsTrue(rom.configure({"SLES_999.99", 0u, 0u}), "configure explicit override");
            t.IsTrue(rom.readFile("rom0:ROMVER", romver) && romver.size() == 14u, "read overridden ROMVER");
            t.Equals(static_cast<char>(romver[4]), 'J', "explicit ROM profile must override derived region");
        });

        tc.Run("EE sceCdRM, sceCdRI, and JST sceCdReadClock reply with valid retail formats", [](TestCase &t)
        {
            TestContext test;
            constexpr uint32_t kModelAddr = GUEST_BUFFER_AREA_START;
            constexpr uint32_t kIdAddr = GUEST_BUFFER_AREA_START + 0x20u;
            constexpr uint32_t kStatusAddr = GUEST_BUFFER_AREA_START + 0x40u;
            constexpr uint32_t kClockAddr = GUEST_BUFFER_AREA_START + 0x60u;

            std::memset(test.rdram.data() + kModelAddr, 0xCC, 16u);
            std::memset(test.rdram.data() + kIdAddr, 0xCC, 8u);
            writeGuestU32(test.rdram.data(), kStatusAddr, 0xDEADBEEFu);

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, kModelAddr);
            setRegU32(test.ctx, 5, kStatusAddr);
            ps2_stubs::sceCdRM(test.rdram.data(), &test.ctx, &test.runtime);
            t.Equals(getRegS32(&test.ctx, 2), 1, "sceCdRM should succeed");
            t.Equals(readGuestU32(test.rdram.data(), kStatusAddr), 0u, "sceCdRM status should be 0");
            t.Equals(std::memcmp(test.rdram.data() + kModelAddr, ps2x::iop::kCdModel, sizeof(ps2x::iop::kCdModel)), 0,
                     "sceCdRM should write SCPH-39001 NUL-padded");

            writeGuestU32(test.rdram.data(), kStatusAddr, 0xDEADBEEFu);
            clearContext(test.ctx);
            setRegU32(test.ctx, 4, kIdAddr);
            setRegU32(test.ctx, 5, kStatusAddr);
            ps2_stubs::sceCdRI(test.rdram.data(), &test.ctx, &test.runtime);
            t.Equals(getRegS32(&test.ctx, 2), 1, "sceCdRI should succeed");
            t.Equals(readGuestU32(test.rdram.data(), kStatusAddr), 0u, "sceCdRI status should be 0");
            t.Equals(std::memcmp(test.rdram.data() + kIdAddr, ps2x::iop::kCdConsoleId.data(), ps2x::iop::kCdConsoleId.size()), 0,
                     "sceCdRI should write 8 zero bytes");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, kClockAddr);
            ps2_stubs::sceCdReadClock(test.rdram.data(), &test.ctx, &test.runtime);
            t.Equals(getRegS32(&test.ctx, 2), 1, "sceCdReadClock should succeed");
            t.Equals(static_cast<uint32_t>(test.rdram[kClockAddr + 0u]), 0u, "clock status byte must be 0");
            t.Equals(static_cast<uint32_t>(test.rdram[kClockAddr + 4u]), 0u, "clock pad byte must be 0");
        });

        tc.Run("EE SifCallRpc accepts Scratchpad 0x70000000 buffers and guards overlapping NOWAIT calls", [](TestCase &t)
        {
            TestContext test;
            t.IsTrue(test.runtime.memory().initialize(), "initialize runtime memory");
            uint8_t *rdram = test.runtime.memory().getRDRAM();
            uint8_t *scratch = test.runtime.memory().getScratchpad();
            ps2SetScratchpadHostPtr(scratch);
            struct ClearScratch { ~ClearScratch() { ps2SetScratchpadHostPtr(nullptr); } } clearScratch;

            constexpr uint32_t kQdAddr = 0x00028000u;
            constexpr uint32_t kSdAddr = 0x00028100u;
            constexpr uint32_t kSdFuncAddr = 0x00028180u;
            constexpr uint32_t kClientAddr = 0x00028200u;
            constexpr uint32_t kServerBufAddr = 0x00028300u;
            constexpr uint32_t kSid = 0x20000555u;
            constexpr uint32_t kSidFunc = 0x20000556u;
            constexpr uint32_t kSpSend = 0x70000100u;
            constexpr uint32_t kSpRecv = 0x70000200u;
            constexpr uint32_t kStack = 0x00080000u;

            SifInitRpc(rdram, &test.ctx, &test.runtime);
            setRegU32(test.ctx, 4, kQdAddr);
            setRegU32(test.ctx, 5, 1u);
            SifSetRpcQueue(rdram, &test.ctx, &test.runtime);

            setRegU32(test.ctx, 29, kStack);
            writeGuestU32(rdram, kStack + 0x10u, 0u);
            writeGuestU32(rdram, kStack + 0x14u, 0u);
            writeGuestU32(rdram, kStack + 0x18u, kQdAddr);
            setRegU32(test.ctx, 4, kSdAddr);
            setRegU32(test.ctx, 5, kSid);
            setRegU32(test.ctx, 6, 0u);
            setRegU32(test.ctx, 7, kServerBufAddr);
            SifRegisterRpc(rdram, &test.ctx, &test.runtime);

            // Second EE server with a live callback for IOP -> EE callEeRpcServer verification.
            test.runtime.registerFunction(0x00123000u, [](uint8_t *ram, R5900Context *ctx, PS2Runtime *) {
                const uint32_t buf = ::getRegU32(ctx, 5);
                const uint32_t inWord = readGuestU32(ram, buf);
                writeGuestU32(ram, buf, inWord ^ 0xA5A5A5A5u);
                setRegU32(*ctx, 2, buf);
                ctx->pc = ::getRegU32(ctx, 31);
            });
            setRegU32(test.ctx, 4, kSdFuncAddr);
            setRegU32(test.ctx, 5, kSidFunc);
            setRegU32(test.ctx, 6, 0x00123000u);
            setRegU32(test.ctx, 7, kServerBufAddr);
            SifRegisterRpc(rdram, &test.ctx, &test.runtime);

            setRegU32(test.ctx, 4, kClientAddr);
            setRegU32(test.ctx, 5, kSid);
            setRegU32(test.ctx, 6, 0u);
            SifBindRpc(rdram, &test.ctx, &test.runtime);

            // Seed Scratchpad send buffer and invoke SifCallRpc with Scratchpad send & recv buffers!
            const uint32_t magic = 0x12345678u;
            std::memcpy(scratch + 0x100u, &magic, sizeof(magic));
            std::memset(scratch + 0x200u, 0, 4u);
            setRegU32(test.ctx, 4, kClientAddr);
            setRegU32(test.ctx, 5, 1u);
            setRegU32(test.ctx, 6, 1u); // NOWAIT
            setRegU32(test.ctx, 7, kSpSend);
            setRegU32(test.ctx, 8, 4u);
            setRegU32(test.ctx, 9, kSpRecv);
            setRegU32(test.ctx, 10, 4u);
            setRegU32(test.ctx, 11, 0u);
            setRegU32(test.ctx, 29, kStack);
            writeGuestU32(rdram, kStack + 0x00u, 0u);
            SifCallRpc(rdram, &test.ctx, &test.runtime);
            t.Equals(getRegS32(&test.ctx, 2), 0, "SifCallRpc with Scratchpad send/recv should succeed");
            t.Equals(readGuestU32(rdram, kServerBufAddr), magic, "Scratchpad send buffer copied into server buf");
            uint32_t recvWord = 0u;
            std::memcpy(&recvWord, scratch + 0x200u, sizeof(recvWord));
            t.Equals(recvWord, magic, "Scratchpad recv buffer received echoed payload");

            // Overlapping NOWAIT call on the same clientPtr must stay busy cleanly.
            setRegU32(test.ctx, 4, kClientAddr);
            SifCheckStatRpc(rdram, &test.ctx, &test.runtime);
            t.Equals(getRegS32(&test.ctx, 2), 1, "first NOWAIT call marks client busy");

            setRegU32(test.ctx, 4, kClientAddr);
            setRegU32(test.ctx, 5, 2u);
            setRegU32(test.ctx, 6, 1u); // second overlapping NOWAIT
            setRegU32(test.ctx, 7, kSpSend);
            setRegU32(test.ctx, 8, 4u);
            setRegU32(test.ctx, 9, kSpRecv);
            setRegU32(test.ctx, 10, 4u);
            setRegU32(test.ctx, 11, 0u);
            SifCallRpc(rdram, &test.ctx, &test.runtime);
            t.Equals(getRegS32(&test.ctx, 2), 0, "overlapping NOWAIT SifCallRpc should succeed");

            setRegU32(test.ctx, 4, kClientAddr);
            SifCheckStatRpc(rdram, &test.ctx, &test.runtime);
            t.Equals(getRegS32(&test.ctx, 2), 1, "client remains busy after overlapping NOWAIT");

            // Test PS2IopHostAdapter::callEeRpcServer directly (IOP -> EE path).
            PS2IopHostAdapter host(test.runtime);
            uint32_t outWord = 0u;
            size_t replySize = 0u;
            t.IsTrue(host.callEeRpcServer(kSdFuncAddr, 9u, &magic, sizeof(magic), &outWord, sizeof(outWord), replySize),
                     "PS2IopHostAdapter::callEeRpcServer should invoke EE server function");
            t.Equals(replySize, sizeof(outWord), "EE server reply size mismatch");
            t.Equals(outWord, magic ^ 0xA5A5A5A5u, "EE server transformed reply mismatch");
        });

        tc.Run("IOP->EE RPC posted from the IOP thread runs once, is withdrawn on timeout, survives a throwing server, fails across an exec and can be polled without waiting", [](TestCase &t)
        {
            TestContext test;
            t.IsTrue(test.runtime.memory().initialize(), "initialize runtime memory");
            uint8_t *rdram = test.runtime.memory().getRDRAM();

            constexpr uint32_t kQdAddr = 0x00029000u;
            constexpr uint32_t kSdEcho = 0x00029100u;
            constexpr uint32_t kSdThrow = 0x00029180u;
            constexpr uint32_t kEchoBuf = 0x00029300u;
            constexpr uint32_t kThrowBuf = 0x00029400u;
            constexpr uint32_t kEchoFn = 0x00124000u;
            constexpr uint32_t kThrowFn = 0x00124100u;
            constexpr uint32_t kStack = 0x00080000u;
            static std::atomic<uint32_t> s_echoRuns{0u};
            static std::atomic<uint32_t> s_throwRuns{0u};
            s_echoRuns = 0u;
            s_throwRuns = 0u;

            test.runtime.registerFunction(kEchoFn, [](uint8_t *ram, R5900Context *ctx, PS2Runtime *) {
                s_echoRuns.fetch_add(1u);
                const uint32_t buf = ::getRegU32(ctx, 5);
                writeGuestU32(ram, buf, readGuestU32(ram, buf) + 1u);
                setRegU32(*ctx, 2, buf);
                ctx->pc = ::getRegU32(ctx, 31);
            });
            test.runtime.registerFunction(kThrowFn, [](uint8_t *, R5900Context *, PS2Runtime *) {
                s_throwRuns.fetch_add(1u);
                throw std::runtime_error("server left through the dispatcher");
            });

            SifInitRpc(rdram, &test.ctx, &test.runtime);
            setRegU32(test.ctx, 4, kQdAddr);
            setRegU32(test.ctx, 5, 1u);
            SifSetRpcQueue(rdram, &test.ctx, &test.runtime);
            setRegU32(test.ctx, 29, kStack);
            writeGuestU32(rdram, kStack + 0x10u, 0u);
            writeGuestU32(rdram, kStack + 0x14u, 0u);
            writeGuestU32(rdram, kStack + 0x18u, kQdAddr);
            const std::pair<uint32_t, uint32_t> servers[] = {{kSdEcho, kEchoFn}, {kSdThrow, kThrowFn}};
            uint32_t sid = 0x20000560u;
            for (const auto &[sd, fn] : servers)
            {
                setRegU32(test.ctx, 4, sd);
                setRegU32(test.ctx, 5, sid++);
                setRegU32(test.ctx, 6, fn);
                setRegU32(test.ctx, 7, sd == kSdEcho ? kEchoBuf : kThrowBuf);
                SifRegisterRpc(rdram, &test.ctx, &test.runtime);
            }

            PS2IopHostAdapter host(test.runtime);
            host.setPostSifCommands(true);
            struct CallResult
            {
                std::atomic<bool> finished{false};
                bool ok = false;
                uint32_t reply = 0u;
                size_t replySize = 0u;
            };
            auto callFromIop = [&host](uint32_t sd, uint32_t value, CallResult &result) {
                return std::thread([&host, sd, value, &result]() {
                    ps2x::iop::IopThreadScopeForTests iopThread;
                    result.ok = host.callEeRpcServer(sd, 3u, &value, sizeof(value), &result.reply, sizeof(result.reply),
                                                     result.replySize);
                    result.finished = true;
                });
            };
            auto waitForQueued = [&host](size_t count) {
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
                while (host.postedRpcCallCount() < count && std::chrono::steady_clock::now() < deadline)
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                return host.postedRpcCallCount() >= count;
            };

            // 1. A queued call runs once on the EE side and its reply reaches the IOP thread.
            host.setPostedRpcTimeout(std::chrono::seconds(5));
            {
                CallResult result;
                std::thread iop = callFromIop(kSdEcho, 41u, result);
                t.IsTrue(waitForQueued(1u), "the IOP thread queues the call instead of running it");
                t.Equals(s_echoRuns.load(), 0u, "nothing runs before the EE thread drains");
                host.drainPosted();
                iop.join();
                t.IsTrue(result.ok, "drained call succeeds");
                t.Equals(result.reply, 42u, "reply comes from the EE server");
                t.Equals(result.replySize, sizeof(uint32_t), "reply size");
                t.Equals(s_echoRuns.load(), 1u, "server ran once");
            }

            // 2. A call the EE thread never started is withdrawn on timeout and does not run on a later drain.
            host.setPostedRpcTimeout(std::chrono::milliseconds(20));
            {
                CallResult result;
                std::thread iop = callFromIop(kSdEcho, 7u, result);
                iop.join();
                t.IsFalse(result.ok, "timed-out call fails on the IOP side");
                host.drainPosted();
                t.Equals(s_echoRuns.load(), 1u, "withdrawn call never runs");
                t.Equals(host.postedRpcCallCount(), static_cast<size_t>(0u), "drain discards the withdrawn call");
            }

            // 3. A server that leaves through an exception fails its own call; the calls queued behind it go back to
            // the queue and run on the next drain.
            host.setPostedRpcTimeout(std::chrono::seconds(5));
            {
                CallResult first;
                CallResult second;
                std::thread iopFirst = callFromIop(kSdThrow, 1u, first);
                t.IsTrue(waitForQueued(1u), "throwing call queued");
                std::thread iopSecond = callFromIop(kSdEcho, 99u, second);
                t.IsTrue(waitForQueued(2u), "second call queued behind it");
                bool threw = false;
                try
                {
                    host.drainPosted();
                }
                catch (const std::runtime_error &)
                {
                    threw = true;
                }
                t.IsTrue(threw, "the server's exception leaves drainPosted");
                iopFirst.join();
                t.IsFalse(first.ok, "the interrupted call fails");
                t.Equals(s_throwRuns.load(), 1u, "throwing server ran once");
                t.Equals(host.postedRpcCallCount(), static_cast<size_t>(1u), "the call behind it is back in the queue");
                t.IsFalse(second.finished.load(), "the call behind it is still waiting");
                host.drainPosted();
                iopSecond.join();
                t.IsTrue(second.ok, "requeued call succeeds");
                t.Equals(second.reply, 100u, "requeued call reply");
                t.Equals(s_echoRuns.load(), 2u, "requeued call ran once");
            }

            // 4. A call posted before an ExecPS2/LoadExecPS2 belongs to the previous program: the next drain fails it
            // instead of running its server address in the new program's memory. Calls posted afterwards run.
            // resetForExec drops every queued scheduler event, the IOP wake-up for that call too, and posts a new one:
            // the scheduler's next event pass drains the queue without another post from the IOP thread.
            {
                constexpr uint32_t kNextEntry = 0x00125000u;
                test.runtime.registerFunction(kNextEntry, [](uint8_t *, R5900Context *ctx, PS2Runtime *rt) {
                    rt->eeScheduler().requestStop();
                    ctx->pc = 0u;
                });
                CallResult stale;
                std::thread iopStale = callFromIop(kSdEcho, 5u, stale);
                t.IsTrue(waitForQueued(1u), "call queued before the exec");
                const uint64_t generation = test.runtime.eeScheduler().execGeneration();
                R5900Context next{};
                next.pc = kNextEntry;
                test.runtime.eeScheduler().resetForExec(rdram, next);
                t.Equals(test.runtime.eeScheduler().execGeneration(), generation + 1u, "resetForExec counts the exec");
                test.runtime.eeScheduler().run(); // events first, then the new program's entry stops the loop
                t.Equals(host.postedRpcCallCount(), static_cast<size_t>(0u), "resetForExec re-armed the IOP wake-up");
                iopStale.join();
                t.IsFalse(stale.ok, "a call posted before the exec fails");
                t.Equals(s_echoRuns.load(), 2u, "its server does not run");

                CallResult fresh;
                std::thread iopFresh = callFromIop(kSdEcho, 10u, fresh);
                t.IsTrue(waitForQueued(1u), "call queued after the exec");
                host.drainPosted();
                iopFresh.join();
                t.IsTrue(fresh.ok, "a call posted after the exec runs");
                t.Equals(fresh.reply, 11u, "and gets its reply");
                t.Equals(s_echoRuns.load(), 3u, "its server ran once");
            }

            // 5. beginEeRpcCall puts the call on the same queue without a waiting IOP thread; the IOP polls it.
            {
                using Poll = ps2x::iop::IopHost::EeRpcPoll;
                auto beginFromIop = [&host](uint32_t value) {
                    uint64_t token = 0u;
                    std::thread([&host, &token, value]() {
                        ps2x::iop::IopThreadScopeForTests iopThread;
                        token = host.beginEeRpcCall(kSdEcho, 3u, &value, sizeof(value), sizeof(uint32_t));
                    }).join();
                    return token;
                };
                const uint32_t value = 20u;
                t.Equals(host.beginEeRpcCall(kSdEcho, 3u, &value, sizeof(value), sizeof(uint32_t)), static_cast<uint64_t>(0u),
                         "outside the IOP thread the host declines (callEeRpcServer runs the server there)");
                const uint64_t token = beginFromIop(value);
                t.IsTrue(token != 0u, "the threaded host takes the call");
                bool ok = true;
                std::vector<uint8_t> reply{0xFFu};
                t.IsTrue(host.pollEeRpcCall(token, ok, reply) == Poll::Pending, "pending until the EE thread drains");
                t.IsFalse(ok, "no result while pending");
                t.Equals(s_echoRuns.load(), 3u, "nothing ran yet");
                host.drainPosted();
                t.IsTrue(host.pollEeRpcCall(token, ok, reply) == Poll::Done, "done after the drain");
                t.IsTrue(ok, "the call succeeded");
                uint32_t word = 0u;
                t.Equals(reply.size(), sizeof(word), "reply size");
                if (reply.size() == sizeof(word))
                    std::memcpy(&word, reply.data(), sizeof(word));
                t.Equals(word, 21u, "reply comes from the EE server");
                t.Equals(s_echoRuns.load(), 4u, "its server ran once");
                t.IsTrue(host.pollEeRpcCall(token, ok, reply) == Poll::Unknown, "a finished token is forgotten");

                const uint64_t forgotten = beginFromIop(30u);
                host.forgetEeRpcCall(forgotten);
                host.drainPosted();
                t.Equals(s_echoRuns.load(), 4u, "a forgotten call never runs");
                t.IsTrue(host.pollEeRpcCall(forgotten, ok, reply) == Poll::Unknown, "and its token is gone");

                const uint64_t orphan = beginFromIop(40u);
                host.setPostSifCommands(false);
                t.IsTrue(host.pollEeRpcCall(orphan, ok, reply) == Poll::Done, "turning posting off finishes a queued call");
                t.IsFalse(ok, "as a failure");
                t.Equals(s_echoRuns.load(), 4u, "without running it");
            }
            host.setPostSifCommands(false);
        });
    });
}
