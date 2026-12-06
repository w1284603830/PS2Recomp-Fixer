// Synchronous EE adapter for PCSX2 microVU and the PCSX2 VU interpreters.
#include "runtime/ps2_vu_backend.h"
#include "ps2_runtime.h"
#include "runtime/ee_scheduler.h"
#include "kzvu.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <string_view>

namespace dodkzvu
{
    namespace
    {
        PS2Runtime *g_runtime = nullptr;
        uint64_t g_codeGeneration = ~0ull;
        uint64_t g_vu0CodeGeneration = ~0ull;
        constexpr uint32_t kBudget = 1u << 24; // synchronous VCALLMS / MSCAL cycle budget

        int clampModeFromEnvironment(const char *name)
        {
            const char *value = std::getenv(name);
            if (!value)
                return 1;
            if (value[0] < '0' || value[0] > '3' || value[1] != '\0')
            {
                // Reported, never silently replaced, and never an exception that would close a windowed build
                // without a message: keep the shared default.
                std::fprintf(stderr, "[vu] %s='%s' is not 0..3; using clamp mode 1\n", name, value);
                return 1;
            }
            return value[0] - '0';
        }

        std::string_view vu0BackendFromEnvironment(std::string_view vu1Mode)
        {
            const std::string_view fallback = vu1Mode == "builtin" ? "builtin" : "microvu";
            const char *value = std::getenv("PS2_VU0_BACKEND");
            if (!value || !*value)
                return fallback;
            const std::string_view mode(value);
            if (mode == "microvu" || mode == "interp" || mode == "builtin")
                return mode;
            std::cerr << "[vu] invalid PS2_VU0_BACKEND='" << mode
                      << "' (expected microvu, interp or builtin); using " << fallback << '\n';
            return fallback;
        }

        void executeVu0(R5900Context *ctx, uint32_t startPC)
        {
            const uint64_t generation = g_runtime->memory().getVU0CodeGeneration();
            if (generation != g_vu0CodeGeneration)
            {
                kzvu0MicroWritten(0, kKzvu0CodeSize);
                g_vu0CodeGeneration = generation;
            }

            alignas(16) uint32_t vf[32][4], acc[4], r[4];
            uint32_t iBits, qBits;
            std::memcpy(vf, ctx->vu0_vf, sizeof(vf));
            std::memcpy(acc, &ctx->vu0_acc, sizeof(acc));
            std::memcpy(r, &ctx->vu0_r, sizeof(r));
            std::memcpy(&iBits, &ctx->vu0_i, sizeof(iBits));
            std::memcpy(&qBits, &ctx->vu0_q, sizeof(qBits));
            const Kzvu0Host host{vf, ctx->vi, acc, &ctx->vu0_status, &ctx->vu0_mac_flags,
                                 &ctx->vu0_clip_flags, &ctx->vu0_clip_flags2, r, &iBits, &qBits};
            kzvu0SetItop(ctx->vu0_itop);
            const Kzvu0CallOut out = kzvu0Call(host, startPC, kBudget, ctx->vu0_fbrst);
            std::memcpy(ctx->vu0_vf, vf, sizeof(vf));
            std::memcpy(&ctx->vu0_acc, acc, sizeof(acc));
            std::memcpy(&ctx->vu0_r, r, sizeof(r));
            std::memcpy(&ctx->vu0_i, &iBits, sizeof(iBits));
            std::memcpy(&ctx->vu0_q, &qBits, sizeof(qBits));
            ctx->vu0_pc = out.tpc;
            ctx->vu0_tpc = out.tpc;
            ctx->vu0_vpu_stat = (ctx->vu0_vpu_stat & 0xFF00u) | (out.vpuStat & 0xFFu);
            ctx->vu0_vpu_stat2 = 0;
        }

        void onXgkick(void *, const uint8_t *packet, uint32_t bytes, uint32_t)
        {
            if (g_runtime)
                g_runtime->memory().submitGifPacket(GifPathId::Path1, packet, bytes);
        }

        R5900Context *eeContext()
        {
            return g_runtime->eeScheduler().currentContext();
        }

        void prepare(uint32_t top, uint32_t itop)
        {
            const uint64_t generation = g_runtime->memory().getVU1CodeGeneration();
            if (generation != g_codeGeneration)
            {
                kzvuMicroWritten(0, kKzvuCodeSize);
                g_codeGeneration = generation;
            }
            const R5900Context *ctx = eeContext();
            kzvuSetFBRST(ctx ? ctx->vu0_fbrst : 0u);
            kzvuSetTop(top, itop);
        }

