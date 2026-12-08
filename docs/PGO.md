# Release builds with clang-cl, PGO and ThinLTO

[繁體中文](PGO.zh-TW.md) · [Porting](GAME_PORTING.md) · [Cross-device performance](CROSS_DEVICE_OPTIMIZATION.md) ·
[Regression testing](REGRESSION_TESTING.md)

The ports built on this base ship their runtime compiled with clang-cl and lld-link (LLVM 23.1.5) and optimised with a
profile recorded while the game runs (profile-guided optimisation, PGO). This page shows how to do the same for your
port: what to install, how to build, how to design the training runs, how to check the result and when to train again.
The base cannot ship a profile for you: a profile describes one game, one build of it and one LLVM version.

Contents: [1 Why](#1-why-and-when-it-is-worth-it) · [2 Setup](#2-setup) · [3 Builds](#3-build-trees-and-commands) ·
[4 Workloads](#4-choosing-workloads) · [5 Training](#5-train-merge-and-read-the-receipt) ·
[6 Verify](#6-build-with-the-profile-and-verify-it) · [7 Retraining](#7-when-to-retrain) ·
[8 ThinLTO](#8-thinlto) · [9 Problems](#9-problems-and-their-causes) · [10 Checklist](#10-checklist)

## 1. Why, and when it is worth it

PS2Recomp turns every guest instruction into a few small C++ operations: register moves, address checks, calls into
the memory, scheduler and VU/GS bridges. How fast that runs depends mostly on the compiler's decisions: whether small
helpers such as `PS2Runtime::isSpecialAddress` and the memory accessors are inlined into the generated functions,
how large their stack frames are, and which side of each branch is laid out as the fall-through. PGO gives the
compiler the actual counts from a run of the game, so the hot paths are inlined and laid out together and the cold
ones (slow memory paths, exceptions, diagnostics) are moved away.

Measured on ports built on this base (each port's own scene and PC; measure your own game before claiming anything):

| Port | Build | Result |
| --- | --- | --- |
| Ultraman Fighting Evolution Rebirth | clang-cl, then + PGO (4 workloads) | game thread CPU 43.3% → 28.1% (−35%): clang alone −20%, PGO a further −19%; EXE 23% smaller |
| Onimusha 3 | clang-cl, + PGO, + ThinLTO | game thread CPU 51.4% → 36.3% in a fight (cumulative −9% / −22% / −29%); capped to 0.6 logical CPUs, the game's own frame rate 29.3 → 36.9 |
| Onimusha: Dawn of Dreams | clang-cl + PGO, plus generated-code `/GS-` and native rewrites | game thread CPU −36% in a fight (the compiler's share was not measured separately) |

All three were measured with the A/B rules of [§6](#6-build-with-the-profile-and-verify-it): two builds running at the
same time on disjoint CPU sets, swapped, four pairs.

Worth it when the port is functionally complete and the game thread (EE) is what limits the frame rate on slower PCs.
Not worth it yet while the port is still changing every day (every change to hot code needs a new training, §7), and
it does little when the GPU or the GS plugin is the limit (`pcsx2gs.dll` is a separate DLL that is not part of the
profile). The clang-cl build alone (no PGO) is a safe first step: it needs no training.

## 2. Setup

- **LLVM 23.1.5**, the official Windows package: `python tools/fetch_llvm.py` downloads it from the LLVM GitHub
  release, checks its size and SHA-256 and extracts what the build needs (about 260 MB) to `third_party\_llvm\`.
  `build_all.ps1` and `tools/pgo/pgo_train.py` find it there; another folder can be given with `-LlvmDir` /
  `--llvm-dir` or `PS2X_LLVM_DIR`. Do not use the LLVM installer or winget (they may ask for administrator rights), and
  do not count on Visual Studio's `VC\Tools\Llvm` (it may have no clang-cl). Other LLVM versions build, but a profile
  only works with the LLVM version that wrote it.
- **Visual Studio 2022** with the C++ x64 tools and its CMake (which includes Ninja). `build_all.ps1` imports the
  `vcvars64` environment by itself; clang-cl uses the MSVC headers and libraries.
- **Python 3.9+** (3.11+ to read `.toml` workload files; older Python reads the same keys from `.json`).
- **Room and time**: an instrumented EXE is about 3 times the size of the release one (164 MB against 51 MB in one
  port), each training run writes 30-55 MB, the merged profile is 45-80 MB, and each instrumented or optimised build of
  a whole port takes as long as a normal clean build (4-7 minutes on 12 threads for the ports above).

`kzvu.lib` (microVU) and `pcsx2gs.dll` stay MSVC builds. lld-link links the MSVC-built `kzvu.lib` without trouble.

## 3. Build trees and commands

`build_all.ps1` keeps each kind of build in its own folder, so switching never forces a clean rebuild:

| Command (`powershell -NoProfile -ExecutionPolicy Bypass -File build_all.ps1 -Part ps2recomp ...`) | Folder |
| --- | --- |
| `-Toolchain clang` (the default, same as no options) | `build\clang\ps2recomp` |
| `-Toolchain clang -Pgo generate` (instrumented training build) | `build\clang-pgogen\ps2recomp` |
| `-Toolchain clang -Pgo use -PgoProfile <merged.profdata>` | `build\clang-pgo\ps2recomp` |
| any of the clang ones with `-Lto runtime` or `-Lto all` (§8) | `...-lto-runtime`, `...-lto-all` |
| `-Toolchain msvc`: Visual Studio generator, no PGO or ThinLTO | `build\ps2recomp` |

The clang builds use Ninja with no `CMAKE_BUILD_TYPE` and the flags `/O2 /DNDEBUG -msse4.1 -Wno-everything`, as the
ports' release builds do. `-msse4.1` is required: MSVC accepts SSE4.1 intrinsics without `/arch`, clang only when the
target feature is on, and SSE4.1 is the runtime's CPU baseline. Every build runs the same test gate as MSVC
(`ps2x_tests`, the IOP suites, the GS cache suites).

### 3.1 Try the whole loop without a game

The same steps as a real port, with the test program `ps2x_tests` standing in for the game (the `ps2x-tests` workflow
runs exactly this in its `clang-pgo` job):

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File fetch_deps.ps1        # once per clone
python tools/fetch_llvm.py                                                # once
powershell -NoProfile -ExecutionPolicy Bypass -File build_all.ps1 -Part kzvu  # once
powershell -NoProfile -ExecutionPolicy Bypass -File build_all.ps1 -Part ps2recomp -Toolchain clang -Pgo generate -NoTests
python tools/pgo/pgo_train.py run --workloads examples/pgo/ci_ps2x_tests.toml --out build/pgo-selftest
python tools/pgo/pgo_train.py merge --out build/pgo-selftest
python tools/pgo/pgo_train.py report --profdata build/pgo-selftest/merged.profdata
powershell -NoProfile -ExecutionPolicy Bypass -File build_all.ps1 -Part ps2recomp -Toolchain clang -Pgo use -PgoProfile build/pgo-selftest/merged.profdata
```

The `run` step prints `ok: exit 24 ...` (24 is the number of named known test failures, which is expected here), the
last step prints a `PGO check` summary and then the usual test results. That profile trains the unit tests, not a
game: do not use it for anything else.

### 3.2 A port with its own CMake

If your port configures PS2Recomp itself instead of through `build_all.ps1`, set the same cache options. A port on a
base from before 2026-12-08 first needs the base's PS2Recomp changes (`cmake/PS2XClangRelease.cmake`, `ps2_pgo`,
`ps2_exit_after`). Bring them in as [SYNC_TO_PORT.md](SYNC_TO_PORT.md) §2.3 shows, not by applying the patch file.

```bat
cmake -S <PS2Recomp> -B build\clang-pgo -G Ninja -DCMAKE_BUILD_TYPE= ^
  -DCMAKE_C_COMPILER=<LLVM>/bin/clang-cl.exe -DCMAKE_CXX_COMPILER=<LLVM>/bin/clang-cl.exe ^
  -DCMAKE_LINKER=<LLVM>/bin/lld-link.exe -DCMAKE_AR=<LLVM>/bin/llvm-lib.exe -DCMAKE_RC_COMPILER=<LLVM>/bin/llvm-rc.exe ^
  "-DCMAKE_CXX_FLAGS=/DWIN32 /D_WINDOWS /EHsc /bigobj /utf-8 /O2 /DNDEBUG -Wno-everything" ^
  "-DCMAKE_C_FLAGS=/DWIN32 /D_WINDOWS /utf-8 /O2 /DNDEBUG -Wno-everything" ^
  -DPS2X_PGO=USE -DPS2X_PGO_PROFILE=C:/path/merged.profdata -DPS2X_LTO=OFF  ...your other options
```

Run it from a Visual Studio x64 developer prompt (or after `vcvars64.bat`). `cmake/PS2XClangRelease.cmake` adds
`-msse4.1`, the instrumentation and the profile runtime (`PS2X_PGO=GENERATE`), the profile and its two diagnostics
(`USE`), and ThinLTO (`PS2X_LTO`). Ninja does not notice when only the profile's contents change: give each new profile
a new file name (`build_all.ps1` passes a copy named after the content hash, so a new profile rebuilds everything and
the same one rebuilds nothing).

### 3.3 The runner must write the profile

The LLVM profile runtime writes the `.profraw` from an `atexit` handler, and `std::_Exit`, `quick_exit` and
`TerminateProcess` skip it. The runners in this repository end with `std::_Exit`, so each exit path calls
`ps2x::pgoFlush()` (`ps2_pgo.h`) first. If your port has its own `main`, do the same on every path that ends a normal
run:

```cpp
#include "ps2_pgo.h"
...
    runtime.run();                 // returns after PS2_EXIT_AFTER_*, the window closing, or the game exiting
    ps2x::pgoFlush();              // a no-op returning false outside -Pgo generate builds
    std::_Exit(0);
```

Crash handlers do not write a profile: a crashed training run does not count.

## 4. Choosing workloads

This is the step that decides how much PGO gives. A workload is one run of the instrumented build that plays one part
of the game and then stops itself. The optimised build is tuned to the sum of all runs; code the workloads never reach
is compiled as if it were cold.

- **Cover what players spend time in**: menus and movies (IPU/MPEG decoding), normal play (walking, the camera,
  loading areas), the heaviest scenes (fights, effects, many models), memory card saves. Four to six workloads of one
  to three minutes each is typical.
- **Reproducible input**: `PS2_PAD_SCRIPT="seconds:BUTTON[:ms];..."`, a memory card or save prepared for the run, and
  any test switches your port has to start in a given place. `tools/explore_capture.py` helps to find a reproducible
  route. Check the captured frames of every run (`PS2_FRAME_CAPTURE_DIR`): an instrumented build runs slower, and a
  script timed for the release build can miss its menu.
- **Each run stops itself**: `PS2_EXIT_AFTER_SECONDS=<host seconds>` or `PS2_EXIT_AFTER_FIELDS=<guest VBlank fields>`.
  Fields measure game time, so they are steadier than seconds when the instrumented build cannot keep up. A run that
  has to be killed leaves no profile. (`DOD_TEST_EXIT_AFTER` / `PS2_TEST_EXIT_AFTER` is different: it counts from a new
  game in the DoD reference runner only.)
- **Release settings**: the same renderer, options and `game.ini` as the release, and no diagnostic switches (tracing,
  dumps and logging change which code is hot). Native internal resolution (`gs_scale 1`) is fine: the GS plugin is not
  part of the profile.
- **Weights** follow playing time: a workload with `weight = 2` counts twice in the merge.

The two ports' sets, for comparison:

| Port | Workloads | Why |
| --- | --- | --- |
| Onimusha: Dawn of Dreams | a fight in a combat room (scripted attack loop), an HD story movie, the new-game prologue, walking in an ordinary room | the fight and walking are where players spend time; the movie covers the IPU path; the prologue covers scripted events and loading |
| Ultraman Fighting Evolution Rebirth | boot, notices, opening movie and main menu; options and memory card format/save; story episode 1 (event scene and 3D fight); VS CPU fight | every mode a player uses, including the memory card code, with the fights as the heaviest part |

The workload file (`examples/pgo/pgo_workloads.example.toml` is a commented template):

| Key | Meaning |
| --- | --- |
| `[train] exe` | the `-Pgo generate` build of your port (paths are relative to the workload file) |
| `[train] cwd`, `args`, `env` | working folder (default: the EXE's), arguments and environment for every run |
| `[train] timeout_margin` | seconds added to `exit_after_seconds` before a run is killed (default 60) |
| `[train] min_workloads` | `merge` refuses to build a profile from fewer usable runs |
| `[train] clear_env_prefixes` | inherited variables dropped first (default `PS2_`, `DOD_`): your shell's switches cannot leak in |
| `[[workload]] id`, `description` | name (used for file names) and what it plays |
| `exit_after_seconds` / `exit_after_fields` | the stop limit (one is required unless `require_exit_after = false`) |
| `timeout` | override the kill timeout |
| `weight` | merge weight, a positive integer (default 1) |
| `args`, `env`, `cwd` | added to / override the `[train]` ones for this workload |

`{run_dir}` in arguments and environment values expands to the run's own folder (`<out>\runs\<id>`): point saves,
memory cards, shader caches and captures there so that training never touches real ones.

## 5. Train, merge and read the receipt

```powershell
python tools/pgo/pgo_train.py run   --workloads my_workloads.toml --out pgo-train
python tools/pgo/pgo_train.py merge --out pgo-train
python tools/pgo/pgo_train.py report --profdata pgo-train/merged.profdata --topn 30
```

`run` refuses an EXE without instrumentation counters (a normal or `-Pgo use` build). Each workload runs without a
console window (with `PS2_WINDOW_UNFOCUSED=1` the game window opens without taking the focus), with its logs in
`pgo-train\runs\<id>\` and its profile in `pgo-train\profraw\`. `--only id,id` reruns some of them and keeps the
others; `--dry-run` prints each command and environment. Everything is recorded in
`pgo-train\pgo-train-receipt.json`:

| Receipt field | Meaning, and what to do when it is wrong |
| --- | --- |
| `ok`, `problems` | a failed workload names the reason; `merge` refuses to continue until it is rerun (or `--allow-partial`) |
| `exit_after` | the runtime's `[run] exit-after: ... reached, stopping cleanly` line. Missing: the run crashed or the game quit early, see `stderr.log` |
| `timed_out` | killed at the timeout: no profile. Raise `timeout`, or find why the run did not stop |
| `pgo_flush_line` | the runner printed `[pgo] training profile written`. Missing while a profile exists: the profile came from the `atexit` writer, fine; missing with no profile: the runner does not call `ps2x::pgoFlush()` (§3.3) |
| `profraw_bytes` | 0 or no file: not an instrumented build, or `LLVM_PROFILE_FILE` pointed somewhere unwritable |
| `exe_sha256` | the build that was trained: keep it with the profile |

`merge` writes `merged.profdata`, `merged-summary.txt` and adds the LLVM version and the profile's hash to the receipt.
`report` lists the hottest functions (demangled). In a good training they are the generated guest functions, the memory
helpers and the VU/GS bridges, the things the game does all the time. A hot list made of boot and menu code means the
scripts never reached the content.

Keep the profile, the receipt, the source commit and the LLVM version together, next to the port. Do not commit a
profile to this base: it is only valid for one game and one build.

## 6. Build with the profile and verify it

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File build_all.ps1 -Part ps2recomp -Toolchain clang -Pgo use -PgoProfile pgo-train\merged.profdata
```

After the build, `pgo_train.py check` (which `build_all.ps1` runs) reads the build log: how many functions did not match
their profile data (`-Wprofile-instr-out-of-date`, those get no profile) and which files had none at all
(`-Wprofile-instr-unprofiled`, code the training never ran, such as `ps2_recomp`'s disassembler). A handful of
single-function mismatches is normal in a full tree: every extra program's `main` has the same name as the trained
program's one, and `ps2x::pgoFlush()` itself is compiled differently in the instrumented build. Many mismatches in
the runtime or the generated code mean the profile is stale (§7).

Then treat the optimised EXE as a new compiler's output, because it is:

- **Same machine requirements**: `python tools/perf/isa_scan.py <exe> out.json` (no BMI/FMA; AVX2 only in code that
  picks it at run time), `dumpbin /dependents` (the same DLLs), the subsystem (console or window) and the stack reserve
  (`/STACK`) as the build it replaces.
- **Full functional acceptance** ([REGRESSION_TESTING.md](REGRESSION_TESTING.md)): a different compiler changes
  floating point and optimisation behaviour. A smoke test is not enough.
- **Measure it the A/B way** with `tools/perf/ab_cpu.py`:

  ```powershell
  python tools/perf/ab_cpu.py --workloads my_workloads.toml --workload battle --a old\port.exe --b new\port.exe --pairs 4 --sample-at 60 --sample-seconds 30 --out ab-battle
  ```

  - Both builds run **at the same time** on disjoint halves of the logical CPUs (the Job Object affinity is read
    back), on the same route and resolution, and swap halves on every other pair. Run at least 4 pairs and nothing
    else on the machine.
  - When both run at full speed, compare **CPU % per named thread** (`GameThread` first): equal frame rates hide the
    difference. With `--cap <logical CPUs> --cap-at <s>` (a weak-host proxy), compare the game's own frame rate.
  - A run counts only if it reached the content and stopped cleanly (`ab-summary.json` marks the others invalid).
    Report each pair's values, not only the mean. Run an A/A pair (the same EXE on both sides) first to know the noise.
  - The build you ship today may predate `PS2_EXIT_AFTER_*` (base 2026-12-08) and cannot stop itself. Name its side
    with `--no-exit-after a`: `ab_cpu.py` stops it once `exit_after_seconds` have passed, and its run counts when the
    CPU window is full and it printed `[fps]` lines in the window (a stuck game prints none).
  - To know what each step gave, keep the intermediate builds (MSVC, clang without PGO, clang + PGO) and compare each
    pair of them.
  - A duty-cycle cap approximates a slower CPU; it does not model one. Call it a proxy in reports.

## 7. When to retrain

A profile matches the code it was recorded from. Train again after:

- changes to hot runtime code, regenerating the game's code, or updating the port to a newer base
  ([SYNC_TO_PORT.md](SYNC_TO_PORT.md) §6);
- a new LLVM version (the old profile cannot be read) or different compile flags;
- adding content that the old workloads do not cover.

`pgo_train.py check --build-log <log> [--fail-above <percent>]` shows how stale a profile is for the units a build
compiled; `build_all.ps1` prints it after every `-Pgo use` build. A few percent in rarely used code costs little; a
mismatch in the generated code or the memory/scheduler helpers loses most of the gain. Stale data is never wrong code:
those functions are simply compiled without a profile.

## 8. ThinLTO

`-Lto runtime` compiles `ps2_runtime` as ThinLTO bitcode, so the linker can inline the scheduler, memory and timer
helpers across files. `-Lto all` does it for every target, including the generated code (one port: game thread CPU
−22% with PGO, −29% with PGO + ThinLTO; its EXE shrank from 150 MB to 110 MB). The link step then does the
optimisation work: it uses one job per logical CPU (`PS2X_LTO_JOBS`) and much more memory, and its cache
(`lto-cache` in the build folder) makes later links of mostly unchanged code fast. Combine it with `-Pgo use`: the
instrumentation works on the source, before link-time optimisation, so the instrumented build needs no `-Lto` and the
same profile serves builds with and without it (that port used one profile for both). MSVC builds keep
`PS2X_RUNTIME_LTCG` instead.

## 9. Problems and their causes

| Symptom | Cause and fix |
| --- | --- |
| Every `.profraw` is 0 bytes or missing | the runner ends with `std::_Exit` without `ps2x::pgoFlush()` (§3.3), or the run was killed |
| `PS2X_PGO_GENERATE` / `__LLVM_INSTR_PROFILE_GENERATE` | clang-cl does not define `__LLVM_INSTR_PROFILE_GENERATE`; the base defines `PS2X_PGO_GENERATE=1` for instrumented builds |
| clang refuses SSE4.1 intrinsics | `-msse4.1` is missing (set by `PS2XClangRelease.cmake`; add it if you configure by hand) |
| `CMAKE_BUILD_TYPE=Release` changes the program | `ReleaseMode.cmake` adds release flags for single-config builds. It no longer adds `/fp:fast` (opt in with `PS2X_ENABLE_FAST_MATH`) or `/Qspectre-` for clang-cl, but `build_all.ps1` still leaves the build type empty, as the ports do |
| No out-of-date warnings although the source changed | `-Wno-everything` came after the profile options, or the change did not alter control flow (the check compares control-flow hashes; such a change keeps its profile) |
| A new profile changes nothing | Ninja did not rebuild: give the profile a new file name (`build_all.ps1` does) |
| `merge` fails to read a `.profraw` | different LLVM versions for the build and `llvm-profdata`; use the same package |
| `LLVM_PROFILE_FILE` patterns | `%p` adds the process id (one file per process, what `pgo_train.py` uses); `%m` merges runs of the same binary into one file as they finish |
| A training run behaves differently | the instrumented build is slower: timing-sensitive scripts drift. Use `exit_after_fields`, check the frames, give menus more time |
| Mixing MSVC and clang objects | fine for `kzvu.lib`; keep the whole PS2Recomp tree on one compiler |

## 10. Checklist

1. `fetch_deps.ps1`, `python tools/fetch_llvm.py` and `build_all.ps1 -Part kzvu` once.
2. `build_all.ps1 -Part ps2recomp -Toolchain clang` passes the test gate.
3. Your runner calls `ps2x::pgoFlush()` before every `std::_Exit`.
4. Copy `examples/pgo/pgo_workloads.example.toml`; one workload per kind of content, weights by playing time; every
   run's saves and caches in `{run_dir}`.
5. `build_all.ps1 ... -Pgo generate`, `pgo_train.py run`: every workload `ok`, frames show the intended content.
6. `pgo_train.py merge`, then `report`: the hot list is game code.
7. `build_all.ps1 ... -Pgo use -PgoProfile ...`: tests pass, `PGO check` shows only stray mismatches.
8. `isa_scan`, DLL dependencies, subsystem, stack reserve unchanged; full functional acceptance.
9. `ab_cpu.py`: A/A noise first, then 4+ swapped pairs against the build you ship today.
10. Keep profile, receipt, commit and LLVM version together; retrain after hot-code changes or base updates.
