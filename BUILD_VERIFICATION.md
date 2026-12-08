# Build verification (2026-10-27, repeated 2026-10-28)

**2026-12-08, the in-game menu (`feat/20261208-host-menu`, upstream patch 28):** [IMPROVEMENTS.md](IMPROVEMENTS.md)
section 37. Same machine and tools as the entries below. The Onimusha 3, DoD and Ultraman trees were only read.
- `build_all.ps1 -Part ps2recomp` with clang-cl 23.1.5 (the default) and with `-Toolchain msvc`: `ps2x_tests` **500
  cases, 476 passed, 24 named exceptions** in both, unchanged; IOP 9/9 suites; GS cache 45/45. `build_all.ps1 -Part gs`
  builds `pcsx2gs.dll` with the menu table at version 7.
- Boundary CTest (`build/boundaries`): **106/106**. New: `sanitizers-host_menu`.
- Python:
  - Full `unittest discover -s tests` on Windows: **332 tests, 331 passed, 1 skipped, 0 failed**, including patch
    parity 28/28. (A first run had one error: `test_ps2_trainer` could not delete its temporary EXE at cleanup because
    the file was still in use. The suite passed 3 times alone and in the next full run; it compiles none of the
    changed files.)
  - The `windows-boundaries` Python list is unchanged (98 tests): the menu suite runs as CTest `sanitizers-host_menu`.
- Defaults: the menu stays off until a runner calls `ps2_host_menu::enable` (fixture mode `neutral`, and the generic
  runner without `host_menu`); with the menu off the pad reader passes Escape and START through as before (cases
  `menu-escape` / `menu-start` with the menu off). The generic runner leaves the performance line to
  `PS2_PERF_OVERLAY` unless `perf_overlay` is set. The F2 / F3 panels use menu table versions 1-3, unchanged.
- Not verified here: the menu in a game run and the DLL's drawing of the new table fields. The fixtures replace the
  GS with a recording table, and no controller was attached.

**2026-12-08, small mechanisms from the Onimusha 3 port (`feat/20261208-port-harvest-small`, upstream patch 27):**
[IMPROVEMENTS.md](IMPROVEMENTS.md) section 36. Same machine and tools as the entries below. The Onimusha 3 tree was
only read.
- `build_all.ps1 -Part ps2recomp` with clang-cl 23.1.5 (the default) and with `-Toolchain msvc`: `ps2x_tests` **500
  cases, 476 passed, 24 named exceptions** in both, unchanged; IOP 9/9 suites; GS cache 45/45.
- Boundary CTest (`build/boundaries`): **105/105**. New: `host-terminate-chain` and `sanitizers-ipu_segment_hash`.
- Python:
  - Full `unittest discover -s tests` on Windows: **317 tests, 316 passed, 1 skipped, 0 failed**, including patch
    parity 27/27.
  - The `windows-boundaries` list with `PS2_REQUIRE_CHDUNPACK=1`: 98 tests, 0 skipped (`test_required_hooks`
    added).
- Defaults: the new IPU log line and the required-hooks check are off unless their variable is set, and nothing in
  the base calls the new `dod_gamepad` functions yet.
- Not verified here: a game run with `PS2_IPU_SEGMENT_HASH` (the fixture decodes one synthetic macroblock), and
  `dodGamepadDescribe` / `dodGamepadSwap` with real controllers. They come with the in-game menu change.

**2026-12-08, the PGO route on a real port: weak-host A/B and an old-CPU check:** the first port in
[PGO.md](docs/PGO.md) §1. It was rebuilt from its own sources with this base's route alone: the
`PS2X_PGO=GENERATE` build, `pgo_train.py run` / `merge` / `check` over its 4 workloads, then `PS2X_PGO=USE`. This
was done on a test copy; the deployed game was only read.
- `tools/perf/ab_cpu.py`, 4 swapped pairs on disjoint CPU halves, one 3D fight workload, a 50 s sample. The baseline
  is the port's hand-built clang-cl + PGO release. It predates `PS2_EXIT_AFTER_*`, so it ran with `--no-exit-after`.

  | CPU cap (Job Object) | Release fps | Rebuilt fps | Game-thread CPU, release → rebuilt |
  | --- | --- | --- | --- |
  | none | 28.68 | 28.70 | 27.23% → 27.68% |
  | 0.5 | 23.47 | 23.45 | 20.77% → 20.50% |
  | 0.35 | 16.12 | 15.57 | 11.35% → 10.78% |

  - Under a cap the game is CPU bound. The per-pair fps differences straddle zero: at 0.35 they average −0.55, with
    a paired t of about −0.8.
  - The rebuilt build reproduces the hand-built one. It is not faster.