        void finish()
        {
            for (int i = 0; i < 16 && kzvuRunning() && (kzvuVpuStat() & 0x0600u) == 0u; ++i)
                kzvuContinue(kBudget);
            if (R5900Context *ctx = eeContext())
                ctx->vu0_vpu_stat = (ctx->vu0_vpu_stat & ~0x0600u) | (kzvuVpuStat() & 0x0600u);
        }
    }

    void releaseForMemoryReset(PS2Memory &memory) noexcept
    {
        if (g_runtime && &g_runtime->memory() == &memory)
        {
            g_runtime->setVu0MicroCallback({});
            memory.setVu1MscalCallback({});
            memory.setVu1MscntCallback({});
            g_runtime = nullptr;
            g_codeGeneration = g_vu0CodeGeneration = ~0ull;
        }
    }
}

void dodKzvuUninstall(PS2Runtime &runtime)
{
    using namespace dodkzvu;
    PS2Memory &memory = runtime.memory();
    memory.detachExternalVu0Memory();
    memory.detachExternalVu1Memory();
    runtime.setVu0MicroCallback({});
    memory.setVu1MscalCallback({});
    memory.setVu1MscntCallback({});
    if (g_runtime == &runtime)
        g_runtime = nullptr;
    g_codeGeneration = g_vu0CodeGeneration = ~0ull;
}

bool dodKzvuInstall(PS2Runtime &runtime, const char *mode)
{
    using namespace dodkzvu;
    const std::string_view vu1Mode = mode ? mode : "microvu";
    const std::string_view vu0Mode = vu0BackendFromEnvironment(vu1Mode);
    const int vu1Clamp = clampModeFromEnvironment("PS2_VU1_CLAMP");
    const int vu0Clamp = clampModeFromEnvironment("PS2_VU0_CLAMP");
    if (vu1Mode == "builtin" && vu0Mode == "builtin")
    {
        dodKzvuUninstall(runtime);
        std::fprintf(stderr, "[vu] VU1=builtin VU0=builtin (PS2Recomp interpreters)\n");
        return false;
    }

    // kzvu owns one pair of VUs per process. Preserve a previous runtime's memory before reusing it.
    if (g_runtime && g_runtime != &runtime)
        dodKzvuUninstall(*g_runtime);
    const bool newSession = !g_runtime && kzvuIsInit();
    KzvuConfig config;
    config.useJit = vu1Mode != "interp";
    config.vu0UseJit = vu0Mode != "interp";
    config.clampMode = vu1Clamp;
    config.vu0ClampMode = vu0Clamp;
    config.iBitHack = false;
    config.flagHack = true;
    config.xgkick = &onXgkick;
    std::string error;
    if (!kzvuInit(config, &error))
    {
        dodKzvuUninstall(runtime);
        std::fprintf(stderr, "[vu] kzvu initialization failed (%s); using builtin VU1 and VU0\n", error.c_str());
        return false;
    }
    if (newSession)
        kzvuReset();
    g_runtime = &runtime;
    PS2Memory &memory = runtime.memory();
    if (vu1Mode == "builtin")
    {
        memory.detachExternalVu1Memory();
        memory.setVu1MscalCallback({});
        memory.setVu1MscntCallback({});
    }
    else
    {
        memory.attachExternalVu1Memory(kzvuCodeMem(), kzvuDataMem());
        g_codeGeneration = ~0ull;
        memory.setVu1MscalCallback([](uint32_t startPC, uint32_t top, uint32_t itop)
        {
            prepare(top, itop);
            kzvuExecute(startPC, kBudget);
            finish();
        });
        memory.setVu1MscntCallback([](uint32_t top, uint32_t itop)
        {
            prepare(top, itop);
            kzvuExecute(0xFFFFFFFFu, kBudget);
            finish();
        });
    }
    if (vu0Mode == "builtin")
    {
        memory.detachExternalVu0Memory();
        runtime.setVu0MicroCallback({});
    }
    else
    {
        memory.attachExternalVu0Memory(kzvu0CodeMem(), kzvu0DataMem());
        g_vu0CodeGeneration = ~0ull;
        runtime.setVu0MicroCallback(executeVu0);
    }
    std::fprintf(stderr, "[vu] VU1=%s (clamp %d) VU0=%s (clamp %d)\n",
                 vu1Mode.data(), vu1Clamp, vu0Mode.data(), vu0Clamp);
    return true;
}
