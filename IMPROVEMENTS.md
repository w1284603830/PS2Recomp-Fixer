# Improvements over upstream PS2Recomp (ran-j/PS2Recomp `eb8688b`)

[繁體中文](IMPROVEMENTS.zh-TW.md)

Full diff: `patches/PS2Recomp_vs_upstream_eb8688b.diff` (97 files, +17,351 / −494 lines; `git apply -p1` on upstream
`eb8688b` reproduces this tree apart from line endings). The cause and verification of every item are in
`docs/DoD_RUNTIME_PATCHES.md` (Chinese); the numbers in parentheses are its row numbers. Most changes in the code carry
a `[DoD]` comment. **That is only a history marker, not "specific to that game"**: the genuinely game-specific parts
are listed in the last section.

## 1. Recompiler (ps2xRecomp): correctness of the generated C++

- MMI / FPU / VU0 macro semantics checked against PCSX2: PMFHL.LW, PEXT/PPAC families, FPU compares and MIN/MAX,
  VU0 FMAC updates the MAC flags, VCLIP sign bits, CFC2/CTC2 R-register masks, VRNEXT/VRINIT/VRXOR as PCSX2's LFSR
  (39, 41, 70, 143)
- BLEZ/BGTZ/BLTZ/BGEZ (incl. likely/AL forms) compare all 64 bits (56)
- Functions reached only through pointers get entry points: `tools/find_missing_function_starts.py`,
  `scan_code_pointers.py`; switch jump-table targets: `scan_jump_tables.py` (42, 83)
- Fragment functions dispatch through their parent's entry: `prefer_parent_entries.py` (123)

## 2. EE kernel, threads, interrupts

- Thread priority 0 allowed, ChangeThreadPriority returns the old priority, Suspend/WakeupThread return the thread
  id (13, 15, 64)
- VSync/alarms advance in real time instead of stalling at ~2 Hz when kernel calls count no cycles (17); NTSC
  59.94 Hz VBlank (76); host time no longer "repaid" faster than real time after slow phases (88, 99)
- DI/EI critical sections are not interrupted or preempted (66); masked interrupts stay pending until re-enabled
  (52); INTC_STAT write-1-to-clear (45)
- A checkpoint yield at a recursive entry is no longer mistaken for a return (44)
- Interrupt/alarm handler stacks no longer carved from the top of RAM (over game stacks) and are reclaimed (14, 137)
- VU0 registers per guest thread, but the random register R shared by all threads as on the single real VU0; vf0
  initialised to (0,0,0,1) (58, 143)
- SetupHeap limit; SIF command packets no longer allocated from the game's heap (72, 74)
- Hang dumps include the guest thread table (139)

## 3. DMA, memory, timers

- IPU DMA ch3/ch4, SPR DMA chain mode, DMA address bit 31 (25, 26, 51)
- D_ENABLEW → D_ENABLER, CHCR reads keep STR, D_STAT clear semantics (53, 65, 52)
- Third-level nested DMA chain CALL (114); chains over 4096 tags not truncated (43)
- DMAC completion interrupts dispatched after writes of any width (71)
- EE timer T3 counts H-BLANKs; lazily evaluated timers (46, 118)
- GS CSR.FIFO read value (69)

## 4. VIF / GIF / GS

- VIF1 UNPACK semantics as PCSX2 (WL=0, fill mode, V2/V3/V4-5, STMOD, masks), with pre-selected fast paths (43, 121)
- VIF1 chains read data as they execute, so data written by a SIGNAL handler is seen (28)
- GIF FLG=3, IMAGE continuation across transfers, PATH3 continuation state cleared on reset (34, 108)
- GS registers 0x59–0x5F are not privileged registers (33); GS SIGNAL/FINISH raise EE interrupts (27)
- Root cause of libvifpk replacements rewriting the open DMA tag's QWC (113)
- sceGsResetPath / sceVpu0Reset really reset (102); GsSetCrt writes SMODE1 (38)

## 5. PCSX2 hardware GS (pcsx2gs.dll) and VU1 (kzvu)

- `third_party/src/pcsx2gs`: PCSX2 `2954ebe`'s GS (DX11/DX12) as a DLL with the C API `pcsx2gs_api.h`; the runtime
  side `gs/dod_pcsx2_gs.cpp` feeds it on a separate GS thread and presents in a child window (36, 37, 67)
- GS fixes: PACKED continuation overrun, Target::Update crash, field offsets (60, 90, 100); HD texture replacement
  with an upload budget, retention, multi-threaded loading and scene prefetch (129, 140); FXAA/SSAA (130); crash at
  window close (131)
- Fullscreen/borderless: only the D3D child window presents (the parent no longer swaps black OpenGL frames);
  exclusive-fullscreen focus checks use the top-level window (145)