- Old CPU: Intel SDE 10.13.1, `-wsm -chip_check WESTMERE`, CPU raster (`PS2_GS_TEST_OPEN_FAIL=1`), game window hidden.
  - A positive control that executes one `vpaddd ymm` was stopped (`SDE-ERROR`). The same program without it
    finished.
  - Both builds ran 900 s with **0 violations**. Each got through boot, all 8 IRX modules, the memory-card module and
    the first IPU data, and ended in the same EE thread state.
  - `tools/perf/isa_scan.py` counts the same hits in both executables: AVX 159, AVX2 114, BMI 44, AES 20.
- Not verified:
  - Boot coverage only under SDE: no 3D scene and no VU1 program ran there.
  - D3D11 presentation on a real Westmere CPU (the SDE `-wsm` DXGI artifact), and physical old or low-end hardware.

**2026-12-08, the sanitizer suites on Windows with clang-cl (`maint/20261208-review-fixes`, after `d0e575a`):**
[IMPROVEMENTS.md](IMPROVEMENTS.md) section 35. Same machine as the entries below: VS 2022 Build Tools with its CMake,
LLVM 23.1.5 from `PS2X_LLVM_DIR`, no `g++`. No vendored source changed, so `ps2x_tests` and the IOP suites were not
rebuilt for this entry.
- Each of the 14 converted suites, run alone with `PS2X_TEST_CXX=clang-cl PS2X_REQUIRE_TEST_CXX=1`: all pass. One case
  is skipped: the resampler's POSIX stack-limit case.
- A probe program with a signed overflow was built with `-fsanitize=undefined` and with `-fsanitize=address,undefined`.
  UBSan reported the overflow and stopped the program in both builds.
- Boundary CTest (`build/boundaries`, Visual Studio generator, as CI `windows-boundaries`): **103/103**. That is the 89
  existing cases and the 14 `sanitizers-*` suites.
- Python:
  - Full `unittest discover -s tests` on Windows: **309 tests, 308 passed, 1 skipped, 0 failed**. Before, 199 were
    skipped there for lack of `g++`. This includes patch parity 26/26.
  - The `windows-boundaries` Python list with `PS2_REQUIRE_CHDUNPACK=1` and `core.autocrlf=false`: 93 tests, 0
    skipped. `test_build_test_gate` moved from this list to CTest.
- `tools/fetch_llvm.py` retries the final rename for up to about 10 s on a permission error. One full discover run,
  made while 14 suites were compiling, failed `test_extract_with_links` that way (`WinError 5` on renaming the
  extracted folder). Run alone it passed 6 of 6 times. A new test covers the retry.
