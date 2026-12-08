# Updating a port to a newer base

[繁體中文](SYNC_TO_PORT.zh-TW.md) · [Porting](GAME_PORTING.md) · [Release builds (PGO)](PGO.md) ·
[Regression testing](REGRESSION_TESTING.md)

A port built on this base keeps the base in its own tree: a git clone with the port's commits on top, or a plain
copy of the files. This page shows how to bring such a tree up to a newer base without losing the port's own work,
which changes force a full regeneration or rebuild, and what to check afterwards. The last step is always a new PGO
training: a profile from before the update no longer matches the code.

## 1. Before you start

1. **Snapshot the tree.**
   - A git port: commit or stash every local change, then tag the state (`git tag before-sync-<date>`).
   - A plain copy: copy the whole folder, or run `git init` in it and commit everything, before touching anything.
   - Keep the deployed build next to the snapshot. You will compare against it at the end.
2. **Find the base version the port is on.** In a git port, `git merge-base HEAD <base remote>/main`.
   For a plain copy see §2.2.
3. **List the port's own changes** to shared files: `git diff <base commit> --stat`, ignoring generated output.
   - Read the list before merging.
   - Changes that are not about the game (a hardware fix, a host service, a tool) belong in the base too. Offer them
     upstream, so that the next update has less to merge.
4. **Read what changed in the base since that version**:
   - the [IMPROVEMENTS.md](../IMPROVEMENTS.md) sections after it;
   - `git log --oneline <old>..<new>`;
   - the behaviour changes listed in §5.

## 2. Bring the new base in

### 2.1 A git port

```sh
git fetch <base remote>
git merge <new base commit or tag>       # or: git rebase, if the port's history is linear and private
```

Resolving conflicts:
- **Keep the game's hooks and profile values.** Take the base's side for shared mechanisms.
- **The same function changed on both sides?** Check whether the base already contains the port's fix in another
  form (see §1.3) before keeping both.
- **Generated output** (`register_functions.cpp`, the `*_functions*` files) is never merged by hand. Regenerate it
  (§3).
- **Patch series files:**
  - `patches/*.diff` and `patches/PS2Recomp_upstream_series.txt` come from the base: take the base's version.
  - If the port changed vendored PS2Recomp sources, record those changes as the port's own patch file, not by
    editing the base's patches.

### 2.2 A plain copy (not git)

Turn the port's changes into a commit, then merge as in §2.1:

1. Clone the base and check out the commit the copy came from.
   - If that commit is unknown, try the candidates: the one where `git diff --stat` against the copy is smallest is
     the base.
2. Create a branch `port`. Copy the port's tree over the clone, keeping the clone's `.git`, and commit.
   - That commit's diff is exactly the port's own work.
3. `git merge <new base>` on that branch, then go on with §3.

This takes longer than copying new base files over the old ones, but nothing the port changed is lost silently.

### 2.3 Taking one base change, not the whole update

Sometimes a port wants a single change from the base, for example the clang-cl/PGO route, without a full update.

- **Never apply `patches/*.diff` to a port tree.** They are zero-context diffs (`--unidiff-zero`) made for the pinned
  upstream commit. On a tree whose line numbers differ, `git apply` puts each hunk at the old line number without
  an error: inside another `if` block, in the middle of another function.
- **Take the base commit's diff with context instead**, and apply it with rejects:

  ```sh
  # in a clone of the base
  git diff -U3 <commit>^ <commit> -- third_party/src/PS2Recomp > change.diff
  # in the port: from the folder that contains PS2Recomp/ (-p4 strips a/third_party/src/PS2Recomp/)
  git apply -p4 --directory=PS2Recomp --reject --verbose change.diff
  ```

  - A git port can `git cherry-pick <commit>` instead. Conflicts then show up as ordinary merge conflicts.
  - If the port's files have CRLF line endings, convert the files the diff touches to LF first, or every hunk is
    rejected.
  - If the port folder sits inside another git repository, run `git apply` from that repository's top level and
    give the full `--directory=<path>/PS2Recomp`. Otherwise it skips the files without saying so.
- **Read every reported hunk.**
  - Each `.rej` file is a hunk that did not find its context. Merge it by hand into the port's version of that
    code, then delete the `.rej`.
  - "Hunk #2 succeeded at 430 (offset 101 lines)" found its context but in a different place: check that the place
    is right.
- Then go on with §3 and §4 as for a full update.

## 3. Regenerate and rebuild

