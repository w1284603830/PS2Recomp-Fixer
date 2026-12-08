#include "ps2_runtime.h"
#include "runtime/ps2_vu_backend.h"
#include "dod_host_pacer.h"
#include "ps2_log.h"
#include "ps2_stubs.h"
#include "ps2_syscalls.h"
#include "game_overrides.h"
#include "ps2_runtime_macros.h"
#include "runtime/gs/gs_frontend.h"
#include "gs/dod_pcsx2_gs.h"
#include "ps2_cheats.h"
#include "ps2_trainer.h"
#include "gs/dod_perf.h"
#include "runtime/ee_scheduler.h"
#include "ThreadNaming.h"
#include "ps2_host_os.h"
#include "ps2_iop_lead.h"
#include "ps2_host_menu.h"
#include "ps2_host_report.h"
#include "ps2_exit_after.h"
#include "Kernel/Stubs/Audio.h"
#include "Kernel/Stubs/Font.h"
#include "Kernel/Stubs/GS.h"
#include "Kernel/Stubs/IPU.h"
#include "Kernel/Stubs/MPEG.h"
#include "Kernel/Stubs/MemoryCard.h"
#include "ps2_host_backend.h"
#include "ps2_iop_host.h"
#include "ps2x/iop/iop_subsystem.h"
#include "ps2_disc.h"
#include "ps2_overlays.h"

#include <iostream>
#include <stdexcept>
#include <fstream>
#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <functional>
#include <vector>
#include <limits>
#include <chrono>
#include <filesystem>
#include <atomic>
#include <thread>
#include <unordered_map>
#include <sstream>
#include <type_traits>

static_assert(std::is_same_v<ps2_overlays::Function, PS2Runtime::RecompiledFunction>,
              "overlay entries must use the recompiled function signature");
static_assert(ps2_overlays::kGuestRamSize == PS2_RAM_SIZE, "overlay bounds must match EE RAM");

namespace ps2_stubs
{
    void resetSifState();
    void resetSifCmdStateForExec();
}

namespace ps2_syscalls
{
    void resetEeRpcStateForExec();
}

#include "ps2_input_readers.h"
// Host input is sampled only by the window thread, after raylib polls events.
void dodPollHostPadInput();
void dodShutdownGamepad();
std::atomic<uint64_t> g_dodHostFrames{0}; // [DoD] host loop heartbeat (runner hang watchdog)

#define ELF_MAGIC 0x464C457F // "\x7FELF" in little endian
#define ET_EXEC 2            // Executable file
#define EM_MIPS 8            // MIPS architecture
#define PT_LOAD 1            // Loadable segment

static constexpr int FB_WIDTH = 640;
static constexpr int FB_HEIGHT = 512;
static constexpr int DEFAULT_DISPLAY_HEIGHT = 448;
static constexpr uint32_t DEFAULT_FB_SIZE = FB_WIDTH * FB_HEIGHT * 4;
static constexpr uint32_t DEFAULT_FB_ADDR = (PS2_RAM_SIZE - DEFAULT_FB_SIZE - 0x10000u);
#if defined(PLATFORM_VITA)
static constexpr int HOST_WINDOW_WIDTH = 960;
static constexpr int HOST_WINDOW_HEIGHT = 544;
#else
static constexpr int HOST_WINDOW_WIDTH = FB_WIDTH;
static constexpr int HOST_WINDOW_HEIGHT = DEFAULT_DISPLAY_HEIGHT;
#endif
struct ElfHeader
{
    uint32_t magic;
    uint8_t elf_class;
    uint8_t endianness;
    uint8_t version;
    uint8_t os_abi;
    uint8_t abi_version;
    uint8_t padding[7];
    uint16_t type;
    uint16_t machine;
    uint32_t version2;
    uint32_t entry;
    uint32_t phoff;
    uint32_t shoff;
    uint32_t flags;
    uint16_t ehsize;
    uint16_t phentsize;
    uint16_t phnum;
    uint16_t shentsize;
    uint16_t shnum;
    uint16_t shstrndx;
};

struct ProgramHeader
{
    uint32_t type;
    uint32_t offset;
    uint32_t vaddr;
    uint32_t paddr;
    uint32_t filesz;
    uint32_t memsz;
    uint32_t flags;
    uint32_t align;
};

namespace
{
    constexpr uint32_t kGuestHeapDefaultBase = 0x00100000u;
    constexpr uint32_t kGuestHeapDefaultAlignment = 16u;
    constexpr uint32_t kGuestHeapSafetyPad = 0x1000u;
    constexpr uint32_t kGuestHeapHardLimit = 0x01F00000u;

    constexpr uint32_t COP0_CAUSE_EXCCODE_MASK = 0x0000007Cu;
    constexpr uint32_t COP0_CAUSE_BD = 0x80000000u;
    constexpr uint32_t COP0_STATUS_EXL = 0x00000002u;
    constexpr uint32_t COP0_STATUS_BEV = 0x00400000u;
    constexpr uint32_t EXCEPTION_VECTOR_GENERAL = 0x80000080u;
    constexpr uint32_t EXCEPTION_VECTOR_TLB_REFILL = 0x80000000u;
    constexpr uint32_t EXCEPTION_VECTOR_BOOT = 0xBFC00200u;

    struct DispatchHistory
    {
        std::array<uint32_t, 64> pcs{};
        uint32_t next = 0u;
        bool wrapped = false;
    };

    thread_local DispatchHistory g_dispatchHistory;

    // Running CRC-32 (IEEE, reflected); start from 0xFFFFFFFF and invert the result.
    uint32_t crc32Update(uint32_t crc, const uint8_t *data, size_t size)
    {
        static const std::array<uint32_t, 256> table = []
        {
            std::array<uint32_t, 256> values{};
            for (uint32_t i = 0; i < values.size(); ++i)
            {
                uint32_t value = i;
                for (uint32_t bit = 0; bit < 8; ++bit)
                {
                    value = (value & 1u) ? (0xEDB88320u ^ (value >> 1u)) : (value >> 1u);
                }
                values[i] = value;
            }
            return values;
        }();
        for (size_t i = 0; i < size; ++i)
        {
            crc = table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8u);
        }
        return crc;
    }

    bool computeFileCrc32(const std::string &path, uint32_t &crcOut)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file.is_open())
        {
            return false;
        }

        uint32_t crc = 0xFFFFFFFFu;
        std::array<uint8_t, 16 * 1024> buffer{};
        while (file.good())
        {
            file.read(reinterpret_cast<char *>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
            const std::streamsize count = file.gcount();
            crc = crc32Update(crc, buffer.data(), static_cast<size_t>(count));
        }
        if (file.bad())
        {
            return false;
        }
        crcOut = ~crc;
        return true;
    }

    void pushDispatchPc(uint32_t pc)
    {
        DispatchHistory &h = g_dispatchHistory;
        h.pcs[h.next] = pc;
        h.next = (h.next + 1u) % static_cast<uint32_t>(h.pcs.size());
        if (h.next == 0u)
        {
            h.wrapped = true;
        }
    }

    std::string formatDispatchHistory()
    {
        const DispatchHistory &h = g_dispatchHistory;
        const uint32_t count = h.wrapped ? static_cast<uint32_t>(h.pcs.size()) : h.next;
        if (count == 0u)
        {
            return "(empty)";
        }

        std::ostringstream oss;
        bool first = true;
        for (uint32_t i = 0u; i < count; ++i)
        {
            const uint32_t idx = (h.next + h.pcs.size() - count + i) % static_cast<uint32_t>(h.pcs.size());
            if (!first)
            {
                oss << " -> ";
            }
            first = false;
            oss << "0x" << std::hex << h.pcs[idx];
        }
        return oss.str();
    }

    uint32_t selectExceptionVector(const R5900Context *ctx, bool tlbRefill)
    {
        if (ctx->cop0_status & COP0_STATUS_BEV)
        {
            return EXCEPTION_VECTOR_BOOT;
        }
        return tlbRefill ? EXCEPTION_VECTOR_TLB_REFILL : EXCEPTION_VECTOR_GENERAL;
    }

    void seedVu0IdleSuccess(R5900Context *ctx)
    {
        if (!ctx)
        {
            return;
        }

        ctx->vu0_clip_flags = 0;
        ctx->vu0_clip_flags2 = 0;
        ctx->vu0_mac_flags = 0;
        ctx->vu0_status = 0;
        ctx->vu0_q = 1.0f;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));
        ctx->vu0_vpu_stat = 0;
        ctx->vu0_vpu_stat2 = 0;
    }

    void copyVu0ContextToState(const R5900Context *ctx, VU1State &state)
    {
        std::memset(&state, 0, sizeof(state));

        for (uint32_t i = 0; i < 32u; ++i)
        {
            _mm_storeu_ps(state.vf[i], ctx->vu0_vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            state.vi[i] = static_cast<int16_t>(ctx->vi[i]);
        }

        _mm_storeu_ps(state.acc, ctx->vu0_acc);
        state.q = ctx->vu0_q;
        state.p = ctx->vu0_p;
        state.i = ctx->vu0_i;
        alignas(16) uint32_t rWords[4]{};
        _mm_storeu_si128(reinterpret_cast<__m128i *>(rWords), _mm_castps_si128(ctx->vu0_r));
        state.r = 0x3F800000u | (rWords[0] & 0x007FFFFFu);
        state.pc = ctx->vu0_pc;
        state.mac = ctx->vu0_mac_flags;
        state.clip = ctx->vu0_clip_flags;
        state.status = ctx->vu0_status;
        state.itop = ctx->vu0_itop;
        state.dBitEnabled = (ctx->vu0_fbrst & (1u << 2)) != 0u;
        state.tBitEnabled = (ctx->vu0_fbrst & (1u << 3)) != 0u;

        state.vf[0][0] = 0.0f;
        state.vf[0][1] = 0.0f;
        state.vf[0][2] = 0.0f;
        state.vf[0][3] = 1.0f;
        state.vi[0] = 0;
    }

    void copyVu0StateToContext(const VU1State &state, R5900Context *ctx)
    {
        for (uint32_t i = 0; i < 32u; ++i)
        {
            ctx->vu0_vf[i] = _mm_loadu_ps(state.vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            ctx->vi[i] = static_cast<uint16_t>(state.vi[i]);
        }

        ctx->vu0_acc = _mm_loadu_ps(state.acc);
        ctx->vu0_q = state.q;
        ctx->vu0_p = state.p;
        ctx->vu0_i = state.i;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int32_t>(state.r)));
        ctx->vu0_mac_flags = state.mac;
        ctx->vu0_clip_flags = state.clip;
        ctx->vu0_clip_flags2 = state.clip;
        ctx->vu0_status = static_cast<uint16_t>(state.status);
        ctx->vu0_itop = state.itop;
        ctx->vu0_pc = state.pc;
        ctx->vu0_tpc = state.pc;
        ctx->vu0_vpu_stat = (ctx->vu0_vpu_stat & 0xFF00u) | (state.stoppedByD ? (1u << 1) : 0u) | (state.stoppedByT ? (1u << 2) : 0u);
        ctx->vu0_vpu_stat2 = 0;

        ctx->vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
        ctx->vi[0] = 0;
    }

    void raiseCop0Exception(R5900Context *ctx, uint32_t exceptionCode, bool tlbRefill = false)
    {
        if (ctx->in_delay_slot)
        {
            ctx->cop0_epc = ctx->branch_pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~COP0_CAUSE_EXCCODE_MASK) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK) |
                              COP0_CAUSE_BD;
        }
        else
        {
            ctx->cop0_epc = ctx->pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~(COP0_CAUSE_EXCCODE_MASK | COP0_CAUSE_BD)) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK);
        }

        ctx->cop0_status |= COP0_STATUS_EXL;
        ctx->pc = selectExceptionVector(ctx, tlbRefill);
        ctx->in_delay_slot = false;
    }

    std::filesystem::path normalizeAbsolutePath(const std::filesystem::path &path)
    {
        if (path.empty())
        {
            return {};
        }

#if defined(PLATFORM_VITA)
        const std::string generic = path.generic_string();
        const std::size_t colon = generic.find(':');
        if (colon != std::string::npos && colon != 0u)
        {
            const std::size_t slash = generic.find_first_of("/\\");
            if (slash == std::string::npos || colon < slash)
            {
                return path.lexically_normal();
            }
        }
#endif

        std::error_code ec;
        const std::filesystem::path absolute = std::filesystem::absolute(path, ec);
        if (ec)
        {
            return path.lexically_normal();
        }
        return absolute.lexically_normal();
    }

    struct DiscManager
    {
        std::mutex mutex;
        uint64_t pathsVersion = 1;
        uint64_t mediaVersion = 1;
        std::shared_ptr<ps2x::iop::Ps2DiscImage> image;

        void resetImage()
        {
            if (image) image->close(); // Outstanding EE/IOP references must release the old OS handle too.
            image.reset();
            ++mediaVersion;
        }
    };

    DiscManager &discManager()
    {
        static DiscManager manager;
        return manager;
    }

    PS2Runtime::IoPaths &runtimeIoPaths()
    {
        static PS2Runtime::IoPaths paths = []()
        {
            PS2Runtime::IoPaths defaults;
            std::error_code ec;
            const std::filesystem::path cwd = std::filesystem::current_path(ec);
            defaults.elfDirectory = ec ? std::filesystem::path(".") : cwd.lexically_normal();
            defaults.hostRoot = defaults.elfDirectory;
            defaults.cdRoot = defaults.elfDirectory;
            defaults.mcRoot = defaults.elfDirectory / "mc0";
            return defaults;
        }();

        return paths;
    }

    std::string readGuestPrintableString(const uint8_t *rdram, uint32_t addr, size_t maxLen)
    {
        std::string out;
        if (!rdram || maxLen == 0)
        {
            return out;
        }

        out.reserve(std::min<size_t>(maxLen, 64));
        for (size_t i = 0; i < maxLen; ++i)
        {
            const char ch = static_cast<char>(rdram[(addr + static_cast<uint32_t>(i)) & PS2_RAM_MASK]);
            if (ch == '\0')
            {
                break;
            }
            if (ch >= 0x20 && ch < 0x7F)
            {
                out.push_back(ch);
            }
            else
            {
                out.push_back('.');
            }
        }
        return out;
    }
}

static void UploadFrame(Texture2D &tex, PS2Runtime *rt, uint32_t &outWidth, uint32_t &outHeight)
{
    dodperf::Scope uploadTimer(dodperf::Upload);
    static uint64_t s_lastPresentationTick = std::numeric_limits<uint64_t>::max();
    static bool s_hasLatchedInitialFrame = false;
    static uint32_t s_lastDisplayFbp = std::numeric_limits<uint32_t>::max();
    static uint32_t s_lastSourceFbp = std::numeric_limits<uint32_t>::max();
    static bool s_lastPreferred = false;
    static uint32_t s_lastWidth = 0u;
    static uint32_t s_lastHeight = 0u;
    static bool s_hasUploadedFrame = false;
    static std::vector<uint8_t> s_scratch;
    static std::vector<uint8_t> s_uploadBuffer(DEFAULT_FB_SIZE, 0u);

    // The scheduler owns its non-atomic tick; consume its published GS counter.
    const uint64_t currentTick = rt->memory().gs().vsyncTick.load(std::memory_order_acquire);
    dodperf::observeTick(currentTick);
    const bool needsLatch = !s_hasLatchedInitialFrame || currentTick != s_lastPresentationTick;
    if (needsLatch)
    {
        rt->gs().latchHostPresentationFrame();
        s_lastPresentationTick = currentTick;
        s_hasLatchedInitialFrame = true;
    }
    else if (s_hasUploadedFrame)
    {
        outWidth = (s_lastWidth != 0u) ? s_lastWidth : FB_WIDTH;
        outHeight = (s_lastHeight != 0u) ? s_lastHeight : DEFAULT_DISPLAY_HEIGHT;
        return;
    }

    s_scratch.clear();
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t displayFbp = 0u;
    uint32_t sourceFbp = 0u;
    bool usedPreferredDisplaySource = false;
    if (!rt->gs().copyLatchedHostPresentationFrame(s_scratch,
                                                   width,
                                                   height,
                                                   &displayFbp,
                                                   &sourceFbp,
                                                   &usedPreferredDisplaySource))
    {
        Image blank = GenImageColor(FB_WIDTH, FB_HEIGHT, MAGENTA);
        UpdateTexture(tex, blank.data);
        UnloadImage(blank);
        outWidth = FB_WIDTH;
        outHeight = DEFAULT_DISPLAY_HEIGHT;
        s_lastWidth = outWidth;
        s_lastHeight = outHeight;
        s_hasUploadedFrame = true;
        return;
    }

    PS2_IF_AGRESSIVE_LOGS({
        static uint32_t s_uploadDebugCount = 0u;
        if (s_uploadDebugCount < 128u ||
            displayFbp != s_lastDisplayFbp ||
            sourceFbp != s_lastSourceFbp ||
            usedPreferredDisplaySource != s_lastPreferred ||
            width != s_lastWidth ||
            height != s_lastHeight)
        {
            std::cout << "[frame:upload] idx=" << s_uploadDebugCount
                      << " tick=" << currentTick
                      << " displayFbp=" << displayFbp
                      << " sourceFbp=" << sourceFbp
                      << " size=" << width << "x" << height
                      << " preferred=" << static_cast<uint32_t>(usedPreferredDisplaySource ? 1u : 0u)
                      << std::endl;
        }
        ++s_uploadDebugCount;
    });
    s_lastDisplayFbp = displayFbp;
    s_lastSourceFbp = sourceFbp;
    s_lastPreferred = usedPreferredDisplaySource;
    s_lastWidth = width;
    s_lastHeight = height;

    std::fill(s_uploadBuffer.begin(), s_uploadBuffer.end(), 0u);
    if (!s_scratch.empty() && width != 0u && height != 0u)
    {
        const uint32_t copyWidth = std::min<uint32_t>(width, FB_WIDTH);
        const uint32_t copyHeight = std::min<uint32_t>(height, FB_HEIGHT);
        const size_t srcRowBytes = static_cast<size_t>(width) * 4u;
        const size_t dstRowBytes = static_cast<size_t>(FB_WIDTH) * 4u;
        const size_t copyRowBytes = static_cast<size_t>(copyWidth) * 4u;
        for (uint32_t y = 0; y < copyHeight; ++y)
        {
            const size_t srcOffset = static_cast<size_t>(y) * srcRowBytes;
            const size_t dstOffset = static_cast<size_t>(y) * dstRowBytes;
            if (srcOffset + copyRowBytes > s_scratch.size() ||
                dstOffset + copyRowBytes > s_uploadBuffer.size())
            {
                break;
            }
            std::memcpy(s_uploadBuffer.data() + dstOffset, s_scratch.data() + srcOffset, copyRowBytes);
        }
    }

    UpdateTexture(tex, s_uploadBuffer.data());
    outWidth = width;
    outHeight = height;
    s_hasUploadedFrame = true;
}