- First CI run (PR #19 at `212fbd6`):
  - `windows-gs` and `windows-iop` passed.
  - `windows-boundaries` fetched LLVM and passed its CTest 103/103, including the `sanitizers-*` suites, but 15
    Python cases failed. On the runner `TEMP` is an 8.3 short path (`RUNNER~1`). `test_pnach`, `test_new_port`
    and `test_pgo_train` compared it with the resolved path a tool printed; they now resolve their temporary
    directory first.
    - With `TEMP` set to an 8.3 short path on this machine, the same 15 failures reproduced before the fix.
    - After it, the three suites pass 50/50, and the full discover passes 309 (308 passed, 1 skipped).
  - `headless` (g++) failed only `test_neutral_base`. On Linux `ps2_pad.cpp` calls `ps2x::pgoFlush`, so the input
    fixture now links `ps2_pgo.cpp`.
- Not verified locally: the Linux `g++` side. This machine has no `g++`, WSL distro or Docker; the CI run of these
  fixes decides it.

**2026-12-08, remaining Windows fixes (`maint/20261208-review-fixes`, after `da7d77a`):**
[IMPROVEMENTS.md](IMPROVEMENTS.md) section 34 and upstream patch #26. Same machine and tools as the entry below, on
existing build folders:
- `build_all.ps1 -Part ps2recomp` (clang-cl 23.1.5) and `-Toolchain msvc`: `ps2x_tests` **500 total, 476 passed, 24
  reviewed historical exceptions, 0 new failures**, the 9 bundled IOP suites (`ps2_iop_sif_cdvd_romdir_tests` 6/6 with
  the new non-blocking `sceSifCallRpc` case), GS cache 45/45.
- Standalone `ps2xIOP` CTest (`build/iop`, Visual Studio generator, as CI `windows-iop`): 9/9.
- `tests.test_upstream_patch`: the series with patch #26 reproduces the vendored source byte for byte.
- Python, the Windows CI list: 102 OK (10 skipped).
- No header that generated code includes changed, so a port that takes patch #26 does not rebuild its generated code.

**2026-12-08, clang-cl release route with PGO and ThinLTO (`maint/20261208-review-fixes`, after `6701bdb`):**
[IMPROVEMENTS.md](IMPROVEMENTS.md) section 33 and upstream patch #25. Windows, VS 2022 Build Tools with its CMake and
Ninja, LLVM 23.1.5 (the official package, unpacked outside the repository and given with `PS2X_LLVM_DIR`), on existing
build folders:
- Every kind of PS2Recomp build passes the same gate: `ps2x_tests` **499 total, 475 passed, 24 reviewed historical
  exceptions, 0 new failures** (the two new cases are the exit-after limits and `pgoFlush`), the 9 bundled IOP suites,
  GS cache 45/45. The builds checked:
  - `build_all.ps1 -Part ps2recomp` with no toolchain option (now clang-cl), and with `-Toolchain msvc`.
  - The clang-cl builds `-Pgo generate`, `-Pgo use`, `-Lto runtime` and `-Lto all`.
- Without LLVM, the default build stops before configuring and names `tools\fetch_llvm.py`, `-LlvmDir` /
  `PS2X_LLVM_DIR` and `-Toolchain msvc` (exit 1).
- The PGO loop of [docs/PGO.md](docs/PGO.md) §3.1, with `ps2x_tests` as the workload
  (`examples/pgo/ci_ps2x_tests.toml`), ran end to end: instrumented build, `pgo_train.py run`, `merge`, `report`,
  `-Pgo use` build, then `check` on its log.
  - `check` reports only the expected mismatches: each test program's `main`, and `pgoFlush`, which compiles
    differently in the two builds.
  - A deliberate control-flow change in a profiled runtime function was reported as a mismatch.
  - Building again with the same profile rebuilt 0 units. A profile under a new name (the content-hash copy) rebuilt
    all 287 units.
- `tools/fetch_llvm.py` downloaded the real package. Its size and SHA-256 matched the pinned values. It extracted the
  build subset (346 files), whose `clang-cl` reports 23.1.5.
- `tools/perf/ab_cpu.py`, with a synthetic two-build A/A run (a Python script standing in for a port, `GameThread`
  named, `[fps]` lines):
  - Two swapped pairs on disjoint CPU halves gave a CPU delta of −2.1%.
  - The `--cap` step's Job Object limits were read back.
- Python:
  - The `windows-boundaries` list with `PS2_REQUIRE_CHDUNPACK=1`, now including `tests.test_pgo_train`: 101 tests
    run, 0 failed, 10 skipped.
  - Full `unittest discover -s tests`: 307 tests, 108 passed, 199 skipped (Linux `g++`/ASan/UBSan), 0 failed. This
    includes patch parity 25/25.
- Not verified:
  - The changed `ps2x-tests.yml` jobs have not run on GitHub: nothing is pushed yet.
  - No game was trained or measured in this repository. The port numbers in PGO.md §1 come from the ports.
  - The ThinLTO builds were checked for correctness only, not for speed.
  - The walkthrough of PGO.md §3.1 was done by the guide's author, not by an independent reader.

**2026-12-08, review fixes for Phases 4A–4C (`maint/20261208-review-fixes`, branched from `main` `5e59a2d`):**
[IMPROVEMENTS.md](IMPROVEMENTS.md) section 32 and upstream patch #24. Windows/MSVC (VS 2022 Build Tools, its bundled
CMake), on the working tree before commit, with the pinned dependencies already fetched:
- `build_all.ps1 -Part ps2recomp`: exit 0. `ps2x_tests` **497 total, 473 passed, 24 reviewed historical exceptions, 0 new
  failures**. That is two new cases: the threaded IOP-to-EE RPC states and the exec code/SIF-state check. The existing
  `LoadExecPS2` / `ExecPS2` and ROMVER cases pass with the changed behavior. The bundled IOP suites pass 9/9, with
  `sif_cdvd_romdir` 5/5 including the new `CDVDFSV` read-error checks. GS cache 45/45.
- Standalone `ps2xIOP` (`build/iop`): CTest 9/9. Boundary CTest (`build/boundaries`): 89/89. Both use the configure,
  build and test commands of the `windows-iop` and `windows-boundaries` jobs, on existing build folders.
- Python:
  - The `windows-boundaries` step with `PS2_REQUIRE_CHDUNPACK=1`: 81 tests run, 0 failed. The native `chdunpack`
    tests ran against `build/boundaries/chdunpack/Release`. The 10 skips are the g++-only MiniTest gate tests.
  - Full `unittest discover -s tests`: 287 tests, 88 passed, 199 skipped (Linux `g++`/ASan/UBSan), 0 failed. This
    includes patch parity 24/24.
- Checked by hand: a clean clone of the commit made with `core.autocrlf=true`, the Git for Windows and GitHub Windows
  runner default, passes `test_upstream_patch`. Before `.gitattributes` it failed with "corrupt patch".