| What changed in the base | What you have to do |
|---|---|
| The recompiler (`third_party/src/PS2Recomp/ps2xRecomp`) | Run `ps2_recomp` on the port's `recomp.toml` again and copy the output into the runtime (`tools/sync_generated.py`). Generated code from an older recompiler can call helpers that changed |
| Headers that generated code includes: `ps2_runtime_macros.h`, `ps2_runtime.h`, `runtime/ps2_memory.h`, `runtime/ps2_address.h` and what they include | Rebuild everything from an empty build folder. Run `tools/perf/frame_sizes.py` on the largest generated function and compare with the deployed build ([CROSS_DEVICE_OPTIMIZATION.md](CROSS_DEVICE_OPTIMIZATION.md) §5) |
| Class layouts (for example `PS2Memory` gained members in 2026-11 and 2026-12) | Never link objects or libraries built against the old headers: no stale unity batches, precompiled headers or prebuilt static libraries of generated code |
| `examples/generic_runner/main.cpp` | If your `main.cpp` started from it, diff it against the new example and take the changes that apply. For example, from 2026-12-08 every `std::_Exit` is preceded by `ps2x::pgoFlush()` |

To see which kind of update this is:

```sh
git diff --stat <old>..<new> -- third_party/src/PS2Recomp/ps2xRecomp                 # recompiler: regenerate
git diff --stat <old>..<new> -- third_party/src/PS2Recomp/ps2xRuntime/include        # headers: full rebuild
```

## 4. Check the result

1. The base's own gate: `build_all.ps1 -Part ps2recomp` (clang-cl, the default, or `-Toolchain msvc`) passes
   `ps2x_tests` with no new failures, and the IOP and GS cache suites pass.
2. The port builds, and the static checks pass:
   - `tools/perf/isa_scan.py` on the EXE and DLLs: no AVX/AVX2/FMA in code that runs unguarded;
   - `frame_sizes.py`: the largest generated function's frame is no bigger than before;
   - subsystem and stack size are as before.
3. The port's own functional acceptance, as written in [REGRESSION_TESTING.md](REGRESSION_TESTING.md): boot,
   movies, the main game modes, saving and loading, the scenes that had bugs before.
   - Compare against the deployed build, not against memory.
   - A clean build and a passing unit suite do not replace this step.
4. Environment and settings: switches renamed since the old version still work through the `DOD_`/`PS2_` aliases
   ([GAME_PORTING.md](GAME_PORTING.md) §3). Check any game-specific value the base now asks for explicitly (§5).

## 5. Behaviour changes to look for

These changed what the base does for every game. A port that relied on the old behaviour needs a look.

| Since | Change | What to check |
|---|---|---|
| 2026-11-27 ([IMPROVEMENTS](../IMPROVEMENTS.md) §16) | The special-address window covers all four VU memories. Generated stores to VU1 data and VU0 micro memory now reach the VU instead of main RAM | A game that wrote VU1 data memory from the EE used to corrupt RAM at `0x0100C000+` and miss the VU. Older ports still have the narrow window: take the base's `runtime/ps2_address.h` |
| 2026-11-27 (§17) | One IOP arena for IRX images and `AllocSysMemory` | `AllocSysMemory` returns different addresses. A port that recorded IOP addresses needs to check them |
| 2026-12-07 (§20) | MSVC Release builds use the SSE4.1 baseline; `/arch:AVX2` only with `PS2X_ENABLE_AVX2` | Ports that relied on AVX2 builds get the baseline |
| 2026-12-07/08 (§29–§32) | `LoadExecPS2`/`ExecPS2` refuse ELFs that were not recompiled. ROMVER maps Korean serials to `'H'`. CDVDFSV read errors are reported | Multi-ELF games register their overlays, or declare the trusted CRC32 (`PS2_EXEC_TRUSTED_CRC32`) |
| 2026-12-08 (§33) | `build_all.ps1` builds PS2Recomp with clang-cl by default. `ReleaseMode.cmake` no longer adds `/fp:fast` (`PS2X_ENABLE_FAST_MATH` to opt in) | A port's own build scripts keep working. Port-specific PGO macros can be replaced by `PS2X_PGO` and `ps2x::pgoFlush()` ([PGO.md](PGO.md) §3.2–§3.3) |

## 6. Retrain PGO, then accept

After any update the old profile is out of date. Functions whose code changed get no profile data, and the build
log says so.

1. Instrumented build, training, merge and the optimised build: [PGO.md](PGO.md) §3–§6, with the port's existing
   workload file.
2. `pgo_train.py check` on the build log, the ISA scan on the new EXE.
3. The functional acceptance of §4 on the optimised build. This is the build you ship.
4. A CPU A/B with `tools/perf/ab_cpu.py`:
   - the updated release against the previous release;
   - the same workload, swapped pairs;
   - the result goes into the port's release notes.

A port without PGO still does steps 2–4 with its plain release build.

## 7. Checklist

1. Snapshot taken; the base version and the port's own changes listed.
2. New base merged; generated output regenerated, not merged.
3. Clean rebuild; no objects from the old headers.
4. Base gate, ISA, frame sizes and subsystem checks pass.
5. Port's functional acceptance against the deployed build.
6. §5 behaviour changes checked.
7. PGO retrained; the optimised build accepted and A/B-measured.
8. Port-local fixes that are not about the game offered back to the base.