namespace
{
    // [DoD] DOD_IOP_THREAD=1 (default): the IOP emulator runs on its own host thread (KillzoneRecomp patch 0015,
    // Urban Reign port PROGRESS 36); =0: the synchronous path, run from EeScheduler::accountCycles on the EE thread.
    // Read on every EE checkpoint: a plain global set once by the constructor.
    bool g_dodIopThreaded = false;
    ps2x::iop::IopSubsystem *g_dodDiscIop = nullptr; // [DoD] for ps2ChangeCdImage
}

extern std::atomic<uint64_t> g_dodIopEeCyclesTotal; // [DoD] defined below

namespace
{
    // [DoD] EE stall watchdog (IOP thread mode). The IOP runs only up to the EE cycles published to it, so while the
    // EE thread is blocked - a disc read from an image not in the file cache yet, a wait for the GS while it compiles
    // shaders - the IOP and the SPU2 stop too, the 100 ms of queued sound runs out and the player hears a gap (user
    // report: an occasional pop; DOD_CD_READ_DELAY_MS=120 reproduces it: 149 output underruns in 160 s). The same cause
    // as god-of-war-recomp#124 (an EE clock behind real time starved the IOP's audio). The IOP gets max(EE count, H):
    // H is a real-time line that follows the EE count while it keeps up (re-anchored whenever the EE count reaches
    // it) and runs on at 294.912 MHz while the EE falls behind, so the IOP never waits on a blocked EE. The EE clock
    // itself is left alone. (The first version added the stall time to the EE clock: an EE that only waited for its
    // next field counted as stalled, its clock was pushed past real time, it then waited longer for its fields and
    // was "stalled" again - the boot and some rooms ran 15-25 s slow and dipped to 14 fps, sweep247.)
    // DOD_EE_STALL_WATCHDOG=0 disables it. =capped bounds the IOP's lead over the EE to one field (ps2_iop_lead.h): a
    // longer EE pause then pauses the sound too; for ports whose speech or music must not run ahead of the picture.
    class EeStallWatchdog
    {
    public:
        void start(ps2x::iop::IopSubsystem *iop)
        {
            const char *v = std::getenv("DOD_EE_STALL_WATCHDOG");
            if ((v && *v == '0') || !iop || m_worker.joinable())
                return;
            m_stop.store(false);
            m_worker = std::thread([this, iop]() { run(iop); });
        }

        void stop()
        {
            m_stop.store(true);
            if (m_worker.joinable())
                m_worker.join();
        }

    private:
        void run(ps2x::iop::IopSubsystem *iop)
        {
            using Clock = std::chrono::steady_clock;
            constexpr double kEeCyclesPerNs = 0.294912; // 294.912 MHz
            constexpr auto kStall = std::chrono::milliseconds(25); // over a field (16.7 ms): the EE moves at least once a field
            const char *policy = std::getenv("DOD_EE_STALL_WATCHDOG");
            const bool capped = policy && std::strcmp(policy, "capped") == 0;
            uint64_t lastTotal = g_dodIopEeCyclesTotal.load(std::memory_order_acquire);
            Clock::time_point lastMove = Clock::now();
            bool stalled = false;
            uint64_t anchorTotal = 0u; // the real-time line H = anchorTotal + (now - anchorTime) * rate
            Clock::time_point anchorTime{};
            while (!m_stop.load(std::memory_order_acquire))
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                const Clock::time_point now = Clock::now();
                const uint64_t total = g_dodIopEeCyclesTotal.load(std::memory_order_acquire);
                if (total == 0u)
                    continue; // the EE has not started
                // Stall log for the audio trace (the IOP keeps going either way).
                if (total != lastTotal)
                {
                    if (stalled)
                    {
                        char text[128];
                        std::snprintf(text, sizeof(text), "EE thread blocked %.0f ms; the IOP and the sound ran on%s",
                                      std::chrono::duration<double, std::milli>(now - lastMove).count(),
                                      capped ? " (lead limited to one field)" : "");
                        dodAudioTraceNote(text);
                    }
                    lastTotal = total;
                    lastMove = now;
                    stalled = false;
                }
                else if (now - lastMove >= kStall)
                    stalled = true;
                const uint64_t line = anchorTotal + static_cast<uint64_t>(
                    std::chrono::duration<double, std::nano>(now - anchorTime).count() * kEeCyclesPerNs);
                if (anchorTotal == 0u || total >= line)
                {
                    anchorTotal = total; // the EE keeps up: the line follows it
                    anchorTime = now;
                    continue;
                }
                // The EE is behind real time: the IOP follows the line (capped: at most one field ahead of the EE).
                iop->publishEeCycles(capped ? ps2host::iopBudget(total, line) : line);
            }
        }

        std::thread m_worker;
        std::atomic<bool> m_stop{false};
    };

    EeStallWatchdog g_dodEeStallWatchdog;
}

void ps2EnvAliasesInstall(); // ps2_env.cpp: PS2_<name> environment variables are also DOD_<name>

PS2Runtime::PS2Runtime()
{
    ps2EnvAliasesInstall();
    m_iopHost = std::make_unique<PS2IopHostAdapter>(*this);
    m_iopSubsystem = std::make_unique<ps2x::iop::IopSubsystem>(*m_iopHost);
    g_dodDiscIop = m_iopSubsystem.get();
    {
        const char *v = std::getenv("DOD_IOP_THREAD");
        if (!(v && *v == '0'))
        {
            m_iopHost->setPostSifCommands(true);
            m_iopSubsystem->enableThread(true);
            g_dodIopThreaded = true;
            g_dodEeStallWatchdog.start(m_iopSubsystem.get());
        }
    }

    m_eeScheduler = std::make_unique<EeScheduler>(*this);

    // Assign rather than memset: R5900Context's constructor zeroes itself and
    // then applies the COP0 reset values, which a memset here would discard.
    m_cpuContext = R5900Context{};

    // R0 is always zero in MIPS
    m_cpuContext.r[0] = _mm_set1_epi32(0);
    m_cpuContext.vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
    m_cpuContext.vu0_q = 1.0f;
    m_cpuContext.vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));

    // Stack pointer (SP) and global pointer (GP) will be set by the loaded ELF

    m_loadedModules.clear();
    m_guestHeapBlocks.clear();
    m_guestHeapBase = kGuestHeapDefaultBase;
    m_guestHeapEnd = kGuestHeapDefaultBase;
    m_guestHeapLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    m_guestHeapSuggestedBase = kGuestHeapDefaultBase;
    m_guestHeapConfigured = false;
    m_asyncCallbackStackFloor = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    m_asyncCallbackStackTop = PS2_RAM_SIZE;
    if (const char *missesEnv = std::getenv("PS2_MISSES_FILE"); missesEnv && *missesEnv)
    {
        setMissesFile(std::filesystem::path(missesEnv));
    }
}

void PS2Runtime::setDebugUiCallbacks(DebugUiCallback initCallback,
                                     DebugUiCallback drawCallback,
                                     DebugUiCallback shutdownCallback,
                                     void *userData)
{
    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }

    m_debugUiInitCallback = initCallback;
    m_debugUiDrawCallback = drawCallback;
    m_debugUiShutdownCallback = shutdownCallback;
    m_debugUiUserData = userData;
}

PS2Runtime::~PS2Runtime()
{
    flushMissesFile();
    dodkzvu::releaseForMemoryReset(m_memory);
    try
    {
        requestStop();
        ps2_stubs::releaseMpegRuntime(*this);
        if (g_dodDiscIop == m_iopSubsystem.get())
            g_dodDiscIop = nullptr;
        g_dodEeStallWatchdog.stop();
        if (m_iopSubsystem) m_iopSubsystem->shutdown();
        m_iopSubsystem.reset();
        m_iopHost.reset();
#if defined(PLATFORM_VITA)
        m_audioBackend.stopAll();
        m_audioBackend.setAudioReady(false);
#else
        if (IsAudioDeviceReady())
        {
            CloseAudioDevice();
            m_audioBackend.setAudioReady(false);
        }
#endif
        if (m_debugUiInitialized && m_debugUiShutdownCallback)
        {
            m_debugUiShutdownCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = false;
        }

        if (IsWindowReady())
        {
            CloseWindow();
        }

        m_loadedModules.clear();
    }
    catch (const std::exception &e)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: unknown" << std::endl;
    }
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModule(std::string_view path, const void *arguments, uint32_t argumentSize)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->loadModule(path, arguments, argumentSize);
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->loadModuleBuffer(guestAddress, arguments, argumentSize);
}

bool PS2Runtime::stopIopModule(int32_t moduleId, int32_t *result)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->stopModule(moduleId, result);
}

ps2x::iop::RpcAbi PS2Runtime::selectIopRpcAbi(const ps2x::iop::RpcAbiRequest &request) const
{
    return m_iopSubsystem->selectRpcAbi(request);
}

bool PS2Runtime::canBindIopRpc(uint32_t sid) const noexcept
{
    return m_iopSubsystem->canBindRpc(sid);
}

ps2x::iop::RpcResult PS2Runtime::handleIopRpc(uint8_t *rdram, R5900Context *ctx, ps2x::iop::RpcRequest request)
{
    auto scope = m_iopHost->enterCall(ctx, rdram);
    request.callToken = scope.token();
    return m_iopSubsystem->handleRpc(request);
}

void PS2Runtime::notifyIopSifTransfer(uint8_t *rdram, const ps2x::iop::SifTransfer &transfer)
{
    auto scope = m_iopHost->enterCall(nullptr, rdram);
    m_iopSubsystem->onSifTransfer(transfer);
}

std::atomic<uint64_t> g_dodIopEeCyclesTotal{0}; // [DoD] EE cycles handed to the IOP (dod_pcsx2_gs.cpp [fps])

void PS2Runtime::advanceIopEeCycles(uint64_t eeCycles) noexcept
{
    if (g_dodIopThreaded)
    {
        // Publish the EE clock; the IOP thread follows it (IOP time = EE / 8) and never runs ahead. In quanta: a
        // store per checkpoint would be needless cache-line traffic (2048 EE cycles ~ 7 us).
        static uint64_t total = 0;
        static uint64_t publishedTotal = 0;
        total += eeCycles;
        g_dodIopEeCyclesTotal.store(total, std::memory_order_relaxed);
        if (total - publishedTotal >= 2048u)
        {
            publishedTotal = total;
            m_iopSubsystem->publishEeCycles(total);
        }
        return;
    }
    // [DoD] Called on every EE checkpoint (nearly every guest call) with a few cycles, and each IOP run pays a fixed
    // scheduling cost. The cycles are handed over in 4096-cycle quanta (upstream PR #328, GoW port #118; IOP time is
    // unchanged, only its service granularity, ~14 us). KillzoneRecomp kept batching off because file reads hung with
    // it; that hang was WaitSema outside an IOP thread (upstream PR #266, fixed here). DOD_IOP_BATCH=<EE cycles>.
    static uint64_t batch = 0u; // [Fixer] plain static, read on the first call (see EeScheduler::accountCycles)
    if (batch == 0u)
    {
        const char *v = std::getenv("DOD_IOP_BATCH");
        batch = v ? std::max<uint64_t>(1u, std::strtoull(v, nullptr, 10)) : 4096u;
    }
    static uint64_t pending = 0;
    // [DoD] DOD_FPS statistics: one writer (this thread); a plain load/store, not a locked add on every checkpoint.
    g_dodIopEeCyclesTotal.store(g_dodIopEeCyclesTotal.load(std::memory_order_relaxed) + eeCycles, std::memory_order_relaxed);
    pending += eeCycles;
    if (pending < batch)
        return;
    const uint64_t run = pending;
    pending = 0; // before running: IOP -> EE callbacks can re-enter here
    m_iopSubsystem->runEeCycles(run);
}

void PS2Runtime::tickMemoryCardFlush()
{
    if (m_iopSubsystem) m_iopSubsystem->tickMemoryCardFlush();
}

void PS2Runtime::resetIop()
{
    m_iopSubsystem->reset();
}

ps2x::iop::DebugSnapshot PS2Runtime::iopDebugSnapshot() const
{
    return m_iopSubsystem->debugSnapshot();
}

uint32_t PS2Runtime::allocateIopMemory(uint32_t size, uint32_t alignment)
{
    return m_iopSubsystem ? m_iopSubsystem->allocateMemory(size, alignment) : 0u;
}

bool PS2Runtime::freeIopMemory(uint32_t address)
{
    return m_iopSubsystem && m_iopSubsystem->freeMemory(address);
}

bool PS2Runtime::readIopMemory(uint32_t address, void *destination, size_t size) const
{
    return m_iopSubsystem && m_iopSubsystem->readMemory(address, destination, size);
}

bool PS2Runtime::writeIopMemory(uint32_t address, const void *source, size_t size)
{
    return m_iopSubsystem && m_iopSubsystem->writeMemory(address, source, size);
}

bool PS2Runtime::zeroIopMemory(uint32_t address, size_t size)
{
    return m_iopSubsystem && m_iopSubsystem->zeroMemory(address, size);
}

bool PS2Runtime::isIopMemoryRange(uint32_t address, size_t size) const
{
    return m_iopSubsystem && m_iopSubsystem->isMemoryRange(address, size);
}

bool dodVu1LastRunHitBudget(); // vu/ps2_vu1_core.cpp

namespace
{
    // [DoD] From godhand-recomp (sweep R2): on a PS2 the VIF1 waits at the next MSCAL/MSCNT/FLUSH until VU1 reaches its
    // E bit. Here VU1 runs synchronously inside the VIF command with a 65536-cycle budget; a microprogram that outlived
    // it was left mid-program, and the next MSCAL reset its PC and dropped the rest of the batch (missing 3D pieces in
    // busy scenes). It is now continued, which is what the VIF wait amounts to, capped at 16 slices (1,048,576 VU
    // cycles) so that a runaway program still returns. DOD_VU1_FINISH=0 keeps the old single slice. Logged either way.
    constexpr uint32_t kDodVu1Slice = 65536u;
    constexpr uint32_t kDodVu1MaxSlices = 16u;

    void dodFinishVu1Program(VU1Interpreter &vu1, PS2Memory &memory, GS &gs, uint32_t top, uint32_t itop,
                             const char *what, uint32_t startPc)
    {
        static const bool enabled = [] { const char *v = std::getenv("DOD_VU1_FINISH"); return !(v && *v == '0'); }();
        uint32_t slices = 1u;
        while (enabled && dodVu1LastRunHitBudget() && slices < kDodVu1MaxSlices)
        {
            vu1.resume(memory.getVU1Code(), PS2_VU1_CODE_SIZE, memory.getVU1Data(), PS2_VU1_DATA_SIZE, gs, &memory,
                       top, itop, kDodVu1Slice);
            ++slices;
        }
        const bool cut = dodVu1LastRunHitBudget();
        if (slices == 1u && !cut)
            return;
        static std::atomic<uint32_t> longRuns{0u};
        const uint32_t n = longRuns.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (n <= 16u || (n & 1023u) == 0u)
            std::fprintf(stderr, "[vu1] %s 0x%04X (top %u) ran %u slice(s) of %u cycles: %s (long runs so far: %u)\n", what,
                         startPc, top, slices, kDodVu1Slice,
                         cut ? "STILL RUNNING, cut off; the next MSCAL restarts VU1 and the rest of this batch is lost"
                             : "finished (was cut off at the first slice before)",
                         n);
    }
}

bool PS2Runtime::syncCoreSubsystems()
{
    uint8_t *const rdram = m_memory.getRDRAM();
    uint8_t *const gsVram = m_memory.getGSVRAM();
    if (!rdram || !gsVram)
    {
        return false;
    }

    if (m_boundRdram == rdram && m_boundGSVram == gsVram)
    {
        return true;
    }

    m_gs.init(gsVram, static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &m_memory.gs());
    m_gifArbiter.setProcessPacketFn([this](const uint8_t *data, uint32_t size)
                                    { m_gs.processGIFPacket(data, size); });
    m_memory.setGifArbiter(&m_gifArbiter);
    m_memory.m_builtinVu1Mscal = [this](uint32_t startPC, uint32_t top, uint32_t itop)
    {
        R5900Context *cpuContext = m_eeScheduler ? m_eeScheduler->currentContext() : nullptr;
        if (!cpuContext)
        {
            cpuContext = &m_cpuContext;
        }
        m_vu1.state().dBitEnabled =
            (cpuContext->vu0_fbrst & (1u << 10)) != 0u;
        m_vu1.state().tBitEnabled =
            (cpuContext->vu0_fbrst & (1u << 11)) != 0u;
        m_vu1.execute(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                      m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                      m_gs, &m_memory, startPC, top, itop, 65536);
        dodFinishVu1Program(m_vu1, m_memory, m_gs, top, itop, "MSCAL", startPC);
        cpuContext->vu0_vpu_stat =
            (cpuContext->vu0_vpu_stat & ~0x0600u) |
            (m_vu1.state().stoppedByD ? 0x0200u : 0u) |
            (m_vu1.state().stoppedByT ? 0x0400u : 0u);
    };
    m_memory.m_builtinVu1Mscnt = [this](uint32_t top, uint32_t itop)
    {
        R5900Context *cpuContext = m_eeScheduler ? m_eeScheduler->currentContext() : nullptr;
        if (!cpuContext)
        {
            cpuContext = &m_cpuContext;
        }
        m_vu1.state().dBitEnabled =
            (cpuContext->vu0_fbrst & (1u << 10)) != 0u;
        m_vu1.state().tBitEnabled =
            (cpuContext->vu0_fbrst & (1u << 11)) != 0u;
        m_vu1.resume(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                     m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                     m_gs, &m_memory, top, itop, 65536);
        dodFinishVu1Program(m_vu1, m_memory, m_gs, top, itop, "MSCNT", m_vu1.state().pc);
        cpuContext->vu0_vpu_stat =
            (cpuContext->vu0_vpu_stat & ~0x0600u) |
            (m_vu1.state().stoppedByD ? 0x0200u : 0u) |
            (m_vu1.state().stoppedByT ? 0x0400u : 0u);
    };
    m_iopSubsystem->reset();
    m_vu0.reset();
    m_vu1.reset();

    m_boundRdram = rdram;
    m_boundGSVram = gsVram;
    return true;
}