- clang-cl, after the commit (`15162c5`): LLVM 23.1.5 (the official Windows tarball, not on PATH) with Ninja, in
  `build/clangcl-review`. The flags are the ones the game ports ship with: no `CMAKE_BUILD_TYPE`,
  `/O2 /DNDEBUG -msse4.1 -Wno-everything`, `kzvu.lib` from MSVC.
  - All 321 targets built. `ps2x_tests` 497 / 473 / 24 named exceptions, IOP 9/9, GS cache 45/45: the same as MSVC.
  - `tools/perf/isa_scan.py` over the clang-built libraries (`ps2_runtime`, `ps2_iop`, `ps2_test_lib`, recompiler,
    analyzer, fmt, libdwarf, raylib): no AVX, AVX2 or POPCNT. The BMI hits are all `tzcnt` encoded as `F3 0F BC`
    (`rep bsf`), which runs as `bsf` on CPUs without BMI1. The linked runner still shows 153 AVX / 108 AVX2 hits (MSVC
    build: 163 / 123). None of them comes from a clang-built library; they were not checked address by address.
  - Phase 0's acceptance list asked for "VS 2022 and Ninja + clang-cl"; its Ninja rows (`build/phase0/verification.md`)
    used MSVC `cl`. This is the first clang-cl build of the Phase 0–4C code.
- Not verified:
  - The Linux `headless` job: there is no g++, WSL distro or Docker on this machine. Its 199 g++ suites have only
    been reviewed statically against this change.
  - The new manual `ps2x-tests.yml` workflow: it needs a push to run.
  - No game was run.

**Correction to the 2026-12-07 entry below:** it said the 199 `g++`/ASan/UBSan tests "run in CI `headless`". The first CI
run of that merge (Actions run 47723291900 on `5e59a2d`) failed in two jobs:
- `windows-boundaries`: the patch series was checked out with CRLF line endings, and `test_disc_tools` needed a
  `chdunpack` binary.
- `headless`: no `chdunpack` binary.

Neither job reached a green state. The Phase 0 plan's Intel SDE Westmere run and the `cpu_cap` A/B timing comparison
were not done in that pass either. Only the default SSE4.1 build was compiled and tested.

**2026-12-07, Phases 0–4C upgrade bundle (`maint/20261207-fixer-upgrades`, merged into `main` at `229b895`):**
full hardware, storage, disc, audio, SIO2, SIF/CDVD/VU, exploration, multi-ELF, and CI upgrade series
([IMPROVEMENTS.md](IMPROVEMENTS.md) sections 20–31; upstream patches #14–#23). Windows/MSVC (VS 2022 Build Tools 17.14,
CMake 3.31), tested on the merged tree with pinned dependencies:
- `build_all.ps1 -Part kzvu` & `build_all.ps1 -Part ps2recomp`: exit 0 (`kzvu.lib`, `ps2_recomp`, `ps2_analyzer`,
  `ps2_runtime`, `ps2EntryRunner`, and all test suites built cleanly with default SSE4.1 baseline, no `/arch:AVX2`).
- `ps2x_tests`: **495 total, 471 passed, 24 reviewed historical exceptions, 0 new failures**.
- IOP test suites: **9/9 passed** both inside `build_all.ps1` and in a clean standalone `ps2xIOP` build (`build/iop`,
  MSVC `PUBLIC /utf-8`, zero `fetch_deps.ps1` downloads): `emulator`, `import`, `compatibility` (18/18),
  `import_version` (6/6), `spu2`, `mailbox` (6/6), `sif_dma_intr` (10/10), `sio2_mc` (2/2), `sif_cdvd_romdir` (5/5).
- GS cache tests: **45/45 passed**.
- Boundary CTest (`build/boundaries`, Release with assertions): **89/89 passed** (CHD/zstd/inflate, ISO/BIN+CUE/CSO/CHD/DVD9
  disc image, WSOLA audio stretch, VFS/encoding, memory/VAG, overlay registry, host utils, MC durability, SIO2 ECC/mcfs/2P).
- Python offline suites (`python -m unittest discover -s tests -v`, `core.autocrlf=false`): **85 Windows-runnable tests
  passed, 0 failed** (199 Linux `g++`/ASan/UBSan tests skipped on Windows and run in CI `headless`); includes
  `test_upstream_patch.py` verifying all **23/23** ordered patches reproduce vendored `third_party/src/PS2Recomp/` byte
  for byte, plus `test_disc_tools.py`, `test_pnach.py`, `test_explore_capture.py`, `test_ps2autotests.py`,
  `test_build_test_gate.py`, and `test_new_port.py`.
- GitHub Actions workflow `.github/workflows/neutral-base.yml` validated with PyYAML (4 jobs: `headless`, `windows-gs`,
  `windows-boundaries`, `windows-iop`).
- Limits: no commercial PS2 game was run on real hardware/GPU in this pass; the `g++`/UBSan/ASan suites and cloud
  `windows-gs` job execute in GitHub Actions CI.

