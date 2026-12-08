#!/usr/bin/env python3
"""Offline-first ps2autotests harness for PS2Recomp-Fixer.

Supports discovering local ps2autotests fixtures (or explicitly downloading a
pinned revision of unknownbrackets/ps2autotests with --fetch), running a
Fixer-built runner command over selected tests, extracting guest output
between ``-- TEST BEGIN`` and ``-- TEST END`` while stripping runtime
diagnostic prefixes, diffing against ``.expected`` files, classifying results
into PASS / DIFF / HANG / FAIL, and writing per-test JSON/diff files plus a
Markdown ``summary.md`` report.

PS2Recomp is a static recompiler: a runner only executes the code it was built
from, so each test ELF has to be recompiled and built before it can run. Pass
``--prepare-cmd`` with a command that does that for one test (it runs before
the test's runner command, with the same placeholders); a test whose prepare
step fails is reported as FAIL. Without it every test runs the same runner
binary, which only makes sense when the runner command itself recompiles.

No network traffic occurs unless ``--fetch`` is explicitly passed.
Python 3 standard library only.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import difflib
import fnmatch
import json
import os
import re
import shlex
import subprocess
import sys
import time
import urllib.request
from dataclasses import dataclass
from pathlib import Path
from typing import Dict, Iterable, List, Optional, Sequence, Tuple

UPSTREAM_REPO = "unknownbrackets/ps2autotests"
DEFAULT_COMMIT = "97469ffbed8631277b94e28d01dabd702aa97ef3"
STATUS_ORDER = ("PASS", "DIFF", "HANG", "FAIL")

# Diagnostic prefixes emitted by PS2Recomp-Fixer / ps2xRuntime / ps2xIOP.
RUNTIME_LOG_RE = re.compile(
    r"^(?:"
    r"\[(?:ee|iop|sif|cdvd|cdvdfsv|exec|gs|vu|vu0|vu1|vif|ipu|pad|pad:ee|pad:rate|"
    r"mc|sio2|spu2|run|dispatch|threads|romdir|vfs|audio|audio_stretch|overlay|runtime)\]"
    r"|RUNTIME_LOG\b"
    r"|Error: No exact recompiled function\b"
    r"|Warning:\s+"
    r")"
)


@dataclass(frozen=True)
class TestSpec:
    name: str
    rel_path: str
    elf_path: Path
    expected_path: Path


def normalize_test_path(text: str) -> str:
    cleaned = text.strip().replace("\\", "/").strip("/")
    if "/" not in cleaned and "-" in cleaned:
        return cleaned.replace("-", "/")
    return cleaned


def strip_trailing_blanks(lines: Sequence[str]) -> List[str]:
    result = list(lines)
    while result and result[-1] == "":
        result.pop()
    return result


def extract_guest_output(log_lines: Sequence[str]) -> Tuple[Optional[List[str]], bool, int]:
    """Extract guest lines from '-- TEST BEGIN' through '-- TEST END'.

    Returns ``(extracted_lines_or_None, saw_end_marker, stripped_runtime_line_count)``.
    """
    begin_idx: Optional[int] = None
    for idx, line in enumerate(log_lines):
        if line.startswith("-- TEST BEGIN"):
            begin_idx = idx
            break
    if begin_idx is None:
        return None, False, 0

    end_idx: Optional[int] = None
    for idx in range(begin_idx, len(log_lines)):
        if log_lines[idx].startswith("-- TEST END"):
            end_idx = idx
            break

    region = log_lines[begin_idx : (end_idx + 1 if end_idx is not None else len(log_lines))]
    kept: List[str] = []
    dropped = 0
    for line in region:
        if RUNTIME_LOG_RE.match(line):
            dropped += 1
        else:
            kept.append(line)
    return strip_trailing_blanks(kept), end_idx is not None, dropped


def diff_stats(expected: Sequence[str], actual: Sequence[str]) -> Tuple[int, Optional[Tuple[int, str, str]]]:
    matcher = difflib.SequenceMatcher(None, expected, actual, autojunk=False)
    changed = 0
    first: Optional[Tuple[int, str, str]] = None
    for tag, i1, i2, j1, j2 in matcher.get_opcodes():
        if tag == "equal":
            continue
        changed += max(i2 - i1, j2 - j1)
        if first is None:
            want = expected[i1] if i1 < i2 else "<EOF>"
            have = actual[j1] if j1 < j2 else "<EOF>"
            first = (i1 + 1, want, have)
    return changed, first


def discover_local_tests(corpus_dir: Path) -> List[TestSpec]:
    """Discover ps2autotests pairs already present on disk.

    Supports both:
      1. Flat layout: ``<corpus>/<name>/TEST.ELF`` + ``<corpus>/<name>/expected``
         (with optional ``SOURCE`` or ``path`` derived by replacing ``-`` with ``/``)
      2. Upstream tree layout: ``<corpus>/tests/<sub/dir/test>.elf`` + ``.expected``
    """
    specs: Dict[str, TestSpec] = {}
    if not corpus_dir.is_dir():
        return []

    # Upstream tree layout: <corpus>/tests/**/*.elf + .expected
    tests_root = corpus_dir / "tests"
    if tests_root.is_dir():
        for elf_path in sorted(tests_root.rglob("*.elf")):
            exp_path = elf_path.with_suffix(".expected")
            if not exp_path.is_file():
                continue
            rel = elf_path.relative_to(tests_root).with_suffix("").as_posix()
            name = rel.replace("/", "-")
            specs[name] = TestSpec(name=name, rel_path=rel, elf_path=elf_path, expected_path=exp_path)

    # Flat layout: <corpus>/<name>/TEST.ELF + expected
    for child in sorted(corpus_dir.iterdir()):
        if not child.is_dir() or child.name == "tests":
            continue
        elf_path = child / "TEST.ELF"
        exp_path = child / "expected"
        if not (elf_path.is_file() and exp_path.is_file()):
            continue
        rel = child.name.replace("-", "/")
        source_file = child / "SOURCE"
        if source_file.is_file():
            first_line = source_file.read_text(encoding="utf-8", errors="replace").splitlines()
            if first_line:
                m = re.search(r"tests/(\S+)", first_line[0])
                if m:
                    rel = m.group(1)
        specs.setdefault(
            child.name,
            TestSpec(name=child.name, rel_path=rel, elf_path=elf_path, expected_path=exp_path),
        )

    return sorted(specs.values(), key=lambda s: s.rel_path)


def filter_tests(tests: Sequence[TestSpec], patterns: Sequence[str]) -> List[TestSpec]:
    if not patterns:
        return list(tests)
    selected: List[TestSpec] = []
    for spec in tests:
        for raw in patterns:
            pat = raw.strip().replace("\\", "/").strip("/")
            if any(ch in pat for ch in "*?["):
                matched = fnmatch.fnmatch(spec.name, pat) or fnmatch.fnmatch(spec.rel_path, pat)
            else:
                matched = pat in (spec.name, spec.rel_path) or pat in spec.rel_path or pat in spec.name
            if matched:
                selected.append(spec)
                break
    return selected


def _http_get(url: str, retries: int = 3) -> bytes:
    headers = {"User-Agent": "PS2Recomp-Fixer-ps2autotests"}
    token = os.environ.get("GITHUB_TOKEN")
    if token and url.startswith("https://api.github.com/"):
        headers["Authorization"] = f"Bearer {token}"
    last_err: Optional[Exception] = None
    for attempt in range(retries):
        try:
            req = urllib.request.Request(url, headers=headers)
            with urllib.request.urlopen(req, timeout=60) as resp:
                return resp.read()
        except Exception as exc:
            last_err = exc
            if attempt + 1 < retries:
                time.sleep(1.0 + attempt)
    raise RuntimeError(f"failed to fetch {url}: {last_err}")


def fetch_pinned_corpus(corpus_dir: Path, commit: str, patterns: Sequence[str]) -> List[TestSpec]:
    """Explicit opt-in fetch of pinned unknownbrackets/ps2autotests binaries."""
    corpus_dir.mkdir(parents=True, exist_ok=True)
    cache = corpus_dir / f"manifest-{commit[:7]}.json"
    if cache.is_file():
        rel_paths: List[str] = json.loads(cache.read_text(encoding="utf-8"))
    else:
        api_url = f"https://api.github.com/repos/{UPSTREAM_REPO}/git/trees/{commit}?recursive=1"
        tree = json.loads(_http_get(api_url).decode("utf-8"))
        if tree.get("truncated"):
            raise RuntimeError("GitHub git tree response was truncated")
        blobs = {e["path"] for e in tree.get("tree", []) if e.get("type") == "blob"}
        rel_paths = sorted(
            p[len("tests/") : -len(".elf")]
            for p in blobs
            if p.startswith("tests/") and p.endswith(".elf") and (p[:-4] + ".expected") in blobs
        )
        cache.write_text(json.dumps(rel_paths, indent=2) + "\n", encoding="utf-8")

    license_dest = corpus_dir / "LICENSE.md"
    if not license_dest.is_file():
        license_dest.write_bytes(
            _http_get(f"https://raw.githubusercontent.com/{UPSTREAM_REPO}/{commit}/LICENSE.md")
        )

    candidates = [
        TestSpec(
            name=rel.replace("/", "-"),
            rel_path=rel,
            elf_path=corpus_dir / rel.replace("/", "-") / "TEST.ELF",
            expected_path=corpus_dir / rel.replace("/", "-") / "expected",
        )
        for rel in rel_paths
    ]
    chosen = filter_tests(candidates, patterns)
    missing = [s for s in chosen if not (s.elf_path.is_file() and s.expected_path.is_file())]

    def _download_one(spec: TestSpec) -> None:
        base = f"https://raw.githubusercontent.com/{UPSTREAM_REPO}/{commit}/tests/{spec.rel_path}"
        elf_bytes = _http_get(base + ".elf")
        exp_bytes = _http_get(base + ".expected")
        if not elf_bytes.startswith(b"\x7fELF"):
            raise RuntimeError(f"downloaded {spec.rel_path}.elf does not start with ELF magic")
        spec.elf_path.parent.mkdir(parents=True, exist_ok=True)
        spec.expected_path.write_bytes(exp_bytes)
        (spec.elf_path.parent / "SOURCE").write_text(
            f"{UPSTREAM_REPO} tests/{spec.rel_path} at {commit}\n", encoding="utf-8"
        )
        tmp_elf = spec.elf_path.with_suffix(".ELF.tmp")
        tmp_elf.write_bytes(elf_bytes)
        tmp_elf.replace(spec.elf_path)

    if missing:
        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
            list(pool.map(_download_one, missing))
    return discover_local_tests(corpus_dir)


def classify_run(
    spec: TestSpec,
    out_dir: Path,
    exit_code: Optional[int],
    timed_out: bool,
    elapsed_seconds: float,
    commit: str,
) -> Dict[str, object]:
    log_path = out_dir / "run.log"
    raw_log = log_path.read_bytes().decode("latin-1", errors="replace") if log_path.is_file() else ""
    log_lines = raw_log.replace("\r\n", "\n").replace("\r", "\n").split("\n")

    expected_raw = spec.expected_path.read_bytes().decode("latin-1", errors="replace")
    expected_lines = strip_trailing_blanks(expected_raw.replace("\r\n", "\n").replace("\r", "\n").split("\n"))

    extracted, complete, dropped = extract_guest_output(log_lines)

    test_out_path = out_dir / "test.out"
    test_diff_path = out_dir / "test.diff"
    if test_diff_path.is_file():
        test_diff_path.unlink()
    if extracted is not None:
        test_out_path.write_text("\n".join(extracted) + "\n", encoding="latin-1", newline="\n")
    elif test_out_path.is_file():
        test_out_path.unlink()

    result: Dict[str, object] = {
        "name": spec.name,
        "path": spec.rel_path,
        "commit": commit,
        "exit_code": exit_code,
        "timed_out": timed_out,
        "seconds": round(elapsed_seconds, 3),
        "expected_lines": len(expected_lines),
        "got_lines": len(extracted) if extracted is not None else 0,
        "dropped_runtime_lines": dropped,
    }

    if timed_out and extracted is None:
        result["status"] = "HANG"
        result["note"] = "timed out with no guest output"
    elif not timed_out and exit_code not in (0, None) and extracted is None:
        result["status"] = "FAIL"
        result["note"] = f"runner exited with code {exit_code} before -- TEST BEGIN"
    elif not complete:
        if extracted is None:
            note = "missing -- TEST BEGIN"
        else:
            last = extracted[-1][:60] if extracted else ""
            note = f"stopped after {len(extracted)}/{len(expected_lines)} lines (last: {last})"
        if timed_out:
            note += "; timed out"
        elif exit_code not in (0, None):
            note += f"; exit {exit_code}"
        result["status"] = "HANG"
        result["note"] = note
    else:
        assert extracted is not None
        diff_count, first = diff_stats(expected_lines, extracted)
        if diff_count == 0:
            result["status"] = "PASS"
            result["note"] = f"{len(expected_lines)} lines matched"
        else:
            unified = list(difflib.unified_diff(expected_lines, extracted, fromfile="expected", tofile="got", lineterm="", n=2))
            test_diff_path.write_text("\n".join(unified) + "\n", encoding="latin-1", newline="\n")
            result["status"] = "DIFF"
            result["differences"] = diff_count
            if first is not None:
                line_no, want, have = first
                result["note"] = (
                    f"{diff_count} line(s) differ; first at line {line_no}: "
                    f"want `{want.strip()[:50]}` got `{have.strip()[:50]}`"
                )
            else:
                result["note"] = f"{diff_count} line(s) differ"

    (out_dir / "result.json").write_text(json.dumps(result, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    return result


def _substitutions(spec: TestSpec, out_dir: Path) -> Dict[str, str]:
    return {
        "elf": str(spec.elf_path),
        "expected": str(spec.expected_path),
        "name": spec.name,
        "path": spec.rel_path,
        "out_dir": str(out_dir),
    }


def _template_command(template: str, subs: Dict[str, str]) -> List[str]:
    # Windows: non-POSIX splitting keeps backslashes in paths but also keeps the quotes around a token, which
    # would make a quoted executable path unstartable; drop one surrounding pair.
    tokens = shlex.split(template, posix=(os.name != "nt"))
    if os.name == "nt":
        tokens = [tok[1:-1] if len(tok) >= 2 and tok[0] == tok[-1] == '"' else tok for tok in tokens]
    return [tok.format(**subs) for tok in tokens]


def build_prepare_command(spec: TestSpec, out_dir: Path, prepare_cmd: Optional[str]) -> Optional[List[str]]:
    if not prepare_cmd:
        return None
    return _template_command(prepare_cmd, _substitutions(spec, out_dir))


def build_runner_command(
    spec: TestSpec,
    out_dir: Path,
    runner: Optional[str],
    runner_args: Sequence[str],
    runner_cmd: Optional[str],
) -> List[str]:
    subs = _substitutions(spec, out_dir)
    if runner:
        if runner_args:
            return [runner] + [arg.format(**subs) for arg in runner_args]
        return [runner, "--elf", str(spec.elf_path)]
    if runner_cmd:
        return _template_command(runner_cmd, subs)
    raise ValueError("either --runner or --runner-cmd is required to execute tests")


def _run_logged(cmd: Sequence[str], log_path: Path, timeout: float) -> Tuple[Optional[int], bool]:
    """Run cmd with stdout+stderr in log_path; returns (exit code, timed out)."""
    timed_out = False
    with log_path.open("wb") as log_file:
        try:
            proc = subprocess.Popen(list(cmd), stdout=log_file, stderr=subprocess.STDOUT)
        except OSError as exc:
            log_file.write(f"cannot start {cmd[0] if cmd else '<empty>'}: {exc}\n".encode("utf-8", "replace"))
            return 127, False
        try:
            exit_code: Optional[int] = proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            timed_out = True
            proc.terminate()
            try:
                exit_code = proc.wait(timeout=3.0)
            except subprocess.TimeoutExpired:
                proc.kill()
                exit_code = proc.wait()
    return exit_code, timed_out


def _write_prepare_failure(
    spec: TestSpec, out_dir: Path, exit_code: Optional[int], timed_out: bool, elapsed_seconds: float, commit: str
) -> Dict[str, object]:
    for stale in ("run.log", "test.out", "test.diff"):
        if (out_dir / stale).is_file():
            (out_dir / stale).unlink()
    note = "prepare command timed out" if timed_out else f"prepare command exited with code {exit_code}"
    result: Dict[str, object] = {
        "name": spec.name,
        "path": spec.rel_path,
        "commit": commit,
        "exit_code": exit_code,
        "timed_out": timed_out,
        "seconds": round(elapsed_seconds, 3),
        "expected_lines": 0,
        "got_lines": 0,
        "dropped_runtime_lines": 0,
        "status": "FAIL",
        "note": note + " (see prepare.log)",
    }
    (out_dir / "result.json").write_text(json.dumps(result, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    return result


def execute_one_test(
    spec: TestSpec,
    out_root: Path,
    runner: Optional[str],
    runner_args: Sequence[str],
    runner_cmd: Optional[str],
    timeout: float,
    commit: str,
    prepare_cmd: Optional[str] = None,
    prepare_timeout: float = 1800.0,
) -> Dict[str, object]:
    out_dir = out_root / spec.name
    out_dir.mkdir(parents=True, exist_ok=True)

    prepare = build_prepare_command(spec, out_dir, prepare_cmd)
    if prepare is not None:
        start = time.monotonic()
        code, timed_out = _run_logged(prepare, out_dir / "prepare.log", prepare_timeout)
        if timed_out or code != 0:
            return _write_prepare_failure(spec, out_dir, code, timed_out, time.monotonic() - start, commit)

    cmd = build_runner_command(spec, out_dir, runner, runner_args, runner_cmd)
    start = time.monotonic()
    exit_code, timed_out = _run_logged(cmd, out_dir / "run.log", timeout)
    elapsed = time.monotonic() - start
    return classify_run(spec, out_dir, exit_code, timed_out, elapsed, commit)


def write_summary(out_root: Path, specs: Sequence[TestSpec], commit: str) -> Tuple[str, Dict[str, int]]:
    results: List[Dict[str, object]] = []
    for spec in specs:
        res_file = out_root / spec.name / "result.json"
        if res_file.is_file():
            results.append(json.loads(res_file.read_text(encoding="utf-8")))

    counts = {st: sum(1 for r in results if r.get("status") == st) for st in STATUS_ORDER}
    total_sec = sum(float(r.get("seconds", 0.0)) for r in results)
    lines = [
        "# ps2autotests summary",
        "",
        f"Completed {len(results)} of {len(specs)} selected test(s): "
        + ", ".join(f"**{counts[st]} {st}**" for st in STATUS_ORDER)
        + ".",
        "",
        f"Pinned corpus: `{UPSTREAM_REPO}` @ `{commit[:7]}` (ISC). Sum of runtimes: {total_sec:.1f}s.",
        "",
        "| Test | Status | Note |",
        "|---|---|---|",
    ]
    for r in results:
        note = str(r.get("note", "")).replace("|", "\\|")
        lines.append(f"| `{r.get('path', r.get('name', '?'))}` | {r.get('status', '?')} | {note} |")
    lines.append("")
    markdown = "\n".join(lines)
    out_root.mkdir(parents=True, exist_ok=True)
    (out_root / "summary.md").write_text(markdown, encoding="utf-8", newline="\n")
    return markdown, counts


def compute_exit_code(
    out_root: Path,
    specs: Sequence[TestSpec],
    known_diffs: Sequence[str],
    no_fail: bool,
) -> int:
    if no_fail:
        return 0
    known = {normalize_test_path(item) for item in known_diffs}
    bad: List[str] = []
    for spec in specs:
        res_file = out_root / spec.name / "result.json"
        if not res_file.is_file():
            bad.append(f"{spec.rel_path}:MISSING")
            continue
        rec = json.loads(res_file.read_text(encoding="utf-8"))
        status = rec.get("status")
        if status in ("FAIL", "HANG"):
            bad.append(f"{spec.rel_path}:{status}")
        elif status == "DIFF" and spec.rel_path not in known:
            bad.append(f"{spec.rel_path}:DIFF")
    return 1 if bad else 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="PS2Recomp-Fixer offline-first ps2autotests harness (ISC corpus, explicit --fetch opt-in)."
    )
    parser.add_argument("patterns", nargs="*", help="Optional test name/path/glob filters.")
    parser.add_argument(
        "--dir",
        default="build/ps2autotests/corpus",
        help="Directory holding local ps2autotests fixtures (default: build/ps2autotests/corpus).",
    )
    parser.add_argument(
        "--out",
        default="build/ps2autotests/results",
        help="Output directory for run.log, result.json, test.diff, and summary.md.",
    )
    parser.add_argument("--commit", default=DEFAULT_COMMIT, help="Pinned unknownbrackets/ps2autotests commit.")
    parser.add_argument("--runner", help="Runner executable (invoked as '<runner> --elf {elf}' unless --runner-arg is given).")
    parser.add_argument(
        "--runner-arg",
        action="append",
        default=[],
        help="Argument template for --runner (placeholders: {elf}, {expected}, {name}, {path}, {out_dir}).",
    )
    parser.add_argument(
        "--runner-cmd",
        help="Alternative full command template with placeholders ({elf}, {expected}, {name}, {path}, {out_dir}).",
    )
    parser.add_argument(
        "--prepare-cmd",
        help="Command template run before each test to recompile and build a runner for {elf} (same placeholders; "
        "output in <out>/<name>/prepare.log; a non-zero exit marks the test FAIL).",
    )
    parser.add_argument(
        "--prepare-timeout",
        type=float,
        default=1800.0,
        help="Per-test timeout for --prepare-cmd in seconds (default: 1800).",
    )
    parser.add_argument("--timeout", type=float, default=120.0, help="Per-test timeout in seconds (default: 120).")
    parser.add_argument("--jobs", "-j", type=int, default=1, help="Parallel worker count (default: 1).")
    parser.add_argument("--list", action="store_true", help="List discovered tests and exit.")
    parser.add_argument("--fetch", action="store_true", help="Explicitly download missing pinned tests from GitHub.")
    parser.add_argument("--reclassify", action="store_true", help="Re-classify saved run.log files without re-running.")
    parser.add_argument("--summary", action="store_true", help="Rebuild summary.md from saved result.json files.")
    parser.add_argument(
        "--known-diff",
        action="append",
        default=[],
        help="Test path or name whose DIFF does not cause a non-zero exit code (repeatable).",
    )
    parser.add_argument("--no-fail", action="store_true", help="Always exit 0 regardless of test outcomes.")
    return parser


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    corpus_dir = Path(args.dir).resolve()
    out_root = Path(args.out).resolve()

    if args.fetch:
        all_specs = fetch_pinned_corpus(corpus_dir, args.commit, args.patterns)
    else:
        all_specs = discover_local_tests(corpus_dir)

    selected = filter_tests(all_specs, args.patterns)
    if args.list:
        for spec in selected:
            print(f"{spec.name:40s} {spec.rel_path}")
        return 0

    if not selected:
        print(f"error: no ps2autotests found in {corpus_dir} (pass --fetch to download pinned corpus)", file=sys.stderr)
        return 2

    if args.reclassify:
        for spec in selected:
            res_dir = out_root / spec.name
            res_file = res_dir / "result.json"
            if not (res_dir / "run.log").is_file():
                continue
            prev = json.loads(res_file.read_text(encoding="utf-8")) if res_file.is_file() else {}
            classify_run(
                spec,
                res_dir,
                exit_code=prev.get("exit_code", 0),
                timed_out=bool(prev.get("timed_out", False)),
                elapsed_seconds=float(prev.get("seconds", 0.0)),
                commit=str(prev.get("commit", args.commit)),
            )
        write_summary(out_root, selected, args.commit)
        return compute_exit_code(out_root, selected, args.known_diff, args.no_fail)

    if args.summary:
        write_summary(out_root, selected, args.commit)
        return compute_exit_code(out_root, selected, args.known_diff, args.no_fail)

    if args.fetch and not args.runner and not args.runner_cmd:
        return 0

    if not args.prepare_cmd:
        print(
            "note: no --prepare-cmd, so every test runs the same runner binary. PS2Recomp only runs code it was "
            "recompiled from: give a --prepare-cmd that recompiles and builds {elf}, or a runner command that does "
            "(tools/README.md).",
            file=sys.stderr,
        )
    out_root.mkdir(parents=True, exist_ok=True)
    workers = max(1, args.jobs)
    with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as pool:
        futs = [
            pool.submit(
                execute_one_test,
                spec,
                out_root,
                args.runner,
                args.runner_arg,
                args.runner_cmd,
                args.timeout,
                args.commit,
                args.prepare_cmd,
                args.prepare_timeout,
            )
            for spec in selected
        ]
        for fut in futs:
            res = fut.result()
            print(f"[{res['status']:4s}] {res['path']} ({res['seconds']:.2f}s) - {res['note']}")

    write_summary(out_root, selected, args.commit)
    return compute_exit_code(out_root, selected, args.known_diff, args.no_fail)


if __name__ == "__main__":
    raise SystemExit(main())
