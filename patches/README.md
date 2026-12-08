# PS2Recomp upstream patch series

`PS2Recomp_upstream_series.txt` is the ordered patch list for upstream `eb8688b`. The existing base patch is retained
unchanged; subsequent deltas contain the later shared timing and capture/API documentation changes. Vendored
PS2Recomp source in this repository already includes the complete series. PCSX2 GS source is vendored separately
and is not part of this series.

In a checkout of PS2Recomp at `eb8688b`, substitute the absolute path to this repository for `<Fixer>`:

```sh
git apply -p1 <Fixer>/patches/PS2Recomp_vs_upstream_eb8688b.diff
git apply -p1 --unidiff-zero <Fixer>/patches/PS2Recomp_host_maintenance_20261103.diff
git apply -p1 --unidiff-zero <Fixer>/patches/PS2Recomp_particle_profiles_20261104.diff
git apply -p1 --unidiff-zero <Fixer>/patches/PS2Recomp_neutral_host_20261105.diff
git apply -p1 --unidiff-zero <Fixer>/patches/PS2Recomp_storage_bounds_20261106.diff
git apply -p1 --unidiff-zero <Fixer>/patches/PS2Recomp_path_utf8_20261106.diff
git apply -p1 --unidiff-zero <Fixer>/patches/PS2Recomp_maint_20261112.diff
git apply -p1 --unidiff-zero <Fixer>/patches/PS2Recomp_overlays_20261112.diff
git apply -p1 --unidiff-zero <Fixer>/patches/PS2Recomp_fixer_compat_perf_20261127.diff
git apply -p1 --unidiff-zero <Fixer>/patches/PS2Recomp_vu_window_vcallmsr_20261127.diff
git apply -p1 --unidiff-zero <Fixer>/patches/PS2Recomp_iop_arena_waiteventflag_20261127.diff
git apply -p1 --unidiff-zero <Fixer>/patches/PS2Recomp_vif_hostsvc_20261127.diff
git apply -p1 --unidiff-zero <Fixer>/patches/PS2Recomp_iop_lead_vif_memo_20261127.diff
git apply -p1 --unidiff-zero <Fixer>/patches/PS2Recomp_phase0_isa_ioptest_20261207.diff
git apply -p1 --unidiff-zero <Fixer>/patches/PS2Recomp_phase1a_mc_durability_20261207.diff
git apply -p1 --unidiff-zero <Fixer>/patches/PS2Recomp_phase1b_wsola_audio_20261207.diff
git apply -p1 --unidiff-zero <Fixer>/patches/PS2Recomp_phase1c_host_utils_20261207.diff
git apply -p1 --unidiff-zero <Fixer>/patches/PS2Recomp_phase2b_runtime_disc_20261207.diff
git apply -p1 --unidiff-zero <Fixer>/patches/PS2Recomp_phase3a_vu0_microvu_20261207.diff
git apply -p1 --unidiff-zero <Fixer>/patches/PS2Recomp_phase3b_sio2_mc_2p_20261207.diff
git apply -p1 --unidiff-zero <Fixer>/patches/PS2Recomp_phase4a_sif_cdvd_vu_20261207.diff
git apply -p1 --unidiff-zero <Fixer>/patches/PS2Recomp_phase4b_misses_execps2_20261207.diff
git apply -p1 --unidiff-zero <Fixer>/patches/PS2Recomp_phase4c_iop_utf8_20261207.diff
git apply -p1 --unidiff-zero <Fixer>/patches/PS2Recomp_review_fixes_20261208.diff
git apply -p1 --unidiff-zero <Fixer>/patches/PS2Recomp_clang_pgo_20261208.diff
git apply -p1 --unidiff-zero <Fixer>/patches/PS2Recomp_p5_fixes_20261208.diff
git apply -p1 --unidiff-zero <Fixer>/patches/PS2Recomp_port_harvest_20261208.diff
git apply -p1 --unidiff-zero <Fixer>/patches/PS2Recomp_host_menu_20261208.diff
```