**2026-11-27, capped IOP lead and the lazy VIF1 chain memo (`maint/20261127-iop-lead-vif-memo`, on `main` `10a8b76`):**
two items from the DoD and Onimusha 3 trees ([IMPROVEMENTS.md](IMPROVEMENTS.md) section 19). Windows/MSVC (VS 2022 Build
Tools), `build_all.ps1` with the pinned dependencies linked from another checkout, run on the tree with only the new test
and again with the memo: kzvu, pcsx2gs and PS2Recomp (including `ps2EntryRunner`) built; `ps2x_tests` 468 cases, 444
passed, 24 named known differences (the same list as the entries below) both times; IOP suites 6/6; GS cache 45/45. The
new lazy-chain test passes before and after the memo and fails with `DOD_NOLAZY=1`. `host_timing_tests` (compiled with
MSVC, all `iop-lead` assertions plus the existing modes) pass; the g++ run is CI only. The VIF1 query count was not
re-measured and no game was run; `DOD_EE_STALL_WATCHDOG=capped` has no automated test beyond the arithmetic.

**2026-11-27, VIF1 V3-32 path, address check, run result and MPEG ingress bound (`maint/20261127-vif-hostsvc`, on `main`
`296e57b`):** four small items selected from the DoD and Onimusha 3 trees ([IMPROVEMENTS.md](IMPROVEMENTS.md) section 18).
Windows/MSVC (VS 2022 Build Tools), `build_all.ps1` from an empty build folder with the pinned dependencies linked from
another checkout: kzvu, pcsx2gs and PS2Recomp (including `ps2EntryRunner`) built; `ps2x_tests` 467 cases, 443 passed, 24
named known differences (the same list as the entries below; the new address-check case is the added pass); IOP suites
6/6; GS cache 45/45. The VIF1 UNPACK differential harness (`tools/diag/vif1_unpack_diff`, MSVC /O2): the default mix
3,000,000 trials equal, and the new `v3` mode 3,000,000 trials equal, with a deliberately wrong W source caught on
trial 110. Python suites in an LF clone pass, including the patch-series parity check. The generic runner's new exit code
(`PS2Runtime::executionFailed()`) and the `DOD_MPEG_INGRESS_KB` override have no automated test. No game was run.

**2026-11-27, IOP module-entry WaitEventFlag and unified IOP arena (`maint/20261127-iop-fixes`, on `main` `26e7523`):**
two IOP fixes ([IMPROVEMENTS.md](IMPROVEMENTS.md) section 17). Windows/MSVC (VS 2022 Build Tools), `build_all.ps1` with the
pinned dependencies linked from another checkout: kzvu, pcsx2gs and PS2Recomp (including `ps2EntryRunner`) built;
`ps2x_tests` 466 cases, 442 passed, 24 named known differences (the same list as the entries below). A first run had one
extra failure, the SIF IOP-heap DMA case, which hard-coded the old heap start `0x00120000`; it now expects the unified
arena and passes. IOP suites 6/6 (the new synthetic-IRX cases: module-entry wait signalled, cleared in the same slice,
deleted while waiting, a busy worker, and the arena cases); GS cache 45/45. The patch-series parity check passes with the
new delta. No game was run: the arena change moves the addresses `AllocSysMemory` returns for every game and has only
synthetic coverage on this base.

**2026-11-27, cross-device compatibility and runtime overhead (`maint/20261127-ultraman-harvest`, on `main` `c5a7148`):**
shared host services and fixes from one port's audit ([IMPROVEMENTS.md](IMPROVEMENTS.md) section 15). Windows/MSVC
(VS 2022 Build Tools), `build_all.ps1` run twice from the committed tree (an empty build folder, then again after
the last source edit) with the pinned dependencies linked from another checkout: kzvu, pcsx2gs and PS2Recomp (including
`ps2EntryRunner`) built; `ps2x_tests` 464 cases, 440 passed, 24 named known differences (the same list as the entries
below; nothing new fails); IOP suites 6/6; GS cache 45/45. `tests/` CTest with MSVC in an LF clone: 62/62. Python suites
in the LF clone pass, including the upstream patch-series parity check with the new delta (on a Windows machine with
global `core.autocrlf=true` run it with `GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=core.autocrlf GIT_CONFIG_VALUE_0=false`);
the g++ suites run in CI only. No game was run for this entry: the IPU, MPEG, GS-open fallback, scheduling and crash
paths compile and link but are not exercised here, and the pre-AVX behaviour rests on the source port's Intel SDE runs
(one host: i5-12400F, discrete GPU, Windows 10), not on a real old CPU or an integrated GPU.
**2026-11-27, VCALLMSR and the VU memory window (`maint/20261127-vu-window-fixes`, on `main` `c5a7148`):** two
hardware-semantics fixes ([IMPROVEMENTS.md](IMPROVEMENTS.md) section 16). Windows/MSVC (VS 2022 Build Tools),
`build_all.ps1` from an empty build folder with the pinned dependencies linked from another checkout: kzvu, pcsx2gs and
PS2Recomp (including `ps2EntryRunner`) built; `ps2x_tests` 466 cases, 442 passed, 24 named known differences (the same
list as the entries below; the two new cases are the added passes); IOP suites 6/6; GS cache 45/45. The patch-series
parity check passes with the new delta (see the autocrlf note in the maintenance entry below). No game was run.