namespace
{
    std::string g_dodWindowTitle; // [DoD] for the audio trace's notes in the title bar
}

bool PS2Runtime::initialize(const char *title)
{
    // [DoD] Test launcher audio trace: the title says it is on ("声音追踪中：听到爆音按 F9 保存最近 60 秒", UTF-8 bytes,
    // whatever the compiler's code page).
    g_dodWindowTitle = title ? title : "";
    if (dodAudioTraceEnabled())
        g_dodWindowTitle += "  \xc2\xb7  \xe5\xa3\xb0\xe9\x9f\xb3\xe8\xbf\xbd\xe8\xb8\xaa\xe4\xb8\xad\xef\xbc\x9a\xe5\x90\xac\xe5\x88\xb0"
                            "\xe7\x88\x86\xe9\x9f\xb3\xe6\x8c\x89 F9 \xe4\xbf\x9d\xe5\xad\x98\xe6\x9c\x80\xe8\xbf\x91 60 \xe7\xa7\x92";
    title = g_dodWindowTitle.c_str();
    try
    {
        if (!m_memory.initialize())
        {
            std::cerr << "Failed to initialize PS2 memory" << std::endl;
            return false;
        }

        if (!syncCoreSubsystems())
        {
            std::cerr << "Failed to bind runtime core subsystems" << std::endl;
            return false;
        }
#if defined(PLATFORM_VITA)
        InitWindow(HOST_WINDOW_WIDTH, HOST_WINDOW_HEIGHT, title); // raylib vita does not support audio
#else
        SetConfigFlags(FLAG_WINDOW_RESIZABLE);
        // [DoD] DOD_WINDOW_UNFOCUSED=1 (long automated tests on the user's desktop): the window opens without taking
        // the keyboard focus, so it neither interrupts typing in another window nor gets those keys.
        if (std::getenv("DOD_WINDOW_UNFOCUSED"))
            SetConfigFlags(FLAG_WINDOW_UNFOCUSED);
        InitWindow(HOST_WINDOW_WIDTH, HOST_WINDOW_HEIGHT, title);
        InitAudioDevice();
        m_audioBackend.setAudioReady(IsAudioDeviceReady());
#endif
        SetTargetFPS(60);
        if (m_debugUiInitCallback)
        {
            m_debugUiInitCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = true;
        }

        return true;
    }
    catch (const std::exception &e)
    {
        std::cerr << "Failed to initialize PS2 runtime: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "Failed to initialize PS2 runtime: unknown exception" << std::endl;
    }

    return false;
}

bool PS2Runtime::loadELF(const std::string &elfPath)
{
    // Overlay images belong to one game: a port registers its own after this call (ps2_overlays.h).
    ps2_overlays::clear();
    if (!ps2_stubs::resetMpegGameProfile(this))
        return false;
    // A runner configures these after loading its game/revision, never for a preceding ELF.
    ps2input::resetSession();
    m_eeScheduler->resetPresentationProfile();
    m_eeScheduler->configurePicturePace(ps2pace::readSettingFromEnv());
    ps2_stubs::resetIpuInitConfig();
    ps2_stubs::resetFontGameProfile();
    ps2_stubs::resetGsGameProfile();
    m_captureMetadataProvider = {};
    configureIoPathsFromElf(elfPath);

    std::ifstream file(elfPath, std::ios::binary);
    if (!file)
    {
        std::cerr << "Failed to open ELF file: " << elfPath << std::endl;
        return false;
    }

    file.seekg(0, std::ios::end);
    const std::streamoff fileSize = file.tellg();
    if (fileSize < static_cast<std::streamoff>(sizeof(ElfHeader)))
    {
        std::cerr << "ELF file is too small: " << elfPath << std::endl;
        return false;
    }
    file.seekg(0, std::ios::beg);

    ElfHeader header{};
    if (!file.read(reinterpret_cast<char *>(&header), sizeof(header)))
    {
        std::cerr << "Failed to read ELF header from: " << elfPath << std::endl;
        return false;
    }

    if (header.magic != ELF_MAGIC)
    {
        std::cerr << "Invalid ELF magic number" << std::endl;
        return false;
    }

    if (header.elf_class != 1u || header.endianness != 1u)
    {
        std::cerr << "Unsupported ELF format (expected 32-bit little-endian)." << std::endl;
        return false;
    }

    if (header.machine != EM_MIPS || header.type != ET_EXEC)
    {
        std::cerr << "Not a MIPS executable ELF file" << std::endl;
        return false;
    }

    if (header.phnum != 0u && header.phentsize < sizeof(ProgramHeader))
    {
        std::cerr << "Unsupported ELF program-header entry size: " << header.phentsize << std::endl;
        return false;
    }

    const uint64_t programHeaderTableEnd =
        static_cast<uint64_t>(header.phoff) +
        static_cast<uint64_t>(header.phnum) * static_cast<uint64_t>(header.phentsize);
    if (programHeaderTableEnd > static_cast<uint64_t>(fileSize))
    {
        std::cerr << "ELF program-header table is out of range." << std::endl;
        return false;
    }

    m_cpuContext.pc = header.entry;
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);

    uint32_t maxLoadedRdramEnd = kGuestHeapDefaultBase;
    uint32_t moduleBase = std::numeric_limits<uint32_t>::max();
    uint32_t moduleEnd = 0u;
    bool loadedAnySegment = false;

    for (uint16_t i = 0; i < header.phnum; i++)
    {
        const uint64_t phOffset =
            static_cast<uint64_t>(header.phoff) +
            static_cast<uint64_t>(i) * static_cast<uint64_t>(header.phentsize);
        if (phOffset + sizeof(ProgramHeader) > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF program header " << i << " is out of range." << std::endl;
            return false;
        }

        ProgramHeader ph{};
        file.seekg(static_cast<std::streamoff>(phOffset), std::ios::beg);
        if (!file.read(reinterpret_cast<char *>(&ph), sizeof(ph)))
        {
            std::cerr << "Failed to read ELF program header " << i << std::endl;
            return false;
        }

        if (ph.type != PT_LOAD || ph.memsz == 0u)
        {
            continue;
        }

        if (ph.filesz > ph.memsz)
        {
            std::cerr << "ELF segment " << i << " has filesz > memsz." << std::endl;
            return false;
        }

        const uint64_t segmentFileEnd = static_cast<uint64_t>(ph.offset) + static_cast<uint64_t>(ph.filesz);
        if (segmentFileEnd > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF segment " << i << " exceeds file bounds." << std::endl;
            return false;
        }

        const bool scratch =
            ph.vaddr >= PS2_SCRATCHPAD_BASE &&
            ph.vaddr < (PS2_SCRATCHPAD_BASE + PS2_SCRATCHPAD_SIZE);

        uint32_t physAddr = 0u;
        try
        {
            physAddr = m_memory.translateAddress(ph.vaddr);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Failed to translate ELF segment " << i
                      << " virtual address 0x" << std::hex << ph.vaddr
                      << std::dec << ": " << e.what() << std::endl;
            return false;
        }
        const uint64_t regionSize = scratch ? static_cast<uint64_t>(PS2_SCRATCHPAD_SIZE)
                                            : static_cast<uint64_t>(PS2_RAM_SIZE);
        const uint64_t segmentMemEnd = static_cast<uint64_t>(physAddr) + static_cast<uint64_t>(ph.memsz);
        if (segmentMemEnd > regionSize && ph.filesz == 0u)
        {
            // [DoD] SLPM_662.75 carries an empty 256-byte PT_LOAD at 0x05000000, outside RDRAM: nothing to copy,
            // and no memory backs that address, so it is skipped instead of failing the load.
            std::cerr << "ELF segment " << i << " (vaddr=0x" << std::hex << ph.vaddr << " memsz=0x" << ph.memsz
                      << std::dec << ") has no file data and lies outside RDRAM; skipped." << std::endl;
            continue;
        }
        if (segmentMemEnd > regionSize)
        {
            std::cerr << "ELF segment " << i << " exceeds "
                      << (scratch ? "scratchpad" : "RDRAM")
                      << " bounds (vaddr=0x" << std::hex << ph.vaddr
                      << " memsz=0x" << ph.memsz << std::dec << ")." << std::endl;
            return false;
        }

        uint8_t *destBase = scratch ? m_memory.getScratchpad() : m_memory.getRDRAM();
        if (!destBase)
        {
            std::cerr << "ELF segment " << i << " has no destination memory backing." << std::endl;
            return false;
        }

        uint8_t *dest = destBase + physAddr;
        if (ph.filesz > 0u)
        {
            file.seekg(static_cast<std::streamoff>(ph.offset), std::ios::beg);
            if (!file.read(reinterpret_cast<char *>(dest), ph.filesz))
            {
                std::cerr << "Failed to read ELF segment " << i << " payload." << std::endl;
                return false;
            }
        }

        if (ph.memsz > ph.filesz)
        {
            std::memset(dest + ph.filesz, 0, ph.memsz - ph.filesz);
        }

        RUNTIME_LOG("Loading segment: 0x" << std::hex << ph.vaddr
                                          << " - 0x" << (static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz))
                                          << " (filesz: 0x" << ph.filesz
                                          << ", memsz: 0x" << ph.memsz << ")"
                                          << std::dec << std::endl);

        if (!scratch)
        {
            maxLoadedRdramEnd = std::max(maxLoadedRdramEnd, static_cast<uint32_t>(segmentMemEnd));
        }

        if (ph.flags & 0x1u) // PF_X
        {
            const uint64_t execEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.filesz);
            if (execEnd <= std::numeric_limits<uint32_t>::max())
            {
                m_memory.registerCodeRegion(ph.vaddr, static_cast<uint32_t>(execEnd));
            }
        }

        loadedAnySegment = true;
        moduleBase = std::min(moduleBase, ph.vaddr);
        const uint64_t segmentVirtualEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz);
        const uint32_t clampedVirtualEnd =
            (segmentVirtualEnd > std::numeric_limits<uint32_t>::max())
                ? std::numeric_limits<uint32_t>::max()
                : static_cast<uint32_t>(segmentVirtualEnd);
        moduleEnd = std::max(moduleEnd, clampedVirtualEnd);
    }

    if (!loadedAnySegment)
    {
        std::cerr << "ELF contains no loadable PT_LOAD segments." << std::endl;
        return false;
    }

    if (maxLoadedRdramEnd > PS2_RAM_SIZE)
    {
        maxLoadedRdramEnd = PS2_RAM_SIZE;
    }

    const uint32_t paddedEnd = (maxLoadedRdramEnd > (PS2_RAM_SIZE - kGuestHeapSafetyPad))
                                   ? PS2_RAM_SIZE
                                   : (maxLoadedRdramEnd + kGuestHeapSafetyPad);
    const uint32_t suggestedHeapBase = alignGuestHeapValue(paddedEnd, kGuestHeapDefaultAlignment);
    {
        std::lock_guard<std::mutex> lock(m_guestHeapMutex);
        if (!m_guestHeapConfigured)
        {
            const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
            m_guestHeapSuggestedBase = std::min(suggestedHeapBase, hardLimit);
            m_guestHeapBase = m_guestHeapSuggestedBase;
            m_guestHeapEnd = m_guestHeapSuggestedBase;
            m_guestHeapLimit = hardLimit;
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
        const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
        m_asyncCallbackStackFloor = std::min(std::max(hardLimit, suggestedHeapBase), PS2_RAM_SIZE);
        m_asyncCallbackStackTop = PS2_RAM_SIZE;
    }

    LoadedModule module;
    module.name = elfPath.substr(elfPath.find_last_of("/\\") + 1);
    module.baseAddress = (moduleBase == std::numeric_limits<uint32_t>::max()) ? 0x00100000u : moduleBase;
    module.size = (moduleEnd > module.baseAddress) ? static_cast<size_t>(moduleEnd - module.baseAddress) : 0u;
    module.active = true;

    m_loadedModules.push_back(module);

    uint32_t elfCrc32 = 0u;
    const bool elfCrc32Valid = computeFileCrc32(elfPath, elfCrc32);
    if (!elfCrc32Valid)
    {
        std::cerr << "[ps2xIOP] failed to compute ELF CRC32 for '" << elfPath << "'" << std::endl;
    }
    {
        std::lock_guard<std::mutex> lock(m_execTrustMutex);
        m_bootElfCrc32 = elfCrc32;
        m_bootElfCrc32Valid = elfCrc32Valid;
    }
    ps2x::iop::GameIdentity identity;
    identity.elfName = module.name;
    identity.entryPoint = m_cpuContext.pc;
    identity.crc32 = elfCrc32;
    std::string discBootName;
    if (const auto disc = ps2GetSharedDiscImage(); disc && disc->isOpen())
    {
        ps2x::iop::DiscFileEntry entry{};
        if (disc->findFile("SYSTEM.CNF", entry, 0) && !entry.isDirectory && entry.size > 0u && entry.size <= 4096u)
        {
            const uint32_t sectorSize = ps2x::iop::Ps2DiscImage::kSectorSize;
            const uint32_t sectors = (entry.size + sectorSize - 1u) / sectorSize;
            std::vector<uint8_t> buf(static_cast<size_t>(sectors) * sectorSize, 0u);
            if (disc->readSectors(entry.lbn, sectors, buf.data()))
            {
                const std::string_view text(reinterpret_cast<const char *>(buf.data()), entry.size);
                size_t pos = 0u;
                while (pos < text.size())
                {
                    size_t end = text.find('\n', pos);
                    if (end == std::string_view::npos)
                        end = text.size();
                    std::string_view line = text.substr(pos, end - pos);
                    pos = end + 1u;
                    while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
                        line.remove_suffix(1u);
                    while (!line.empty() && (line.front() == ' ' || line.front() == '\t'))
                        line.remove_prefix(1u);
                    if (line.size() >= 5u &&
                        std::toupper(static_cast<unsigned char>(line[0])) == 'B' &&
                        std::toupper(static_cast<unsigned char>(line[1])) == 'O' &&
                        std::toupper(static_cast<unsigned char>(line[2])) == 'O' &&
                        std::toupper(static_cast<unsigned char>(line[3])) == 'T' &&
                        line[4] == '2')
                    {
                        if (const size_t eq = line.find('='); eq != std::string_view::npos)
                        {
                            std::string_view value = line.substr(eq + 1u);
                            while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
                                value.remove_prefix(1u);
                            discBootName.assign(value);
                            break;
                        }
                    }
                }
            }
        }
    }
    std::string romError;
    if (!m_romDevice.configure(identity, &romError, discBootName))
    {
        std::cerr << "[ROM0] failed to configure profile: " << romError << std::endl;
        return false;
    }

    resetIop();

    ps2_game_overrides::applyMatching(*this,
                                      elfPath,
                                      m_cpuContext.pc,
                                      elfCrc32,
                                      elfCrc32Valid);

    RUNTIME_LOG("ELF file loaded successfully. Entry point: 0x" << std::hex << m_cpuContext.pc << std::dec);
    return true;
}

const PS2Runtime::IoPaths &PS2Runtime::getIoPaths()
{
    // Preserve the reference-returning API without letting a writer mutate another thread's paths.
    thread_local IoPaths snapshot;
    thread_local uint64_t version = 0;
    auto &manager = discManager();
    std::lock_guard lock(manager.mutex);
    if (version != manager.pathsVersion)
    {
        snapshot = runtimeIoPaths();
        version = manager.pathsVersion;
    }
    return snapshot;
}

std::shared_ptr<ps2x::iop::Ps2DiscImage> ps2GetSharedDiscImage(uint64_t *generation)
{
    auto &manager = discManager();
    std::lock_guard lock(manager.mutex);
    if (generation) *generation = manager.mediaVersion;
    const auto &path = runtimeIoPaths().cdImage;
    if (path.empty()) return nullptr;
    if (!manager.image)
    {
        auto image = std::make_shared<ps2x::iop::Ps2DiscImage>();
        image->open(path);
        manager.image = std::move(image);
    }
    return manager.image->isOpen() ? manager.image : nullptr;
}

void ps2ResetSharedDiscImage()
{
    auto &manager = discManager();
    std::lock_guard lock(manager.mutex);
    manager.resetImage();
}

