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
```

The incremental patch uses zero context to carry only the shared changes, so `--unidiff-zero` is required. Apply it
to the specified base after the first patch, not to an arbitrary port fork. The headless patch test reverses the
series, reapplies it in order and checks that every vendored file is reproduced byte for byte. Future changes must
update the appropriate delta or append a new one to the series and preserve that check.

The Phase 2B delta contains the shared EE/IOP disc reader, its self-contained codecs, DVD9 search and media-change handling, and the vendored CDVD tests.

Patch 19 (Phase 3A, Y1) adds the runtime VU0 backend callback, VU memory ownership, resumable VIF0 MPG uploads and
the VU backend integration tests. The companion kzvu changes live in the separately vendored kzvu source tree.