**2026-11-12, run-time code overlays (`feature/overlay-registry`, on `main` `eff29a5`):** opt-in overlay registry and
`[overlay]` recompiler input ([IMPROVEMENTS.md](IMPROVEMENTS.md) section 14). Fresh clone of `ccdde21` with an LF
checkout, pinned dependencies added, `build_all.ps1` from an empty build folder (VS 2022 Build Tools, default
configuration): kzvu, pcsx2gs and PS2Recomp (including `ps2EntryRunner`) built; `ps2x_tests` 464 cases, 440 passed,
24 named known differences, the same list as the maintenance entry below (the 16 new `PS2Overlays`,
`PS2RuntimeOverlays` and `PS2RecompilerOverlays` cases all pass); IOP suites 6/6; GS cache 45/45. `tests/` CTest with
MSVC: 62/62 including the six `overlay-*` cases. Python suites in the LF clone pass, including the upstream
patch-series parity check; the g++ suites (among them the new ASan/UBSan registry test) run in CI only. End to end:
`ps2_recomp.exe` generated two synthetic overlays at one load address (single-file and per-function output); MSVC
compiled and linked both with `ps2_overlays.cpp` into one program, `installCatalog()` registered both and the signature
in RAM selected each overlay's own generated function. Synthetic images only; no game was run for this entry.

**2026-11-12, maintenance (`maint/20261112-harvest`):** shared fixes collected from the local port trees, upstream
#384 (GIF FLG=3), optional F2/F3 cheat tools (both compiled out by default) and `tools/new_port.py`
([IMPROVEMENTS.md](IMPROVEMENTS.md) section 13). Windows/MSVC (VS 2022 Build Tools 17.14), `build_all.ps1` from an
empty build folder with the pinned dependencies: kzvu, pcsx2gs and PS2Recomp built; `ps2x_tests` 448 cases, 424
passed, 24 named known differences (the historical exception `PS2GS/sceGsSyncV resumes through the scheduler with
deterministic field parity` passes in this build; this branch does not touch `sceGsSyncV`, the list is unchanged for
a separate review); IOP suites 6/6 including the new `ps2_iop_mailbox_tests` (6/6 cases); GS cache 45/45. A second
configuration with `-CheatMenu -Trainer` built the full runtime and runner. The trainer's headless cases were compiled
and run with MSVC locally (registry, limit, hotkeys, shared menu slot, panel controls, test variables, disabled build);
GCC/UBSan runs them in CI. `test_new_port.py` and the static switch checks pass. No game was run for this entry.
Fresh clone of `88fe7bf` with an LF checkout (as CI): every Python suite that needs no compiler passes, including the
upstream patch-series parity check (on a Windows machine with global `core.autocrlf=true`, run it with
`GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=core.autocrlf GIT_CONFIG_VALUE_0=false`); the pinned dependencies were added and
`build_all.ps1` from an empty build folder gave the identical results above (default configuration: F2 menu OFF,
F3 trainer OFF).

**2026-11-03, final portability review:** fixed MPEG exact-entry detection, hook ownership/release/rollback,
dynamic image/work/reference bounds and allocation failure. Font loading validates complete payloads and allocations;
font close checks owned pointers and distinguishes single/double-byte resources. MiniTest emits structured results;
the build checks named exceptions, report completeness and native exit codes, and rejects missing IOP/GS test binaries.
Current host validation is described in `tests/README.md` and `docs/FINAL_REVIEW_2026-11-03.md`; the PowerShell/MSVC
build and real-game acceptance have not been rerun here. The historical Windows results below are not a new pass.

**2026-11-03, address portability:** IPU table defaults, MPEG callbacks/globals/movie hooks, font table/GP offsets,
the movie FIELD instruction and capture-state addresses are now explicit per-port configuration. `loadELF` clears the
preceding configuration; runners must reapply it after loading. The previous full Windows build results below predate
these changes. Current validation compiles production IPU/MPEG/font units and the generic runner headlessly with
GCC/UndefinedBehaviorSanitizer, plus the existing headless suite and distributable-patch parity. No new Windows/MSVC
build, game visual/audio acceptance or deployed binaries are claimed.