void PS2Runtime::setIoPaths(const IoPaths &paths)
{
    IoPaths normalized = paths;
    normalized.elfPath = normalizeAbsolutePath(normalized.elfPath);
    normalized.elfDirectory = normalizeAbsolutePath(normalized.elfDirectory);
    normalized.hostRoot = normalizeAbsolutePath(normalized.hostRoot);
    normalized.cdRoot = normalizeAbsolutePath(normalized.cdRoot);
    normalized.mcRoot = normalizeAbsolutePath(normalized.mcRoot);
    normalized.cdImage = normalizeAbsolutePath(normalized.cdImage);

    if (normalized.elfDirectory.empty() && !normalized.elfPath.empty())
    {
        normalized.elfDirectory = normalized.elfPath.parent_path();
    }

    if (normalized.hostRoot.empty())
    {
        normalized.hostRoot = normalized.elfDirectory;
    }
    if (normalized.cdRoot.empty())
    {
        normalized.cdRoot = normalized.elfDirectory;
    }
    if (normalized.mcRoot.empty())
    {
        normalized.mcRoot = normalized.elfDirectory / "mc0";
    }

    ps2_stubs::setMemoryCardRootPath(normalized.mcRoot);
    auto &manager = discManager();
    std::lock_guard lock(manager.mutex);
    auto &current = runtimeIoPaths();
    if (current.cdImage != normalized.cdImage)
        manager.resetImage();
    else if (current.cdRoot != normalized.cdRoot)
        ++manager.mediaVersion;
    current = std::move(normalized);
    ++manager.pathsVersion;
}

void ps2ChangeCdImage(const std::filesystem::path &image)
{
    const auto update = [&image]()
    {
        PS2Runtime::IoPaths paths = PS2Runtime::getIoPaths();
        if (paths.cdImage == normalizeAbsolutePath(image))
            ps2ResetSharedDiscImage();
        paths.cdImage = image;
        PS2Runtime::setIoPaths(paths);
    };
    if (g_dodDiscIop)
        g_dodDiscIop->changeMedia(update);
    else
        update();
}

void PS2Runtime::configureIoPathsFromElf(const std::string &elfPath)
{
    IoPaths paths = getIoPaths();
    paths.elfPath = normalizeAbsolutePath(std::filesystem::path(elfPath));
    if (!paths.elfPath.empty())
    {
        paths.elfDirectory = paths.elfPath.parent_path();
    }

    if (!paths.elfDirectory.empty())
    {
        paths.hostRoot = paths.elfDirectory;
        paths.cdRoot = paths.elfDirectory;
        paths.mcRoot = paths.elfDirectory / "mc0";
    }

    setIoPaths(paths);
}

namespace
{
    bool generatedFunctionTableSlot(uint32_t address, uint32_t &slot)
    {
        if ((address & 3u) != 0u || g_ps2RecompiledFunctionTableSlotCount == 0u)
        {
            return false;
        }

        if (address < g_ps2RecompiledFunctionTableBase || address >= g_ps2RecompiledFunctionTableEnd)
        {
            return false;
        }

        const uint32_t offset = address - g_ps2RecompiledFunctionTableBase;
        slot = offset >> 2;
        return slot < g_ps2RecompiledFunctionTableSlotCount;
    }

    // [DoD] Native trampolines (CD callback, RPC wake-ups) live at unused EE kernel-area addresses below the ELF.
    // They are outside the generated dense table, so they get their own small table.
    constexpr uint32_t kKernelAreaFunctionLimit = 0x00100000u;
    PS2Runtime::RecompiledFunction g_kernelAreaFunctions[kKernelAreaFunctionLimit / 4u] = {};

    PS2Runtime::RecompiledFunction *kernelAreaFunctionSlot(uint32_t address)
    {
        if ((address & 3u) != 0u || address >= kKernelAreaFunctionLimit)
        {
            return nullptr;
        }
        return &g_kernelAreaFunctions[address >> 2];
    }

    // The main function table (and the kernel-area trampolines), without the overlay registry.
    bool staticFunctionAt(uint32_t address)
    {
        uint32_t slot = 0u;
        if (generatedFunctionTableSlot(address, slot))
        {
            return g_ps2RecompiledFunctionTable[slot] != nullptr;
        }
        const PS2Runtime::RecompiledFunction *native = kernelAreaFunctionSlot(address);
        return native != nullptr && *native != nullptr;
    }
}

bool PS2Runtime::replaceFunction(uint32_t address, RecompiledFunction func)
{
    uint32_t slot = 0u;
    if (!generatedFunctionTableSlot(address, slot))
    {
        if (RecompiledFunction *native = kernelAreaFunctionSlot(address))
        {
            *native = func;
            return true;
        }
        std::cerr << "[function-table] cannot replace guest PC 0x" << std::hex << address
                  << ": outside generated dense table [0x" << g_ps2RecompiledFunctionTableBase
                  << ", 0x" << g_ps2RecompiledFunctionTableEnd << ")"
                  << std::dec << std::endl;
        return false;
    }

    g_ps2RecompiledFunctionTable[slot] = func;
    return true;
}

bool PS2Runtime::registerFunction(uint32_t address, RecompiledFunction func)
{
    return replaceFunction(address, func);
}

bool PS2Runtime::hasFunction(uint32_t address) const
{
    if (ps2_overlays::mayCover(address))
    {
        // A resident registered image owns its range, even where the main ELF had code before it was loaded.
        const ps2_overlays::Lookup overlay = ps2_overlays::resolve(m_memory.getRDRAM(), address);
        if (overlay.resolution != ps2_overlays::Resolution::NotCovered)
            return overlay.resolution == ps2_overlays::Resolution::Found;
    }
    return staticFunctionAt(address);
}

const char *describeGuestBranchKind(PS2Runtime::GuestBranchKind kind)
{
    switch (kind)
    {
    case PS2Runtime::GuestBranchKind::DirectJump:
        return "DirectJump";
    case PS2Runtime::GuestBranchKind::DirectCall:
        return "DirectCall";
    case PS2Runtime::GuestBranchKind::IndirectJump:
        return "IndirectJump";
    case PS2Runtime::GuestBranchKind::IndirectCall:
        return "IndirectCall";
    case PS2Runtime::GuestBranchKind::Return:
        return "Return";
    default:
        return "Unknown";
    }
}

PS2Runtime::RecompiledFunction PS2Runtime::lookupFunction(uint32_t address)
{
    pushDispatchPc(address);

    bool overlayOwnsAddress = false;
    if (ps2_overlays::mayCover(address))
    {
        const ps2_overlays::Lookup overlay = ps2_overlays::resolve(m_memory.getRDRAM(), address);
        if (overlay.resolution == ps2_overlays::Resolution::Found)
            return overlay.function;
        overlayOwnsAddress = overlay.resolution == ps2_overlays::Resolution::Missing;
    }

    uint32_t slot = 0u;
    if (overlayOwnsAddress)
    {
        // The resident image has no function here; the main ELF's code at this address was overwritten.
    }
    else if (generatedFunctionTableSlot(address, slot))
    {
        RecompiledFunction fn = g_ps2RecompiledFunctionTable[slot];
        if (fn != nullptr)
        {
            return fn;
        }
    }
    else if (const RecompiledFunction *native = kernelAreaFunctionSlot(address); native != nullptr && *native != nullptr)
    {
        return *native;
    }

    std::cerr << "Error: No exact recompiled function for guest PC 0x" << std::hex << address
              << " tableBase=0x" << g_ps2RecompiledFunctionTableBase
              << " tableEnd=0x" << g_ps2RecompiledFunctionTableEnd
              << " codeRegion=" << (m_memory.isCodeAddress(address) ? "yes" : "no");
    if (ps2_overlays::mayCover(address))
        std::cerr << " overlays=[" << ps2_overlays::describeResident(m_memory.getRDRAM()) << "]";
    std::cerr << " trace=" << formatDispatchHistory()
              << std::dec << std::endl;

    static RecompiledFunction missingFunction = [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t badPc = ctx->pc;
        runtime->reportMissingFunction(rdram,
                                       ctx,
                                       badPc,
                                       0u,
                                       PS2Runtime::GuestBranchKind::IndirectJump,
                                       "dispatch");
    };

    return missingFunction;
}

void PS2Runtime::setMissingFunctionPolicy(MissingFunctionPolicy policy)
{
    m_missingFunctionPolicy.store(static_cast<uint32_t>(policy), std::memory_order_release);
}

PS2Runtime::MissingFunctionPolicy PS2Runtime::missingFunctionPolicy() const
{
    return static_cast<MissingFunctionPolicy>(m_missingFunctionPolicy.load(std::memory_order_acquire));
}

void PS2Runtime::resetMissingFunctionReportOnce()
{
    m_missingFunctionReported.store(false, std::memory_order_release);
}

void PS2Runtime::setMissesFile(const std::filesystem::path &path)
{
    std::lock_guard<std::mutex> lock(m_missesMutex);
    m_missesFilePath = path;
    m_missesHeaderWritten = false;
    m_recordedMisses.clear();
    m_missesEnabled.store(!path.empty(), std::memory_order_release);
}

std::filesystem::path PS2Runtime::missesFile() const
{
    std::lock_guard<std::mutex> lock(m_missesMutex);
    return m_missesFilePath;
}

void PS2Runtime::recordMissingTarget(const uint8_t *rdram, uint32_t targetPc, uint32_t callerRa, uint32_t sourcePc)
{
    constexpr size_t kMaxRecordedMisses = 16384u;
    std::string moduleName = "-";
    if (rdram && ps2_overlays::mayCover(targetPc))
    {
        const ps2_overlays::Lookup ovl = ps2_overlays::resolve(rdram, targetPc);
        if (ovl.image && *ovl.image)
        {
            moduleName = ovl.image;
        }
    }

    char keyBuf[96];
    std::snprintf(keyBuf, sizeof(keyBuf), "%s:%08X", moduleName.c_str(), targetPc);
    const std::string key(keyBuf);

    std::lock_guard<std::mutex> lock(m_missesMutex);
    if (m_missesFilePath.empty())
    {
        return;
    }
    const auto it = m_recordedMisses.find(key);
    if (it != m_recordedMisses.end())
    {
        ++it->second.hits;
        return;
    }
    if (m_recordedMisses.size() >= kMaxRecordedMisses)
    {
        return;
    }

    RecordedMiss entry{};
    entry.targetPc = targetPc;
    entry.callerRa = callerRa;
    entry.sourcePc = sourcePc;
    entry.module = std::move(moduleName);
    entry.hits = 1u;
    const auto [inserted, _] = m_recordedMisses.emplace(key, std::move(entry));

    std::error_code ec;
    if (m_missesFilePath.has_parent_path())
    {
        std::filesystem::create_directories(m_missesFilePath.parent_path(), ec);
    }
    std::ofstream out(m_missesFilePath, std::ios::binary | std::ios::app);
    if (!out)
    {
        return;
    }
    if (!m_missesHeaderWritten)
    {
        out << "# target_pc caller_ra source_pc module hits\n";
        m_missesHeaderWritten = true;
    }
    char line[192];
    std::snprintf(line, sizeof(line),
                  "0x%08X caller=0x%08X source=0x%08X module=%s hits=1\n",
                  inserted->second.targetPc,
                  inserted->second.callerRa,
                  inserted->second.sourcePc,
                  inserted->second.module.c_str());
    out << line;
    out.flush();
}

void PS2Runtime::flushMissesFile()
{
    if (!m_missesEnabled.load(std::memory_order_acquire))
    {
        return;
    }
    std::lock_guard<std::mutex> lock(m_missesMutex);
    if (m_missesFilePath.empty() || m_recordedMisses.empty())
    {
        return;
    }
    std::vector<const RecordedMiss *> sorted;
    sorted.reserve(m_recordedMisses.size());
    for (const auto &[_, rec] : m_recordedMisses)
    {
        sorted.push_back(&rec);
    }
    std::sort(sorted.begin(), sorted.end(), [](const RecordedMiss *a, const RecordedMiss *b)
              {
                  if (a->module != b->module)
                      return a->module < b->module;
                  return a->targetPc < b->targetPc;
              });

    std::error_code ec;
    if (m_missesFilePath.has_parent_path())
    {
        std::filesystem::create_directories(m_missesFilePath.parent_path(), ec);
    }
    std::ofstream out(m_missesFilePath, std::ios::binary | std::ios::trunc);
    if (!out)
    {
        return;
    }
    out << "# target_pc caller_ra source_pc module hits\n";
    char line[224];
    for (const RecordedMiss *rec : sorted)
    {
        std::snprintf(line, sizeof(line),
                      "0x%08X caller=0x%08X source=0x%08X module=%s hits=%llu\n",
                      rec->targetPc,
                      rec->callerRa,
                      rec->sourcePc,
                      rec->module.c_str(),
                      static_cast<unsigned long long>(rec->hits));
        out << line;
    }
    out.flush();
    m_missesHeaderWritten = true;
}

void PS2Runtime::trustExecElfCrc32(uint32_t crc32)
{
    std::lock_guard<std::mutex> lock(m_execTrustMutex);
    if (std::find(m_execTrustedCrc32.begin(), m_execTrustedCrc32.end(), crc32) == m_execTrustedCrc32.end())
        m_execTrustedCrc32.push_back(crc32);
}

bool PS2Runtime::execElfTrusted(uint32_t crc32) const
{
    {
        std::lock_guard<std::mutex> lock(m_execTrustMutex);
        if (m_bootElfCrc32Valid && m_bootElfCrc32 == crc32)
            return true;
        if (std::find(m_execTrustedCrc32.begin(), m_execTrustedCrc32.end(), crc32) != m_execTrustedCrc32.end())
            return true;
    }
    // PS2_EXEC_TRUSTED_CRC32=<hex>[,<hex>...] (with or without 0x), read on every exec: execs are rare.
    const char *env = std::getenv("PS2_EXEC_TRUSTED_CRC32");
    if (!env)
        return false;
    std::string_view list(env);
    while (!list.empty())
    {
        const size_t comma = list.find(',');
        std::string item(list.substr(0, comma));
        list = comma == std::string_view::npos ? std::string_view{} : list.substr(comma + 1u);
        item.erase(std::remove_if(item.begin(), item.end(), [](unsigned char c) { return std::isspace(c) != 0; }),
                   item.end());
        if (item.empty())
            continue;
        char *end = nullptr;
        const unsigned long value = std::strtoul(item.c_str(), &end, 16);
        if (end && *end == '\0' && static_cast<uint32_t>(value) == crc32)
            return true;
    }
    return false;
}