- Upscaling: no more 1-pixel lines around effect sprites (fractional coordinates, bilinear, texture atlases; the
  same family as PCSX2 #5851 / #6396). For scene particles the sprite's texture rectangle is pulled in by half a texel
  of the coarsest mip level it actually reads, with or without mipmaps (`DoDNativeParticleEdges`;
  `DOD_PARTICLE_EDGES=0` turns it off) (146)
- GPU choice: `gs_options` `adapter=<name>`; otherwise the Windows graphics preference for the executable, otherwise
  the high-performance hardware adapter (D3D11 used to take adapter 0, the integrated GPU on many laptops); the GPU in
  use is written to `logs\gpu.txt` (147)
- Menu API v3 for the host (`pcsx2gs_api.h`): a panel docked at the left (`begin_panel`), tooltips, the system's
  CJK font merged into the ImGui font (150)
- `third_party/src/kzvu`: PCSX2 microVU (646df006a4) as a static library replacing upstream's VU1Interpreter (50);
  the fallback interpreter no longer cuts programs off at 65536 cycles (138)

## 6. IPU / MPEG movies

- Full IPU (AC5-Recomp's `ps2_ipu.c`, Apache-2.0, via urban-reign-recomp): IDEC/BDEC/VDEC/CSC; snapshot replay no
  longer drops data (24, 40, 54, 55)
- sceIpuInit HLE no longer hard-codes another game's addresses (29); libdma Recv family (31)
- FFmpeg-backed HLE MPEG path (`PS2X_ENABLE_FFMPEG`)
- HD movie replacement (`dod_hd_cg.h`) decodes up to 8 frames ahead on a background thread: the game thread no longer
  decodes 1080p HEVC while it holds the MPEG lock, so playback and sound no longer hitch (149)
- HD movie replacement no longer hangs a movie: its CH4 queue reads far ahead of the IPU and, about 26 pictures into
  every movie, gets ring areas the CD stream has not refilled (the previous movie's leftovers, then the movie's start
  again); a leftover sequence end used to end the movie early and the game waited forever. A sequence end no longer
  ends a movie on that route (the game's own sceMpegReset does), and if the HD pictures run out the last one stays.
  The pacing itself (CH4 at the IPU's speed) is still open (151)

## 7. IOP (ps2xIOP, runs the original IRX modules)

- loadcore `start(argc, argv)`, SIFMAN initialised at boot, sceSifBindRpc / GetOtherData, EE→IOP RPC through real
  server threads (3, 4, 5, 20, 47)
- sysclib look_ctype_table, wmemcopy/wmemset sizes (19, 61); stdio printf formatting (7)
- No DMA completion or thread switch inside CpuSuspendIntr critical sections (68); LWL/LWR in delay slots, heap
  reuse, WaitSema/DelayThread outside threads (75)
- IOP on its own host thread (78, 84)
- **SIO2 + DualShock 2** with rumble (32, 127)
- **SPU2**: voices, ADPCM, Gaussian interpolation, envelopes and volume slides as PCSX2, AutoDMA rate, reverb
  (85, 89, 106, 111, 112, 115)

## 8. CD / DVD

- EE `sceCdSearchFile` indexes the image's ISO9660 directory with real LBNs; sceCdCallback / sceCdRead notify (8, 9)
- Dual-layer DVD9 layer 1 (95); disc swapping via sceCdTrayReq (80, 81)

## 9. Host

- Gamepads: SDL2 loaded dynamically, Sony pads, rumble (`dod_gamepad.cpp`) (127)
- Frame pacing: one deadline pacer, VSync off, game clocks untouched (128, `dod_host_pacer`)
- UTF-8 process code page manifest: runs from folders with any characters (144)
- Master volume (`dod_audio_settings.h`), key binding parser (`dod_input_settings.h`)
- Hybrid-GPU laptops: the example runner exports `NvOptimusEnablement` / `AmdPowerXpressRequestHighPerformance`
  (copy them into your own runner's `main.cpp`) (147)

## 10. Performance

IOP advancing, chain buffer pool, cached getenv (77); timers (118); GS command chunks not zero-filled (120); VIF1
UNPACK fast paths (121); scheduler fast hops (122).

## 11. Diagnostics (environment variables; inactive unless set)

`DOD_PERF`, `DOD_FPS`, `DOD_FRAME_CAPTURE_DIR`, `DOD_GS_CAPTURE`, `DOD_LAYER_LOG`, `DOD_VIF_EVENTS`,
`DOD_ADMA_WATCH`, `DOD_SPU2_WAV` / `DOD_SPU2_STATS`, `DOD_RAM_DUMP`, `DOD_HANG_DUMP_AT`, `DOD_RNG_TRACE`,
`DOD_PAD_SCRIPT`, `DOD_TEST_AUTOSTART`, `DOD_TEST_EXIT_AFTER`, `PS2X_PRESENT_STATS` and more.
`DOD_LINE_CAPTURE_DIR` (F8 or `DOD_LINE_CAPTURE_AT=<seconds,…>`): the GS output plus PCSX2 dumps of every draw of the
next frames and per-draw logs (`dod_draws.tsv`, `dod_sprites.tsv`, a summary that classes draws as 3d / particle /
world-sprite / hud / post / fill / cg; `DOD_LINE_CAPTURE_MODE=light|ab`) (148). `DOD_PRESENT_SHOT=<dir>:<first>:<every>:<count>`:
the final presented image, menus included (150). `DOD_MPEG_ES_DUMP=<dir>`: the video stream each movie's HD route
receives, to compare with the movie file; `DOD_CG_TEST_SEQEND_AT=<picture>`: inject a sequence end there (151).
Scripts in `tools/`:
disassemblers, instruction/HLE/IOP-import census, GIF parsing, thread profiling, WAV analysis, GitHub issue fetching.

## 12. Specific to the original game: change or remove when porting another one

| Where | What | For another game |
|---|---|---|
| `examples/dod_runner/main.cpp` (not built) | The original game's entry: ini file, hooks by address, disc swap, widescreen switch, RNG trace, HD texture scene prefetch (scene number at 0x7E1344) | Use as a template for your own `ps2xRuntime/src/runner/main.cpp` |
| `ps2xRuntime/src/lib/Kernel/Stubs/GS.cpp` `sceGsSyncV` | The libgraph record address is no longer fixed: `game.ini` `gparam`, `PS2_GS_GPARAM` or `setGsGParamAddress()` (the original game used `0x003FD4A0`) | Pass the address your game's `sceGsGetGParam` returns when its libgraph runs natively; with none, the HLE's own record is used |
| pcsx2gs `compat/Bridge.cpp` `ApplyGameFixes` | PCSX2's per-game fixes (`GameIndex.yaml`) used to be fixed to the original game's entry; now none are applied | Pass your game's entry in `gs_options` (`blending=...;half_pixel_offset=...;native_scaling=...;bilinear_upscale=...`) |
| `ps2xRuntime/src/lib/Kernel/EeScheduler.cpp`, `ps2_runtime.cpp` diagnostics | `DOD_PAD_TRACE` guest addresses, `DOD_RAM_DUMP` range and `DOD_VU0_TRACE` range were the original game's | They are now parameters: `PS2_PAD_TRACE_ADDRS`, `PS2_RAM_DUMP_RANGE`, `PS2_VU0_TRACE_RANGE` (docs/GAME_PORTING.md); every `DOD_*` switch also reads as `PS2_*` |
| `ps2xRuntime/src/lib/Kernel/Stubs/dod_hd_cg.h` (used by MPEG.cpp) | 1080p movie replacement from `movies_hd\movies.tsv` next to the executable | Falls back before playback when the folder is absent; `DOD_CG_HD_DIR=0` disables it |
| `ps2xRuntime/src/lib/gs/dod_cg_cadence.h` | Movie frame cadence, fed by hooks in the original game's generated code | A new game has no such hooks; `DOD_CG_CADENCE=keep` disables it |
| `ps2xRuntime/src/lib/gs/dod_widescreen.h`, pcsx2gs `GS/DoDWidescreen.h` and the widescreen block in `GSState.cpp` | The original game's 16:9 (projection constants live in its generated code) | Only on when the runner passes `widescreen=1`; leave it off |
| pcsx2gs `GS/DoDHdStatic.h`, `DoDHdCg.h` | GS side of that game's HD static pages and movies | Depend on that game's textures/movies |
| `ps2xRuntime/CMakeLists.txt` | `dod_branding.rc.in` (icon resource, skipped when absent), `dod_utf8.manifest` (generic, keep) | Put your icon resource at `src/runner/dod_branding.rc.in` |
| `ps2xRuntime/src/lib/ps2_cheats.[h,cpp]` (called from `ps2_runtime.cpp` and `ps2_pad.cpp`; mouse input in `gs/dod_pcsx2_gs.cpp`) | F2 in-game cheat menu, generic and **optional (CMake `PS2X_ENABLE_CHEAT_MENU`, default OFF: `ps2_cheats_disabled.cpp` is built instead)**: the entries are RAM writes read from the game's own `cheats.ini` (`docs/CHEATS.md`); the repository ships no cheats of any game. Everything starts off | Left panel, mouse / keyboard / controller, follows the image size. Cheats that change game code are not supported by the file (the recompiled functions do not read instructions from RAM); add such switches to your own generated code with the optional F3 trainer (`ps2_trainer.h`, `PS2X_ENABLE_TRAINER`, default OFF, `docs/TRAINER.md`) |

Many `[DoD]` fixes were found with that game but follow PCSX2 or hardware behaviour (SPU2, IOP critical sections,
VIF1…) and apply to other games as well. If a new game behaves differently, check the matching row of
`docs/DoD_RUNTIME_PATCHES.md` for its explanation and environment switch.

## 13. 2026-11-12 maintenance: shared fixes from later ports, optional cheat tools, new-port scaffolding

Collected by comparing the three local port trees that build on this base with public `main` (`5e907ef`) by content,
each against the published commit it started from, and keeping only shared mechanisms. Game data, generated code,
port-specific hooks and diagnostics stay in those ports. Patch delta: `patches/PS2Recomp_maint_20261112.diff`.

| Where | What | Why / reference |
|---|---|---|
| `ps2xRecomp` `types.h`, `config_manager.cpp`, `ps2_recompiler.cpp` | `native = ["name@0xADDR", ...]` in `[general]`: address-qualified functions stay recompiled guest code even when their name matches an SDK function the runtime replaces (automatic name binding, explicit `stubs`, `skip`, J/JAL relocation lowering). Name-only selectors are rejected; a selector without a discovered function fails `initialize()` | A game's own one-argument `SetEventFlag`/`ClearEventFlag` (bit arrays in game RAM) were bound by name to the kernel's event-flag HLE, so the game silently lost its own event state. Test: `native addresses override automatic and explicit SDK stubs` |
| `ps2xRecomp` `control_flow_emitter.cpp` | Resuming at a delay-slot address runs that branch's control flow only when the context was really stopped in *that* branch's slot (`in_delay_slot && branch_pc == branch`); a branch target that happens to be another branch's delay slot no longer jumps to the other branch's target | Follows upstream issue #260's resume rule without its false positive |
| `ps2xRecomp` `ps2_recompiler.cpp`, `function_table_emitter.cpp` | Imported `entry_*` blocks nested in a real function are dispatched through their complete owner (innermost owner, deterministic), so a scheduler resume cannot fall out of a truncated block | Only synthetic `entry_*` names yield; named functions and HLE bindings keep their registrations |
| `ps2xIOP` `iop_kernel.[h,cpp]`, `iop_emulator.cpp` | `thmsgbx` message boxes: CreateMbx, DeleteMbx, SendMbx/iSendMbx, ReceiveMbx/PollMbx, ReferMbxStatus/iReferMbxStatus with FIFO / priority-ordered queues and waiters, intrusive circular packet links, KE_* errors, delete/release wakeups, suspend states; `QueryIntrContext` reports interrupt/callback context (DMA, guest callbacks, timer callbacks); an outside-thread `ReceiveMbx` pumps real IOP producers instead of returning a fake empty result | ps2sdk `iop/system/threadman` `thmsgbx.h`/`thmsgbx.c`, `kerr.h` (reviewed at `f1ca58a468ea`). New suite `ps2_iop_mailbox_tests` (6 cases) |
| `ps2xRuntime` `Kernel/Stubs/MemoryCard.cpp` | Memory card file descriptors are allocated like MCMAN: the lowest free slot from 0, reused after close, independent read positions | A game that expects descriptor 0 for its first file. `ps2_runtime_io_tests` extended |
| `ps2xRuntime` `Kernel/Stubs/Pad.cpp` | Rumble through libpad HLE: `scePadSetActAlign` validates and stores the actuator map, `scePadSetActDirect` drives the small (on/off) and large (0-255) motor, `scePadInfoAct` returns DualShock 2 actuator descriptors; motors stop on open/close/reset | Games that use libpad's EE HLE path had no vibration |
| `ps2xRuntime` `vu/dod_kzvu.cpp` | `PS2_VU1_CLAMP` / `PS2_VU0_CLAMP` (0..3, default 1) select microVU clamp modes independently; an invalid value is reported and the default kept | PCSX2's GameIndex gives some games stronger clamping; VU0 must not inherit VU1's per-game value |
| `ps2xRuntime` `Kernel/Stubs/GS.cpp` (sceGifPk close), `gs/ps2_gif_arbiter.cpp`, `vu/ps2_vu1_core.cpp` (XGKICK length) | GIFtag FLG=3 (IMAGE2) is IMAGE everywhere a tag is parsed: NLOOP counts qwords, not NREG groups. The GS front end and VIF1 interpreter already did this | Upstream PS2Recomp `e5636981a1` (#384), PCSX2 `Gif_Unit.h` `GIF_FLG_IMAGE2`; upstream test `GIF FLG=3 (IMAGE2) packet writes host-to-local data like IMAGE` ported |
| `ps2xRuntime` `ps2_cheats_disabled.cpp`, `ps2_trainer.[h,cpp]`, `ps2_trainer_disabled.cpp`, `CMakeLists.txt`, `build_all.ps1` | **Optional cheat tools, both OFF by default:** `PS2X_ENABLE_CHEAT_MENU` (F2, `cheats.ini`) and `PS2X_ENABLE_TRAINER` (F3, a panel for switches/choices a port registers for its own code hooks; disabled queries are compile-time constants). `build_all.ps1 -CheatMenu / -Trainer` | `docs/CHEATS.md`, `docs/TRAINER.md`; tests `test_ps2_trainer.py`, `input_readers` `trainer-capture` |
| `tools/new_port.py` | Lays out a port folder outside the repository from a disc image or boot ELF: boot ELF from SYSTEM.CNF (checked), `recomp.toml` (ps2_analyzer when built, else a minimal template with `native`), `game.ini`, `port.json`, `PORT_STEPS.md` with the exact commands | `tests/test_new_port.py` on synthetic ISO9660 images |
| `docs/ECOSYSTEM_SURVEY.md` | Survey of 30 related projects: code lineage by content, the IOP routes (HLE services / interpreted IRX / recompiled IRX), VU, GS, and what this base takes from them | |

## 14. 2026-11-12: run-time code overlays (opt-in)

The first follow-up of the ecosystem survey. Other projects handle code a game loads at run time with game-specific
generators; a downstream port of this base dispatched it by the header at the load address, with the addresses and
header layout fixed in the runtime. This generalises that mechanism: every value comes from the port's own
configuration, nothing is registered by default. Usage: [docs/GAME_PORTING.md](docs/GAME_PORTING.md) section 6.
Patch delta: `patches/PS2Recomp_overlays_20261112.diff`.

| Where | What | Why / reference |
|---|---|---|
| `ps2xRuntime` `ps2_overlays.[h,cpp]` | Registry of images: load address, size, a 1..256-byte signature at an offset from the load address, the image's {guest address, function} table and a name. Lookups pick the image whose signature is in EE RAM now (higher load addresses first, so a small image inside a larger one owns its range). Registration copies and validates everything (bounds, alignment, ordering, unique names) and rejects images at one load address whose signatures some RAM contents could match together. A passive catalog lets generated sources add themselves; `installCatalog()` activates them. Lookups are lock-free and safe from several guest threads (the per-area resident cache is re-verified on every lookup) | Several images commonly share one load address; a signature that only some images carry (for example a common magic) would dispatch into the wrong image, so ambiguity is a registration error, not a run-time guess |
| `ps2xRuntime` `ps2_runtime.cpp`, `runtime/ps2_memory.h` | `lookupFunction` / `hasFunction` consult the registry behind an inline range check (one subtract and compare; always false when nothing is registered). A resident image owns its range: no fall-through to main-ELF code it overwrote. `loadELF` clears the registry first. Missing-function reports list the resident images. `PS2Memory::getRDRAM() const` | The registry is per game like the other profiles that `loadELF` resets |
| `ps2xRecomp` `types.h`, `config_manager.cpp` | `[overlay]` section: `name`, `load_address`, `signature_offset`, `signature_size` (required: name, load address, signature size), optional `image_size`, `input_format`, and for raw input `code_offset`, `code_size`, `bss_size`, `entry`. Strict validation; unknown keys are errors | |
| `ps2xRecomp` `elf_parser.[h,cpp]` | Raw images: a file without the ELF magic is presented as an in-memory ELF (data / `.text` / data / `.bss` at the load address), so the existing function discovery, Ghidra maps and `entry_points` work unchanged | |
| `ps2xRecomp` `ps2_recompiler.cpp`, `code_generator.[h,cpp]`, `function_emitter.cpp`, `function_table_emitter.[h,cpp]` | Overlay output: namespace `ps2x_overlay_<name>`, files `<name>_*` with relative includes, no ELF bootstrap and no dense table; `<name>_overlay.cpp/.h` hold the entry table (same entries, resume targets and stubs as the main table), the signature read from the image, `ps2x_register_overlay_<name>()` and the catalog entry. The signature must be initialized image data and every function must lie inside the image | Several images with identical guest addresses and function names link into one executable |
| `ps2xTest/src/ps2_overlay_tests.cpp`, `tests/overlay_registry_tests.cpp`, `tests/test_overlay_registry.py` | 16 `ps2x_tests` cases (registry, `PS2Runtime` dispatch and `loadELF` clearing, `[overlay]` parsing, raw and ELF input, single-file and per-function output, rejected inputs) and a standalone registry test run by CTest (MSVC) and by g++ with ASan/UBSan, including concurrent lookups that keep moving the resident cache | Synthetic images and addresses only |

## 15. 2026-11-27: cross-device compatibility and runtime overhead (shared host services)

Taken from one port's 2026-11-21 audit and fixes (full text: [docs/CROSS_DEVICE_OPTIMIZATION.md](docs/CROSS_DEVICE_OPTIMIZATION.md)).
The port's cumulative diff also carried that port's own changes (relocatable-module support, an EE interpreter, an in-game
menu, texture-edge rules, diagnostics); those were left out, and each remaining hunk was classified before it was kept.
Measured on one PC only (12-thread Alder Lake CPU, discrete GPU, Windows 10); pre-AVX behaviour was checked under Intel
SDE, not on a real old CPU. Patch delta: `patches/PS2Recomp_fixer_compat_perf_20261127.diff`.

| Where | What | Why / reference |
|---|---|---|
| `kzvu` `CMakeLists.txt`, `shim/unity/KzvuMicroVU.cpp`, `src/kzvu.cpp` | No `/arch:AVX2` for kzvu; the two explicit 256-bit paths (`kzvuVu1CodeChanged`, `CopyVf31`) use 128-bit SSE4.1 | A pre-AVX CPU (Nehalem/Westmere) stopped with an illegal instruction in a static initializer, and again at the first VU1 program. The microVU JIT still selects SSE4/AVX/AVX2 at run time; PCSX2's own baseline is SSE4.1 |
| `ps2xRuntime` `ps2_host_cpu.[h,cpp]` | `cpuMeetsBaseline()`: logs one `[cpu]` line (brand, cores, SSE4.1/4.2, AVX with OS support, AVX2, FMA, BMI2) and reports a missing SSE4.1 instead of crashing. `examples/generic_runner` calls it | OSXSAVE/XCR0 are read, not only the CPUID bit |
| `ps2xRuntime` `gs/dod_pcsx2_gs.[h,cpp]` | `attach()` opens the GS on its worker before the game thread starts and, if device or swap-chain creation definitely fails, falls back to the built-in CPU raster and host presentation. `PS2_GS_TEST_OPEN_FAIL=1` simulates the failure. `flips()`, `scale()`, `setOsdLine()` | A failed open used to leave the window drawing nothing for the whole session |
| `pcsx2gs` `GSDevice11.cpp`, `GSTextureCache.cpp` | `EndPresent` logs a failed `Present` once with the device-removed reason. `PrepareDownloadTexture` checks the created texture (upstream checks the address of the owning pointer, which is never null) and keeps the old one on failure | A failed staging allocation returned success and the caller dereferenced null |
| `ps2xRuntime` `Kernel/Stubs/MPEG.cpp` | The FFmpeg parser reads from a reused, zero-padded copy (`AV_INPUT_BUFFER_PADDING_SIZE`); MPEG-1/2 slice threads (`min(4, cores/2)` on 4+ cores, `PS2_MPEG_THREADS=1` restores one thread); a `mpeg_decode` counter | FFmpeg requires readable padding after the input. Slice threading is bit-identical; not run here on an MPEG-HLE game |
| `ps2xRuntime` `ipu/ps2_ipu.c` | A starved IDEC resumes at its last macroblock boundary instead of decoding the frame again from the first one; the IDCT skips all-zero coefficient rows (same arithmetic, same order). `PS2_IPU_IDEC_RESTART=1` / `PS2_IPU_IDCT_REF=1` restore the old paths | Output hashes (FNV-1a every 16 MiB under `DOD_PERF`) matched the old paths at every milestone up to 352 MiB; IPU time on the measured CG fell by about half |
| `ps2xRuntime` `ps2_host_os.[h,cpp]` | `configureHostProcess()` (no EcoQoS power throttling), `setCurrentThreadRole()` (EE and GS threads one step above normal on 4+ logical CPUs, `PS2_THREAD_PRIORITY=0` keeps normal; GS thread named), `installCrashHandler()` (`logs\crash-<time>.dmp` plus a `[crash]` line, newest 4 kept), `gpuReport()` / `autoScaleCap()` (integrated GPU 2x, discrete 4x; `PS2_GPU_TIER` for tests) | With 12 busy background processes the raised priority kept 30 game frames/s where normal priority fell to 13-18 |
| `ps2xRuntime` `ps2_host_report.[h,cpp]` | Performance overlay line (`30 fps (60 fields/s) | EE 48% | GS 10% | D3D11 3x`) and a diagnostics zip (summary, run log, GPU log, settings file, newest crash dumps; never saves). Off until a port calls `setOverlay()` / `exportDiagnostics()`; `PS2_PERF_OVERLAY=1` for tests | One screenshot tells a CPU limit from a GPU limit from a slow game |
| `ps2xRuntime` `ps2_runtime.cpp`, `EeScheduler.cpp`, `ps2_memory.cpp`, `dod_vif1_unpack.h`, `gs/ps2_gif_arbiter.cpp`, `ps2_runtime_macros.h`, `CMakeLists.txt` | Hot-path overhead with identical behaviour: one table probe on a direct dispatch hit; per-call guarded statics became plain statics; the out-of-range throw moved out of line; the wrapped RAM access moved out of line; VIF1 UNPACK V4-32 (no mask, no STMOD) as 16-byte copies; PACKED GIF tags without an A+D register skipped as a whole. `ps2_runtime` links with LTCG (`PS2X_RUNTIME_LTCG`, default ON); the runner gets `/GS-` and a 16 MB stack | Checked with the VIF1 differential harness (3,000,000 trials) and a frame-size scan; forcing inlining was tried and rejected (it doubled the hottest function's frame and overflowed the default stack) |
| `tools/perf/` | `thread_cpu_sample.py`, `thread_profile.py` (RIP sampling with a linker map), `cpu_cap.py` (weak-host CPU cap), `isa_scan.py`, `frame_sizes.py` | Game-neutral measurement helpers; usage in the guide |

Not included: a real pre-AVX or integrated-GPU run, MPEG-HLE playback, and any other game's behaviour. The guide lists the
switches and a checklist for a new port.
## 16. 2026-11-27: VCALLMSR and the VU memory window (hardware semantics)

Two EE-side defects found while porting one game and checked against the EE manuals and PCSX2. Both are hardware
behaviour, independent of any game. Patch delta: `patches/PS2Recomp_vu_window_vcallmsr_20261127.diff`.

| Where | What | Why / reference |
|---|---|---|
| `ps2xRecomp` `vu_translation_helpers.cpp` | `VCALLMSR` starts the VU0 microprogram at CMSAR0 (`(ctx->vu0_cmsar0 & 0x1FF) << 3`). The generated code used to read `ctx->vi[27]` | VCALLMSR's only encoding names VI27, which is CMSAR0 in the CTC2/CFC2 numbering (EE Core Instruction Set Manual; PCSX2 reads `VU0.VI[REG_CMSAR0]`). `ctx->vi[]` holds VI0..VI15, so the old code read past the array and started VU0 at an unrelated address. Test `VCALLMSR starts VU0 at CMSAR0` |
| `ps2xRuntime` `runtime/ps2_address.h` | The special-address window covers all four VU memories, VU0 micro `0x11000000` through VU1 data `0x1100FFFF`. It used to start at VU0 data and stop at the end of VU1 micro | Generated stores to VU1 data memory (and VU0 micro memory) took the RAM fast path, were masked into RDRAM and never reached VU1. Test `generated stores treat the whole VU window as special and reach VU1 data` (bounds, KSEG1 alias, a 128-bit store landing in VU1 data and not in RDRAM) |

Not included from the same port: its VIF1 flight recorder and other diagnostics.

## 17. 2026-11-27: IOP module-entry WaitEventFlag and one sysmem/loadcore arena

Two IOP fixes from later ports (the first had been carried from one port to another). Patch delta:
`patches/PS2Recomp_iop_arena_waiteventflag_20261127.diff`. Both are covered by synthetic IRX images in the IOP suites;
neither has been run against a game on this base.

| Where | What | Why / reference |
|---|---|---|
| `ps2xIOP` `iop_kernel.[h,cpp]`, `iop_emulator.cpp` | `WaitEventFlag` called from a module's entry routine (a synchronous call with no IOP thread to suspend) waits for worker threads and transfer interrupts instead of returning `-418` at once: `SetEventFlag` and `DeleteEventFlag` wake the caller, the bits are captured at notification time, the wait times out after one IOP second with a log line, and instructions other threads ran meanwhile are credited back to the entry's instruction budget | A start routine that waits for its worker thread was abandoned (or saw `EVF_NOT_READY`). Tests: signal-then-clear in one slice, delete while waiting, a busy worker (~3.7 M instructions) |
| `ps2xIOP` `iop_memory.[h,cpp]`, `iop_sysmem.cpp`, `iop_module_loader.[h,cpp]`, `iop_emulator.cpp` | One IOP arena for loaded IRX images and `AllocSysMemory`: `0x00010000..0x001F0000` (1,920 KB; the heap used to start at `0x00120000`, leaving the module area unused and capping allocations at 832 KB). Relocatable modules take their span from the arena and `stopModule` frees it; fixed-address modules reserve theirs. `AllocSysMemory` mode 1 (ALLOC_LAST) allocates from the top, KSEG0 addresses are normalised for alloc/free/query, `QueryTotalFreeMemSize` is the total (not the largest block), and size arithmetic cannot wrap | On the real IOP loaded modules and sysmem allocations share one pool. **This changes the addresses `AllocSysMemory` returns for every game**; a port that depends on the old layout needs its own check. Tests: ALLOC_FIRST/LAST/ADDR, KSEG0, fragmentation, oversize and invalid mode, a >1.3 MB allocation after a relocatable IRX, and `stopModule` returning the span |

Not included: the same source patch's VBlank-handler guard. This base's `iop_vblank` does not deliver handlers (it only
implements the Wait calls), so there is nothing to guard until that delivery is brought over separately.

## 18. 2026-11-27: VIF1 V3-32 upload path, address check, run result, MPEG ingress bound

Selected from a classification of the DoD and Onimusha 3 port trees against this base (most of their differences are
the base having moved on, or game content; the larger items below were left out on purpose). Patch delta:
`patches/PS2Recomp_vif_hostsvc_20261127.diff`.

| Where | What | Why / reference |
|---|---|---|
| `ps2xRuntime` `dod_vif1_unpack.h` | UNPACK V3-32 with the mask bit, when XYZ is unmasked in every MASK row (skipping mode, STMOD off): 12-byte copy per vector, W from data, ROW or COL per write cycle as selected | Same bytes, addresses and write-cycle stepping as the general loop; VU1 vertex streams use it. `tools/diag/vif1_unpack_diff` now has a `v3` mode that aims at this path (random masks almost never leave XYZ unmasked): 3,000,000 focused trials equal, and a deliberately wrong W source is caught on the 110th |
| `ps2xRuntime` `runtime/ps2_address.h` | `Ps2IsSpecialAddress` answers "below 32 MB" first | Every special region (BIOS, scratchpad, I/O, GS registers, VU window, kseg2/3) lies above RAM, so the result is unchanged. Test `special-address RAM early-out keeps the full classification` compares against the full classification over the 4 GB space and the region edges. Not forced inline (see the note in `ps2_runtime_macros.h`) |
| `ps2xRuntime` `PS2Runtime::executionFailed()`, `generic_runner` | True once a run hit a guest exception or executed a function the image does not contain (even when the missing-function policy continues); the generic runner exits 1 then | A caught guest exception was reported to the shell as a successful exit. Treating an executed missing target as a failure is a policy choice; a port that wants the old behaviour ignores the accessor. Not covered by an automated test |
| `ps2xRuntime` `dod_mpeg_dma_ingress.h`, `dod_to_ipu_dma.h` | `capacity()` and `DOD_MPEG_INGRESS_KB` (64..8192) for the MPEG DMA ingress bound; the CH4 gather uses the same bound as the queue. The default stays 2 MB | One port needed a 384 KB bound so its movie library stops a whole-ring CH4 chain and sends only what the next picture needs; that is a per-game finding, so only the mechanism is taken |

Reviewed and not taken (reasons in the classification): the two-player input and per-player rumble (about 600 lines that
must be re-merged into this base's input model), the in-game menu (depends on a newer GS menu table and on the
two-player work), the bounded IOP lead in the EE-stall watchdog (reverses this base's design; at most an opt-in policy),
the lazy VIF1 chain memo (performance only; its differential test lives in the port), and port-specific diagnostics.

## 19. 2026-11-27: capped IOP lead (opt-in) and the lazy VIF1 chain memo

The two items of section 18's "not taken" list that were taken afterwards. Patch delta:
`patches/PS2Recomp_iop_lead_vif_memo_20261127.diff`.

| Where | What | Why / reference |
|---|---|---|
| `ps2xRuntime` `ps2_iop_lead.h`, `ps2_runtime.cpp` (EE stall watchdog) | `DOD_EE_STALL_WATCHDOG=capped`: while the EE thread is blocked, the IOP may run at most one NTSC field (4,920,115 EE cycles) ahead of the EE instead of following the real-time line without limit. **Off by default**; `0` still disables the watchdog and the default is unchanged | By default a blocked EE (a disc read, shader compilation) does not starve the sound queue, but the IOP then runs far ahead of the EE for the length of the stall, and a game that ties speech or music to what the EE shows can drift (one port saw speech run ahead of the event animation after a long load). Capping trades that drift for a possible audio gap on stalls longer than the sound queue. Which trade-off is right is a per-game finding, so it is a switch. `host_timing_tests` case `iop-lead` covers the bound, the no-wrap arithmetic near `UINT64_MAX` and a custom bound |
| `ps2xRuntime` `ps2_memory.cpp`, `ps2_vif1_interpreter.cpp` | `dodVif1Ensure` returns the chain offset of the first segment not yet copied (or `UINT32_MAX`); `processVIF1Data` remembers it and does not ask again for bytes below it | The interpreter asked for every command; the port measured 1,200,719 queries fall to 164,538 in a gameplay capture. A segment is still copied only when its data is first needed, so the invariant that a GS interrupt between tags is seen is unchanged. New test `VIF1 chain data is read when its tag is reached, not when the chain starts` (a callback rewrites the second DIRECT payload's source RAM after the first packet): it passes before and after this change and fails with `DOD_NOLAZY=1`, so it does guard the lazy copy. The count of queries was not re-measured here |

## 20. Phase 0 build defaults and IOP test coverage (2026-12-07)

- MSVC Release builds of the runtime and runner use the SSE4.1 baseline. `ReleaseMode.cmake` enables static
  `/arch:AVX2` only with `-DPS2X_ENABLE_AVX2=ON` (default OFF). The standalone boundary tests in
  `tests/CMakeLists.txt` also use the baseline.
- `PS2X_RUNTIME_LTCG` controls Release IPO on `ps2_runtime` and the runner's link-only `/LTCG`. On both Ninja and
  Visual Studio, the runner's generated translation units compile without `/GL`.
- `ps2xIOP/CMakeLists.txt` registers `ps2_iop_sif_dma_intr_tests` with CTest and the existing `build_all.ps1`
  discovery. Its ten cases cover DMA results, callback ordering and caller state, and rejection of invalid transfers.

With MSVC 19.44 and Windows SDK 10.0.26100.0, the raw AVX/AVX2 counts were 18/14 in `vfs_boundary`, 7/6 in
`overlay_registry`, 48/41 in `ps2_iop_sif_dma_intr_tests` and 154/117 in `ps2EntryRunner`. All 405 sites were
guarded in the linked code. They include STL algorithms, the SDK's wide-memory functions, and compiler-generated
AVX2 branches in IOP CDVD and raylib's Vorbis decoder. None of the four images contained an FMA hit.

The vendored changes are in [PS2Recomp_phase0_isa_ioptest_20261207.diff](patches/PS2Recomp_phase0_isa_ioptest_20261207.diff).

## 21. Phase 1A memory card durability (2026-12-07)

The libmc HLE keeps the existing `mc0/` and `mc1/` directories. Writable handles edit private sibling files.
`sceMcFlush` publishes a durable copy and preserves the handle's position. Closing a dirty handle flushes and
renames its stage over the save. A cut before either rename leaves the previous save intact. Host paths support
Unicode, and directory listings hide staging files.

Each port takes a sibling OS lock on its first mutation. A second process can read the card and receives
`sceMcResDeniedPermit` for writes until the owner releases it. Changing the card root or ending libmc commits
pending writes and releases the old locks. `PS2_MC_LOCK=0` disables writer exclusion.

Before changing committed data, the runtime snapshots a nonempty card into `mc0.backups/mc_YYYY-MM-DD_HH-MM-SS/`
(likewise for port 1). It compares relative paths and file contents with the latest snapshot, skips duplicates
and retains the ten newest copies. The default interval is 900 seconds. `PS2_MC_BACKUP_INTERVAL_SEC=0` checks
every mutation and `PS2_MC_BACKUP=0` disables backups. The host CTests cover Unicode paths, blocked replacement,
a child process interrupted before rename and lock contention. The runtime tests exercise the libmc call sequence.

The vendored changes are in [PS2Recomp_phase1a_mc_durability_20261207.diff](patches/PS2Recomp_phase1a_mc_durability_20261207.diff).

## 22. Phase 1B WSOLA audio time-stretcher (2026-12-07)

The host SPU2 output now stretches 48 kHz stereo audio during sustained slow emulation. WSOLA preserves pitch
down to one fifth of normal speed. At unity tempo the pipe copies the resampler output bit for bit. The 64-tap
windowed sinc filter corrects up to ±0.5% clock drift while the queue holds at least 40 ms and tempo is at least
0.995. The IOP thread supplies both samples and timing measurements. The device callback renders from the pipe
without taking the producer's mutex.

Set `PS2_AUDIO_STRETCH=0` or `DOD_AUDIO_STRETCH=0` before opening the stream to use the original ring buffer,
100 ms priming and underrun fades. `DOD_AUDIO_LINEAR=1` selects linear interpolation. WAV capture, mute and
the audio trace keep their original signal points. While stretching, the five-second statistics and audio trace
report playback tempo, queue depth, underruns and dropped input frames.

Three offline CTests cover DSP identity and pitch, virtual-time pauses and pacing, and the production sinc-to-WSOLA
path under clock drift, half-speed emulation and recovery. The vendored changes are in
[PS2Recomp_phase1b_wsola_audio_20261207.diff](patches/PS2Recomp_phase1b_wsola_audio_20261207.diff).

## 23. Phase 1C host micro-utilities (2026-12-07)

SDL and raylib map each analog stick from a circular gate to the full PS2 byte range. A full diagonal reaches
both corners of the corresponding axes. Set `PS2_STICK_SQUARE=0` to select linear mapping.

Diagnostics ZIP text and the crash handler's minidump path abbreviate the home directory as `~`.
Windows recognizes UTF-8 profile names, short paths and Git Bash paths. Binary dump entries retain their
original bytes. Dumps larger than the 256 MiB per-entry limit are omitted. Set `PS2_LOG_FULL_PATHS=1` before startup for full paths.

Picture pacing is opt-in for each session. `PS2_PACE=30`, `20` or `15` selects two, three or four VBlanks
per picture. The default sign is a change to DISPFB1/2. Append `copy` to detect PACKED A+D FRAME writes into
an enabled display buffer. The EE dispatcher holds the originating thread at a safe checkpoint, preserves
its registers and reports it to the guest as ready or suspended. IPU decoding bypasses holds for four refreshes.
An absent or invalid value disables pacing. Each switch accepts the corresponding `DOD_` alias when the
`PS2_` value is empty or absent.

Memory card backup publication retries Windows sharing or access errors up to 20 attempts, 50 ms apart.
The POSIX path syncs the parent directory after rename. The vendored changes are in
[PS2Recomp_phase1c_host_utils_20261207.diff](patches/PS2Recomp_phase1c_host_utils_20261207.diff).

## 24. Phase 2A offline disc and CHD tools (2026-12-07)

`python -I tools/new_port.py --disc image.chd --out <port-directory>` and the existing `--iso` option accept
ISO, cooked or raw BIN, CUE, CISO v1/v2 and CHD v5. Port creation reads the boot ELF directly through the container
and records `disc_format` alongside the original image path in `port.json`. The generated `game.ini` keeps that
path. Runtime support for these containers belongs to Phase 2B.

`python -I tools/iso_extract.py <disc> <directory> <max_bytes> [path_prefix ...]` reads both DVD9 layers.
Layer 0 keeps its original paths. A path also present on layer 1 is extracted under `layer1/`
(with an added underscore if that directory name already exists on the disc). Prefixes match the original ISO path.
The toolkit can inspect or extract a virtual disc with `python -I tools/ps2_disc_toolkit/cli.py --help`.
The optional PS2PACK bundler takes an explicitly supplied compatible runner and an extracted disc directory.

Build the standalone C++20 unpacker with `cmake -S tools/chdunpack -B build/chdunpack` and
`cmake --build build/chdunpack --config Release`. The boundary build also produces
`build/boundaries/chdunpack/Release/chdunpack.exe` on Visual Studio x64. Run
`chdunpack [--jobs N] input.chd output.iso` to export a DVD or the first CD data track.
Both readers handle uncompressed, zlib, LZMA, Huffman, FLAC, Zstandard, cdzl, cdlz, cdzs and cdfl.
The Python reader includes a pure-Python Zstandard fallback. Compressed map and hunk CRCs are checked as read.
Complete native DVD exports also verify the raw SHA-1 when present. Parent-dependent CHDs require a standalone image.

CTest exercises raw deflate, Zstandard and CLI error handling. The Python suite requires a built unpacker and
compares both readers against synthetic data for each DVD codec and both CD data modes, including trailing audio.

## 25. Phase 2B shared runtime disc access (G4b, 2026-12-07)

The EE and threaded IOP mount the same `Ps2DiscImage` from `cdImage`. ISO, 2352-byte BIN, CUE,
CISO v1/v2 with stored or raw-deflate blocks, and standalone CHD v5 expose 2048-byte logical sectors.
CUE and CD CHD mount the first data track. A CISO v2 image containing LZ4-compressed blocks reports an open error.
CHD supports stored, zlib, LZMA, Huffman, FLAC, Zstandard and the four CD codecs. Reads decode the requested
hunks synchronously and check compressed-map and hunk CRCs. The shared LRU stores 8 MiB by default and can retain
one oversized block. Changing or ejecting the image closes its backing file and invalidates guest file registrations.

Each DVD9 layer has its own directory index. A search prefers the requested layer and falls back to the other
for a path present only there. Both processors return absolute LBNs and expose the layer break to the guest.
Loose-file mounts remain available through `cdRoot` when the image is absent. The six `disc-*` boundary tests
cover sector data, malformed metadata, Unicode paths and a sparse DVD9 crossing 4 GiB. EE/IOP integration tests
exercise the guest CDVD calls and media swaps.

## 26. Phase 2C offline PNACH patches for new ports (G5, 2026-12-07)

Run `python -I tools/pnach.py crc <disc-or-elf>` for the eight-digit PCSX2 ELF CRC. ISO, BIN, CUE, CSO and CHD
use the BOOT2 program named in SYSTEM.CNF. `sections patch.pnach <disc-or-elf> --json` reports section metadata,
supported lines, skipped codes, write destinations and filename CRC mismatches.

```text
python -I tools/new_port.py --disc disc.chd --out ../port --pnach local.pnach --pnach-section "Option"
python -I tools/pnach.py apply boot.elf patched.elf --runtime-list writes.txt --section "Option" local.pnach
python -I tools/pnach.py export-cheats local.pnach --elf boot.elf --out cheats.ini
```

Top-level lines always apply. Repeat the file and section options to combine local selections. The patcher writes
file-backed loads, materialises executable BSS and creates executable loads for code outside the original loads.
It resolves 16-bit E-code tests on constants set by the patch. A supported two-word conditional produces a base
word and a sibling `toggles.txt` when a runtime list is requested. Applying the alternate word requires a runtime
consumer. Other unresolved conditions are skipped with a warning.

`new_port.py` saves `game/<elf>.orig` and feeds the patched ELF to the analyzer and recompiler. `port.json` records
the original CRC, both SHA-1 hashes, local patch paths, selected sections and write counts. The BSS and cave counts
refer to segments. Data writes, including non-executable BSS, automatically produce `cheats.ini`. Use
`--pnach-cheats` to include all selected writes. Build with `-DPS2X_ENABLE_CHEAT_MENU=ON` and enable the desired
checkboxes in F2. Doublewords become two little-endian u32 writes. Large checkboxes split at the runtime's
64-write limit and the 512-entry limit includes headings. See [the F2 menu format](docs/CHEATS.md).

Standalone `export-cheats` includes all named sections unless filtered with `--section`. Supplying `--elf` selects
RAM/data writes and reports code that needs `apply`. Omit `--elf` or pass `--all` for all usable writes.
Only `fetch <disc-or-elf> [--out DIR] [--json]` accesses HTTP. Its default directory is `./pnach_patches` when
running outside the checkout. `PS2_PNACH_REPO` selects a mirror and `PS2_PNACH_TREE_URL` can supply its tree.
Exit codes are 0 for success, 1 for a missing patch and 2 for an input or network error.

## 27. Phase 3A VU0 microprogram backends (Y1, 2026-12-07)

VCALLMS and VCALLMSR use microVU0 by default when the runner selects either PCSX2 VU1 backend. With builtin VU1,
VU0 defaults to builtin. Set `PS2_VU0_BACKEND` to `microvu`, `interp` (PCSX2), or `builtin` (PS2Recomp) to
select VU0 independently. The installer reads the environment on each call and reports an invalid selection on
stderr. `PS2_VU0_CLAMP` and `PS2_VU1_CLAMP` each accept 0 through 3 and independently default to 1.

Both kzvu VU0 engines run synchronous VCALLMS through M-bit pauses, the E-bit delay slot or an enabled FBRST D/T
stop, with a cycle budget of 2²⁴. The EE context supplies the COP2 registers and VIF0 ITOP on every call. R is
broadcast back to all four lanes for the scheduler. Selecting kzvu for both units connects VU0's register window
to the live VU1 registers. VIF0 MPG continues across FIFO/DMA fragments and wraps at 4 KiB. MPG and EE code stores
invalidate compiled VU0 code on the next call.

Attaching or detaching external VU buffers preserves their contents. `dodKzvuUninstall` returns both units to
runtime-owned memory and builtin execution. The VU1 microcode memo selects its AES hash with CPUID leaf 1 ECX
bit 25 and uses a 128-bit integer hash on SSE4.1 CPUs without AES-NI. microVU selects AVX only when the CPU and OS
support it. The hardware behavior follows the pinned PCSX2 VU and VIF sources at revision `646df006a4`.

## 28. Phase 3B SIO2 memory cards and two controllers (Y2, 2026-12-07)

Set `PS2_SIO2_MC0` or `PS2_SIO2_MC1` to a card image path to attach it to the corresponding slot. Both slots
start empty by default. The HLE memory card service continues to use its existing folders. The SIO2 device
accepts an 8 MiB image with 16 spare bytes per 512-byte page (8,650,752 bytes on disk). A missing image starts
erased and is created on the first save. The independent read-only `ps2x::iop::mcfs::Card` reader also accepts
formatted images with the spare bytes removed and checks FAT and directory bounds while looking up files.

Each mounted image holds an exclusive sibling lock. Writes publish atomically after 50 quiet VBlanks, at IOP
reset, or at shutdown. Recovery preserves a damaged original beside the card and restores the newest verified
backup when available. An exact-size damaged image can still expose intact pages. Other unusable images fall
back to `<stem>.fresh.ps2`. A busy image or unusable fallback leaves the slot empty. The crash-save API writes
`<stem>.crash.ps2`. Scheduled backups retain the ten newest distinct pre-write images in `<stem>.backups/`,
with a default interval of 900 seconds. Set `PS2_MC_BACKUP_INTERVAL_SEC` to change the interval or
`PS2_MC_BACKUP=0` to disable scheduled copies. A write with invalid ECC or geometry forces protection of the
previous valid image even when scheduled backups are off.

The first controller retains keyboard fallback. A second attached SDL or raylib gamepad supplies its own buttons,
sticks, configuration and motor requests. `PS2_PAD2_CONNECTED=1` exposes a neutral second pad for headless tests.
`PS2_PAD_LOG=1` traces pad commands and mode or button changes by port.

## 29. Phase 4A SIF completeness, CDVD/CDVDFSV/ROMVER/ROMDIR, and VU MAX/MIN (Y3, 2026-12-07)

- **SIF completeness & Scratchpad safety**: `PS2IopHostAdapter::guestRange` and `SifCallRpc` now accept valid EE
  Scratchpad spans (`[0x70000000, 0x70004000)` and its `0xF0000000` alias) while strictly rejecting cross-boundary
  spans past 16 KiB. IOP `sifcmd` ordinal 16 (`sceSifCallRpc`) invokes registered EE RPC servers via
  `IopHost::callEeRpcServer` (executing synchronously on the EE thread or marshalling safely through the posted-work
  queue with shutdown-safe wakeup in threaded IOP mode), copies replies back into IOP RAM, and schedules `endFunc(endParam)`
  completions. `sceSifBindRpc` clears stale `buff`/`cbuff`/`server` pointers when unbound, and EE `SifCallRpc` tracks
  per-client NOWAIT tokens and active depth so overlapping calls cannot prematurely clear each other.
- **CDVD / CDVDFSV / ROMVER / IOPRP ROMDIR**: Added `ps2x::iop::formatPs2ClockJst` (UTC+9 full date rollover across
  day, month, leap-year, and year boundaries) shared across EE `sceCdReadClock`, IOP `cdvdman` ordinals 24/51, and
  `CDVDFSV`. Implemented IOP `cdvdman` stream (`56..61`), `sceCdTrayReq`, `sceCdStop`, `sceCdRI`, `sceCdRM`,
  `sceCdPause`, `sceCdBreak`, `sceCdGetReadPos`, `sceCdPowerOff`, `sceCdPOffCallback`, and missing `sceCdSC` controls,
  plus EE `sceCdRM` / `sceCdRI`. Added optional HLE `CDVDFSV` service (`0x80000592..59C`, active only when `CDVDFSV`
  is loaded without overriding guest-loaded IRXs) with chunked RAM-bounded sector reads, DVD9 layer search, and
  `(banks - 1) * (buf / banks)` `sceCdStStat`. `PS2RomDevice` derives the base `rom0:ROMVER` region byte from standard
  Sony boot prefixes (falling back to `SYSTEM.CNF` `BOOT2` when the ELF name has no prefix) before explicit profiles
  override it. Added the `ps2x::iop::romdir` diagnostic parser to summarize `IOPRP` reboot images on `sceSifRebootIop`
  / `sceSifResetIop`.
- **VU1 interpreter `MAX` / `MINI` sign-magnitude bits**: All six `VU1Interpreter` `MAX`/`MINI` opcodes (`MAXbc`,
  `MINIbc`, `MAXi`, `MINIi`, `MAX`, `MINI`) now compare raw unnormalized sign-magnitude integer bits, matching hardware
  and `ps2_vu_max_ps`/`ps2_vu_min_ps` on exponent-255 values, denormals, signed zeros, and negative pairs.

## 30. Phase 4B Missing-PC Capture, Headless Explore Helper, and Multi-ELF `LoadExecPS2` / `ExecPS2` (Y4, 2026-12-07)

- **Deduplicated `PS2_MISSES_FILE` / `--misses` capture**: `PS2Runtime` now reads `PS2_MISSES_FILE` once at construction
  (zero hot-path `getenv` or I/O overhead when unset) and exposes `setMissesFile`, `missesFile`, and `flushMissesFile`.
  `examples/generic_runner` adds `--misses <path>` and the `misses` `game.ini` key. When a missing recompiled target PC
  is hit, the runtime appends a first-seen line (`0x<pc> caller=0x<ra> source=0x<src> module=<overlay|-> hits=1`) immediately
  so timed-out or crashed exploration runs keep every discovered PC, deduplicates up to 16,384 unique `(module, pc)`
  entries, and writes a sorted summary with final hit counts on flush/shutdown.
- **Neutral `PS2_RAM_DUMP*` aliases & offline `tools/explore_capture.py`**: `PS2_RAM_DUMP`, `PS2_RAM_DUMP_CALL`, and
  `PS2_RAM_DUMP_RANGE` are accepted alongside legacy `DOD_RAM_DUMP*` env names. Added stdlib-only `tools/explore_capture.py`
  with `run` (timeout-bounded runner launch with `PS2_MISSES_FILE`, optional `PS2_PAD_BOOT_SEQUENCE`, and RAM capture),
  `merge-misses` (multi-run aggregation into text, JSON, or TOML `entry_points = [...]`), and `inspect-ram` (SHA-256,
  non-zero signature slice selection, optional MIPS `addiu $sp` prologue scan, and `[overlay]` TOML skeleton output).
- **Multi-ELF `LoadExecPS2` (`0x06`) and `ExecPS2` (`0x07`)**: Implemented `PS2Runtime::execPs2Elf`, `PS2Runtime::execPs2Entry`,
  and `EeScheduler::resetForExec` (preserving monotonic `eeCycle`/`vsyncTick`, clearing stale threads/sync objects/handlers,
  and guarding `catch (const EeDispatcherTransfer &)` with an exec-generation counter so VU0 save never touches destroyed
  thread state). `LoadExecPS2` reads the target ELF from the shared disc image or VFS, validates ELF32 MIPS headers and
  all `PT_LOAD` bounds before modifying EE RAM, rejects `rom0:` targets without clobbering RAM, clears user RAM
  `[0x00080000, PS2_RAM_SIZE)`, loads segments and zeros `.bss`, resets the guest heap, marshals `argc`/`argv` into kernel
  space `0x00002000..0x00004000`, preserves registered `ps2_overlays` so recompiled secondary ELFs dispatch seamlessly, and
  transfers control to the new entry point. Both syscalls are wired in `Dispatcher.cpp` and `PS2_SYSCALL_LIST`.

## 31. Phase 4C CI Wiring and Offline-First `ps2autotests` Harness (Y5, 2026-12-07)

- **Offline-first `tools/run_ps2autotests.py` harness**: Added a stdlib-only, game-neutral test runner for the
  `unknownbrackets/ps2autotests` suite (ISC, pinned commit `97469ffbed8631277b94e28d01dabd702aa97ef3`). Supports local
  discovery (both upstream `tests/**/*.elf` and flat `<name>/TEST.ELF` layouts), explicit opt-in `--fetch` (zero
  network activity unless requested), configurable `--runner` / `--runner-arg` / `--runner-cmd` templates, `-- TEST BEGIN`
  to `-- TEST END` extraction that filters Fixer runtime diagnostic lines, unified diffs against `.expected`, `PASS` /
  `DIFF` / `HANG` / `FAIL` classification, `--known-diff`, `--reclassify`, `--summary` (`summary.md` + per-test
  `result.json` + `test.diff`), and `--no-fail`. Verified offline in `tests/test_ps2autotests.py`.
- **CI expansion (`.github/workflows/neutral-base.yml`)**: Preserved `headless`, `windows-gs`, and `windows-boundaries`,
  added Windows offline Python tooling & upstream patch parity verification (`test_upstream_patch`, `test_disc_tools`,
  `test_pnach`, `test_explore_capture`, `test_ps2autotests`, `test_build_test_gate`, `test_new_port`) inside
  `windows-boundaries`, and added a dedicated `windows-iop` job that configures, builds, and runs all 9 standalone
  `ps2xIOP` CTest suites without external downloads. Added `PUBLIC /utf-8` on MSVC in `ps2xIOP/CMakeLists.txt` (patch #23)
  so standalone IOP builds handle Unicode filename fixtures identically across all Windows locales.


## 32. Review fixes for Phases 4A–4C (2026-12-08)

A review of the Phase 4A–4C work and its merge found these problems. Upstream patch #24
(`patches/PS2Recomp_review_fixes_20261208.diff`) holds the vendored changes.

- **IOP-to-EE RPC from the IOP thread**: a posted call that timed out after 250 ms stayed queued, so the EE ran the
  server later anyway and an IOP-side retry ran it twice. Each call now has a state (queued, running, done, abandoned).
  On timeout a queued call is withdrawn and never runs; a running one finishes, but its reply is dropped. If a server
  leaves through an exception (an exec or a dispatcher transfer), only its own call fails. The calls queued behind it
  go back to the front of the queue with a new wake-up, where before the whole batch was lost. Test:
  `IOP->EE RPC posted from the IOP thread ...` (`IopThreadScopeForTests` marks the test thread as the IOP thread).
- **Exec reset and the IOP wake-up**: `EeScheduler::resetForExec` clears every queued event, including the threaded
  IOP's wake-up for work it had already posted. The IOP posts a new one only after a drain, so IOP-to-EE commands
  stopped after the first `LoadExecPS2`. The exec reset now re-arms the wake-up.
- **Old program state across an exec**: the previous program's SIF command handlers and buffers, its SIF packet slots
  (held by guest invocations that the reset drops) and its EE RPC servers and clients are now forgotten. An IOP-to-EE
  call or command can no longer reach an address in RAM that the new program has replaced. SIF registers stay, because
  an EE exec does not reboot the IOP.
- **`LoadExecPS2` / `ExecPS2` code check**: the runtime only runs code recompiled ahead of time, but `LoadExecPS2`
  loaded any valid ELF and then ran the boot ELF's functions over it. It now stages the load and accepts the ELF only
  if one of these holds:
  - A registered overlay image matches the staged bytes at the entry.
  - The ELF is the boot ELF itself (same file CRC32).
  - The ELF's CRC32 was declared with `PS2Runtime::trustExecElfCrc32` or `PS2_EXEC_TRUSTED_CRC32`, and the function
    table has the entry.

  Otherwise it refuses with a message that names these options, before EE RAM changes. `ExecPS2` refuses an entry with
  no function instead of resetting the old program first. Test: `exec refuses code that was not recompiled ...`.
- **`CDVDFSV` read errors**: a failed disc read returned zero-filled sectors as a success. Readable leading sectors are
  delivered, the transfer stops at the first failing sector, and `sceCdGetError` reports `SCECdErREAD` (`0x30`), or
  `SCECdErNODISC` (`0x12`) without a disc, until the next N-command.
- **ROMVER region**: Korean serials (`SLKA`/`SCKA`) mapped to `'K'`, a letter PCSX2's `BiosTools.cpp` does not know
  (it reads as region 0, Japan). They now map to the Asia zone `'H'`, like `SLAJ`/`SCAJ`.
- **Provenance**: `ps2_romdir.cpp` and `cdvdfsv.cpp` now name their source (exoteric33/ps2-native-recomp `f6d3068`,
  MIT), as `THIRD_PARTY.md` already did.
- **Tools**:
  - `explore_capture.py merge-misses --format toml` printed integers, but `ps2_recomp` reads `entry_points` as
    strings. It now prints `"0xADDR"`.
  - New `apply-misses` adds the main ELF's misses to `recomp.toml` and can run a rebuild command.
  - `run` now returns a meaningful exit code (and `--fail-on-misses`); before, it always returned 0.
  - `run_ps2autotests.py` gains `--prepare-cmd`: a static recompiler cannot run arbitrary test ELFs through one
    prebuilt runner.
  - On Windows, quoted executable paths in `--runner-cmd` templates no longer keep their quotes.
- **CI**:
  - The 2026-12-07 run failed in two places:
    - `windows-boundaries`: the Windows runner's `core.autocrlf=true` checkout turned the LF patch series into
      "corrupt patch", and `test_disc_tools` required a `chdunpack` binary.
    - `headless`: also no `chdunpack` binary.
  - `.gitattributes` now checks out `patches/*.diff` and `third_party/src/PS2Recomp/**` byte for byte.
  - The native `chdunpack` tests skip when the binary was not built. `windows-boundaries`, which builds it, sets
    `PS2_REQUIRE_CHDUNPACK=1` so that a missing binary still fails there.
  - The full `ps2x_tests` build was planned as a CI job but never added. It is now the manual workflow
    `.github/workflows/ps2x-tests.yml`, which runs `fetch_deps.ps1` then `build_all.ps1` with the same test gate. It does
    not run on push.

## 33. clang-cl release route with PGO and ThinLTO (2026-12-08)

The ports built on this base ship their runtime compiled with clang-cl and lld-link 23.1.5 and a profile trained on
the game (PGO), but the base itself only built with MSVC and had no way to train or check a profile. Upstream patch #25
(`patches/PS2Recomp_clang_pgo_20261208.diff`) holds the vendored changes; the guide is [docs/PGO.md](docs/PGO.md)
([繁體中文](docs/PGO.zh-TW.md)).

- **Build**: `build_all.ps1` now builds PS2Recomp with clang-cl by default (`-Toolchain clang`), with Ninja and the
  flags the ports ship with (no `CMAKE_BUILD_TYPE`, `/O2 /DNDEBUG -msse4.1`). Without LLVM it stops and says how to get
  it, instead of switching compilers; `-Toolchain msvc` keeps the Visual Studio build. New options: `-LlvmDir`,
  `-Pgo off|generate|use`, `-PgoProfile`, `-Lto off|runtime|all`. Each kind of build has its own folder
  (`build\clang[-pgogen|-pgo][-lto-<mode>]\ps2recomp`, MSVC `build\ps2recomp`). `kzvu.lib` and `pcsx2gs.dll` stay MSVC.
- **CMake** (`cmake/PS2XClangRelease.cmake`): the `-msse4.1` clang needs for the runtime's SSE4.1 intrinsics, the
  profile runtime found through clang's resource directory, `PS2X_PGO`, `PS2X_PGO_PROFILE`, `PS2X_LTO`,
  `PS2X_LTO_JOBS`. With a profile the out-of-date and unprofiled warnings stay on so the build log can be checked.
  `ReleaseMode.cmake` no longer adds `/fp:fast` unless `PS2X_ENABLE_FAST_MATH` is set, and gives clang-cl no
  `/Qspectre-`.
- **A profile must reach the disk**: the runtime, the pad code and both bundled runners leave through `std::_Exit`,
  which skips the profile writer. `ps2x::pgoFlush()` (`ps2_pgo.h`) writes it first and does nothing in other builds.
  `PS2_EXIT_AFTER_SECONDS` / `PS2_EXIT_AFTER_FIELDS` stop a run cleanly after host seconds or guest fields, so training
  runs end by themselves.
- **A changed profile is used**: Ninja does not track the profile file's content. `build_all.ps1` passes a copy named
  after its SHA-256, so a new profile rebuilds everything and the same profile again rebuilds nothing.
- **Tools**:
  - `tools/fetch_llvm.py` downloads the pinned LLVM 23.1.5 Windows package, checks its size and SHA-256 and unpacks
    the subset a build needs to `third_party\_llvm\`.
  - `tools/pgo/pgo_train.py` has four commands. `run` trains on the workloads of a TOML or JSON file: hidden, with a
    clean environment, a timeout and a receipt. `merge` combines the profiles with weights. `report` lists the
    hottest functions. `check` counts mismatched functions in a `-Pgo use` build log.
  - `tools/perf/ab_cpu.py` runs two builds at the same time on disjoint CPU halves, swapped between pairs, and
    reports per-thread CPU and game frames/s.
  - `tools/perf/cpu_cap.py` now reads its Job Object limits back.
  - Templates are in `examples/pgo/`.
- **CI**: the manual `ps2x-tests.yml` runs three jobs: `msvc`, `clang` and `clang-pgo`. The `clang-pgo` job runs the
  whole loop with `ps2x_tests` as the workload. `neutral-base.yml` runs `tests.test_pgo_train` on Windows.
- **Tests**: 2 new `ps2x_tests` cases (`pgoFlush` outside an instrumented build, the exit-after limits), and
  `tests/test_pgo_train.py`. `tools/new_port.py` finds the clang-built tools first.
- **Not done here**: no game was trained in this repository. The numbers in PGO.md §1 come from the ports, each
  measured on its own scene and PC.

## 34. Disc search results, IOP-to-EE RPC without blocking the IOP, and exec follow-ups (2026-12-08)

The remaining Windows fixes of the 2026-12-08 round. Upstream patch #26 (`patches/PS2Recomp_p5_fixes_20261208.diff`)
holds the vendored changes.

- **`sceCdSearchFile` results**: the EE stub, the IOP `cdvdman` import and the `CDVDFSV` module filled `sceCdlFILE`
  three different ways. The stub and the import wrote the searched name, upper-cased and without `;1`, and no date;
  `CDVDFSV` wrote only the sector and the size. For a file on a disc image all three now use `packCdlFile`
  (`ps2_disc_image.h`), which fills the structure as ps2sdk's `CD_cachefile` does:
  - `name` is the ISO 9660 identifier as the disc stores it, `;1` included, case unchanged. **Behaviour change**: a
    game that compared the name with the searched string without `;1` now sees the disc's spelling, as on a PS2.
  - `date[1..7]` are the record's second, minute, hour, day, month and year (little-endian, 1900 + the recorded year).
    `date[0]` stays 2 for a directory and 0 for a file.
  - `CDVDFSV` writes the whole structure to the reply and to the EE address in the request (offset `0x124`).

  A file served from a host folder has no directory record and keeps the old name and no date.
- **IOP-to-EE RPC without blocking the IOP**: with the threaded IOP, an IOP thread's `sceSifCallRpc` to an EE server
  waited for the EE thread, up to 250 ms, while it held the IOP: no other IOP thread, interrupt or timer ran, and an
  EE server that needed the IOP could only end the wait by timing out. `IopHost` gains `beginEeRpcCall`,
  `pollEeRpcCall` and `forgetEeRpcCall`; `PS2IopHostAdapter` puts the call on the same queue and returns at once.
  A NOWAIT caller goes on; a wait-mode caller sleeps until the reply, as on hardware, while the IOP keeps running.
  The IOP scheduler polls the calls in flight, writes the reply, wakes the caller and runs the end function; a reply
  also ends an idle stretch. No timeout applies: the call ends when the EE runs it, fails it after an exec, or the
  threaded IOP stops. An IOP reset gives the calls still out back (a call not yet started never runs). Hosts that do
  not override the new functions, a host without the threaded IOP, and a wait-mode call from outside any IOP thread
  (a module entry) keep the blocking `callEeRpcServer`.
- **Posted IOP-to-EE calls across an exec**: a call posted before `ExecPS2`/`LoadExecPS2` named a server of the old
  program. `EeScheduler` counts execs (`execGeneration()`, atomic); each posted call records the count and the drain
  fails a call from an earlier program instead of running it.
- **What `ExecPS2` cannot detect** is now documented ([GAME_PORTING.md](docs/GAME_PORTING.md) §6 and the code): a
  program loaded over the boot ELF's own addresses with no overlay image runs the boot ELF's functions. Recompile such
  a program as an overlay image.
- **Tools**: `tools/perf/ab_cpu.py --no-exit-after a|b` measures a build from before `PS2_EXIT_AFTER_*`, usually the
  one a port ships today: it is stopped from outside once `exit_after_seconds` have passed and its run counts when the
  CPU window is full and it printed `[fps]` lines. Without it such a baseline was always reported invalid.
- **Docs**: [SYNC_TO_PORT.md](docs/SYNC_TO_PORT.md) §2.3 shows how to take one base change into a port with a
  context diff (`git diff -U3`, `git apply --reject`); the zero-context patches in `patches/` only apply to the pinned
  upstream and misplace hunks in a port's tree. [PGO.md](docs/PGO.md) §3.2 points ports on an older base there.
- **Tests**: `IOP sceSifCallRpc to a threaded EE host does not block the IOP` (NOWAIT, a waiting thread, reset); the
  posted-RPC test gains a stale call across `resetForExec` and the poll/forget/turn-off cases; the three disc-search
  tests check the identifier and the date; `PS2_EXEC_TRUSTED_CRC32` parsing; `ab_cpu.py` argument checks.

## 35. The sanitizer suites run on Windows with clang-cl (2026-12-08)

The 14 Python suites that compile C++ fixtures with AddressSanitizer and UBSan were `g++` only, so on Windows, the
maintained target, they were skipped and ran only in the Linux `headless` job. They now go through `tests/cxx.py`:
`g++` on Linux, unchanged, and `clang-cl` on Windows with the same `-fsanitize` checks. No vendored source changed; there
is no new upstream patch.

- **`tests/cxx.py`** finds the compiler (`PS2X_LLVM_DIR`, `tools/fetch_llvm.py`'s folder, PATH, the default LLVM
  install; `PS2X_TEST_CXX` picks one) and translates the `g++` command. It picks the C runtime each sanitizer runtime
  needs, links LLVM's runtime libraries by full path instead of the older copies in Visual Studio's own folder, and
  copies the ASan DLL next to the executable. [tests/README.md](tests/README.md) lists what differs on Windows: no UBSan
  `vptr`, no LeakSanitizer, and no POSIX stack-limit case.
- **CTest and CI**: `tests/CMakeLists.txt` registers each suite as `sanitizers-<suite>` when it finds clang-cl, and makes
  a missing compiler a failure there. `windows-boundaries` fetches LLVM 23.1.5 (cached) and runs them, so the job that
  gates now also covers these suites. The Linux `headless` job still runs them with `g++` and does not fail the run.
- **Fixture fixes found by running them**, which also apply to `g++`:
  - The IPU runner fixture did not build against the current generic runner. Its stub runtime lacked
    `setMissesFile`, and the fixture did not link `ps2x::pgoFlush`. It now compiles the production `ps2_pgo.cpp`.
  - The UTF-8 sources copied into fixtures are read and written as UTF-8.
  - The input fixture links what `ps2_pad.cpp` calls: `user32` on Windows, `ps2_pgo.cpp` everywhere.
  - `test_pnach`, `test_new_port` and `test_pgo_train` resolve their temporary directory before comparing it with a
    path a tool printed. On GitHub's Windows runners `TEMP` is an 8.3 short path. This was found by this change's
    first CI run.
  - The MiniTest gate decodes the validator's report as UTF-8.

## 36. Small generic mechanisms from the Onimusha 3 port (2026-12-08)

The Onimusha 3 port's uncommitted tree was compared with this base, file by file. Most of its differences turned out to
be already here, sometimes in a newer form: the host CPU check, the GS-wait pacing (`PS2_GS_WAIT_PACING`), the 1 ms
host pump with the asynchronous GS, the texture-readback fail-safe, shader compile timing, the padded MPEG parser
input, the output resampler and the GS-open fallback to the CPU raster. Of the rest, the in-game menu is a separate
change, the game's own content stays in the port, and the generic pieces are the items below. Each is off or unchanged
by default. Patch delta: `patches/PS2Recomp_port_harvest_20261208.diff` (patch #27).

| Where | What | Default / why |
|---|---|---|
| `ps2xRuntime` `dod_gamepad.h/.cpp` | `dodGamepadDescribe` (each attached controller: name, layout family PlayStation / Xbox / Nintendo, the port it drives), `dodGamepadSwap` (port 1 and port 2 trade controllers, motors stopped first) and `dodGamepadRumbleEnabled`. The SDL device-index calls hold `SDL_LockJoysticks` | Nothing calls them yet: the in-game menu does. The four SDL functions are loaded as optional, so an older `SDL2.dll` still drives the pads and only the list stays empty. Controllers SDL cannot type (generic X-input pads) count as the Xbox layout, since SDL maps them to A/B/X/Y |
| `ps2xRuntime` `ipu/ps2_ipu.c` | `PS2_IPU_SEGMENT_HASH=1` (`DOD_IPU_SEGMENT_HASH=1` kept): an `ipu-seg <index> bytes=<n> hash=<FNV-1a>` line at every IPU reset, for the output the game received since the previous reset. `ps2_ipu_init` numbers from 0 again | Diagnostics only, off. Movie decoding restarts at a reset, so two decoder builds can be compared movie segment by segment even when the time-dependent part before a movie delivered different amounts. New test `test_ipu_segment_hash`, the first that drives `ps2_ipu.c` itself (one CSC macroblock) |
| `ps2xRuntime` `cmake/ps2x_required_hooks.py`, `CMakeLists.txt` | `PS2X_REQUIRED_HOOKS=<manifest.json>`: before every build of `ps2EntryRunner` the listed files must have their recorded SHA-256. `record` writes the manifest; a changed or missing file stops the build and is named | Empty, no check. For ports that hand-edit generated or vendored files: a regeneration that drops an edit fails the build instead of shipping without it. The manifest is per port. New test `test_required_hooks` |
| `ps2xRuntime` `ps2_host_os.cpp` | The crash handler keeps the `std::terminate` handler installed before it and calls it after writing the minidump | Before, `installCrashHandler` replaced it, so `dod_runner`'s own handler (which prints the exception's message) never ran. Still ends in `abort()`. New CTest case `host-terminate-chain` |

`tests/cxx.py` also accepts `-x c` (`/TC`), so a suite can build a C source such as `ps2_ipu.c` as C.

Compared and not taken:
- A bounded latency-trace header: nothing in the port's tree calls it, and its state snapshot reads the game's RAM
  addresses.
- A message box when Direct3D 11 cannot open: this base already falls back to the CPU raster at that point.
- A native-body takeover with a shadow-replay compare mode for one hot guest function: the takeover is
  `PS2Runtime::replaceFunction` plus the function's own body, and the compare mode depends on that function's resume
  points. The build-time check above is the part every port can use.
- Forcing `Ps2IsSpecialAddress` inline: this base keeps it out of line on purpose (MSVC doubles the largest generated
  stack frames); with clang-cl and PGO the profile decides. Not changed until measured (`frame_sizes.py`, `ab_cpu.py`).

## 37. An in-game menu for any port (2026-12-08)

The DoD, Ultraman and Onimusha 3 ports each carry an in-game menu drawn by the PCSX2 GS. Most of their code is shared;
they differ in texts, colors and the settings each port keeps. This change takes the shared part into the base: a
game-neutral menu service, the GS's menu table up to version 7, and the hand-off of Escape and START in the pad reader.
It stays off until a runner calls `ps2_host_menu::enable`; the generic runner does so with `host_menu = 1`. Patch delta:
`patches/PS2Recomp_host_menu_20261208.diff` (patch #28). The GS DLL's half is in `third_party/src/pcsx2gs`, which the
patch series does not cover.

| Where | What | Default / why |
|---|---|---|
| `ps2xRuntime` `ps2_host_menu.h/.cpp` (new) | Hold Escape for 0.75 s, or 1P's controller START for 1 s, and a rail slides in from the left with a page beside it. Pages: Display (window / borderless, exclusive fullscreen when the port supports it, window size, internal resolution for this run), Sound and controllers (master volume, rumble, the attached controllers from `dodGamepadDescribe`, 1P / 2P devices, swapping the first two controllers with `dodGamepadSwap`, button art), Diagnostics (the performance line, this PC, the diagnostics package of `ps2_host_report`) and Exit, with a confirmation. A row is shown only when the port gives its hook (`Hooks`). A changed setting goes to `Hooks::save` | Off: until `enable()`, `hostTick` returns at once and the pad reader sees no owner. The game keeps running under the menu. Texts are English; `Hooks::text` translates them, and `Hooks::title` / `subtitle` / `theme` give the port its look. With the CPU raster the menu stays off, since that renderer has no UI layer |
| `pcsx2gs` `compat/HostStubs.cpp`, both copies of `pcsx2gs_api.h` | The menu table `Pcsx2GsUi` gains version 4 `button_wide`; 5 the sidebar set (`push_theme` / `pop_theme`, `dim`, `begin_sidebar`, `rail_cap`, `rail_item`, `rail_bottom`, `page_title`, `section`, `segment`, `PCSX2GS_PANEL_CENTER`, the `PCSX2GS_THEME_*` color slots); 6 `slider_int` / `slider_float` (clamped, no text entry); 7 `overlay_text` / `overlay_mark` (text on the image that takes no input, kept inside the image) | Fields are only appended, and the F2 / F3 panels keep using versions 1-3. The runtime checks `version` before it uses a newer field: with an older DLL the menu draws one centered panel per page (`begin_panel` from version 3, else `begin_window`). The default colors are a neutral dark set |
| `ps2xRuntime` `ps2_pad.cpp` | While the menu owns Escape or 1P's START, a short press still reaches the game once, when it is let go (Escape as the button bound to it, START as START). While the menu is open, and after it closes until the keys and buttons used in it are let go, the game reads a released pad; the controller's buttons drive the menu instead. `DOD_PAD_SCRIPT` gains `PADSTART`: 1P's controller START through the same path as a real controller | With the menu off nothing changes. The new input-reader cases `menu-escape`, `menu-start`, `menu-open`, `padstart-owned` and `padstart-free` check both sides |
| `ps2xRuntime` `gs/dod_pcsx2_gs.h/.cpp` | `dodpcsx2::setScale`: a new internal resolution, applied by the GS thread at the next vsync | Only the menu calls it |
| `ps2xRuntime` `ps2_runtime.cpp`, `CMakeLists.txt` | `ps2_host_menu::hostTick()` runs in the host loop, before `ps2_host_report::hostTick()` | Returns at once while the menu is off |
| `examples/generic_runner/main.cpp` | `host_menu = 1` turns the menu on, with `game.ini` as its settings file. `saveIniValue` writes a changed setting back: the lines with that key are rewritten in place (comments, a UTF-8 BOM, line endings and the line order stay), else one line is appended; through a temporary file and a rename. `perf_overlay = 0 / 1` sets the performance line at start | Both unset by default. With `perf_overlay` unset, `PS2_PERF_OVERLAY=1` still turns the line on, as before |

Menu table versions: the DoD and Ultraman ports defined version 4 (`button_wide`) and 5 (the sidebar set). This base
keeps that numbering and adds 6 (sliders) and 7 (overlay text). The Onimusha 3 port numbered the same functions another
way: 4 the sliders, 5 `overlay_text`, 6 `overlay_mark`, 7 `button_wide` and the sidebar set. The runtime trusts the
table's version, not the names, so `pcsx2gs.dll` and the runtime must come from the same tree. A port that moves to this
base rebuilds both: an Onimusha 3 DLL with this base's runtime, or the reverse, would call the wrong function.

Left in the ports: their texts, colors, settings files and the rows only one game has. They reach the menu through
`Hooks`. [docs/PORT_CASE_ONIMUSHA3.md](docs/PORT_CASE_ONIMUSHA3.md) lists the Onimusha 3 fixes that stay in that port,
for reference.

Tests:
- `test_host_menu.py` (new; ASan / UBSan, CTest `sanitizers-host_menu`) compiles the production `ps2_host_menu.cpp` with
  recording stubs for raylib, the GS, the report service, the gamepad and the F2 / F3 panels, and a fake menu table of
  each version. Its 10 cases: off until `enable()`; off with the CPU raster; an Escape tap reaches the game and a hold
  opens the menu; a START tap, the hold-back and closing; the sidebar pages and translations; centered panels with an
  older table; the F2 / F3 panels taking the slot; the scripted actions of `PS2_HOST_MENU_TEST`; a hidden window keeps
  its display mode; exclusive fullscreen only when the port supports it.
- `test_neutral_base.py`: the five input-reader cases above.
- `test_ipu_init.py`: the generic runner without `host_menu` (no menu, the overlay left to `PS2_PERF_OVERLAY`) and with
  it (the hooks it hands over, and `game.ini` rewritten byte for byte: BOM, comments, CRLF, a duplicated key, an
  appended key).