**2026-11-01, generalisation pass:** the F2 cheat menu no longer carries a game's cheats (generic `cheats.ini`, `ps2_cheats.cpp`),
the GS bridge applies no per-game fixes, the libgraph GParam address, pad-trace addresses and RAM / VU0 trace ranges are
parameters, and `PS2_*` environment names alias the `DOD_*` ones. `build_all.ps1` (kzvu, pcsx2gs, all of PS2Recomp)
built from an empty build folder with the same toolchain; `ps2x_tests` 422 / 446 (24 known differences, one fewer than
before: `sceGsSyncV` without a configured GParam address uses the HLE record again), IOP tests all pass, GS cache 45 / 45.
`examples/generic_runner/main.cpp` copied to `src/runner/main.cpp` compiles and links as `ps2EntryRunner`, and without a
game says `boot ELF not found` and exits. The cheat menu, the GParam path with an address, and the diagnostics were not run
against a game in this pass.

**2026-11-02:** SPU2 reverb FIR now follows PCSX2's SSE path (per-tap rounding, saturating lane sums) and the host audio
output resamples with a 64-tap windowed sinc instead of linear interpolation (`PS2_AUDIO_LINEAR=1` returns to linear).
Same toolchain: `ps2x_tests` 422 / 446, IOP tests (including SPU2) all pass, GS cache 45 / 45. The sinc resampler was
checked offline (exact DC gain, 47762 outputs per 48000 inputs at step 1.005); its sound against a game was judged by
the original port only, with no subjective listening done in this pass.

**2026-11-02, headless audio follow-up (Linux/GCC):** the existing SPU2 smoke test and eight focused regression
tests pass (`python -m unittest discover -s tests -v`). The production reverb FIR matches the pinned PCSX2 SSE
instruction sequence in 2,560,000 comparisons (both coefficient tables, every ring position, random and full-scale
inputs). The resampler passes rate, DC/stereo, impulse-delay, invalid-step and frequency-response checks.

Coefficient construction now happens directly in static storage. With NRVO and compiler folding of trigonometric
calls disabled, the original constructor failed under a 128 KiB stack limit; the revised constructor passes.
A deterministic 12,000-frame stereo signal with changing drift rates produced identical PCM before/after the
storage change (FNV-1a fingerprint `14f39a8017a039d1`). The distributable upstream patch and its diffstat now include
the audio update and pass reverse-application parity checks. No Windows/MSVC rebuild or in-game listening was done
in this follow-up; the full-build results above belong to the preceding pass.

**2026-10-28 update (rows 146–150):** the commit was cloned into an empty folder, `fetch_deps.ps1` extracted the same
pinned zips (all SHA256 matched; PCSX2 `646df006a4` reused), and `build_all.ps1` from an empty build folder built
`kzvu.lib`, `pcsx2gs.dll` and all of PS2Recomp. Results are unchanged from 2026-10-27: IOP tests all pass, GS cache
45 / 45, `ps2x_tests` 421 / 446 with the same 25 known differences (section 3, same test names). The new code
(particle edges, GPU choice, background HD movie decoding, capture, menu API v3, cheat menu) was tested in the original
game's port, not by these tests. The row 151 commit (HD movie route hang) was verified the same way, with the same
results; its behaviour was tested in the port (an injected sequence end at pictures 28 and 1000, a shorter HD file,
movies back to back: every movie plays and the game goes on).

Environment: Windows 10 Pro 22H2 (19045) x64, Visual Studio 2022 Build Tools (MSVC 19.44.35229), CMake 3.31.6,
Windows PowerShell 5.1.

## 1. Fresh clone + `fetch_deps.ps1`

The files git tracks under `.gitignore` (796 files, 37 MB) were copied to an empty folder and `fetch_deps.ps1` was run
there:

- all 8 dependency zips matched their pinned SHA256 (raylib, ELFIO, toml11, fmt, libdwarf, rabbitizer, nlohmann/json,
  SDL2 VC package); PCSX2 was fetched at commit `646df006a4688063e56c0826e7ea4b8bb0c112c4`
- the extracted folders are file-for-file identical to the ones the build below used (PCSX2 compared without `.git`)
- `build_all.ps1` in that fresh folder (FFmpeg downloaded by CMake, same SHA256 as the local copy
  `b985887dbca8c0a9…`) built everything and gave exactly the test results of section 2

Upstream's own `.gitignore` (in `third_party/src/PS2Recomp`) ignores `ps2xRuntime/src/runner/`, so the two files this
base keeps there (`register_functions.cpp`, `dod_utf8.manifest`) are committed with `git add -f`; do the same for your
game's `main.cpp`.

`patches/PS2Recomp_vs_upstream_eb8688b.diff` applied with `git apply -p1` to upstream `eb8688b` reproduces
`third_party/src/PS2Recomp` exactly (apart from line endings).

## 2. `build_all.ps1` from an empty build folder