bool PS2Runtime::execPs2Elf(uint8_t *rdram,
                            R5900Context *ctx,
                            std::string_view filename,
                            const std::vector<std::string> &args)
{
    if (!rdram || filename.empty())
    {
        return false;
    }

    // Reject rom0: console ROM executables (not present in a no-BIOS runtime).
    if (filename.size() >= 5u &&
        std::tolower(static_cast<unsigned char>(filename[0])) == 'r' &&
        std::tolower(static_cast<unsigned char>(filename[1])) == 'o' &&
        std::tolower(static_cast<unsigned char>(filename[2])) == 'm' &&
        filename[3] == '0' && filename[4] == ':')
    {
        std::cerr << "[exec] LoadExecPS2 rejected console ROM target: " << filename << std::endl;
        return false;
    }

    constexpr size_t kMaxExecElfBytes = PS2_RAM_SIZE;
    std::vector<uint8_t> elfBytes;
    bool loaded = false;

    if (const auto disc = ps2GetSharedDiscImage(); disc && disc->isOpen())
    {
        ps2x::iop::DiscFileEntry entry{};
        if (disc->findFile(filename, entry, 0) && !entry.isDirectory &&
            entry.size >= sizeof(ElfHeader) && entry.size <= kMaxExecElfBytes)
        {
            const uint32_t sectorSize = ps2x::iop::Ps2DiscImage::kSectorSize;
            const uint32_t sectors = (entry.size + sectorSize - 1u) / sectorSize;
            elfBytes.resize(static_cast<size_t>(sectors) * sectorSize, 0u);
            if (disc->readSectors(entry.lbn, sectors, elfBytes.data()))
            {
                elfBytes.resize(entry.size);
                loaded = true;
            }
        }
    }

    if (!loaded)
    {
        const IoPaths &paths = getIoPaths();
        const PS2VfsMounts mounts{paths.hostRoot, paths.cdRoot, paths.mcRoot};
        std::filesystem::path hostPath;
        if (m_vfs.resolveHostPath(filename, mounts, hostPath))
        {
            std::error_code ec;
            const uint64_t size = std::filesystem::file_size(hostPath, ec);
            if (!ec && size >= sizeof(ElfHeader) && size <= kMaxExecElfBytes)
            {
                std::ifstream in(hostPath, std::ios::binary);
                if (in)
                {
                    elfBytes.resize(static_cast<size_t>(size));
                    if (in.read(reinterpret_cast<char *>(elfBytes.data()), static_cast<std::streamsize>(size)))
                    {
                        loaded = true;
                    }
                }
            }
        }
    }

    if (!loaded || elfBytes.size() < sizeof(ElfHeader))
    {
        std::cerr << "[exec] LoadExecPS2 could not read ELF: " << filename << std::endl;
        return false;
    }

    ElfHeader header{};
    std::memcpy(&header, elfBytes.data(), sizeof(header));
    if (header.magic != ELF_MAGIC || header.elf_class != 1u || header.endianness != 1u ||
        header.machine != EM_MIPS || header.phentsize < sizeof(ProgramHeader) || header.phnum == 0u)
    {
        std::cerr << "[exec] LoadExecPS2 invalid PS2 ELF header: " << filename << std::endl;
        return false;
    }

    const uint64_t phTableBytes = static_cast<uint64_t>(header.phnum) * static_cast<uint64_t>(header.phentsize);
    if (header.phoff > elfBytes.size() || phTableBytes > elfBytes.size() - header.phoff)
    {
        std::cerr << "[exec] LoadExecPS2 truncated program headers: " << filename << std::endl;
        return false;
    }

    struct ValidSegment
    {
        ProgramHeader ph{};
        uint32_t physAddr = 0u;
        bool scratch = false;
    };
    std::vector<ValidSegment> segments;
    segments.reserve(header.phnum);

    for (uint16_t i = 0u; i < header.phnum; ++i)
    {
        ProgramHeader ph{};
        std::memcpy(&ph, elfBytes.data() + header.phoff + static_cast<size_t>(i) * header.phentsize, sizeof(ph));
        if (ph.type != PT_LOAD || ph.memsz == 0u)
            continue;
        if (ph.filesz > ph.memsz)
        {
            std::cerr << "[exec] LoadExecPS2 segment filesz > memsz in " << filename << std::endl;
            return false;
        }
        if (ph.offset > elfBytes.size() || ph.filesz > elfBytes.size() - ph.offset)
        {
            std::cerr << "[exec] LoadExecPS2 segment payload out of file bounds in " << filename << std::endl;
            return false;
        }

        const bool scratch = ph.vaddr >= PS2_SCRATCHPAD_BASE &&
                             ph.vaddr < (PS2_SCRATCHPAD_BASE + PS2_SCRATCHPAD_SIZE);
        uint32_t physAddr = 0u;
        try
        {
            physAddr = m_memory.translateAddress(ph.vaddr);
        }
        catch (...)
        {
            return false;
        }
        const uint64_t regionSize = scratch ? static_cast<uint64_t>(PS2_SCRATCHPAD_SIZE)
                                            : static_cast<uint64_t>(PS2_RAM_SIZE);
        const uint64_t segEnd = static_cast<uint64_t>(physAddr) + static_cast<uint64_t>(ph.memsz);
        if (segEnd > regionSize)
        {
            if (ph.filesz == 0u)
                continue;
            std::cerr << "[exec] LoadExecPS2 segment exceeds memory bounds in " << filename << std::endl;
            return false;
        }
        segments.push_back(ValidSegment{ph, physAddr, scratch});
    }

    if (segments.empty() || header.entry == 0u || (header.entry & 3u) != 0u || header.entry >= PS2_RAM_SIZE)
    {
        std::cerr << "[exec] LoadExecPS2 found no valid segments or bad entry in " << filename << std::endl;
        return false;
    }

    constexpr uint32_t kExecUserRamBase = 0x00080000u;

    // [Fixer] Only code recompiled ahead of time can run. Stage the EE RAM this load would produce and ask what
    // hasFunction() will answer at the entry afterwards: a registered overlay image that matches the staged bytes,
    // or, for the boot ELF itself or a port-declared ELF (same file CRC32), the main function table. Anything else
    // would run the boot ELF's functions over another program's memory, so refuse while EE RAM is still intact.
    const uint32_t elfCrc32 = ~crc32Update(0xFFFFFFFFu, elfBytes.data(), elfBytes.size());
    {
        std::vector<uint8_t> staged(PS2_RAM_SIZE, 0u);
        std::memcpy(staged.data(), rdram, kExecUserRamBase);
        for (const ValidSegment &seg : segments)
        {
            if (!seg.scratch && seg.ph.filesz != 0u)
                std::memcpy(staged.data() + seg.physAddr, elfBytes.data() + seg.ph.offset, seg.ph.filesz);
        }
        ps2_overlays::Lookup overlay{};
        if (ps2_overlays::mayCover(header.entry))
            overlay = ps2_overlays::resolve(staged.data(), header.entry);
        const bool covered = overlay.resolution == ps2_overlays::Resolution::Found ||
                             (overlay.resolution == ps2_overlays::Resolution::NotCovered &&
                              execElfTrusted(elfCrc32) && staticFunctionAt(header.entry));
        if (!covered)
        {
            std::cerr << "[exec] LoadExecPS2 refused " << filename << " (CRC32 0x" << std::hex << elfCrc32
                      << ", entry 0x" << header.entry << std::dec
                      << "): no recompiled code for this ELF. Recompile it as an [overlay] image and register it,"
                      << " or, if the port's function table already holds it, declare its CRC32 with"
                      << " PS2Runtime::trustExecElfCrc32 or PS2_EXEC_TRUSTED_CRC32" << std::endl;
            return false;
        }
    }

    // Clear user EE RAM [0x00080000, PS2_RAM_SIZE) while keeping kernel space < 0x00080000 intact.
    std::memset(rdram + kExecUserRamBase, 0, PS2_RAM_SIZE - kExecUserRamBase);

    uint32_t maxLoadedRdramEnd = kGuestHeapDefaultBase;
    for (const ValidSegment &seg : segments)
    {
        uint8_t *destBase = seg.scratch ? m_memory.getScratchpad() : rdram;
        if (!destBase)
            return false;
        uint8_t *dest = destBase + seg.physAddr;
        if (seg.ph.filesz != 0u)
        {
            std::memcpy(dest, elfBytes.data() + seg.ph.offset, seg.ph.filesz);
        }
        if (seg.ph.memsz > seg.ph.filesz)
        {
            std::memset(dest + seg.ph.filesz, 0, seg.ph.memsz - seg.ph.filesz);
        }
        if (!seg.scratch)
        {
            maxLoadedRdramEnd = std::max(maxLoadedRdramEnd, seg.physAddr + seg.ph.memsz);
        }
        if (seg.ph.flags & 0x1u)
        {
            const uint64_t execEnd = static_cast<uint64_t>(seg.ph.vaddr) + static_cast<uint64_t>(seg.ph.filesz);
            if (execEnd <= std::numeric_limits<uint32_t>::max())
            {
                m_memory.registerCodeRegion(seg.ph.vaddr, static_cast<uint32_t>(execEnd));
            }
        }
    }

    const uint32_t paddedEnd = (maxLoadedRdramEnd > (PS2_RAM_SIZE - kGuestHeapSafetyPad))
                                   ? PS2_RAM_SIZE
                                   : (maxLoadedRdramEnd + kGuestHeapSafetyPad);
    const uint32_t suggestedHeapBase = alignGuestHeapValue(paddedEnd, kGuestHeapDefaultAlignment);
    {
        std::lock_guard<std::mutex> lock(m_guestHeapMutex);
        const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
        m_guestHeapSuggestedBase = std::min(suggestedHeapBase, hardLimit);
        m_guestHeapConfigured = false;
        resetGuestHeapLocked(m_guestHeapSuggestedBase, hardLimit);
    }

    std::vector<std::string> fullArgs;
    fullArgs.reserve(1u + args.size());
    fullArgs.emplace_back(filename);
    for (const std::string &a : args)
        fullArgs.push_back(a);

    std::cerr << "[exec] LoadExecPS2 loaded " << filename << " entry=0x" << std::hex << header.entry
              << " argc=" << std::dec << fullArgs.size() << std::endl;
    return execPs2Entry(rdram, ctx, header.entry, 0u, fullArgs);
}

bool PS2Runtime::execPs2Entry(uint8_t *rdram,
                              R5900Context *ctx,
                              uint32_t entry,
                              uint32_t gp,
                              const std::vector<std::string> &args)
{
    if (!rdram || entry == 0u || (entry & 3u) != 0u || entry >= PS2_RAM_SIZE)
    {
        return false;
    }
    // [Fixer] This only checks that some function answers at the entry, not whose code it is: a program the game's
    // loader put over the boot ELF's range, with no overlay image registered for it, passes with the boot ELF's own
    // function there and then runs the wrong code (docs/GAME_PORTING.md section 6 in PS2Recomp-Fixer).
    if (!hasFunction(entry))
    {
        // [Fixer] ExecPS2 into code that was never recompiled would only reach the missing-function path after the
        // old program's threads and state are gone; refuse while the caller can still handle the error.
        std::cerr << "[exec] ExecPS2 refused entry 0x" << std::hex << entry << std::dec
                  << ": no recompiled function there (add it as an entry point or register its overlay image)"
                  << std::endl;
        return false;
    }

    // Kernel-reserved argument area (8 KiB) above native trampolines (0x1000) and well below SIF slots (0x78000).
    constexpr uint32_t kExecArgvBase = 0x00002000u;
    constexpr uint32_t kExecArgvLimit = 0x00004000u;
    constexpr size_t kMaxArgs = 64u;
    const size_t count = std::min(args.size(), kMaxArgs);
    const uint32_t tableBytes = static_cast<uint32_t>((count + 1u) * sizeof(uint32_t));
    std::memset(rdram + kExecArgvBase, 0, kExecArgvLimit - kExecArgvBase);

    uint32_t strCursor = kExecArgvBase + tableBytes;
    uint32_t writtenCount = 0u;
    for (size_t i = 0u; i < count; ++i)
    {
        const size_t len = args[i].size() + 1u;
        if (len > static_cast<size_t>(kExecArgvLimit - strCursor))
            break;
        std::memcpy(rdram + kExecArgvBase + writtenCount * 4u, &strCursor, sizeof(strCursor));
        std::memcpy(rdram + strCursor, args[i].c_str(), len);
        strCursor += static_cast<uint32_t>(len);
        ++writtenCount;
    }
    const uint32_t nullTerminator = 0u;
    std::memcpy(rdram + kExecArgvBase + writtenCount * 4u, &nullTerminator, sizeof(nullTerminator));

    {
        std::lock_guard<std::mutex> lock(m_eeKernelStateMutex);
        m_eeExitHandlers.clear();
        m_eeSyscallOverrides.clear();
    }
    // The old program's SIF command handlers, packet slots and RPC servers/clients lived in its RAM and threads.
    ps2_stubs::resetSifCmdStateForExec();
    ps2_syscalls::resetEeRpcStateForExec();

    R5900Context nextCtx{};
    nextCtx.pc = entry;
    SET_GPR_U32(&nextCtx, 4, writtenCount);
    SET_GPR_U32(&nextCtx, 5, kExecArgvBase);
    SET_GPR_U32(&nextCtx, 28, gp);
    SET_GPR_U32(&nextCtx, 29, PS2_RAM_SIZE - 0x100u);
    SET_GPR_U32(&nextCtx, 31, 0u);
    m_cpuContext = nextCtx;
    if (ctx)
    {
        *ctx = nextCtx;
    }

    if (m_eeScheduler)
    {
        m_eeScheduler->resetForExec(rdram, nextCtx);
    }
    return true;
}

void PS2Runtime::reportMissingFunction(uint8_t *rdram,
                                       R5900Context *ctx,
                                       uint32_t targetPc,
                                       uint32_t sourcePc,
                                       GuestBranchKind kind,
                                       const char *debugName)
{
    // A missing target that was actually executed is a failed run, even if the configured policy continues for
    // diagnostics and the player later quits.
    m_executionFailed.store(true, std::memory_order_release);
    const MissingFunctionPolicy policy = missingFunctionPolicy();
    const bool firstReport = !m_missingFunctionReported.exchange(true, std::memory_order_acq_rel);

    const uint32_t pc = ctx->pc;
    const uint32_t ra = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0));
    if (m_missesEnabled.load(std::memory_order_relaxed))
    {
        recordMissingTarget(rdram, targetPc, ra, sourcePc);
    }
    const uint32_t sp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[29], 0));
    const uint32_t gp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[28], 0));
    const uint32_t a0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[4], 0));
    const uint32_t a1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[5], 0));
    const uint32_t a2 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[6], 0));
    const uint32_t a3 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[7], 0));
    const uint32_t s0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[16], 0));
    const uint32_t s1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[17], 0));
    const uint32_t v0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[2], 0));
    const uint32_t v1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[3], 0));

    auto readGuestU32At = [rdram](uint32_t addr, uint32_t &out) -> bool
    {
        // TODO this !rdram exist only because of test fix those test later
        if (!rdram || addr > PS2_RAM_SIZE - sizeof(uint32_t))
        {
            out = 0u;
            return false;
        }

        std::memcpy(&out, rdram + addr, sizeof(uint32_t));
        return true;
    };

    auto readGuestU32Offset = [&readGuestU32At](uint32_t base, uint32_t offset, uint32_t &out) -> bool
    {
        if (base > PS2_RAM_SIZE - sizeof(uint32_t) || offset > PS2_RAM_SIZE - sizeof(uint32_t) - base)
        {
            out = 0u;
            return false;
        }

        return readGuestU32At(base + offset, out);
    };

    uint32_t a0Word0 = 0u;
    uint32_t a0Word4 = 0u;
    uint32_t a0Word8 = 0u;
    uint32_t a0WordC = 0u;
    const bool a0Readable =
        readGuestU32Offset(a0, 0x00u, a0Word0) &&
        readGuestU32Offset(a0, 0x04u, a0Word4) &&
        readGuestU32Offset(a0, 0x08u, a0Word8) &&
        readGuestU32Offset(a0, 0x0cu, a0WordC);

    uint32_t s0Word0 = 0u;
    uint32_t s0Word4 = 0u;
    uint32_t s0Word8 = 0u;
    uint32_t s0WordC = 0u;
    const bool s0Readable =
        readGuestU32Offset(s0, 0x00u, s0Word0) &&
        readGuestU32Offset(s0, 0x04u, s0Word4) &&
        readGuestU32Offset(s0, 0x08u, s0Word8) &&
        readGuestU32Offset(s0, 0x0cu, s0WordC);

    uint32_t recordWord0 = 0u;
    uint32_t recordWord4 = 0u;
    uint32_t recordWord8 = 0u;
    uint32_t recordWordC = 0u;
    const bool recordReadable =
        s0Readable && s0Word4 != 0u &&
        readGuestU32Offset(s0Word4, 0x00u, recordWord0) &&
        readGuestU32Offset(s0Word4, 0x04u, recordWord4) &&
        readGuestU32Offset(s0Word4, 0x08u, recordWord8) &&
        readGuestU32Offset(s0Word4, 0x0cu, recordWordC);

    uint32_t vtableSlot0 = 0u;
    uint32_t vtableSlot4 = 0u;
    uint32_t vtableSlot8 = 0u;
    uint32_t vtableSlotC = 0u;
    const bool vtableReadable =
        a0Readable && a0Word0 != 0u &&
        readGuestU32Offset(a0Word0, 0x00u, vtableSlot0) &&
        readGuestU32Offset(a0Word0, 0x04u, vtableSlot4) &&
        readGuestU32Offset(a0Word0, 0x08u, vtableSlot8) &&
        readGuestU32Offset(a0Word0, 0x0cu, vtableSlotC);

    if (firstReport)
    {
        std::ostringstream oss;
        oss << "[guest-branch:missing-target] kind=" << describeGuestBranchKind(kind)
            << " op=" << (debugName ? debugName : "<unknown>")
            << " source=0x" << std::hex << sourcePc
            << " target=0x" << targetPc
            << " pc=0x" << pc
            << " ra=0x" << ra
            << " sp=0x" << sp
            << " gp=0x" << gp
            << " a0=0x" << a0
            << " a1=0x" << a1
            << " a2=0x" << a2
            << " a3=0x" << a3
            << " s0=0x" << s0
            << " s1=0x" << s1
            << " v0=0x" << v0
            << " v1=0x" << v1
            << " a0Readable=" << (a0Readable ? "yes" : "no")
            << " a0[0]=0x" << a0Word0
            << " a0[4]=0x" << a0Word4
            << " a0[8]=0x" << a0Word8
            << " a0[c]=0x" << a0WordC
            << " s0Readable=" << (s0Readable ? "yes" : "no")
            << " s0[0]=0x" << s0Word0
            << " s0[4]=0x" << s0Word4
            << " s0[8]=0x" << s0Word8
            << " s0[c]=0x" << s0WordC
            << " recordReadable=" << (recordReadable ? "yes" : "no")
            << " record[0]=0x" << recordWord0
            << " record[4]=0x" << recordWord4
            << " record[8]=0x" << recordWord8
            << " record[c]=0x" << recordWordC
            << " vtableReadable=" << (vtableReadable ? "yes" : "no")
            << " vtbl[0]=0x" << vtableSlot0
            << " vtbl[4]=0x" << vtableSlot4
            << " vtbl[8]=0x" << vtableSlot8
            << " vtbl[c]=0x" << vtableSlotC
            << " codeRegion=" << (m_memory.isCodeAddress(targetPc) ? "yes" : "no");
        if (ps2_overlays::mayCover(targetPc))
            oss << " overlays=[" << ps2_overlays::describeResident(rdram) << "]";
        oss << " policy=" << static_cast<uint32_t>(policy)
            << " trace=" << formatDispatchHistory()
            << std::dec;

        static std::mutex s_missingFunctionLogMutex;
        {
            std::lock_guard<std::mutex> lock(s_missingFunctionLogMutex);
            std::cerr << oss.str() << std::endl;
        }
    }

    if (firstReport && policy == MissingFunctionPolicy::BreakOnce)
    {
#if defined(_MSC_VER)
        __debugbreak();
#endif // TODO others breakpoints
    }

    if (ctx)
    {
        ctx->pc = targetPc;
    }

    if (policy == MissingFunctionPolicy::Stop)
    {
        requestStop();
    }
}

// [DoD] Set when guest code gives control back to the EE scheduler (a checkpoint yield, or a branch the dispatcher
// cannot follow in place): every generated frame on the host stack must then return. Cleared by the scheduler before
// it enters guest code again. Without it a yield whose pc equals the callee's entry (a recursive call, or a loop head at
// a function's first instruction) looked like "the callee returned" and the caller resumed early with garbage
// (KillzoneRecomp patch 0008: random crashes).
bool g_ps2GuestUnwinding = false;

R5900Context *g_dodLastCtx = nullptr; // [DoD] see dispatchGuestBranch

