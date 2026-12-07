# Third-party code and licenses

This repository as a whole is distributed under the **GNU General Public License v3.0** (`LICENSE`), because it
contains GPL-3.0 code (PS2Recomp, PCSX2, KillzoneRecomp, urban-reign-recomp). Every component keeps its own license
file next to its source.

## In this repository

| Path | What | Origin | License |
|---|---|---|---|
| `tools/chdunpack/`, `tests/zstd_frames_tests.cpp` | Offline CHD v5 unpacker, raw deflate, LZMA, Huffman, FLAC and Zstandard decoders | [exoteric33/ps2-native-recomp](https://github.com/exoteric33/ps2-native-recomp/tree/f6d3068/recomp/chdunpack) `f6d3068` | [MIT](docs/licenses/ps2-native-recomp-MIT.txt) |
| `tools/ps2_disc_toolkit/`, `tests/chd_fixtures.py` and synthetic fixture generators | Random-access disc containers, ISO9660, virtual-disc packaging and synthetic chdman corpus | [exoteric33/ps2-native-recomp](https://github.com/exoteric33/ps2-native-recomp/tree/f6d3068) `f6d3068` | [MIT](docs/licenses/ps2-native-recomp-MIT.txt) |
| `tools/pnach.py` | PNACH parsing, PCSX2 ELF CRC, static EE patches, runtime toggle lists and patch lookup | [exoteric33/ps2-native-recomp scripts/pnach.py](https://github.com/exoteric33/ps2-native-recomp/blob/f6d3068/scripts/pnach.py) `f6d3068` | [MIT](docs/licenses/ps2-native-recomp-MIT.txt) |
| `third_party/src/PS2Recomp/ps2xIOP/src/disc/` | Shared runtime sector reader and codecs, ISO9660 directory traversal and DVD9 layer lookup | [ISO9660 and DVD9 traversal](https://github.com/exoteric33/ps2-native-recomp/blob/02c8c22646e83b2e419f8ddeb55d9b4d319173c5/runtime/src/disc.cpp) `02c8c22`, [codec sources](https://github.com/exoteric33/ps2-native-recomp/tree/f6d3068/recomp/chdunpack) `f6d3068`, [ECMA-119](https://ecma-international.org/publications-and-standards/standards/ecma-119/) and [ECMA-130](https://ecma-international.org/publications-and-standards/standards/ecma-130/), CD-ROM XA and the CISO specification below | [MIT notice](docs/licenses/ps2-native-recomp-MIT.txt), CHD format attribution below |
| CHD layout, CD framing and LZMA dictionary conventions | Format references for the offline tools and the runtime reader | [MAME](https://github.com/mamedev/mame/blob/master/src/lib/util/chd.cpp), [libchdr](https://github.com/rtissera/libchdr) | [BSD-3-Clause notice](docs/licenses/MAME-libchdr-BSD-3-Clause.txt), also retained in `containers.py` |
| CISO v1/v2 layout | Block indexes, alignment and codec selection | BOOSTER and Unknown W. Brackets, [maxcso format specification](https://github.com/unknownbrackets/maxcso/blob/master/README_CSO.md) | [ISC](https://github.com/unknownbrackets/maxcso/blob/master/LICENSE.md) |
| `third_party/src/PS2Recomp/` | Static recompiler, runtime, IOP emulation, tests — **modified** (`patches/`, `IMPROVEMENTS.md`) | [ran-j/PS2Recomp](https://github.com/ran-j/PS2Recomp) commit `eb8688b2fd191129f103a39543002c005b33409c` | GPL-3.0 (`third_party/src/PS2Recomp/LICENSE`) |
| `third_party/src/PS2Recomp/ps2xRuntime/src/lib/ipu/` | IPU (MPEG decoder) emulation | AC5-Recomp `runtime/src/ps2_ipu.c`, `ps2_ipu_dct.inc`, via urban-reign-recomp | Apache-2.0 (`docs/licenses/AC5-Recomp-APACHE-2.0.txt`), GPL-3.0 compatible |
| `ps2_host_os.{h,cpp}`, `Kernel/Stubs/MemoryCard.cpp`, `ps2_audio_stretch.{h,cpp}`, `ps2_stick_map.h`, `ps2_hide_home.h` and `ps2_picture_pace.h` in `ps2xRuntime`, plus `tests/audio_stretch_tests.cpp` and `tests/host_utils_tests.cpp` | Atomic file and directory publication, memory card locking and backups, WSOLA audio stretching, stick mapping, path redaction, and picture pacing | [exoteric33/ps2-native-recomp](https://github.com/exoteric33/ps2-native-recomp/tree/f6d3068) commit `f6d3068` | [MIT](docs/licenses/ps2-native-recomp-MIT.txt) |
| `ps2xIOP/src/sio2/ps2_mc_card.cpp`, `ps2_mcfs.cpp`, their public headers and the SIO2 memory card commands | Raw card ECC, durable image storage and read-only filesystem traversal | [exoteric33/ps2-native-recomp, f6d3068](https://github.com/exoteric33/ps2-native-recomp/tree/f6d3068/runtime/src/iop). Format and ECC references include [Ross Ridge’s mymc](https://github.com/ps2dev/mymc), [ps2tek SIO2](https://psi-rockin.github.io/ps2tek/) and [ps2sdk mcman](https://github.com/ps2dev/ps2sdk/tree/master/iop/memorycard/mcman). | [MIT, Samir Nuri and exoteric33](docs/licenses/ps2-native-recomp-MIT.txt). mymc is public domain. The ps2sdk reference is AFL-2.0. |
| `ps2xIOP/include/ps2x/iop/ps2_romdir.h`, `ps2xIOP/src/emulator/services/ps2_romdir.cpp`, `ps2xIOP/src/modules/cdvdfsv.cpp` | IOPRP ROMDIR diagnostic parser and optional HLE `CDVDFSV` RPC service | [exoteric33/ps2-native-recomp, f6d3068](https://github.com/exoteric33/ps2-native-recomp/tree/f6d3068/runtime/src/iop). ROMDIR and `libcdvd` RPC formats follow [ps2sdk `romimg` and `libcdvd`](https://github.com/ps2dev/ps2sdk). | [MIT](docs/licenses/ps2-native-recomp-MIT.txt); ps2sdk format references are AFL-2.0. |
| `PS2_MISSES_FILE`, `LoadExecPS2` / `ExecPS2` (`ps2_runtime.cpp`, `EeScheduler.cpp`, `Kernel/Syscalls/System.cpp`), `tools/explore_capture.py`, `tools/run_ps2autotests.py` | Missing-PC capture, multi-ELF chaining, headless exploration helper, and offline-first `ps2autotests` harness | Original Fixer C++/Python implementations; workflow concepts cross-referenced with [exoteric33/ps2-native-recomp, f6d3068](https://github.com/exoteric33/ps2-native-recomp/tree/f6d3068) (`dispatch.cpp`, `kernel.cpp`, `scripts/autotests.py`) and [ps2sdk](https://github.com/ps2dev/ps2sdk) EE syscall ABI (`0x06`/`0x07`). | GPL-3.0 (Fixer); upstream references MIT / AFL-2.0 |
| `third_party/src/PS2Recomp/ps2xRuntime/src/lib/gs/dod_pcsx2_gs.cpp` | Runtime side of the PCSX2 GS bridge | Adapted from [thiagordsfx/urban-reign-recomp](https://github.com/thiagordsfx/urban-reign-recomp) `gs_pcsx2_backend.cpp` | GPL-3.0 |
| `third_party/src/PS2Recomp/ps2xRuntime/src/lib/ps2_ipu_vlc.h` | MPEG-2 VLC tables | PCSX2 `IPU_mpeg2_vlc.h` | GPL-3.0-or-later |
| `third_party/src/pcsx2gs/pcsx2/` | PCSX2's hardware GS (DX11/DX12), `common/` and their libraries (fmt, imgui, cpuinfo, D3D12MA, xbyak, fast_float, WIL, xxhash) — only the files the build uses, some **modified** (marked `[DoD]`) | [PCSX2/pcsx2](https://github.com/PCSX2/pcsx2) commit `2954ebe` | GPL-3.0-or-later (`pcsx2/COPYING.GPLv3`); each library's license is in its folder |
| `third_party/src/pcsx2gs/pcsx2-gs/` | Builds the above into `pcsx2gs.dll` with a C interface, host stubs, shaders and font | urban-reign-recomp's `thirdparty/pcsx2` layout, extended here | GPL-3.0 |
| `third_party/src/pcsx2gs/directx-headers/` | DirectX-Headers `include/` | [microsoft/DirectX-Headers](https://github.com/microsoft/DirectX-Headers) commit `461ef51` | MIT |
| `third_party/src/kzvu/` | PCSX2 microVU as a static library (extended here with `kzvu0*` microVU0 support and CPUID AVX/OSXSAVE guards) | [drakolordx7/KillzoneRecomp](https://github.com/drakolordx7/KillzoneRecomp) `ext/kzvu` | GPL-3.0 (`third_party/src/kzvu/LICENSE`) |

Several runtime fixes follow PCSX2's behaviour or were cross-checked against the issues, PRs and notes of other
PS2Recomp-based projects (KillzoneRecomp, urban-reign-recomp, god-of-war-recomp, sotc-vibe-pc, godhand-recomp and
others); the source comments name the project and patch where code or a technique came from.

## Downloaded by `fetch_deps.ps1` (not in the repository)

| Folder | Version | Source | License |
|---|---|---|---|
| `third_party/src/raylib` | 5.5 | [raysan5/raylib](https://github.com/raysan5/raylib) | Zlib |
| `third_party/src/SDL2-2.30.9` | 2.30.9 VC development package | [libsdl-org/SDL](https://github.com/libsdl-org/SDL) | Zlib |
| `third_party/src/elfio` | Release_3.12 | [serge1/ELFIO](https://github.com/serge1/ELFIO) | MIT |
| `third_party/src/fmt` | 12.1.0 | [fmtlib/fmt](https://github.com/fmtlib/fmt) | MIT |
| `third_party/src/rabbitizer` | 1.14.3 | [Decompollaborate/rabbitizer](https://github.com/Decompollaborate/rabbitizer) | MIT |
| `third_party/src/toml11` | v4.4.0 | [ToruNiina/toml11](https://github.com/ToruNiina/toml11) | MIT |
| `third_party/src/libdwarf` | v2.2.0 | [davea42/libdwarf-code](https://github.com/davea42/libdwarf-code) | LGPL-2.1 (the library; see its `COPYING`) |
| `third_party/src/nlohmann_json` | v3.11.3 | [nlohmann/json](https://github.com/nlohmann/json) | MIT |
| `third_party/_downloads/pcsx2_646df006a4` | commit `646df006a4688063e56c0826e7ea4b8bb0c112c4` | [PCSX2/pcsx2](https://github.com/PCSX2/pcsx2) (kzvu compiles its VU code from it) | GPL-3.0-or-later |
| FFmpeg (downloaded by CMake) | n7.1-241205 LGPL shared | [System233/ffmpeg-msvc-prebuilt](https://github.com/System233/ffmpeg-msvc-prebuilt) | LGPL-2.1-or-later |
| `ps2autotests` corpus (optional, downloaded only via `tools/run_ps2autotests.py --fetch`) | commit `97469ffbed8631277b94e28d01dabd702aa97ef3` | [unknownbrackets/ps2autotests](https://github.com/unknownbrackets/ps2autotests/tree/97469ffbed8631277b94e28d01dabd702aa97ef3) | [ISC](https://github.com/unknownbrackets/ps2autotests/blob/97469ffbed8631277b94e28d01dabd702aa97ef3/LICENSE.md) |

Pinned SHA256 values are in `fetch_deps.ps1` and `third_party/sources.lock.json`.

## No game content

Nothing in this repository comes from a PlayStation 2 game disc: no executables, data, textures, audio or video.
The names `DoD` / `dod_` in the code and the notes in `docs/` come from the project this base was developed in (a PC
port of *Shin Onimusha: Dawn of Dreams*); that port and its game-derived code are **not** part of this repository.
PlayStation 2 is a trademark of Sony Interactive Entertainment; this project is not affiliated with Sony, Capcom or
the PCSX2 team.