| Step | Result |
|---|---|
| `kzvu.lib` | built |
| `pcsx2gs.dll` | built |
| PS2Recomp `ALL_BUILD` | built: `ps2_recomp.exe`, `ps2_analyzer.exe`, `ps2_runtime.lib`, `ps2EntryRunner.exe`, all test programs |
| IOP tests (`ps2_iop_compatibility_tests` 18/18, `ps2_iop_emulator_tests`, `ps2_iop_import_tests`, `ps2_iop_import_version_tests` 6/6, `ps2_iop_spu2_tests`) | all pass |
| GS cache tests (texture, CLUT, memory: one process per registered test name) | 45 / 45 pass |
| `ps2x_tests` | 421 / 446 pass, 25 known differences (below) |

Fixed while preparing this base: `ps2_gs_clut_cache_tests` did not link, because the runtime's `gs_frontend.cpp`
calls the PCSX2 GS bridge, which this CPU-backend test suite does not build. `ps2xTest/gs_cache/gs_cache_no_pcsx2_gs.cpp`
stands in for the absent bridge.

## 3. The 25 known `ps2x_tests` differences

Upstream `eb8688b` itself fails 1 of these tests (the first row). The rest expect upstream's behaviour where this
base deliberately follows the hardware, PCSX2 or the original SDK. Each was reviewed against its source change
(`docs/DoD_UPSTREAM_TEST_REVIEW_20261020.md`, `docs/DoD_RUNTIME_PATCHES.md` rows in parentheses); none is a regression.

| Test | Why it differs |
|---|---|
| VU0 macro mappings cover all S1/S2 enums | Test environment: reads `instructions.h` relative to the working directory (fails upstream too) |
| VU random helpers emit line comments on separate lines | VRNEXT/VRINIT/VRXOR were rewritten as PCSX2's LFSR; the test looks for comment text of upstream's old implementation |
| unresolved JALR marks internal labels as indirect fallback resume entries | Performance: only return addresses of indirect calls become entries (41) |
| GIF PACKED A+D writes DISPFB1 and DISPLAY1 privileged registers | Hardware: A+D addresses 0x59–0x5F are not GS registers (33) |
| GIF PACKED A+D writes DISPFB2 and DISPLAY2 privileged registers | Same |
| GS CSR/IMR support coherent 64-bit and 32-bit access | Hardware: CSR event bits are write-1-to-clear, FIELD/FIFO read-only |
| sceGsSyncV resumes through the scheduler with deterministic field parity | Reads the original game's libgraph record at a fixed address (IMPROVEMENTS.md §12) |
| sceGsSyncVCallback runs as a scheduler invocation on its callback stack | Handler stacks moved below the ELF so they no longer overwrite game stacks (14, 137) |
| GIF DMA chain IRQ stops only when TIE is set | PCSX2: GIF state persists across transfers; the test reuses one instance |
| GIF arbiter prioritizes PATH1 then PATH2 then PATH3 | Deliberate (upstream #299): submission order, so texture uploads precede their draws; `DOD_GIF_PRIORITY_SORT=1` restores sorting (73) |
| VIF FBRST RST clears VIF1 command state | PCSX2: RST does not clear CYCLE/MODE/NUM/MARK (102) |
| VIF STMOD offset and difference modes apply to UNPACK data | PCSX2: the test never sets STCYCL, and CYCLE=0 unpacks nothing (43) |
| VIF UNPACK V4-16 sign and zero extension follow immediate bit14 | Same |
| VIF UNPACK bit15 adds TOPS to destination address | Same |
| VIF UNPACK num zero uploads 256 vectors | Same |
| VIF masked UNPACK uses data row col and protect selectors | Same |
| VIF1 DIRECT finds an image continuation after packed setup | Hardware: data outside a DIRECT's declared size is the next VIFcode (104) |
| VIF1 DIRECT image tag can continue with raw image qwords | Same |
| VIF1 packet builders keep chain qwc live before terminate | Original SDK: libvifpk adds the QWC once when the packet is closed (113) |
| IPU init executes its guest helper as a scheduler invocation | PCSX2 IPU: IPU_CTRL.RST triggers a reset and does not read back (29, 54) |
| IPU init skips missing optional helper instead of dispatching the default trap | Same |
| thread lifecycle, nested suspend, WAIT-SUSPEND, and wakeup count are centralized | Hardware: SuspendThread returns the thread id (64) |
| SifInitRpc does not reset the running IOP | Performance: the IOP runs in 4096-cycle quanta on its own thread (77, 78); the test advances 80 cycles |
| SifCallRpc falls back to stack ABI when register pack is implausible (error) | A blocking sceSifCallRpc sleeps the caller through the scheduler as on hardware (16); the test has no scheduler loop |
| register bind call updates descriptors and payload (error) | Same |

## Not covered

- Only this machine; no other PC or clean Windows install.
- No game was recompiled from this base folder: the original game's port was built and tested from the same sources
  in its own project, and another game needs its own testing.