// [DoD] DOD_CALL_HIST=<first field>[:<fields>]: counts guest calls (target, call site) over a window of fields and
// prints the most frequent ones (EeScheduler drives the window at VBlankStart).
int g_dodCurrentThreadId = 0; // [DoD] set by EeScheduler before each guest slice (-1: nested interrupt handler)
namespace
{
    bool g_dodCallHistOn = false;
    bool g_dodCallHistByThread = std::getenv("DOD_CALL_HIST_THREAD") != nullptr; // key = (target, thread id)
    std::unordered_map<uint64_t, uint64_t> g_dodCallHist;
}
// [DoD] DOD_RAM_DUMP_CALL=<target>:<first field>:<count>: once the field counter reaches <first field>, dump EE RAM
// (DOD_RAM_DUMP dir, DOD_RAM_DUMP_RANGE part) at each of the next <count> calls to <target>, e.g. the game's frame
// flip, so consecutive dumps are exactly one logic tick apart (the guest is stopped while the file is written).
static std::atomic<uint64_t> g_dodField{0};
// [Fixer] Evaluated once at start-up: dispatchGuestBranch runs for every guest call, so the disabled diagnostic
// must cost a predictable branch, not a call plus a thread-safe static guard.
static const bool g_dodRamDumpCallOn =
    (std::getenv("PS2_RAM_DUMP_CALL") != nullptr || std::getenv("DOD_RAM_DUMP_CALL") != nullptr) &&
    (std::getenv("PS2_RAM_DUMP") != nullptr || std::getenv("DOD_RAM_DUMP") != nullptr);
static void dodRamDumpAtCall(uint8_t *rdram, uint32_t target)
{
    static const struct Cfg { uint32_t target = 0; uint64_t first = 0, count = 0; uint32_t lo = 0, hi = 0x2000000u; const char *dir = nullptr; } cfg = []() {
        Cfg c;
        const char *v = std::getenv("PS2_RAM_DUMP_CALL");
        if (!v || !*v) v = std::getenv("DOD_RAM_DUMP_CALL");
        c.dir = std::getenv("PS2_RAM_DUMP");
        if (!c.dir || !*c.dir) c.dir = std::getenv("DOD_RAM_DUMP");
        if (v && c.dir)
        {
            char *end = nullptr;
            c.target = static_cast<uint32_t>(std::strtoul(v, &end, 0));
            if (*end == ':') c.first = std::strtoull(end + 1, &end, 10);
            if (*end == ':') c.count = std::strtoull(end + 1, &end, 10);
        }
        const char *r = std::getenv("PS2_RAM_DUMP_RANGE");
        if (!r || !*r) r = std::getenv("DOD_RAM_DUMP_RANGE");
        if (r)
        {
            char *end = nullptr;
            const uint32_t a = static_cast<uint32_t>(std::strtoul(r, &end, 0));
            if (*end == '-') { const uint32_t b = static_cast<uint32_t>(std::strtoul(end + 1, nullptr, 0)); if (a < b && b <= 0x2000000u) c.lo = a, c.hi = b; }
        }
        return c;
    }();
    static uint64_t done = 0;
    if (cfg.count == 0 || target != cfg.target || done >= cfg.count || g_dodField.load(std::memory_order_relaxed) < cfg.first)
        return;
    char path[512];
    std::snprintf(path, sizeof(path), "%s/call_%03llu.bin", cfg.dir, static_cast<unsigned long long>(done));
    if (FILE *f = std::fopen(path, "wb"))
    {
        std::fwrite(rdram + cfg.lo, 1, cfg.hi - cfg.lo, f);
        std::fclose(f);
    }
    std::fprintf(stderr, "[ram-dump] call %llu at field %llu\n", static_cast<unsigned long long>(done),
                 static_cast<unsigned long long>(g_dodField.load()));
    ++done;
}
void dodCallHistTick(uint64_t field)
{
    g_dodField.store(field, std::memory_order_relaxed);
    static uint64_t first = 0, length = 300;
    static int state = -1;
    if (state < 0)
    {
        const char *v = std::getenv("DOD_CALL_HIST");
        state = v ? 0 : 2;
        if (v)
        {
            first = std::strtoull(v, nullptr, 10);
            if (const char *c = std::strchr(v, ':')) length = std::strtoull(c + 1, nullptr, 10);
        }
    }
    if (state == 0 && field >= first)
    {
        state = 1;
        g_dodCallHistOn = true;
    }
    else if (state == 1 && field >= first + length)
    {
        state = 2;
        g_dodCallHistOn = false;
        std::vector<std::pair<uint64_t, uint64_t>> rows(g_dodCallHist.begin(), g_dodCallHist.end());
        std::sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
        std::fprintf(stderr, "[callhist] fields %llu..%llu, %zu distinct\n", static_cast<unsigned long long>(first),
                     static_cast<unsigned long long>(first + length), rows.size());
        // DOD_CALL_HIST_RANGE=<lo>-<hi> (hex): print every target in that range instead of the top 60.
        uint32_t rangeLo = 0, rangeHi = 0;
        if (const char *r = std::getenv("DOD_CALL_HIST_RANGE"))
        {
            rangeLo = static_cast<uint32_t>(std::strtoul(r, nullptr, 16));
            if (const char *dash = std::strchr(r, '-'))
                rangeHi = static_cast<uint32_t>(std::strtoul(dash + 1, nullptr, 16));
        }
        size_t printed = 0;
        // DOD_CALL_HIST_LIMIT=<n>: print up to n rows (default 200).
        static const size_t limit = []() { const char *v = std::getenv("DOD_CALL_HIST_LIMIT"); return v ? std::strtoull(v, nullptr, 10) : 200ull; }();
        for (size_t i = 0; i < rows.size() && printed < limit; ++i)
        {
            const uint32_t target = static_cast<uint32_t>(rows[i].first >> 32);
            if (rangeHi != 0u ? (target < rangeLo || target >= rangeHi) : i >= 60)
                continue;
            ++printed;
            std::fprintf(stderr, "[callhist] %10llu  %08X <- %08X\n", static_cast<unsigned long long>(rows[i].second),
                         target, static_cast<uint32_t>(rows[i].first));
        }
        g_dodCallHist.clear();
    }
}
uint32_t dodLastGuestPc() { return g_dodLastCtx ? g_dodLastCtx->pc : 0u; }
uint32_t dodLastGuestRa() { return g_dodLastCtx ? static_cast<uint32_t>(_mm_extract_epi32(g_dodLastCtx->r[31], 0)) : 0u; }

bool PS2Runtime::dispatchGuestBranch(uint8_t *rdram,
                                     R5900Context *ctx,
                                     uint32_t targetPc,
                                     uint32_t sourcePc,
                                     uint32_t fallthroughPc,
                                     GuestBranchKind kind,
                                     const char *debugName)
{
    g_dodLastCtx = ctx; // [DoD] diagnostics: the guest context that ran last (ps2_memory.cpp I/O probes)
    if (g_dodRamDumpCallOn)
        dodRamDumpAtCall(rdram, targetPc);
    if (g_dodCallHistOn)
        ++g_dodCallHist[(static_cast<uint64_t>(targetPc) << 32) |
                        (g_dodCallHistByThread ? static_cast<uint32_t>(g_dodCurrentThreadId) : sourcePc)];
    ctx->pc = targetPc;
    const bool isCall = (kind == GuestBranchKind::DirectCall || kind == GuestBranchKind::IndirectCall);

    // Every inter-function transfer is also a deterministic EE safe point.
    // Backward edges inside generated functions use eeCheckpointDue(), while
    // this charge bounds straight-line call chains that have no local loop.
    if (m_eeScheduler && m_eeScheduler->checkpointDue(EeScheduler::kGuestDispatchCycles))
    {
        g_ps2GuestUnwinding = true;
        return false;
    }

    if (!isCall)
    {
        if (!hasFunction(targetPc))
        {
            reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);
        }

        ctx->pc = targetPc;
        g_ps2GuestUnwinding = true;
        return false;
    }

    // [Fixer] Direct hit in the generated function table (nearly every call): the same function and dispatch-history
    // entry hasFunction() + lookupFunction() would give, with one table probe instead of two.
    RecompiledFunction targetFn = nullptr;
    uint32_t directSlot = 0u;
    if (generatedFunctionTableSlot(targetPc, directSlot) &&
        (targetFn = g_ps2RecompiledFunctionTable[directSlot]) != nullptr)
    {
        pushDispatchPc(targetPc);
    }
    else if (!hasFunction(targetPc))
    {
        reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);

        const MissingFunctionPolicy policy = missingFunctionPolicy();

        if (policy == MissingFunctionPolicy::SkipCallDebug && isCall)
        {
            ctx->pc = fallthroughPc;
            return true;
        }

        if (policy == MissingFunctionPolicy::ContinueToTarget)
        {
            ctx->pc = targetPc;
            // if you need the app to keep open to open debug pannel change this to false
            g_ps2GuestUnwinding = true;
            return false;
        }

        g_ps2GuestUnwinding = true;
        return false;
    }

    if (targetFn == nullptr)
        targetFn = lookupFunction(targetPc);
    const uint32_t entryPc = ctx->pc;
    // PS2_VU0_TRACE=<n>: the first n calls to each function in PS2_VU0_TRACE_RANGE=<first>-<last> (the game's libvu0,
    // e.g. 0x105050-0x105D94; without a range nothing is traced) with their register arguments, the 64 bytes at
    // a1/a2/a3 before and at a0 after.
    // [Fixer] Plain statics read on the first call (this runs for every guest call; a guarded static costs a TLS check).
    static int vu0Trace = -1;
    if (vu0Trace < 0)
    {
        const char *v = std::getenv("DOD_VU0_TRACE");
        vu0Trace = v ? std::max(0, std::atoi(v)) : 0;
    }
    static std::pair<uint32_t, uint32_t> vu0TraceRange{0u, 0u};
    static bool vu0TraceRangeRead = false;
    if (vu0Trace > 0 && !vu0TraceRangeRead)
    {
        vu0TraceRangeRead = true;
        if (const char *v = std::getenv("DOD_VU0_TRACE_RANGE"))
        {
            char *end = nullptr;
            vu0TraceRange.first = static_cast<uint32_t>(std::strtoul(v, &end, 0));
            if (*end == '-')
                vu0TraceRange.second = static_cast<uint32_t>(std::strtoul(end + 1, nullptr, 0));
        }
    }
    if (vu0Trace > 0 && targetPc >= vu0TraceRange.first && targetPc < vu0TraceRange.second)
    {
        static std::unordered_map<uint32_t, int> counts;
        if (counts[targetPc]++ < vu0Trace)
        {
            auto guestFloats = [&](uint32_t addr, float (&out)[16])
            {
                std::memset(out, 0, sizeof(out));
                const uint8_t *base = nullptr;
                if ((addr & 0xF0000000u) == 0x70000000u)
                    base = m_memory.getScratchpad() + (addr & 0x3FC0u);
                else if ((addr & 0x1FFFFFFFu) + 64u <= PS2_RAM_SIZE)
                    base = rdram + (addr & 0x1FFFFFFFu);
                if (base)
                    std::memcpy(out, base, sizeof(out));
            };
            const uint32_t a[4] = {getRegU32(ctx, 4), getRegU32(ctx, 5), getRegU32(ctx, 6), getRegU32(ctx, 7)};
            float in1[16], in2[16], in3[16];
            guestFloats(a[1], in1);
            guestFloats(a[2], in2);
            guestFloats(a[3], in3);
            float f[8];
            std::memcpy(f, &ctx->f[12], sizeof(f));
            targetFn(rdram, ctx, this);
            float out[16];
            guestFloats(a[0], out);
            auto line = [](const float *v, int n)
            {
                std::string s;
                char item[24];
                for (int i = 0; i < n; ++i)
                {
                    std::snprintf(item, sizeof(item), "%s%.4g", i ? " " : "", v[i]);
                    s += item;
                }
                return s;
            };
            std::fprintf(stderr, "[vu0-trace] %06X from %06X a0=%08X a1=%08X a2=%08X a3=%08X f12..19=[%s] f0=%.4g\n",
                         targetPc, sourcePc, a[0], a[1], a[2], a[3], line(f, 8).c_str(), ctx->f[0]);
            std::fprintf(stderr, "[vu0-trace]   a1: %s\n[vu0-trace]   a2: %s\n[vu0-trace]   a3: %s\n[vu0-trace]   a0 after: %s\n",
                         line(in1, 16).c_str(), line(in2, 16).c_str(), line(in3, 16).c_str(), line(out, 16).c_str());
        }
        else
        {
            targetFn(rdram, ctx, this);
        }
    }
    else
    {
        targetFn(rdram, ctx, this);
    }

    if (isStopRequested() || ctx->pc == 0u || g_ps2GuestUnwinding)
    {
        return false;
    }

    if (ctx->pc == entryPc)
    {
        ctx->pc = fallthroughPc;
    }

    if (ctx->pc != fallthroughPc)
    {
        g_ps2GuestUnwinding = true; // non-local return (longjmp, tail jump): the scheduler continues at ctx->pc
        return false;
    }
    return true;
}

void PS2Runtime::SignalException(R5900Context *ctx, PS2Exception exception)
{
    if (exception == EXCEPTION_INTEGER_OVERFLOW)
    {
        HandleIntegerOverflow(ctx);
        return;
    }

    raiseCop0Exception(ctx, static_cast<uint32_t>(exception),
                       exception == EXCEPTION_TLB_REFILL);
}

void PS2Runtime::executeVU0Microprogram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    (void)rdram;

    uint8_t *const vu0Code = m_memory.getVU0Code();
    uint8_t *const vu0Data = m_memory.getVU0Data();
    const uint32_t startPC = address & ~0x7u;

    if (!ctx || !vu0Code || !vu0Data || uint64_t{startPC} + 8u > PS2_VU0_CODE_SIZE)
    {
        seedVu0IdleSuccess(ctx);
        return;
    }

    if (m_vu0MicroCallback)
    {
        m_vu0MicroCallback(ctx, startPC);
        return;
    }

    m_vu0.reset();
    copyVu0ContextToState(ctx, m_vu0.state());
    m_vu0.execute(vu0Code, PS2_VU0_CODE_SIZE,
                  vu0Data, PS2_VU0_DATA_SIZE,
                  m_gs, &m_memory,
                  startPC, 0u, ctx->vu0_itop, 4096);
    copyVu0StateToContext(m_vu0.state(), ctx);
}

void PS2Runtime::vu0StartMicroProgram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    // VCALLMS and VCALLMSR both route here.
    executeVU0Microprogram(rdram, ctx, address);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx)
{
    handleSyscall(rdram, ctx, 0);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx, uint32_t encodedSyscallId)
{
    if (ctx->in_delay_slot)
    {
        throw std::runtime_error("Attempted to execute a syscall inside a branch delay slot! "
                                 "This breaks the atomic basic block model and is structurally unsupported by the emulator.");
    }

    const uint32_t syscallId = (encodedSyscallId != 0u)
                                   ? encodedSyscallId
                                   : getRegU32(ctx, 3); // $v1 / $3 is the EE kernel syscall number

    if (ps2_syscalls::dispatchNumericSyscall(syscallId, rdram, ctx, this))
    {
        return;
    }

    // God help you
    ps2_syscalls::TODO(rdram, ctx, this, encodedSyscallId);
}

void PS2Runtime::handleBreak(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_BREAKPOINT);
}

extern std::atomic<bool> g_dodDmacCausesPending; // ps2_memory.cpp

void PS2Runtime::drainCompletedDmacHandlers(uint8_t *rdram)
{
    if (!g_dodDmacCausesPending.load(std::memory_order_acquire))
        return; // [DoD] nothing queued (upstream PR #343)
    for (uint32_t cause : m_memory.consumeCompletedDmacCauses())
    {
        ps2_syscalls::dispatchDmacHandlersForCause(rdram, this, cause);
    }
}

void PS2Runtime::handleTrap(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_TRAP);
}

