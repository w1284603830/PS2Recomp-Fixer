// [Fixer] PS2X_PGO=GENERATE support: write the training profile before the runner's std::_Exit (ps2_pgo.h).
#include "ps2_pgo.h"

#include <cstdio>
#include <mutex>

// cmake/PS2XClangRelease.cmake defines PS2X_PGO_GENERATE for instrumented builds; clang-cl does not define
// __LLVM_INSTR_PROFILE_GENERATE, clang on other targets does.
#if defined(PS2X_PGO_GENERATE) || defined(__LLVM_INSTR_PROFILE_GENERATE)
#define PS2X_PGO_RUNTIME 1
extern "C" int __llvm_profile_write_file(void);
#else
#define PS2X_PGO_RUNTIME 0
#endif

namespace ps2x
{
    bool pgoInstrumented() noexcept
    {
        return PS2X_PGO_RUNTIME != 0;
    }

    bool pgoFlush() noexcept
    {
#if PS2X_PGO_RUNTIME
        static std::mutex s_mutex;
        std::lock_guard<std::mutex> lock(s_mutex);
        const int rc = __llvm_profile_write_file();
        // tools/pgo/pgo_train.py looks for this line to tell a written profile from an empty one.
        std::fprintf(stderr, "[pgo] training profile %s\n", rc == 0 ? "written" : "NOT written (see LLVM_PROFILE_FILE)");
        std::fflush(stderr);
        return rc == 0;
#else
        return false;
#endif
    }
}