The incremental patch uses zero context to carry only the shared changes, so `--unidiff-zero` is required. Apply it
to the specified base after the first patch, not to an arbitrary port fork. The headless patch test reverses the
series, reapplies it in order and checks that every vendored file is reproduced byte for byte. Future changes must
update the appropriate delta or append a new one to the series and preserve that check.

The Phase 2B delta contains the shared EE/IOP disc reader, its self-contained codecs, DVD9 search and media-change handling, and the vendored CDVD tests.

Patch 19 (Phase 3A, Y1) adds the runtime VU0 backend callback, VU memory ownership, resumable VIF0 MPG uploads and
the VU backend integration tests. The companion kzvu changes live in the separately vendored kzvu source tree.

Patch 20 (Phase 3B, Y2) adds two opt-in raw memory card slots, the read-only card filesystem reader, independent
DualShock 2 input and rumble, and the IOP MMIO/DMA integration suite. The host runner examples and standalone
durability tests live in the Fixer checkout.

Patch 21 (Phase 4A, Y3) adds EE Scratchpad SIF buffer safety, IOP-to-EE `sceSifCallRpc` (sifcmd ordinal 16), per-client
NOWAIT overlap tracking, JST UTC+9 clock rollover (`ps2_cdvd.h`), missing IOP `cdvdman` stream/control ordinals, the
optional HLE `CDVDFSV` service, disc-region `rom0:ROMVER` derivation, the `IOPRP` ROMDIR diagnostic parser, and raw
sign-magnitude integer comparison for `VU1Interpreter` `MAX`/`MINI` opcodes, plus the 9th IOP test suite.

Patch 22 (Phase 4B, Y4) adds `PS2_MISSES_FILE` / `PS2Runtime::setMissesFile` deduplicated missing-PC capture with
overlay module attribution, neutral `PS2_RAM_DUMP*` environment aliases, and multi-ELF EE syscalls `0x06` (`LoadExecPS2`)
and `0x07` (`ExecPS2`) backed by `EeScheduler::resetForExec`, plus their runtime tests. The companion offline helper
`tools/explore_capture.py` and runner CLI `--misses` live in the Fixer checkout.

Patch 23 (Phase 4C, Y5) adds MSVC `/utf-8` (`PUBLIC`) to `ps2xIOP/CMakeLists.txt` so standalone `ps2xIOP` builds (and
the Unicode memory-card filename test in `ps2_iop_sio2_mc_tests`) compile reliably on non-UTF-8 Windows locales and in
the `windows-iop` CI job.

Patch 24 (2026-12-08 review fixes) corrects Phases 4A and 4B. An IOP-to-EE RPC call posted from the IOP thread that
times out is withdrawn and never runs later, and a server that leaves through an exception fails only its own call
while the calls behind it are requeued. `EeScheduler::resetForExec` re-arms the threaded IOP's wake-up event.
`LoadExecPS2` refuses an ELF that has no recompiled code (boot ELF CRC32, `trustExecElfCrc32` /
`PS2_EXEC_TRUSTED_CRC32`, or an overlay image matching the staged load) before touching EE RAM, and `ExecPS2` refuses
an entry without a function. Both forget the old program's SIF command handlers, packet slots and EE RPC registry.
`CDVDFSV` reports read failures through `sceCdGetError` instead of returning zero-filled sectors. Korean serials map
to ROMVER zone `H`. Two source files gain provenance comments. The patch adds tests for each change and the
`IopThreadScopeForTests` test hook.

