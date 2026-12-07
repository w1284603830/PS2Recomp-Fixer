# Tool boundaries

`new_port.py` starts a port: from a disc image (**ISO, BIN+CUE, CSO, CHD**) or boot ELF (with optional `--pnach`) it
lays out a port folder outside this repository (boot ELF from `SYSTEM.CNF`, `recomp.toml`, `game.ini`, `port.json`,
`PORT_STEPS.md`). It reads the image only and refuses an output folder inside the repository. Tests:
`tests/test_new_port.py`.

## Offline disc, patch, exploration, and autotest tools (2026-12-07)

All tools below are game-neutral and require no third-party Python packages:

- `tools/chdunpack/`: self-contained C++20 multithreaded CHD v5 unpacker (deflate, LZMA, Huffman, FLAC, Zstandard;
  adapted from `exoteric33/ps2-native-recomp`, MIT; format specs from MAME/libchdr, BSD-3-Clause).
- `tools/ps2_disc_toolkit/`: multi-format PS2 disc reader (`ISO`, `BIN+CUE`, `CSO v1/v2`, `CHD v5`), ISO9660/DVD9
  inspector, extractor, verifier, and `PS2PACK1`/`PS2PACK2` single-file bundler (adapted from
  `exoteric33/ps2-native-recomp`, MIT). Also backs `tools/iso_extract.py` and `tools/new_port.py`.
- `tools/pnach.py`: PCSX2 `.pnach` parser, ELF CRC calculator, offline static ELF patcher (segment/BSS growth and code
  caves), and runtime toggle list generator (adapted from `exoteric33/ps2-native-recomp`, MIT).
- `tools/explore_capture.py`: headless exploration wrapper (`run` with timeout, `PS2_MISSES_FILE`,
  `PS2_PAD_BOOT_SEQUENCE`, `PS2_RAM_DUMP*`), multi-run miss aggregator (`merge-misses` to text/JSON/TOML), and RAM
  window inspector (`inspect-ram` with SHA-256, non-zero signature picker, MIPS prologue scan, and `[overlay]` TOML
  output).
- `tools/run_ps2autotests.py`: offline-first harness for `unknownbrackets/ps2autotests` (ISC, pinned commit
  `97469ffbed8631277b94e28d01dabd702aa97ef3`; zero network activity unless `--fetch` is explicitly passed) with runtime
  log stripping, unified diffing, `--known-diff`, `--reclassify`, `--summary`, and `--no-fail`.

General tools in this directory operate on caller-supplied source, maps, captures or archives. Hardware address
labels in GIF/IO census tools describe PS2 registers. They are not a game's RAM layout. Run tools on copies and
review generated function-map changes before rebuilding a port.

The following fixed-range/counter scripts moved to `examples/dod_runner/tools/`, preserving the relative `diag/`
subdirectory. Their constants describe the reference game's executable and are not generic defaults:

- `fix_function_map.py`, `scan_code_pointers.py`, `scan_jump_tables.py`, `find_missing_function_starts.py`
- `diag/cop2_census.py`, `diag/mmi_census.py`, `diag/find_const.py`, `diag/find_io.py`, `diag/find_io2.py`
- `diag/hle_inventory.py`, `diag/pcsx2_compare_report.py`

These scripts remain historical reference tools, with their original bounds/assumptions. Other games need ELF segment
mapping, executable/data ranges, instruction/ABI guards and measured counters from their own revision. No renamed
script is claimed to implement a general ELF analysis. `tools/diag/ee_dis.py` already reads ELF load segments;
`tools/diag/mips_dis.py` takes an explicit module load base. Library-prefix inventory and capture analyzers remain
shared where their inputs determine the addresses.

For failure triage, capture consumed input and the first differing EE/VU/GIF state, then use
[REGRESSION_TESTING.md](../docs/REGRESSION_TESTING.md). Opcode counts, missing-map counts or an empty smoke runner
cannot establish full-game correctness.

## Performance and compatibility (`tools/perf/`)

Game-neutral, Windows x64, read-only except `cpu_cap.py` (a Job Object CPU cap on the process it is given). See
[docs/CROSS_DEVICE_OPTIMIZATION.md](../docs/CROSS_DEVICE_OPTIMIZATION.md).

- `thread_cpu_sample.py`: CPU % per named thread per interval (mean / p95 / max).
- `thread_profile.py`: RIP sampling of one named thread, symbolized with the EXE `/MAP` (and `--map` for DLLs).
- `cpu_cap.py`: weak-host simulation on a schedule (attach to a running port by process id).
- `isa_scan.py`, `frame_sizes.py`: AVX/AVX2/FMA/BMI instruction counts and per-function stack frames (dumpbin; set
  `DUMPBIN` or use a Visual Studio developer prompt).