void PS2Runtime::handleTLBR(uint8_t *rdram, R5900Context *ctx)
{
    uint32_t vpn = 0;
    uint32_t pfn = 0;
    uint32_t mask = 0;
    bool valid = false;

    const uint32_t index = ctx->cop0_index & 0x3Fu;
    if (!m_memory.tlbRead(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Preserve low ASID bits in EntryHi.
    ctx->cop0_entryhi = (ctx->cop0_entryhi & 0x00000FFFu) | (vpn & 0xFFFFF000u);
    ctx->cop0_entrylo0 = (ctx->cop0_entrylo0 & ~0x03FFFFC2u) |
                         ((pfn & 0x000FFFFFu) << 6) |
                         (valid ? 0x2u : 0u);
    ctx->cop0_pagemask = mask & 0x01FFE000u;
}

void PS2Runtime::handleTLBWI(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t index = ctx->cop0_index & 0x3Fu;
    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
    }
}

void PS2Runtime::handleTLBWR(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t entryCount = static_cast<uint32_t>(m_memory.tlbEntryCount());
    if (entryCount == 0)
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    const uint32_t wired = std::min(ctx->cop0_wired, entryCount - 1);
    uint32_t random = ctx->cop0_random % entryCount;
    if (random < wired)
    {
        random = wired;
    }

    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(random, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Keep COP0 bookkeeping in sync with the selected slot.
    ctx->cop0_index = (ctx->cop0_index & ~0x3Fu) | (random & 0x3Fu);
    ctx->cop0_random = (random <= wired) ? (entryCount - 1) : (random - 1);
}

void PS2Runtime::handleTLBP(uint8_t *rdram, R5900Context *ctx)
{
    const int32_t index = m_memory.tlbProbe(ctx->cop0_entryhi & 0xFFFFF000u);
    if (index >= 0)
    {
        ctx->cop0_index = (ctx->cop0_index & ~0x8000003Fu) |
                          (static_cast<uint32_t>(index) & 0x3Fu);
    }
    else
    {
        // MIPS sets probe failure bit (P) in Index[31].
        ctx->cop0_index |= 0x80000000u;
    }
}

void PS2Runtime::clearLLBit(R5900Context *ctx)
{
    // LL/SC reservation is tracked separately from COP0 Status.
    ctx->llbit = 0;
    ctx->lladdr = 0;
}

uint32_t PS2Runtime::alignGuestHeapValue(uint32_t value, uint32_t alignment)
{
    if (alignment == 0)
    {
        return value;
    }

    const uint32_t mask = alignment - 1u;
    if (value > (std::numeric_limits<uint32_t>::max() - mask))
    {
        return std::numeric_limits<uint32_t>::max();
    }
    return (value + mask) & ~mask;
}

bool PS2Runtime::isGuestHeapAlignmentValid(uint32_t alignment)
{
    return alignment != 0u && (alignment & (alignment - 1u)) == 0u;
}

uint32_t PS2Runtime::normalizeGuestHeapAlignment(uint32_t alignment)
{
    if (!isGuestHeapAlignmentValid(alignment))
    {
        return kGuestHeapDefaultAlignment;
    }
    return std::max(alignment, kGuestHeapDefaultAlignment);
}

uint32_t PS2Runtime::clampGuestHeapBase(uint32_t guestBase) const
{
    uint32_t normalized = guestBase;
    if (normalized >= PS2_RAM_SIZE)
    {
        normalized &= PS2_RAM_MASK;
    }
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    return std::min(normalized, hardLimit);
}

uint32_t PS2Runtime::clampGuestHeapLimit(uint32_t guestLimit) const
{
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    if (guestLimit == 0u)
    {
        return hardLimit;
    }
    // [DoD] An explicit limit may reach the end of RAM: SetupHeap(-1) ends at the main thread's stack base, which is
    // above 0x01F00000 in most games (Urban Reign port, PROGRESS 25: their malloc ran out of room).
    return std::min(guestLimit, PS2_RAM_SIZE);
}

void PS2Runtime::resetGuestHeapLocked(uint32_t guestBase, uint32_t guestLimit)
{
    uint32_t base = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    uint32_t limit = clampGuestHeapLimit(guestLimit);
    if (base == 0u)
    {
        const uint32_t fallbackBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
        base = alignGuestHeapValue(clampGuestHeapBase(fallbackBase), kGuestHeapDefaultAlignment);
    }

    if (limit <= base)
    {
        base = alignGuestHeapValue(clampGuestHeapBase(m_guestHeapSuggestedBase), kGuestHeapDefaultAlignment);
        limit = clampGuestHeapLimit(0u);
    }

    if (limit <= base)
    {
        base = 0u;
        limit = 0u;
    }

    m_guestHeapBlocks.clear();
    if (limit > base)
    {
        m_guestHeapBlocks.push_back({base, limit - base, true});
    }

    m_guestHeapBase = base;
    m_guestHeapEnd = base;
    m_guestHeapLimit = limit;
    m_guestHeapConfigured = true;
}

void PS2Runtime::ensureGuestHeapInitializedLocked()
{
    if (m_guestHeapConfigured)
    {
        return;
    }

    const uint32_t suggested = (m_guestHeapSuggestedBase == 0u) ? kGuestHeapDefaultBase : m_guestHeapSuggestedBase;
    resetGuestHeapLocked(suggested, clampGuestHeapLimit(0u));
}

int32_t PS2Runtime::findGuestHeapBlockIndexLocked(uint32_t guestAddr) const
{
    const uint32_t normalizedAddr = guestAddr & PS2_RAM_MASK;
    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock &block = m_guestHeapBlocks[i];
        if (!block.free && block.addr == normalizedAddr)
        {
            return static_cast<int32_t>(i);
        }
    }
    return -1;
}

uint32_t PS2Runtime::allocateGuestBlockLocked(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    if (size > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock block = m_guestHeapBlocks[i];
        if (!block.free)
        {
            continue;
        }

        const uint64_t blockStart = block.addr;
        const uint64_t blockEnd = blockStart + static_cast<uint64_t>(block.size);
        const uint32_t alignedAddr = alignGuestHeapValue(block.addr, normalizedAlignment);
        if (alignedAddr < block.addr)
        {
            continue;
        }

        const uint64_t alignedStart = alignedAddr;
        if (alignedStart > blockEnd)
        {
            continue;
        }

        const uint64_t allocEnd = alignedStart + static_cast<uint64_t>(allocSize);
        if (allocEnd > blockEnd)
        {
            continue;
        }

        const uint32_t prefixSize = static_cast<uint32_t>(alignedStart - blockStart);
        const uint32_t suffixSize = static_cast<uint32_t>(blockEnd - allocEnd);

        std::vector<GuestHeapBlock> replacement;
        replacement.reserve(3);
        if (prefixSize > 0u)
        {
            replacement.push_back({block.addr, prefixSize, true});
        }
        replacement.push_back({alignedAddr, allocSize, false});
        if (suffixSize > 0u)
        {
            replacement.push_back({static_cast<uint32_t>(allocEnd), suffixSize, true});
        }

        m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
        m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i),
                                 replacement.begin(),
                                 replacement.end());

        m_guestHeapEnd = std::max(m_guestHeapEnd, static_cast<uint32_t>(allocEnd));
        return alignedAddr;
    }

    return 0u;
}

void PS2Runtime::coalesceGuestHeapLocked()
{
    if (m_guestHeapBlocks.empty())
    {
        return;
    }

    size_t i = 1;
    while (i < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &prev = m_guestHeapBlocks[i - 1];
        GuestHeapBlock &curr = m_guestHeapBlocks[i];
        const uint64_t prevEnd = static_cast<uint64_t>(prev.addr) + static_cast<uint64_t>(prev.size);
        if (prev.free && curr.free && prevEnd == curr.addr)
        {
            prev.size += curr.size;
            m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
            continue;
        }
        ++i;
    }
}

void PS2Runtime::freeGuestBlockLocked(uint32_t guestAddr)
{
    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    if (index < 0)
    {
        return;
    }

    m_guestHeapBlocks[static_cast<size_t>(index)].free = true;
    coalesceGuestHeapLocked();
}

void PS2Runtime::configureGuestHeap(uint32_t guestBase, uint32_t guestLimit)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    uint32_t normalizedBase = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    if (normalizedBase == 0u)
    {
        normalizedBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
    }
    m_guestHeapSuggestedBase = normalizedBase;
    resetGuestHeapLocked(normalizedBase, guestLimit);
}

uint32_t PS2Runtime::guestMalloc(uint32_t size, uint32_t alignment)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    const uint32_t address = allocateGuestBlockLocked(size, alignment);
    // [DoD] diagnostics: this heap starts right after the ELF, where the game keeps its own heap (upstream PR #347);
    // the first allocations are logged with the guest caller so any HLE path that still uses it shows up.
    static int s_logged = 0;
    if (s_logged < 32)
    {
        ++s_logged;
        std::fprintf(stderr, "[guest-heap] malloc 0x%X -> %08X (guest pc %08X ra %08X)\n", size, address, dodLastGuestPc(),
                     dodLastGuestRa());
    }
    return address;
}

uint32_t PS2Runtime::guestCalloc(uint32_t count, uint32_t size, uint32_t alignment)
{
    if (count == 0u || size == 0u)
    {
        return 0u;
    }
    if (count > (std::numeric_limits<uint32_t>::max() / size))
    {
        return 0u;
    }

    const uint32_t totalSize = count * size;
    const uint32_t guestAddr = guestMalloc(totalSize, alignment);
    if (guestAddr != 0u)
    {
        uint8_t *rdram = m_memory.getRDRAM();
        if (rdram)
        {
            uint32_t physAddr = guestAddr & PS2_RAM_MASK;
            if (physAddr + totalSize <= PS2_RAM_SIZE)
                std::memset(rdram + physAddr, 0, totalSize);
        }
    }

    return guestAddr;
}

uint32_t PS2Runtime::guestRealloc(uint32_t guestAddr, uint32_t newSize, uint32_t alignment)
{
    if (guestAddr == 0u)
    {
        return guestMalloc(newSize, alignment);
    }
    if (newSize == 0u)
    {
        guestFree(guestAddr);
        return 0u;
    }

    if (newSize > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t requestedSize = alignGuestHeapValue(newSize, kGuestHeapDefaultAlignment);

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();

    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    if (index < 0)
    {
        return 0u;
    }

    const size_t blockIndex = static_cast<size_t>(index);
    const uint32_t oldAddr = m_guestHeapBlocks[blockIndex].addr;
    const uint32_t oldSize = m_guestHeapBlocks[blockIndex].size;

    if (requestedSize <= oldSize)
    {
        if (requestedSize < oldSize)
        {
            const uint32_t tailAddr = oldAddr + requestedSize;
            const uint32_t tailSize = oldSize - requestedSize;
            m_guestHeapBlocks[blockIndex].size = requestedSize;
            m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u),
                                     GuestHeapBlock{tailAddr, tailSize, true});
            coalesceGuestHeapLocked();
        }
        return oldAddr;
    }

    if (blockIndex + 1u < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &next = m_guestHeapBlocks[blockIndex + 1u];
        const uint64_t blockEnd = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].addr) +
                                  static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size);
        if (next.free && blockEnd == next.addr)
        {
            const uint64_t combined = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size) +
                                      static_cast<uint64_t>(next.size);
            if (combined >= requestedSize)
            {
                const uint32_t extraNeeded = requestedSize - m_guestHeapBlocks[blockIndex].size;
                m_guestHeapBlocks[blockIndex].size = requestedSize;
                if (next.size == extraNeeded)
                {
                    m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u));
                }
                else
                {
                    next.addr += extraNeeded;
                    next.size -= extraNeeded;
                }
                m_guestHeapEnd = std::max(m_guestHeapEnd, oldAddr + requestedSize);
                return oldAddr;
            }
        }
    }

    const uint32_t newAddr = allocateGuestBlockLocked(newSize, normalizedAlignment);
    if (newAddr == 0u)
    {
        return 0u;
    }

    uint8_t *rdram = m_memory.getRDRAM();
    if (rdram)
    {
        const uint32_t copyBytes = std::min(oldSize, newSize);
        uint32_t dstPhys = newAddr & PS2_RAM_MASK;
        uint32_t srcPhys = oldAddr & PS2_RAM_MASK;
        if (dstPhys + copyBytes <= PS2_RAM_SIZE && srcPhys + copyBytes <= PS2_RAM_SIZE)
            std::memmove(rdram + dstPhys, rdram + srcPhys, copyBytes);
    }

    freeGuestBlockLocked(oldAddr);
    return newAddr;
}

void PS2Runtime::guestFree(uint32_t guestAddr)
{
    if (guestAddr == 0u)
    {
        return;
    }

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    freeGuestBlockLocked(guestAddr);
}

uint32_t PS2Runtime::guestHeapBase() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapBase : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapEnd() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapEnd : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapLimit() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapLimit : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::reserveAsyncCallbackStack(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
    // [DoD] Interrupt/alarm handler stacks come from the EE kernel's part of RAM, below the game's ELF (0x00100000),
    // as on hardware where the kernel runs handlers on its own stack. Carving them from the top of RAM overwrote the
    // stacks Dawn of Dreams keeps there: its main thread (sp 0x01FFFF60) and a task thread (sp 0x01FF7FE0) lost the
    // return addresses they had saved while an alarm handler ran, and returned to pc 0.
    constexpr uint32_t kKernelStackWindowTop = 0x00100000u;
    constexpr uint32_t kKernelStackWindowFloor = 0x00080000u;
    static uint32_t s_kernelStackTop = kKernelStackWindowTop;
    if (s_kernelStackTop >= kKernelStackWindowFloor + allocSize)
    {
        const uint32_t kernelBase = (s_kernelStackTop - allocSize) & ~(normalizedAlignment - 1u);
        if (kernelBase >= kKernelStackWindowFloor)
        {
            const uint32_t kernelTop = s_kernelStackTop;
            s_kernelStackTop = kernelBase;
            return kernelTop - 0x10u;
        }
    }

    uint32_t top = m_asyncCallbackStackTop;
    if (top > PS2_RAM_SIZE)
    {
        top = PS2_RAM_SIZE;
    }
    top &= ~(kGuestHeapDefaultAlignment - 1u);

    if (top <= allocSize)
    {
        return 0u;
    }

    uint32_t base = top - allocSize;
    base &= ~(normalizedAlignment - 1u);
    if (base < m_asyncCallbackStackFloor || base >= top)
    {
        return 0u;
    }

    m_asyncCallbackStackTop = base;
    {
        // [DoD] Past the kernel window: this stack is carved from the top of RAM, where the game keeps thread stacks.
        static uint32_t s_warned = 0u;
        if (s_warned++ < 8u)
            std::fprintf(stderr, "[ee] WARNING: handler/invocation stack %u bytes at 0x%08X is past the kernel window (top of RAM)\n",
                         allocSize, base);
    }
    return top - 0x10u;
}

