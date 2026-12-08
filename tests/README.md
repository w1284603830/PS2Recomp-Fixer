# Headless regression tests

From the repository root:

```sh
python -m unittest discover -s tests -v
```

The sync tests use only Python's standard library and temporary directories. They exercise incomplete output,
overlapping paths, dry runs, initial setup, pruning and preservation of hand-written files and timestamps.

The cheat tests, like every suite that compiles C++, need the test compiler with UndefinedBehaviorSanitizer: `g++` on
Linux, `clang-cl` on Windows ([one compiler for the C++ suites](#one-compiler-for-the-c-suites-g-on-linux-clang-cl-on-windows-2026-12-08)).
Without one, unittest explicitly skips those classes.
They compile the production implementation against headless input stubs; they do not load graphics, audio or game
data. Coverage includes malformed/overflowing numbers, RAM bounds, mirror addresses, repeated writes, BOM and
trailing comments, literal help text, `skip_zero`, and disabling a cheat. Each binary invocation has a five-second
timeout so a regression to a billions-of-stores loop fails promptly.

These tests do not replace the Windows/MSVC full build or in-game validation described in `BUILD_VERIFICATION.md`.

## Per-game particle policies

`test_particle_edges.py` compiles production policy headers and the actual renderer gate/transform and Bridge
Open/Close/reset function bodies against recording GS services, using C++20 and UndefinedBehaviorSanitizer.
Fifteen cases cover no/valid/invalid/mismatched profiles, strict option parsing, force-off alias precedence,
session/environment/capture reset, failed and duplicate opens, repeated game switches, draw/vertex exclusions,
profile-owned sampling parameters and numeric compatibility. A frozen public legacy function from main `05807db`
provides an independent differential baseline for 12,000 synthetic draws, including applied FST/STQ and mip/base-only
paths. The production files supply the tested bodies at build time; the tests do not redefine those implementations.

The fixture deliberately substitutes platform/GS types and host services. It does not compile the complete Windows
GS translation units/DLL, load commercial game data, render pixels or certify visual compatibility. A synthetic
session trace is an operator-observed simulation, not a real-game or GUI test. See
[the separate verification record](../docs/PARTICLE_EDGE_REVIEW_2026-11-04.md).

## Host timing and pack manifests

`test_host_timing.py` compiles production host pacing/options helpers with C++20, threads and UndefinedBehaviorSanitizer.
It covers a genuinely blocked producer versus an already-satisfied wait, consume-once timing, host-only deadline
shifts and overflow, the asynchronous idle wait, absolute host scheduling, bounded numeric/DXGI options and UI manifest
whitespace/BOM/deduplication/path/size limits. It does not exercise a Windows GS worker, DXGI calls, PNG decoding or GPU
uploads. See [HOST_TIMING.md](../docs/HOST_TIMING.md) for the required per-port timing, cache and listening checks.

## Audio and patch parity

Requires the test compiler (resampler: C++17 + UndefinedBehaviorSanitizer; SPU2: C++20). The resampler checks output rates,
DC gain, stereo isolation, impulse delay, invalid steps and frequency response. On POSIX, initialization also
runs with a 128 KiB stack, NRVO and compiler folding of trigonometric calls disabled, to detect large temporary
coefficient tables during actual runtime construction. A patch parity check also verifies that the distributable
upstream patch series still matches the vendored source, by reversing/reapplying the ordered patches and comparing
every file byte for byte. The original base patch stays unchanged; later shared changes are carried by a small delta.

On x86 with SSSE3, the production private SPU2 FIR is compared 2,560,000 times against the instruction sequence
in pinned PCSX2 `646df006a4`, `pcsx2/SPU2/ReverbResample.cpp`, SSE path. This verifies per-tap rounding, saturating
lane sums, horizontal reduction, full-scale inputs and all ring positions. AVX2 uses a different accumulation
order and is not the reference for this scalar SSE-compatible implementation.

No game, graphics or audio device is needed. These tests do not replace a Windows/MSVC build or in-game listening.

## Per-game addresses

IPU, MPEG and font tests compile the complete production translation units against recording host services, with
UndefinedBehaviorSanitizer. They require the C++20 test compiler and exercise missing/invalid profiles, instruction mismatch,
RAM bounds/aliases, IPU helper continuation, relocated MPEG callbacks/globals, optional movie metadata, repeat-safe
HD hook installation/restoration, font GP arithmetic and font ID bounds. MPEG decoding and font rendering are not
validated by these host stubs. The actual generic runner is also compiled and exercised for configuration errors,
missing CLI values and reapplying validated IPU settings after ELF-load reset.

These checks do not certify a game's ABI or visuals and do not replace a Windows/MSVC build. Existing generated
runners must migrate profile configuration to after `loadELF`; no executable or DLL is deployed by these tests.

Game-level coverage and the failure-to-fix workflow live in [REGRESSION_TESTING.md](../docs/REGRESSION_TESTING.md)
([繁體中文](../docs/REGRESSION_TESTING.zh-TW.md)). A passing headless suite is one gate, not full port acceptance.

## Final portability review checks

MPEG and font tests now also use AddressSanitizer for image/work/header/payload bounds, allocation failure and
corrupt reference/free pointers. The MPEG host stub models production's non-null missing-function trap, so a missing
HD entry cannot masquerade as a native function. Hook ownership, release and partial-install rollback are exercised.
On Linux, non-PIE binaries avoid sanitizer shadow-map collisions. In a ptraced executor without usable `/proc` thread
access, run `ASAN_OPTIONS=detect_leaks=0 python -m unittest discover -s tests -v`; this disables leak scanning only,
not address/undefined-behaviour checks. These tests do not establish leak freedom or game-rendering acceptance.

`test_build_test_gate.py` compiles the production MiniTest header and feeds its real structured output into
`tools/check_test_results.py`. It checks named historical failures, new failures with the same count, unexpected
exceptions/suites, JSON escaping, zero tests, stale/truncated/duplicate reports, summary/exit inconsistencies and
crashes. `build_all.ps1` requires Python 3.9+ for this gate and requires all configured IOP and GS-cache executables.
The named exception list documents historical Windows observations; it does not revalidate their current causes.

## Neutral host and asset adapters

`test_neutral_base.py` compiles the production pad translation unit, presentation/input policy and HD asset headers,
PNG saver and host identity functions with recording services and UBSan. It covers independent acknowledgements,
menu/source changes, stale tokens, concurrent publication/reads, movie transition combinations, explicit format
selection/reset, relocated HD buffers, sparse-signature collisions, packet arithmetic, split alpha, pitch and write
failures. It requires no commercial game assets or real window/device. Particle lifecycle cases additionally exercise
actual Bridge reset paths and the bounded A/B force-off window. See `docs/NEUTRAL_BASE_MIGRATION.md` for port acceptance.

The cloud CI workflow also compiles the full Windows GS DLL. Read the actual CI result before claiming a Windows
build passed; recording-service tests and Linux syntax checks cover different boundaries. No user-PC build is needed.

## Storage, HLE memory and VAG boundaries

`test_storage_boundaries.py` compiles real VFS/ROM/path/audio translation units and extracted production HLE bodies
with ASan/UBSan. It tests creation versus truncation, permissions, exclusive creation, ROM seek overflow, large host
positions, disc read-only behavior, UTF-8/ISO path rules, backing-allocation boundaries, SIF mirror descriptors and
metadata, and corrupt VAG sizes. Fixtures use temporary synthetic files/buffers and no game assets.

`cmake -S tests -B build/boundaries`, build, then `ctest --test-dir build/boundaries --output-on-failure` runs the same
portable boundary cases. For MSVC use a configured Release build and `-C Release`; the target explicitly undefines
NDEBUG. The GitHub-hosted Windows job must actually run before claiming these platform branches passed.

## Dawn of Dreams reference adapter

`test_dod_reference.py` compiles the actual reference option builder and extracted runner INI/preflight bodies with UBSan and the existing production GS
particle policy. It tests explicit revision/CRC selection, default/force-off, conflicting inputs, independent
UI/CG flags, environment/INI order, reload independence, malformed arguments and synthetic ELF CRC against zlib.
Pack preparation tests use temporary placeholder files and exercise dry run, explicit creation and no-overwrite.
These fixtures do not build the full generated game runner or validate its visuals.

## VFS path encoding

`test_vfs_encoding.py` compiles production VFS/path/ROM and the optional port decoder, using independent Python codec
fixtures for UTF-8, Shift-JIS/CP932, GBK/CP936 and Big5/CP950 common mappings. Temporary files cover read/create/save,
explicit truncation, DBCS trail `0x5c`, invalid input, ambiguous valid UTF-8, ASCII and stateless selection.
POSIX uses iconv with ASan/UBSan; its 27 cases do not establish Windows behavior. One Windows-native-path case is
explicitly skipped on Linux. CMake adds all 28 to the Windows boundary job (56 total with existing cases), using Win32
code-page APIs, the production wide-file path and Release assertions. Read the candidate CI result before claiming
Windows passed. None of these fixtures exercises libmc, IOP filesystem bypasses or real game saves; see
[scope and test matrix](../docs/VFS_PATH_ENCODING_REVIEW_2026-11-06.md).

## Run-time code overlays

`test_overlay_registry.py` compiles the production overlay registry (`ps2_overlays.cpp`) on its own with ASan/UBSan:
empty registry, signature-selected dispatch between images at one load address, a small image inside a larger one,
rejected descriptions and ambiguous signatures, clear, copying of caller storage, and four threads whose lookups use
different RAM contents so the resident cache keeps changing hands. The same six cases run in the Windows boundary job
(`overlay-*`, Release with assertions). Static checks confirm that `loadELF` clears the registry first, that dispatch
consults it only behind the inline range check, and that no shared source registers an image. The `PS2Runtime`
integration and the recompiler's `[overlay]` output are covered by `ps2x_tests` (suites `PS2Overlays`,
`PS2RuntimeOverlays`, `PS2RecompilerOverlays`) in `build_all.ps1`. All images and addresses are synthetic.

## 2026-12-07 offline tooling, disc, durability, audio, SIO2, and standalone IOP suites

- **Offline Python suites (Windows & Linux, stdlib only)**:
  - `test_disc_tools.py`: ISO, BIN+CUE, CSO v1/v2, CHD v5 (all codecs via `chdunpack`), DVD9 dual-layer, `ps2_disc_toolkit`, and `iso_extract.py`. The native `chdunpack` cases look for the binary in `build/boundaries/chdunpack` or `build/chdunpack` (or the `--chdunpack` path when the file is run as a script) and skip when it was not built; `PS2_REQUIRE_CHDUNPACK=1` (set in CI `windows-boundaries`) turns a missing binary into a failure.
  - `test_pnach.py`: `.pnach` parsing, PCSX2 ELF CRC across disc formats, static patching/caves, and runtime toggles.
  - `test_explore_capture.py`: `explore_capture.py` `run` (timeout/env/RAM dumps, exit codes, `--fail-on-misses`), `merge-misses`, `apply-misses` (edits `recomp.toml` `entry_points` keeping comments and CRLF, dry run, rebuild command), and `inspect-ram` MIPS prologue scanning.
  - `test_ps2autotests.py`: `run_ps2autotests.py` log extraction, `PASS`/`DIFF`/`HANG`/`FAIL` classification, the per-test `--prepare-cmd` build hook, `--known-diff`, `--reclassify`, `--summary`, and `--no-fail` (zero network access).
  - `test_upstream_patch.py`: reverses and reapplies all **28** ordered patches in `patches/PS2Recomp_upstream_series.txt` and verifies byte-for-byte identity against `third_party/src/PS2Recomp/`.
  - `test_pgo_train.py` (2026-12-08): `tools/pgo/pgo_train.py` workload loading and validation (TOML and JSON,
    defaults, timeouts, rejected files, the shipped example files), the per-run environment (cleared prefixes,
    layering), instrumented-build detection, `run` with a fake port (a Python script: good, crashed and hung runs,
    the receipt, `--only`, `--dry-run`, an uninstrumented exe refused), `merge` weights, `--allow-partial` and the
    minimum, `report` parsing, `check` counting and thresholds (UTF-8 and UTF-16 logs), `tools/perf/ab_cpu.py`
    CPU-set, fps-window and summary helpers and its `--no-exit-after` argument checks, and `tools/fetch_llvm.py`
    subset selection, path safety and link handling on a synthetic archive. No LLVM is needed.
- **Expanded CMake/CTest boundary suite (`build/boundaries`, 89 tests)**: adds `chd-zstd-frames`, `chd-inflate`, `chd-cli`, `disc-*` (6 cases), `audio-stretch-*` (3 cases), `host-*` (5 cases), `mc-*` (5 durability/locking cases), and `sio2-*` (5 ECC/mcfs/protocol/durability/2P pad cases).
- **Standalone `ps2xIOP` CTest (`build/iop`, 9 suites, CI job `windows-iop`)**: builds `third_party/src/PS2Recomp/ps2xIOP` with `-DPS2X_IOP_BUILD_TESTS=ON` and zero external downloads, exercising all 9 IOP test executables including `ps2_iop_sio2_mc_tests` and `ps2_iop_sif_cdvd_romdir_tests`.

## One compiler for the C++ suites: g++ on Linux, clang-cl on Windows (2026-12-08)

The 16 suites that compile C++ fixtures (`test_audio`, `test_build_test_gate`, `test_dod_reference`,
`test_font_profile`, `test_host_menu`, `test_host_timing`, `test_ipu_init`, `test_ipu_segment_hash`,
`test_mpeg_profile`, `test_neutral_base`, `test_overlay_registry`, `test_particle_edges`, `test_ps2_cheats`,
`test_ps2_trainer`, `test_storage_boundaries`, `test_vfs_encoding`) write their compile commands in `g++` form and run
them through `tests/cxx.py`. A C source is compiled with `-x c` (clang-cl `/TC`); `-x c++` gives `/TP`.

- **Linux**: `g++`, with the command unchanged.
- **Windows**: `clang-cl`, found in this order: `PS2X_LLVM_DIR`, `third_party/_llvm/llvm-23.1.5`
  (`python tools/fetch_llvm.py`), PATH, `C:\Program Files\LLVM`. It finds Visual Studio's headers and libraries by
  itself; no developer prompt is needed. `PS2X_TEST_CXX=g++` or `PS2X_TEST_CXX=clang-cl` picks one when both exist.
- **The same sanitizers**: the `-fsanitize` checks of each suite run with LLVM's Windows runtimes. What differs on
  Windows:
  - UBSan's `vptr` check needs the Itanium C++ ABI and does not exist with clang-cl. Every other check, including
    `float-cast-overflow`, runs.
  - There is no LeakSanitizer on Windows.
  - The resampler's 128 KiB stack case uses POSIX resource limits and is skipped.
- **Runtime libraries**: with UBSan alone a fixture is built `/MT`, because LLVM builds its stand-alone UBSan runtime
  static. With ASan (a DLL) or without sanitizers it is built `/MD`. LLVM's runtime libraries are linked by full
  path: Visual Studio 2022's `lib\x64` holds older `clang_rt.*` copies that would otherwise be linked first. An ASan
  executable gets `clang_rt.asan_dynamic-x86_64.dll` copied next to it.
- **CTest and CI**: when `cmake -S tests -B build/boundaries` finds clang-cl, it registers each suite as
  `sanitizers-<suite>` with `PS2X_REQUIRE_TEST_CXX=1`, so a missing compiler fails the suite instead of skipping it.
  The CI job `windows-boundaries` fetches LLVM (cached) and runs them with the other boundary tests. The Linux
  `headless` job still runs the `g++` side and reports it, but does not fail the run.

Running the suites on Windows found fixture problems that had been hidden by the skip. They also fail with `g++`:

- The generic runner calls `PS2Runtime::setMissesFile` (Phase 4B) and `ps2x::pgoFlush` (the PGO route). The IPU
  runner fixture's stub runtime lacked the first, and the fixture did not link the second. It now links the
  production `ps2_pgo.cpp`.
- Production sources copied into fixtures are read and written as UTF-8. Python on Windows otherwise uses the
  locale's code page.
- `ps2_pad.cpp` posts `WM_CLOSE` through `user32` on Windows, as the runtime's CMake links it, and elsewhere calls
  `ps2x::pgoFlush` before `std::_Exit`. The input fixture links `user32` on Windows and `ps2_pgo.cpp` everywhere.
  The first CI run of this change failed on Linux without `ps2_pgo.cpp`.
- Suites that compare a path a tool prints with their temporary directory resolve that directory first. On GitHub's
  Windows runners `TEMP` is an 8.3 short path (`RUNNER~1`), and the tools print resolved, long paths.
- The MiniTest gate reads the validator's report as UTF-8. On Windows a pipe got the locale's code page, and cp1252
  cannot encode the test suite's name.

## Small mechanisms from the Onimusha 3 port (patch 27, 2026-12-08)

[IMPROVEMENTS.md](../IMPROVEMENTS.md) section 36.

- `test_ipu_segment_hash.py`: compiles the production `ps2_ipu.c` as C (`-x c -std=c11`, UBSan) and links it with a
  fixture that stubs the DMAC and the log. The fixture runs CSC on one macroblock and reads the `ipu-seg` lines:
  - without `PS2_IPU_SEGMENT_HASH` nothing is logged;
  - with it, an IPU reset closes a segment, the hash and byte count cover only the bytes the DMA read, an empty
    segment logs nothing but still takes its index, and `ps2_ipu_init` starts again at 0;
  - the older name `DOD_IPU_SEGMENT_HASH` works the same way.
- `test_required_hooks.py`: `ps2xRuntime/cmake/ps2x_required_hooks.py` `record` / `check` on a temporary tree (a
  changed and a missing file, an update after review, `--root` fixed once the manifest exists), bad manifests
  (escaping, absolute, backslash and drive paths, bad digests, an empty list, wrong shape, bad JSON, a missing
  file) as exit status 2, and the CMake block, which adds the check only when `PS2X_REQUIRED_HOOKS` is set. It runs
  in the CI job `windows-boundaries` with the other tooling suites.
- Boundary CTest: `host-terminate-chain` installs a terminate handler, then the crash handler, then calls
  `std::terminate()`. The earlier handler must still run. `build/boundaries` now has 90 cases and 15
  `sanitizers-*` suites, 105 in all.

## The in-game menu (patch 28, 2026-12-08)

[IMPROVEMENTS.md](../IMPROVEMENTS.md) section 37.

- `test_host_menu.py`: compiles the production `ps2_host_menu.cpp` (ASan / UBSan) with `tests/host_menu_tests.cpp`,
  which records raylib, the GS, `ps2_host_report`, the gamepad and the F2 / F3 panels, and builds a fake menu table of
  any version (newer fields stay null). Modes: `neutral` (no `enable()`: nothing drawn, Escape and START not owned),
  `cpu-raster`, `escape` (tap and hold), `start` (tap, hold-back, close), `sidebar` (pages, translations, theme),
  `centered` (version 3 and older), `yield` (an F2 / F3 panel takes the slot), `script` (`PS2_HOST_MENU_TEST`: every
  action and the settings it saves, in order), `hidden` (a hidden window refuses mode changes), `exclusive` and
  `no-exclusive`. On Windows it links `user32` for the default exit (`WM_CLOSE`).
- `test_neutral_base.py`, input readers: `menu-escape` (the menu owns Escape; a tap comes back as the button bound to
  it; with the menu off Escape is that button again), `menu-start` (the menu owns START and gets the controller's
  navigation bits; a tap comes back as START), `menu-open` (an open menu captures input like the F2 / F3 panels),
  `padstart-owned` and `padstart-free` (`DOD_PAD_SCRIPT` `PADSTART` with and without the menu owning START).
- `test_ipu_init.py`: the generic runner's `host_menu` and `perf_overlay` keys and the `game.ini` write-back.
- `build/boundaries` now has 90 cases and 16 `sanitizers-*` suites, 106 in all.
