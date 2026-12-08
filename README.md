# PS2Recomp-Fixer — a PCSX2-accurate, reusable PS2Recomp base

[繁體中文說明](README.zh-TW.md)

**PS2Recomp-Fixer** is a hardened, game-independent fork of [ran-j/PS2Recomp](https://github.com/ran-j/PS2Recomp)
(commit `eb8688b`), the PlayStation 2 static recompiler. Originally hardened while bringing up a full PC port of a
commercial two-disc 3D PS2 game (*Shin Onimusha: Dawn of Dreams*), it has since been generalized into a reusable base
and expanded with vetted hardware, storage, disc, audio, memory-card, tooling, and CI improvements adapted from across
the PS2 recompilation and emulation ecosystem.

**This repository contains no game.** It ships only the reusable base: static recompiler, EE/IOP runtime, PCSX2 GS and
microVU modules, offline disc/patch/exploration tools, and automated regression suites. Porting a game requires your
own legally obtained copy.

**Project contract: a neutral, game-independent base anyone can reuse.** Shared code implements guest hardware and host
services; every port supplies explicit game/revision profiles for addresses, SDK/library ABIs, overlays, and rendering
workarounds. Particle-edge fixes require independent qualification per game. Development rules live in
[AGENTS.md](AGENTS.md), and the current portability boundary audit lives in [docs/REUSABLE_BASE.md](docs/REUSABLE_BASE.md).

---

## Highlights

### Hardware & Execution Accuracy
- **PCSX2 hardware GS** (DX11/DX12) built as `pcsx2gs.dll` on a dedicated worker thread, with resolution upscaling,
  FXAA/SSAA, asynchronous HD texture replacement packs, exclusive/borderless fullscreen, and CPU-raster fallback on
  DX11-class or integrated GPUs.
- **PCSX2 microVU for VU1 and VU0** via `kzvu` (`dodKzvuInstall`, `PS2_VU0_BACKEND=microvu|interp`), with independent
  clamping, runtime VU memory ownership, resumable VIF0 MPG uploads, CPUID-guarded AES-NI / AVX selection, and raw
  sign-magnitude `MAX`/`MINI` semantics in `VU1Interpreter`.
- **SSE4.1 low-end CPU baseline**: default builds omit `/arch:AVX2`; all AVX/AVX2/AES-NI code paths are runtime
  CPUID-gated so pre-AVX SSE4.1 CPUs remain supported without illegal-instruction crashes.
- **SPU2 & host audio**: full IOP SPU2 voices, ADPCM, Gaussian interpolation, envelopes, AutoDMA, PCSX2 SSE-accurate
  reverb FIR, 64-tap windowed-sinc host resampling (`PS2_AUDIO_LINEAR=1` fallback), and an opt-in dependency-free WSOLA
  audio time-stretcher (`PS2_AUDIO_STRETCH=1`) to eliminate crackle during minor frame-rate dips.
- **SIO2, 2P DualShock 2, and durable memory cards**:
  - Unmodified IOP pad stacks with independent 2-player DualShock 2 input, analog stick mapping, and rumble
    (`PS2_PAD2_CONNECTED=1` for headless 2P tests).
  - Durable HLE folder memory cards with atomic staging, OS sibling file locking, UTF-8/Unicode paths, and rotating
    backups (`ps2_host_os`).
  - Opt-in raw 8 MiB `.ps2` memory cards on SIO2 device `0x81` (`PS2_SIO2_MC0` / `PS2_SIO2_MC1`), nibble-table ECC
    (no `POPCNT` required), atomic commits, recovery/backups, and an independent read-only `mcfs` card reader.
- **IPU & movies**: hardware IPU (`IDEC`/`BDEC`/`VDEC`/`CSC`) for `libmpeg`/Sofdec playback, FFmpeg path for HLE MPEG,
  and opt-in movie/field picture pacing (`PS2_PACE`).
- **EE kernel, multi-ELF, and overlays**:
  - Threaded EE scheduler with thread priorities, `Suspend`/`Wakeup` return values, `DI`/`EI` critical sections, masked
    interrupt preservation, real-time 59.94 Hz NTSC VBlank, isolated interrupt stacks, and `LoadExecPS2` (`0x06`) /
    `ExecPS2` (`0x07`) multi-ELF chaining with pre-load ELF validation, `rom0:` rejection, and a recompiled-code check
    (the boot ELF itself, a CRC32 declared with `trustExecElfCrc32` / `PS2_EXEC_TRUSTED_CRC32`, or a registered
    overlay image matching the loaded bytes) that refuses unrecompiled targets before EE RAM is touched.
  - Run-time code overlays (`ps2_overlays`, `ps2_recomp` `[overlay]` mode) dispatching by live RAM signature.
  - `native = ["name@0xADDR"]` recompiler selectors preserving game-owned functions that collide with SDK symbol names.
- **IOP, SIF, and CDVD**:
  - Threaded IOP with kernel critical sections, `thmsgbx`, unified `sysmem`/`loadcore` arena, Scratchpad-safe SIF
    transfers, bidirectional IOP-to-EE `sceSifCallRpc` (sifcmd #16), per-client NOWAIT overlap tracking, and `IOPRP`
    ROMDIR diagnostics.
  - Shared EE/IOP runtime disc reader (`Ps2DiscImage`) supporting **ISO, BIN+CUE, CSO v1/v2, and CHD v5** (raw deflate,
    LZMA, Huffman, FLAC, Zstandard), dual-layer **DVD9**, disc swapping, UTC+9 JST clock rollover, optional HLE
    `CDVDFSV` (read failures reported through `sceCdGetError`), and automatic `rom0:ROMVER` region derivation from boot
    prefixes / `SYSTEM.CNF`.

### Porting, Exploration & Diagnostics
- **Zero-dependency disc & patch toolchain**: `tools/new_port.py` (supports ISO/BIN+CUE/CSO/CHD and `--pnach`),
  `tools/iso_extract.py`, `tools/chdunpack/` (C++20 multithreaded CHD v5 unpacker), `tools/ps2_disc_toolkit/`
  (`inspect`/`extract`/`verify`/`bundle` `PS2PACK1`/`PS2PACK2`), and `tools/pnach.py` (PCSX2 ELF CRC, offline `.pnach`
  ELF patching, and runtime toggle extraction).
- **Missing-PC capture & headless exploration**: `PS2_MISSES_FILE` / `--misses` deduplicated target-PC logging with
  overlay module attribution, neutral `PS2_RAM_DUMP*` aliases, and `tools/explore_capture.py` (`run`, `merge-misses`,
  `apply-misses` into `recomp.toml` `entry_points` with an optional rebuild command, `inspect-ram` with MIPS prologue
  scanning).
- **Offline-first `ps2autotests` harness**: `tools/run_ps2autotests.py` for running `unknownbrackets/ps2autotests`
  (explicit `--fetch` opt-in only) with a per-test `--prepare-cmd` recompile/build hook, runtime-log filtering, unified
  diffs, `--known-diff`, `--reclassify`, and Markdown summaries. A static recompiler only runs code it was built from,
  so each test ELF needs its own recompile and build.
- **Optional cheat tools (compiled out by default)**: F2 `cheats.ini` RAM menu (`-DPS2X_ENABLE_CHEAT_MENU=ON`) and F3
  port-registered trainer panel (`-DPS2X_ENABLE_TRAINER=ON`). No game cheats are shipped.
- **In-game menu (off by default)**: `ps2_host_menu.h`, held Escape or 1P's START over the game, drawn by the PCSX2 GS:
  display mode, window size, internal resolution, volume, rumble, controllers, the performance line and a diagnostics
  package. A port enables it and gives a hook per row; the generic runner uses `host_menu = 1` in `game.ini`
  ([docs/GAME_PORTING.md](docs/GAME_PORTING.md) section 9).
- **Host ergonomics**: UTF-8 process code page, home-directory log redaction (`ps2_hide_home.h`), one-deadline frame
  pacer, and `tools/perf/` profiling/ISA-audit scripts.
- **clang-cl release route with PGO and ThinLTO**: PS2Recomp builds with clang-cl by default, with the pinned LLVM
  23.1.5 from `tools/fetch_llvm.py`; `build_all.ps1 -Pgo generate|use -Lto runtime|all`, `ps2x::pgoFlush()` and
  `PS2_EXIT_AFTER_SECONDS` / `PS2_EXIT_AFTER_FIELDS` for self-ending training runs, `tools/pgo/pgo_train.py`
  (run / merge / report / check) and `tools/perf/ab_cpu.py` (simultaneous disjoint-core A/B). Each port trains its own
  profile: [docs/PGO.md](docs/PGO.md).

Full chronological changelog: [IMPROVEMENTS.md](IMPROVEMENTS.md) ([繁體中文](IMPROVEMENTS.zh-TW.md)).
Line-by-line PS2Recomp changes against upstream `eb8688b` are maintained as an ordered 25-patch series in
[patches/README.md](patches/README.md) (already applied to the vendored source and verified byte-for-byte in tests).

---

## Borrowed & Adapted Sources

This repository integrates and adapts components from multiple open-source PS2 projects. Every borrowed or adapted
piece keeps its upstream license and attribution; see [THIRD_PARTY.md](THIRD_PARTY.md) for the full file-level
inventory and license files in `docs/licenses/`.

| Upstream Project / Spec | Revision / Reference | Borrowed / Adapted Here | License |
|---|---|---|---|
| **[ran-j/PS2Recomp](https://github.com/ran-j/PS2Recomp)** | `eb8688b` (+ PR #384 GIF FLG=3) | Core static recompiler (`ps2xRecomp`), analyzer (`ps2xAnalyzer`), EE runtime (`ps2xRuntime`), IOP emulator (`ps2xIOP`), and `ps2xTest` — extended via `patches/` (23 ordered patches) | GPL-3.0 |
| **[PCSX2/pcsx2](https://github.com/PCSX2/pcsx2)** | `2954ebe`, `646df006a4` | Hardware GS (DX11/DX12) & `common/` (`third_party/src/pcsx2gs/`), microVU0/microVU1 core (compiled by `kzvu`), IPU MPEG-2 VLC tables (`ps2_ipu_vlc.h`), SPU2 reverb FIR SSE reference, and hardware semantics | GPL-3.0-or-later |
| **[drakolordx7/KillzoneRecomp](https://github.com/drakolordx7/KillzoneRecomp)** | `ext/kzvu` | `kzvu` PCSX2 microVU static library (`third_party/src/kzvu/`, extended here with microVU0 `kzvu0*` wiring and CPUID guards) and cited runtime fixes | GPL-3.0 |
| **[thiagordsfx/urban-reign-recomp](https://github.com/thiagordsfx/urban-reign-recomp)** | `thirdparty/pcsx2`, `gs_pcsx2_backend.cpp` | `pcsx2gs.dll` C-API bridge layout (`third_party/src/pcsx2gs/pcsx2-gs/`), runtime bridge (`dod_pcsx2_gs.cpp`), and IPU integration lineage | GPL-3.0 |
| **AC5-Recomp** (via `urban-reign-recomp`) | `runtime/src/ps2_ipu.c`, `ps2_ipu_dct.inc` | IPU MPEG decoder (`third_party/src/PS2Recomp/ps2xRuntime/src/lib/ipu/`) | Apache-2.0 (GPL-3.0 compatible) |
| **[exoteric33/ps2-native-recomp](https://github.com/exoteric33/ps2-native-recomp)** (built on `ps2-web-recomp` by Samir Nuri) | `f6d3068` (2026-12-06) | Adapted for Fixer's SSE4.1/C++20 baseline: atomic file/MC durability (`ps2_host_os.{h,cpp}`, `MemoryCard.cpp`); WSOLA audio stretch (`ps2_audio_stretch.{h,cpp}`); `ps2_stick_map.h`, `ps2_hide_home.h`, `ps2_picture_pace.h`; offline `tools/chdunpack/`, `tools/ps2_disc_toolkit/`, and `tools/pnach.py`; runtime `Ps2DiscImage` codecs & ISO9660/DVD9 reader (`ps2xIOP/src/disc/`); SIO2 raw `.ps2` MC & `mcfs` (`ps2xIOP/src/sio2/`); `ps2_romdir.{h,cpp}` & HLE `cdvdfsv.cpp`; plus workflow/design inspiration for `PS2_MISSES_FILE`, `LoadExecPS2`/`ExecPS2`, and `tools/run_ps2autotests.py` | [MIT](docs/licenses/ps2-native-recomp-MIT.txt) |
| **[MAME](https://github.com/mamedev/mame) & [libchdr](https://github.com/rtissera/libchdr)** | `chd.cpp` format spec | CHD v5 container layout, CD framing, and LZMA dictionary conventions used by `chdunpack`, `ps2_disc_toolkit`, and `ps2xIOP/src/disc/` | [BSD-3-Clause](docs/licenses/MAME-libchdr-BSD-3-Clause.txt) |
| **[unknownbrackets/maxcso](https://github.com/unknownbrackets/maxcso)** | `README_CSO.md` | CISO v1/v2 block-index and codec layout specification | ISC |
| **[unknownbrackets/ps2autotests](https://github.com/unknownbrackets/ps2autotests)** | `97469ffbed8631277b94e28d01dabd702aa97ef3` | Optional PS2 hardware test suite downloaded on demand only via `tools/run_ps2autotests.py --fetch` (not vendored in git) | ISC |
| **[ps2dev/ps2sdk](https://github.com/ps2dev/ps2sdk)**, **[ps2dev/mymc](https://github.com/ps2dev/mymc)**, **[ps2tek](https://psi-rockin.github.io/ps2tek/)**, **ECMA-119/130** | Public hardware & SDK specs | Specifications for `mcman`/ECC, `romimg`/ROMDIR, `libcdvd`, `thmsgbx`, SIF/SIO2 registers, and ISO9660/CD-ROM XA | AFL-2.0 / Public Domain / Open specs |
| **Other PS2Recomp community ports** | Cited inline in source comments | Hardware findings cross-checked against `god-of-war-recomp`, `sotc-vibe-pc`, `godhand-recomp`, etc. | Cited per comment |

> **Intentionally NOT adopted from `ps2-native-recomp`**: its WebGPU compute GS (`hwdraw.cpp`), runtime EE DLL compiler (`ee_live.cpp`), inline soft-float generated headers, recursive `[[clang::musttail]]` interpreter, and hardcoded per-game serial tables — preserving Fixer's PCSX2 DX11/DX12 GS, SSE4.1 low-end CPU baseline, compact generated code, and neutral-base contract.

---

## Repository Layout

| Path | Contents |
|---|---|
| `third_party/src/PS2Recomp/` | Hardened PS2Recomp (`ps2xRecomp`, `ps2xAnalyzer`, `ps2xRuntime`, standalone-buildable `ps2xIOP`, `ps2xTest`) |
| `third_party/src/pcsx2gs/` | PCSX2 hardware GS built as `pcsx2gs.dll` (`pcsx2-gs/include/pcsx2gs_api.h`) |
| `third_party/src/kzvu/` | PCSX2 microVU0/microVU1 static library `kzvu.lib` (origin: KillzoneRecomp) |
| `fetch_deps.ps1`, `third_party/sources.lock.json` | Downloads unmodified, SHA256-pinned third-party dependencies (`raylib`, `SDL2`, `ELFIO`, `fmt`, `rabbitizer`, `toml11`, `libdwarf`, `nlohmann/json`, PCSX2 `646df006a4`, FFmpeg) |
| `build_all.ps1` | Builds `kzvu`, `pcsx2gs`, and `PS2Recomp` and enforces the named-exception test gate |
| `tools/` | `new_port.py`, `iso_extract.py`, `chdunpack/`, `ps2_disc_toolkit/`, `pnach.py`, `explore_capture.py`, `run_ps2autotests.py`, `merge_stubs.py`, `sync_generated*.py`, `check_test_results.py`, `diag/`, `perf/` ([tools/README.md](tools/README.md)) |
| `examples/generic_runner/main.cpp` | Game-agnostic runner driven by `game.ini` and CLI flags (including `--misses`, `--iso`, `--elf`) |
| `examples/dod_runner/` | Reference runner and isolated historical scripts from the original two-disc port (not built by default) |
| `patches/` | Ordered 23-patch series reproducing `third_party/src/PS2Recomp/` from upstream `eb8688b` ([patches/README.md](patches/README.md)) |
| `tests/` | Offline Python unit suites, C++ boundary CTest fixtures (`build/boundaries`), and upstream patch parity check ([tests/README.md](tests/README.md)) |
| `docs/` | Porting guide ([GAME_PORTING.md](docs/GAME_PORTING.md)), reusable-base audit ([REUSABLE_BASE.md](docs/REUSABLE_BASE.md)), regression guide ([REGRESSION_TESTING.md](docs/REGRESSION_TESTING.md)), cross-device optimization ([CROSS_DEVICE_OPTIMIZATION.md](docs/CROSS_DEVICE_OPTIMIZATION.md)), release builds with PGO ([PGO.md](docs/PGO.md)), updating a port to a newer base ([SYNC_TO_PORT.md](docs/SYNC_TO_PORT.md)), ecosystem survey ([ECOSYSTEM_SURVEY.md](docs/ECOSYSTEM_SURVEY.md)), cheat/trainer docs, licenses, and historical port notes |

Keep the `third_party/src/<module>` directory structure intact; subprojects reference each other via relative paths.

---

## Requirements

- Windows 10/11 x64, CPU with **SSE4.1** (AVX/AVX2 not required)
- Visual Studio 2022 with *Desktop development with C++* and *C++ CMake tools* (tested with MSVC 19.44, CMake 3.31)
- `git` and Windows PowerShell 5.1
- Python 3.9+ (required by `tools/check_test_results.py` and the offline Python tools/tests)
- ~2 GB free disk space for downloaded dependencies and a full build
- LLVM 23.1.5 for the default clang-cl build of PS2Recomp (`python tools/fetch_llvm.py` downloads the official
  package once, about 900 MB, checks its SHA-256 and extracts about 260 MB to `third_party\_llvm\`); not needed with
  `-Toolchain msvc`

---

## Build

Run from **PowerShell** (not Git Bash, which rewrites `/DWIN32`-style flags into paths):

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File fetch_deps.ps1
python tools/fetch_llvm.py
powershell -NoProfile -ExecutionPolicy Bypass -File build_all.ps1
```

`build_all.ps1` builds `kzvu.lib`, `pcsx2gs.dll`, and PS2Recomp (`ps2_recomp.exe`, `ps2_analyzer.exe`,
`ps2_runtime.lib`, `ps2EntryRunner.exe`, and all test suites), then validates `ps2x_tests` by suite/name/status
against reviewed historical exceptions alongside all 9 IOP suites and 45 GS cache tests. Options:
`-BuildDir <folder>`, `-Part kzvu|gs|ps2recomp`, `-NoTests`, `-CheatMenu`, `-Trainer`, `-Toolchain clang|msvc`,
`-LlvmDir <LLVM>`, and for release builds `-Pgo off|generate|use`, `-PgoProfile <merged.profdata>`,
`-Lto off|runtime|all`.

PS2Recomp is compiled with clang-cl and lld-link 23.1.5 by default, the compiler the ports ship with; the build
stops with a message when LLVM is missing instead of switching compilers. `-Toolchain msvc` builds it with Visual
Studio as before (folder `build\ps2recomp`); both pass the same test gate.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File build_all.ps1 -Part ps2recomp                      # build\clang\ps2recomp
powershell -NoProfile -ExecutionPolicy Bypass -File build_all.ps1 -Part ps2recomp -Pgo generate        # instrumented
powershell -NoProfile -ExecutionPolicy Bypass -File build_all.ps1 -Part ps2recomp -Pgo use -PgoProfile pgo-train\merged.profdata
powershell -NoProfile -ExecutionPolicy Bypass -File build_all.ps1 -Part ps2recomp -Toolchain msvc      # build\ps2recomp
```

kzvu and the GS DLL stay MSVC builds. The profile comes from your game, so training is part of each port's release
work: [docs/PGO.md](docs/PGO.md) ([繁體中文](docs/PGO.zh-TW.md)).

Standalone suites that need **no `fetch_deps.ps1` downloads**:

```powershell
# 90 storage, encoding, disc, audio-stretch, host-util, overlay, and SIO2 MC boundary tests
cmake -S tests -B build/boundaries -G "Visual Studio 17 2022" -A x64
cmake --build build/boundaries --config Release --parallel
ctest --test-dir build/boundaries -C Release --output-on-failure

# All 9 standalone ps2xIOP emulator/SIO2/CDVD/SIF/ROMDIR suites
cmake -S third_party/src/PS2Recomp/ps2xIOP -B build/iop -G "Visual Studio 17 2022" -A x64 -DPS2X_IOP_BUILD_TESTS=ON
cmake --build build/iop --config Release --parallel
ctest --test-dir build/iop -C Release --output-on-failure
```

`ps2EntryRunner.exe` uses an empty function table only to verify runtime linkage; a real game needs its own generated
code and port entry point (below).

---

## Quick Start for a New Port

```powershell
python -I tools/new_port.py --iso D:\games\MyGame.chd --out D:\ports\mygame --title "My Game"
```

`tools/new_port.py` accepts **ISO, BIN+CUE, CSO, CHD, or a bare ELF** (plus optional `--pnach <file.pnach>`), reads
`SYSTEM.CNF`, copies and verifies the boot ELF, generates `recomp.toml`, `game.ini`, and `PORT_STEPS.md`. The output
folder must live outside this repository; game files are never committed.

---

## Optional Cheat Tools (Off by Default)

Both tools are compiled out unless explicitly requested: zero F2/F3 handling, zero file reads, zero guest RAM writes.

| Tool | Enable | Docs |
|---|---|---|
| F2 cheat menu: RAM cheats from the game's own `cheats.ini` | `-DPS2X_ENABLE_CHEAT_MENU=ON` or `build_all.ps1 -CheatMenu` | [docs/CHEATS.md](docs/CHEATS.md) |
| F3 trainer: port-registered switches/choices (`ps2_trainer.h`) | `-DPS2X_ENABLE_TRAINER=ON` or `build_all.ps1 -Trainer` | [docs/TRAINER.md](docs/TRAINER.md) |

---

## Porting a Game

1. **Extract disc files** (supports ISO/BIN+CUE/CSO/CHD): `python tools/iso_extract.py <disc> <out_dir> [max_bytes]`,
   or inspect/verify/bundle with `python -m ps2_disc_toolkit` (from `tools/`).
2. **Optional static `.pnach` patches**: `python tools/pnach.py ...` (or `--pnach` in `tools/new_port.py`).
3. **Discover functions**: export from Ghidra (`ps2xRecomp/tools/ghidra/ExportPS2Functions.java`), validate against your
   game's ELF segments, and identify SDK routines with `ps2_analyzer <elf> analyzer.toml` + `tools/merge_stubs.py`.
   Reference fixed-range scripts live in `examples/dod_runner/tools/` and must be adapted to each game's own ranges
   ([tools/README.md](tools/README.md)).
4. **Recompile**: `ps2_recomp <config.toml>` (and `[overlay]` configs for runtime-loaded code or secondary ELFs
   chained via `LoadExecPS2`), then sync into `ps2xRuntime/src/runner/` with `tools/sync_generated*.py`.
5. **Explore & close missing targets**: run your port with `--misses misses.txt` (or `PS2_MISSES_FILE`), or drive
   timeout-bounded sessions with `python tools/explore_capture.py run ...`, add the main ELF's misses to `recomp.toml`
   with `apply-misses <recomp.toml> <misses...> [--rebuild-cmd "..."]` (or print them with `merge-misses --format toml`),
   repeat until a run records no new misses, and inspect captured RAM windows via `inspect-ram --scan-mips`.
6. **Configure `main.cpp` & `game.ini`**: copy `examples/generic_runner/main.cpp` and configure explicit per-game
   values ([docs/GAME_PORTING.md](docs/GAME_PORTING.md)): `gs_options`, `gparam`, validated post-`loadELF`
   IPU/MPEG/font profiles, `dodKzvuInstall(runtime, "microvu")`, optional `PS2_VU0_BACKEND`, `PS2_AUDIO_STRETCH`,
   `PS2_PACE`, and `PS2_SIO2_MC0`/`PS2_SIO2_MC1`.
7. **Deploy next to the executable**: `pcsx2gs.dll`, `resources\` (from `third_party/src/pcsx2gs/pcsx2-gs/resources`),
   `SDL2.dll` (`third_party/src/SDL2-2.30.9/lib/x64`), FFmpeg DLLs (copied by the build), and your legally obtained
   game media.
8. **Release build**: once the port is functionally complete, build it with clang-cl and a profile trained on your
   game (instrumented build, scripted self-ending workloads, merge, optimised build, A/B measurement), then repeat the
   full functional acceptance: [docs/PGO.md](docs/PGO.md).

---

## Tests & Verification

Latest local Windows full regression, clang-cl and MSVC (2026-12-08, branch `feat/20261208-host-menu`; full history in
[BUILD_VERIFICATION.md](BUILD_VERIFICATION.md)):

| Suite | Result (2026-12-08) |
|---|---|
| `ps2x_tests` (`build_all.ps1`) | **500 total / 476 passed / 24 reviewed historical exceptions / 0 new failures**, with clang-cl 23.1.5 (the default) and with `-Toolchain msvc`; the `-Pgo generate`, `-Pgo use`, `-Lto runtime` and `-Lto all` builds passed the same gate before upstream patch #26 added one case |
| `ps2xIOP` suites (bundled & standalone `build/iop`) | **9 / 9 passed** (emulator, imports, compat 18/18, import version 6/6, SPU2, mailbox 6/6, SIF DMA/intr 10/10, SIO2 MC/2P 2/2, SIF/CDVD/ROMDIR 6/6) |
| GS cache tests | **45 / 45 passed** |
| Boundary CTest (`build/boundaries`) | **106 / 106 passed** (CHD/zstd, disc ISO/BIN+CUE/CSO/CHD/DVD9, WSOLA audio stretch, VFS/UTF-8/CP932/GBK/Big5, memory/VAG, overlays, host utils, MC durability, SIO2 ECC/mcfs/2P, and the 16 C++ suites with clang-cl ASan/UBSan, `sanitizers-*`) |
| Python offline suites (`unittest discover -s tests`) | **332 tests on Windows: 331 passed, 0 failed, 1 skipped** (the POSIX stack-limit case); the C++ suites build with clang-cl and ASan/UBSan on Windows, `g++` on Linux ([tests/README.md](tests/README.md)); includes **28 / 28** upstream patch-series round-trip byte parity (`test_upstream_patch.py`) and the PGO / A/B tooling (`test_pgo_train.py`) |
| PGO loop with `ps2x_tests` as the workload | instrumented build → `pgo_train.py run` / `merge` / `report` → `-Pgo use` build: tests pass, `pgo_train.py check` reports a deliberate control-flow change |
| GitHub Actions CI ([neutral-base.yml](.github/workflows/neutral-base.yml)) | 4 jobs on every push / PR: `headless` (Ubuntu), `windows-gs`, `windows-boundaries` (+ Windows Python tooling & patch parity), `windows-iop` (9 standalone IOP suites); `headless` reports but does not fail the run (its C++ suites also run with clang-cl in `windows-boundaries`). The full `ps2x_tests` build runs in the manual [ps2x-tests.yml](.github/workflows/ps2x-tests.yml) workflow, in three jobs: `msvc`, `clang` and `clang-pgo` (the whole PGO loop). The last run of PR #20 and the push of `main` at `759c4ba` passed all 4 jobs, `headless` (`g++` on Linux) included ([BUILD_VERIFICATION.md](BUILD_VERIFICATION.md)) |

> **Evidence boundary**: passing base builds, synthetic unit suites, and empty runners validate shared mechanisms only —
> they never substitute for per-game progression, visual/audio review, or hardware/GPU testing. Follow
> [docs/REGRESSION_TESTING.md](docs/REGRESSION_TESTING.md) ([繁體中文](docs/REGRESSION_TESTING.zh-TW.md)) for port
> acceptance, [docs/NEUTRAL_BASE_MIGRATION.md](docs/NEUTRAL_BASE_MIGRATION.md),
> [docs/PARTICLE_EDGE_PROFILES.md](docs/PARTICLE_EDGE_PROFILES.md), and [docs/HOST_TIMING.md](docs/HOST_TIMING.md).

---

## Author & License

- **Author**: She39 — original PC port and `PS2Recomp-Fixer` base.
- **License**: **GNU General Public License v3.0** (`LICENSE`). Third-party components, exact commit origins, and
  licenses are listed in [THIRD_PARTY.md](THIRD_PARTY.md) and `docs/licenses/`.

This project is not affiliated with Sony Interactive Entertainment, Capcom, or the PCSX2 team. PlayStation 2 is a
trademark of Sony Interactive Entertainment.