uint8_t PS2Runtime::Load8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read8(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint16_t PS2Runtime::Load16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read16(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint32_t PS2Runtime::Load32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        const uint32_t value = m_memory.read32(vaddr);
        if (vaddr == 0x12001000u && ps2_stubs::mpegMovieFieldRead(rdram, ctx))
            return value | 0x2000u;
        return value;
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint64_t PS2Runtime::Load64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read64(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

__m128i PS2Runtime::Load128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read128(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return _mm_setzero_si128();
    }
}

void PS2Runtime::Store8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint8_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 1u, value, 0u, "WRITE8", ctx);
    try
    {
        m_memory.write8(vaddr, value);
        drainCompletedDmacHandlers(rdram); // [DoD] any store width can start a DMA (upstream PR #343)
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint16_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 2u, value, 0u, "WRITE16", ctx);
    try
    {
        m_memory.write16(vaddr, value);
        drainCompletedDmacHandlers(rdram); // [DoD] any store width can start a DMA (upstream PR #343)
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint32_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 4u, value, 0u, "WRITE32", ctx);
    try
    {
        m_memory.write32(vaddr, value);
        drainCompletedDmacHandlers(rdram);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint64_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 8u, value, 0u, "WRITE64", ctx);
    try
    {
        m_memory.write64(vaddr, value);
        drainCompletedDmacHandlers(rdram); // [DoD] any store width can start a DMA (upstream PR #343)
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, __m128i value)
{
    alignas(16) uint64_t _parts[2];
    _mm_storeu_si128(reinterpret_cast<__m128i *>(_parts), value);
    ps2TraceGuestWrite(rdram, vaddr, 16u, _parts[0], _parts[1], "WRITE128", ctx);
    try
    {
        m_memory.write128(vaddr, value);
        drainCompletedDmacHandlers(rdram); // [DoD] any store width can start a DMA (upstream PR #343)
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::kickGifDmaChainFromMMIO(uint8_t *rdram,
                                         R5900Context *ctx,
                                         uint32_t dPcrValue,
                                         uint32_t dStatValue,
                                         uint32_t tadr,
                                         uint32_t chcr)
{
    constexpr uint32_t D_PCR = 0x1000E020u;
    constexpr uint32_t D_STAT = 0x1000E010u;
    constexpr uint32_t GIF_TADR = 0x1000A030u;
    constexpr uint32_t GIF_CHCR = 0x1000A000u;

    ps2TraceGuestWrite(rdram, D_PCR, 4u, dPcrValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_PCR, dPcrValue);
    ps2TraceGuestWrite(rdram, D_STAT, 4u, dStatValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_STAT, dStatValue);
    ps2TraceGuestWrite(rdram, GIF_TADR, 4u, tadr, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(GIF_TADR, tadr);
    ps2TraceGuestWrite(rdram, GIF_CHCR, 4u, chcr, 0u, "WRITE32", ctx);
    if (m_memory.tryProcessNativeGifImageUploadChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    if (m_memory.tryProcessNativeGifPackedChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    m_memory.writeIORegister(GIF_CHCR, chcr);
    m_memory.processPendingTransfers();
    drainCompletedDmacHandlers(rdram);
}

void PS2Runtime::requestStop()
{
    m_stopRequested.store(true, std::memory_order_relaxed);
    if (m_eeScheduler)
    {
        m_eeScheduler->requestStop();
    }
}

bool PS2Runtime::isStopRequested() const
{
    return m_stopRequested.load(std::memory_order_relaxed);
}

EeScheduler &PS2Runtime::eeScheduler()
{
    return *m_eeScheduler;
}

const EeScheduler &PS2Runtime::eeScheduler() const
{
    return *m_eeScheduler;
}

void PS2Runtime::postEeEvent(EeEvent event)
{
    m_eeScheduler->postEvent(event);
}

bool PS2Runtime::eeCheckpointDue(uint32_t cycles) noexcept
{
    const bool due = m_eeScheduler->checkpointDue(cycles);
    if (due)
        g_ps2GuestUnwinding = true; // [DoD] the generated frames return to the scheduler
    return due;
}

[[noreturn]] void PS2Runtime::eeWaitVSyncTicks(uint32_t ticks, uint32_t resumePc)
{
    const uint64_t currentTick = m_eeScheduler->currentVSyncTick();
    const uint64_t waitTicks = std::max<uint64_t>(1u, ticks);
    m_eeScheduler->waitVSync(currentTick + waitTicks - 1u,
                             0,
                             [resumePc](R5900Context &context)
                             {
                                 context.pc = resumePc;
                             });
}

void PS2Runtime::addEeExitHandler(int threadId, uint32_t function, uint32_t argument)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers[threadId].push_back({function, argument});
}

std::vector<PS2Runtime::EeExitHandlerRegistration> PS2Runtime::takeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    auto it = m_eeExitHandlers.find(threadId);
    if (it == m_eeExitHandlers.end())
    {
        return {};
    }
    auto handlers = std::move(it->second);
    m_eeExitHandlers.erase(it);
    return handlers;
}

void PS2Runtime::removeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers.erase(threadId);
}

bool PS2Runtime::findEeSyscallOverride(uint32_t syscallNumber, uint32_t &handler) const
{
    std::lock_guard lock(m_eeKernelStateMutex);
    const auto it = m_eeSyscallOverrides.find(syscallNumber);
    if (it == m_eeSyscallOverrides.end())
    {
        return false;
    }
    handler = it->second;
    return true;
}

void PS2Runtime::setEeSyscallOverride(uint8_t *rdram, uint32_t syscallNumber, uint32_t handler)
{
    constexpr uint32_t kTableBase = 0x80011F80u & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
    const int64_t address = static_cast<int64_t>(kTableBase) + offset;

    std::lock_guard lock(m_eeKernelStateMutex);
    if (handler == 0u)
    {
        m_eeSyscallOverrides.erase(syscallNumber);
    }
    else
    {
        m_eeSyscallOverrides[syscallNumber] = handler;
    }
    if (!rdram || address < 0 || address + 4 > kMirrorLimit)
    {
        return;
    }
    const uint32_t guestAddress = static_cast<uint32_t>(address);
    std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
    if (handler == 0u)
    {
        m_eeSyscallMirrorAddresses.erase(guestAddress);
    }
    else
    {
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::initializeEeKernelState(uint8_t *rdram)
{
    if (!rdram)
    {
        return;
    }
    constexpr uint32_t kTableGuestBase = 0x80011F80u;
    constexpr uint32_t kTableBase = kTableGuestBase & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    constexpr uint32_t kProbeBase = 0x000002F0u;

    std::lock_guard lock(m_eeKernelStateMutex);
    for (const uint32_t address : m_eeSyscallMirrorAddresses)
    {
        const uint32_t zero = 0u;
        std::memcpy(rdram + address, &zero, sizeof(zero));
    }
    m_eeSyscallMirrorAddresses.clear();
    const uint32_t high = kTableGuestBase >> 16;
    const uint32_t low = kTableGuestBase & 0xFFFFu;
    std::memcpy(rdram + kProbeBase, &high, sizeof(high));
    std::memcpy(rdram + kProbeBase + 8u, &low, sizeof(low));
    m_eeSyscallMirrorAddresses.insert(kProbeBase);
    m_eeSyscallMirrorAddresses.insert(kProbeBase + 8u);

    for (const auto &[syscallNumber, handler] : m_eeSyscallOverrides)
    {
        const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
        const int64_t address = static_cast<int64_t>(kTableBase) + offset;
        if (address < 0 || address + 4 > kMirrorLimit)
        {
            continue;
        }
        const uint32_t guestAddress = static_cast<uint32_t>(address);
        std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::HandleIntegerOverflow(R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_INTEGER_OVERFLOW);
}

void PS2Runtime::run()
{
    m_executionFailed.store(false, std::memory_order_relaxed);
    m_stopRequested.store(false, std::memory_order_relaxed);
    ps2_stubs::resetSifState();
    resetIop();
    ps2_stubs::resetAudioStubState();
    ps2_stubs::resetMpegStubState();
    initializeEeKernelState(m_memory.getRDRAM());
    m_cpuContext.r[4] = _mm_setzero_si128();
    m_cpuContext.r[5] = _mm_setzero_si128();
    m_cpuContext.r[29] = _mm_set_epi64x(0, static_cast<int64_t>(PS2_RAM_SIZE - 0x10u));
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);
    m_debugRa.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)), std::memory_order_relaxed);
    m_debugSp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[29], 0)), std::memory_order_relaxed);
    m_debugGp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[28], 0)), std::memory_order_relaxed);

    RUNTIME_LOG("Starting execution at address 0x" << std::hex << m_cpuContext.pc << std::dec);

    // A blank image to use as a framebuffer
    Image blank = GenImageColor(FB_WIDTH, FB_HEIGHT, BLANK);
    Texture2D frameTex = LoadTextureFromImage(blank);
    UnloadImage(blank);

    std::atomic<bool> gameThreadFinished{false};

    // [Fixer] PS2_EXIT_AFTER_SECONDS / PS2_EXIT_AFTER_FIELDS (ps2_exit_after.h): automated runs stop themselves cleanly.
    const ps2x::ExitAfter exitAfter = ps2x::ExitAfter::fromEnvironment();
    const auto runStartedAt = std::chrono::steady_clock::now();
    if (exitAfter.enabled())
        std::fprintf(stderr, "[run] exit-after: armed (seconds %.1f, fields %llu; 0 = off)\n", exitAfter.seconds,
                     static_cast<unsigned long long>(exitAfter.fields));

    // [DoD] PCSX2's GS presents into a child window over this one (dod_pcsx2_gs.h); the host loop then only pumps
    // the window and input. Attached before the game thread sends its first GIF data.
    // [Fixer] No EcoQoS for the port, a minidump on crashes (ps2_host_os.h); before any worker thread exists.
    ps2host::configureHostProcess();
    ps2host::installCrashHandler();
    const bool dodPcsx2Gs = dodpcsx2::attach(GetWindowHandle());
    if (dodPcsx2Gs)
        std::fprintf(stderr, "[display] Direct3D child is the sole presenter; host OpenGL swaps disabled\n");

    std::thread gameThread([&]()
                           {
        ThreadNaming::SetCurrentThreadName("GameThread");
        ps2host::setCurrentThreadRole(ps2host::ThreadRole::Game);
        try
        {
            m_eeScheduler->reset(m_memory.getRDRAM(), m_cpuContext);
            m_eeScheduler->run();
            uint32_t pc = m_debugPc.load(std::memory_order_relaxed);
            RUNTIME_LOG("Game thread returned. PC=0x" << std::hex << pc
                      << " RA=0x" << static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)) << std::dec << std::endl);
        }
        catch (const std::exception &e)
        {
            m_executionFailed.store(true, std::memory_order_release);
            std::cerr << "Error during program execution: " << e.what() << std::endl;
        }
        catch (...)
        {
            m_executionFailed.store(true, std::memory_order_release);
            std::cerr << "Error during program execution: unknown exception" << std::endl;
        }
        gameThreadFinished.store(true, std::memory_order_release); });

    uint64_t tick = 0;
    // Encode diagnostic PNGs off the render thread; GL readback stays here.
    // Only one worker exists, so a slow disk cannot grow an unbounded queue.
    std::thread frameCaptureWorker;
    std::atomic<bool> frameCaptureBusy{false};
    dodhost::Pacer hostPacer(dodpcsx2::asynchronous());
    while (!isStopRequested() && !gameThreadFinished.load(std::memory_order_acquire))
    {
        const uint64_t hostFrameStart = dodperf::begin();
        PS2_IF_AGRESSIVE_LOGS({
            tick++;
            if ((tick % 120) == 0)
            {
                uint64_t curDma = m_memory.dmaStartCount();
                uint64_t curGif = m_memory.gifCopyCount();
                uint64_t curGs = m_memory.gsWriteCount();
                uint64_t curVif = m_memory.vifWriteCount();
                const GSRegisters &gs = m_memory.gs();
                const uint32_t dbgPc = m_debugPc.load(std::memory_order_relaxed);
                const uint32_t dbgRa = m_debugRa.load(std::memory_order_relaxed);
                const uint32_t dbgSp = m_debugSp.load(std::memory_order_relaxed);
                const uint32_t dbgGp = m_debugGp.load(std::memory_order_relaxed);
                const auto eeSnapshot = m_eeScheduler->snapshot();

                RUNTIME_LOG("[run:tick] tick=" << tick
                                               << " pc=0x" << std::hex << dbgPc
                                               << " ra=0x" << dbgRa
                                               << " sp=0x" << dbgSp
                                               << " gp=0x" << dbgGp
                                               << " dispfb1=0x" << gs.dispfb1
                                               << " display1=0x" << gs.display1
                                               << std::dec
                                               << " activeThreads=" << eeSnapshot.threads.size()
                                               << " dma=" << curDma
                                               << " gif=" << curGif
                                               << " gsw=" << curGs
                                               << " vif=" << curVif
                                               << std::endl);

            }
        });
        const uint64_t endDrawingStart = dodperf::begin();
        if (dodPcsx2Gs)
        {
            dodpcsx2::hostTick();
            // The GS owns presentation. EndDrawing() would swap a second, black
            // OpenGL surface over the D3D child, especially when the parent fills
            // the monitor. Pump events explicitly: keyboard/gamepad, resize,
            // minimize/restore and WM_CLOSE must keep working without GL swaps.
            PollInputEvents();
        }
        else
        {
            uint32_t presentWidth = FB_WIDTH;
            uint32_t presentHeight = DEFAULT_DISPLAY_HEIGHT;
            UploadFrame(frameTex, this, presentWidth, presentHeight);

            BeginDrawing();
            ClearBackground(BLACK);
            const float srcWidth = static_cast<float>(std::max<uint32_t>(1u, presentWidth));
            const float srcHeight = static_cast<float>(std::max<uint32_t>(1u, presentHeight));
            const float screenWidth = static_cast<float>(GetScreenWidth());
            const float screenHeight = static_cast<float>(GetScreenHeight());
            // [DoD] The GS framebuffer has non-square pixels (e.g. 512x224 in an
            // interlaced field). Present the complete source at the game's 4:3
            // display aspect, as the launcher promises, rather than treating the
            // half-height framebuffer dimensions as its physical screen shape.
            const float displayAspect = 4.0f / 3.0f;
            const float dstWidth = std::min(screenWidth, screenHeight * displayAspect);
            const float dstHeight = dstWidth / displayAspect;
            const Rectangle srcRect{0.0f, 0.0f, srcWidth, srcHeight};
            const Rectangle dstRect{
                (screenWidth - dstWidth) * 0.5f,
                (screenHeight - dstHeight) * 0.5f,
                dstWidth,
                dstHeight};
            DrawTexturePro(frameTex, srcRect, dstRect, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
            if (m_debugUiInitialized && m_debugUiDrawCallback)
            {
                m_debugUiDrawCallback(*this, m_debugUiUserData);
            }
            EndDrawing();
        }
        ps2_host_menu::hostTick();   // [Fixer] the in-game menu, when the runner enabled it (ps2_host_menu.h)
        ps2_host_report::hostTick(); // [Fixer] perf overlay samples (ps2_host_report.h)
        // Optional host tools, both off by default (no-ops then): the F2 cheat menu and its RAM cheats (ps2_cheats.cpp),
        // then the F3 trainer panel (ps2_trainer.cpp), which yields to an open F2 panel.
        ps2CheatsHostTick(m_memory.getRDRAM());
        ps2TrainerHostTick();
        dodPollHostPadInput(); // publish capture/menu state and fresh input before the idle wait
        hostPacer.wait();
        dodperf::end(dodperf::EndDrawing, endDrawingStart);

        // [DoD] Test launcher audio trace: F9 saves the last 60 s of sound and events (ps2_iop_host.cpp); the title
        // shows "已保存声音追踪：<folder>" for 5 s.
        if (dodAudioTraceEnabled())
        {
            static double titleResetAt = 0.0;
            // DOD_AUDIO_TRACE_AUTOSAVE=<seconds>: one save at that time, as F9 would (tests).
            static double autoSaveAt = []() { const char *v = std::getenv("DOD_AUDIO_TRACE_AUTOSAVE"); return v ? std::atof(v) : 0.0; }();
            const bool autoSave = autoSaveAt > 0.0 && GetTime() >= autoSaveAt;
            if (autoSave)
                autoSaveAt = 0.0;
            if (IsKeyPressed(KEY_F9) || autoSave)
            {
                const std::string saved = dodAudioTraceSave();
                SetWindowTitle((g_dodWindowTitle + "  \xc2\xb7  \xe5\xb7\xb2\xe4\xbf\x9d\xe5\xad\x98\xe5\xa3\xb0\xe9\x9f\xb3\xe8\xbf\xbd\xe8\xb8\xaa\xef\xbc\x9a" + saved).c_str());
                titleResetAt = GetTime() + 5.0;
            }
            else if (titleResetAt > 0.0 && GetTime() >= titleResetAt)
            {
                SetWindowTitle(g_dodWindowTitle.c_str());
                titleResetAt = 0.0;
            }
        }

        // [DoD] DOD_LINE_CAPTURE_DIR=<dir> (diagnostics, the upscaling-lines hunt): F8 saves, into a new
        // <dir>\capture_<n>, a burst of GS output snapshots, the draw table (each draw's effect kind and the particle
        // fix's decision) and PCSX2's dump of the next frames, and info.txt (room, movie, game frame, scale, options,
        // GPU); the title shows the folder for 5 s.
        if (static const char *lineCaptureDir = std::getenv("DOD_LINE_CAPTURE_DIR"); lineCaptureDir && *lineCaptureDir)
        {
            static unsigned lineCaptures = 0u;
            static double lineTitleResetAt = 0.0;
            // DOD_LINE_CAPTURE_AT=<seconds>[,<seconds>...]: a capture at each time, as F8 would (tests);
            // DOD_LINE_CAPTURE_MODE=light: one snapshot and the frame output only (about 10 MB instead of 100).
            static std::vector<double> lineAutoAt = []() {
                std::vector<double> at;
                if (const char *v = std::getenv("DOD_LINE_CAPTURE_AT"))
                    for (const char *p = v; *p;)
                    {
                        char *end = nullptr;
                        const double t = std::strtod(p, &end);
                        if (end == p)
                            break;
                        if (t > 0.0)
                            at.push_back(t);
                        p = *end == ',' ? end + 1 : end;
                    }
                std::sort(at.begin(), at.end(), std::greater<double>()); // the next one last
                return at;
            }();
            // DOD_LINE_CAPTURE_MODE=ab: light, and of two frames the second without the particle fix (A/B at one moment).
            static const char *lineMode = std::getenv("DOD_LINE_CAPTURE_MODE");
            static const bool lineAb = lineMode && std::strcmp(lineMode, "ab") == 0;
            static const bool lineLight = lineAb || (lineMode && std::strcmp(lineMode, "light") == 0);
            const bool lineAuto = !lineAutoAt.empty() && GetTime() >= lineAutoAt.back();
            while (!lineAutoAt.empty() && GetTime() >= lineAutoAt.back())
                lineAutoAt.pop_back();
            if (IsKeyPressed(KEY_F8) || lineAuto)
            {
                std::string dir;
                do
                    dir = std::string(lineCaptureDir) + "/capture_" + std::to_string(++lineCaptures);
                while (std::filesystem::exists(dir));
                std::error_code ec;
                std::filesystem::create_directories(dir + "/draws", ec);
                std::string gameInfo = "time " + std::to_string(GetTime()) + " s\n";
                if (m_captureMetadataProvider)
                    gameInfo += m_captureMetadataProvider(m_memory.getRDRAM());
                dodpcsx2::requestLineCapture(dir.c_str(), lineLight, lineAb, gameInfo.c_str());
                std::fprintf(stderr, "[line-capture] %s -> %s (field %llu)\n", lineAuto ? "auto" : "F8", dir.c_str(),
                             static_cast<unsigned long long>(dodpcsx2::presents()));
                SetWindowTitle((g_dodWindowTitle + "  \xc2\xb7  F8 " + dir).c_str());
                lineTitleResetAt = GetTime() + 5.0;
            }
            else if (lineTitleResetAt > 0.0 && GetTime() >= lineTitleResetAt)
            {
                SetWindowTitle(g_dodWindowTitle.c_str());
                lineTitleResetAt = 0.0;
            }
        }

        // [DoD] Opt-in validation of the final application framebuffer, including
        // GS circuit composition and the window aspect transform. This uses our
        // own graphics context, not an OS screenshot or a replacement game image.
        static const char *frameCaptureDir = std::getenv("DOD_FRAME_CAPTURE_DIR");
        static const double frameCaptureEvery = []() { const char *v = std::getenv("DOD_FRAME_CAPTURE_EVERY"); const double s = v ? std::atof(v) : 0.0; return s > 0.05 ? s : 5.0; }(); // [DoD] seconds
        static double nextFrameCapture = frameCaptureEvery;
        static unsigned frameCaptureIndex = 0;
        if (frameCaptureDir && *frameCaptureDir && frameCaptureIndex < 720u &&
            GetTime() >= nextFrameCapture && !frameCaptureBusy.load(std::memory_order_acquire))
        {
            dodperf::Scope exportTimer(dodperf::Export);
            if (dodPcsx2Gs)
            {
                // [DoD] The image is PCSX2's GS output (its final presentation, internal resolution).
                const std::string bmpPath = std::string(frameCaptureDir) + "/present_" +
                                            std::to_string(frameCaptureIndex++) + ".bmp";
                dodpcsx2::requestSnapshot(bmpPath.c_str());
                nextFrameCapture = GetTime() + frameCaptureEvery;
            }
            else
            {
            if (frameCaptureWorker.joinable()) frameCaptureWorker.join();
            const std::string capturePath = std::string(frameCaptureDir) + "/present_" +
                                            std::to_string(frameCaptureIndex++) + ".png";
            // TakeScreenshot strips directory components in raylib 5.5; export
            // the same final framebuffer explicitly to the isolated run folder.
            Image capture = LoadImageFromScreen();
            frameCaptureBusy.store(true, std::memory_order_release);
            frameCaptureWorker = std::thread([capture, capturePath, &frameCaptureBusy]() {
                ExportImage(capture, capturePath.c_str());
                UnloadImage(capture);
                frameCaptureBusy.store(false, std::memory_order_release);
            });
            nextFrameCapture = GetTime() + frameCaptureEvery;
            }
        }
        dodperf::end(dodperf::HostFrame, hostFrameStart);
        g_dodHostFrames.fetch_add(1u, std::memory_order_relaxed);
        dodperf::report();

        if (exitAfter.enabled())
        {
            const double hostSeconds =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - runStartedAt).count();
            const std::string reached = exitAfter.reached(hostSeconds, g_dodField.load(std::memory_order_relaxed));
            if (!reached.empty())
            {
                std::fprintf(stderr, "[run] exit-after: %s reached, stopping cleanly\n", reached.c_str());
                std::fflush(stderr);
                requestStop();
                break;
            }
        }

        if (WindowShouldClose())
        {
            RUNTIME_LOG("[run] window close requested, breaking out of loop");
            requestStop();
            break;
        }
    }

    requestStop();
    if (frameCaptureWorker.joinable()) frameCaptureWorker.join();
    if (gameThread.joinable())
    {
        gameThread.join();
    }

    dodpcsx2::shutdown();

    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }
    dodShutdownGamepad();
    UnloadTexture(frameTex);
    CloseWindow();
    flushMissesFile();

    RUNTIME_LOG("[run] exiting loop");
}
