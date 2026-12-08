#pragma once
// [Fixer] Profile-guided optimisation support (PS2X_PGO, docs/PGO.md in PS2Recomp-Fixer).

namespace ps2x
{
    // True in a PS2X_PGO=GENERATE (instrumented) build.
    bool pgoInstrumented() noexcept;

    // Writes the training profile (.profraw, named by LLVM_PROFILE_FILE) now. The LLVM profile runtime writes it from
    // an atexit handler, which std::_Exit, quick_exit and TerminateProcess skip, and the runners end with std::_Exit:
    // without this call every training run leaves an empty profile. Call it on each runner exit path, after the
    // runtime has stopped. Later calls rewrite the file with the counters so far. Thread-safe; returns true when a
    // profile was written. Does nothing and returns false in other builds.
    bool pgoFlush() noexcept;
}