Patch 25 (2026-12-08 clang-cl release route) adds `cmake/PS2XClangRelease.cmake`: the `-msse4.1` flag clang-cl needs
for the SSE4.1 baseline, `PS2X_PGO=OFF|GENERATE|USE` with `PS2X_PGO_PROFILE` (instrumented build with the LLVM profile
runtime, or an optimised build that keeps the two profile diagnostics on), and `PS2X_LTO=OFF|runtime|all` (ThinLTO with
an lld-link cache). PGO and LTO need clang-cl and are refused for MSVC. `ReleaseMode.cmake` no longer turns on
`/fp:fast` unless `PS2X_ENABLE_FAST_MATH` is set, passes `/Qspectre-` only to MSVC, and leaves link-time optimisation
of clang-cl builds to `PS2X_LTO`. The runtime gains `ps2x::pgoFlush()` (`ps2_pgo.h`), called before every
`std::_Exit` of `ps2EntryRunner` and the pad test exit so a training run writes its profile, and
`PS2_EXIT_AFTER_SECONDS` / `PS2_EXIT_AFTER_FIELDS` (`ps2_exit_after.h`), which stop `PS2Runtime::run()` through the
normal shutdown. Two `ps2x_tests` cases cover the limits and the flush. The Fixer checkout carries the build route
(`build_all.ps1 -Toolchain clang -Pgo -Lto`), `tools/pgo/pgo_train.py`, `tools/fetch_llvm.py` and `docs/PGO.md`.

Patch 26 (2026-12-08 remaining fixes) fills `sceCdlFILE` from the disc's directory record in all three disc searches
(EE `sceCdSearchFile`, the IOP `cdvdman` import and `CDVDFSV`, which also writes the EE copy at request offset
`0x124`): `packCdlFile` (`ps2_disc_image.h`) copies the identifier as stored, `;1` included, and the recording date as
ps2sdk's `CD_cachefile` lays it out. `IopHost` gains `beginEeRpcCall` / `pollEeRpcCall` / `forgetEeRpcCall`, and an
IOP thread's `sceSifCallRpc` to an EE server no longer blocks the IOP on a host that implements them
(`PS2IopHostAdapter` with the threaded IOP): the caller sleeps in wait mode, the IOP scheduler polls the calls in flight
and wakes the caller, and an IOP reset hands the tokens back. `EeScheduler::execGeneration()` (atomic) tags posted
IOP-to-EE calls so a call posted before an exec fails at the drain instead of running in the new program. A comment in
`execPs2Entry` states what `ExecPS2` cannot detect. The patch adds an IOP test for the non-blocking call, extends the
posted-RPC, disc-search and `PS2_EXEC_TRUSTED_CRC32` tests, and changes no header that generated code includes.

Patch 27 (2026-12-08 port harvest) takes four small generic pieces from the Onimusha 3 port. `dod_gamepad` gains
`dodGamepadDescribe` (attached controllers: name, layout family, the port each drives), `dodGamepadSwap` and
`dodGamepadRumbleEnabled`; its SDL device-index calls hold `SDL_LockJoysticks`, and the four new SDL functions are
optional. `ps2_ipu.c` gains `PS2_IPU_SEGMENT_HASH` (alias `DOD_IPU_SEGMENT_HASH`): an FNV-1a line for the output of each
segment between IPU resets, off by default. `cmake/ps2x_required_hooks.py` with the CMake cache variable
`PS2X_REQUIRED_HOOKS` checks a port's manifest of hand-reviewed files (SHA-256) before every runner build; empty, the
default, checks nothing. The crash handler in `ps2_host_os.cpp` calls the `std::terminate` handler that was installed
before it, after writing the minidump. The Fixer checkout carries the tests (`test_ipu_segment_hash`,
`test_required_hooks`, CTest `host-terminate-chain`). No header that generated code includes changed.

Patch 28 (2026-12-08 in-game menu) adds `ps2_host_menu.h/.cpp`, a game-neutral in-game menu that stays off until a
runner calls `ps2_host_menu::enable`. Holding Escape or 1P's START opens it; the PCSX2 GS draws it through the menu
table, which the runtime's copy of `pcsx2gs_api.h` extends to version 7 (the DLL's half is in `third_party/src/pcsx2gs`,
outside this series). `ps2_pad.cpp` hands Escape and START to the menu while it owns them and gains the `PADSTART`
script button; `dodpcsx2::setScale` changes the internal resolution at the next vsync; `ps2_runtime.cpp` runs the
menu's tick before the report service's. The Fixer checkout carries the tests (`test_host_menu`, the `menu-*` and
`padstart-*` input-reader cases, the generic runner's `host_menu` case). No header that generated code includes changed.
