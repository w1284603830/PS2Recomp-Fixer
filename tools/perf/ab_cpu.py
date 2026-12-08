"""A/B CPU comparison of two builds of a port, or one build on a simulated weak host (Windows).

  ab_cpu.py --workloads w.toml --workload battle --a old\\port.exe --b new\\port.exe [--pairs 4]
            [--sample-at 60] [--sample-seconds 40] [--cap 1.0 --cap-at 50] [--out ab-out]
  ab_cpu.py --workloads w.toml --workload battle --a port.exe --cap 1.0 --cap-at 50      (one build, weak host)

Each pair starts both builds suspended, binds each to its own half of the logical CPUs through a Job Object (the
affinity is read back), resumes them together and swaps the halves on every other pair, so both builds see the same
machine load and the same cores. From --sample-at host seconds on, tools/perf/thread_cpu_sample.py records the CPU
use of every named thread (GameThread, GS, IOP, audio, ...) of both processes for --sample-seconds; the "[fps]" lines
printed in that window (PS2_FPS / DOD_FPS) are averaged too. --cap C additionally gives each job a hard CPU-rate cap
of C logical CPUs from --cap-at on (as tools/perf/cpu_cap.py does), which approximates a slower machine.

The workload comes from the same file as PGO training (tools/pgo/pgo_train.py, docs/PGO.md): arguments, environment
and the exit-after limit. Give the window enough time to reach the content the workload is about. Builds that print
the same frame rate can still differ in CPU time: compare the threads, and run at least 4 pairs (2 per core half).
Lower CPU % for the same work means a faster build. Results go to <out>/ab-summary.json.

A build from before ps2_exit_after (base 2026-12-08), usually the one you ship today, cannot stop itself: name it with
--no-exit-after a (or b). It is stopped once the workload's exit_after_seconds have passed instead of being killed at
the timeout, and its run counts when the CPU window is full and it printed [fps] lines in the window (a stuck game
prints none).
"""
import argparse
import ctypes
import importlib.util
import json
import os
import re
import statistics
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
FPS = re.compile(r'\[fps\] field (\d+): ([\d.]+) game frames/s, ([\d.]+) fields/s')
CREATE_NO_WINDOW = 0x08000000
CREATE_SUSPENDED = 0x00000004


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


pgo = load('pgo_train', HERE.parent / 'pgo' / 'pgo_train.py')


# ------------------------------------------------------------------------------------------------- pure helpers

def parse_cpus(text):
    """'0-3,8,10-11' -> [0, 1, 2, 3, 8, 10, 11]"""
    cpus = set()
    for part in text.split(','):
        part = part.strip()
        if not part:
            continue
        if '-' in part:
            lo, hi = (int(x) for x in part.split('-', 1))
            if hi < lo:
                raise ValueError(f'bad CPU range {part!r}')
            cpus.update(range(lo, hi + 1))
        else:
            cpus.add(int(part))
    if not cpus or min(cpus) < 0 or max(cpus) > 63:
        raise ValueError(f'CPU list {text!r} must name logical CPUs 0..63')
    return sorted(cpus)


def default_halves(logical):
    half = max(1, logical // 2)
    return list(range(0, half)), list(range(half, min(logical, 2 * half)))


def fps_window(log_bytes, start, end):
    """Mean game frames/s and fields/s of the [fps] lines printed between two log offsets."""
    rows = [(float(m.group(2)), float(m.group(3)))
            for m in FPS.finditer(log_bytes[start:end].decode('utf-8', errors='replace'))]
    if not rows:
        return {'fps_lines': 0, 'game_fps': None, 'fields_per_s': None}
    return {'fps_lines': len(rows), 'game_fps': round(statistics.mean(r[0] for r in rows), 2),
            'fields_per_s': round(statistics.mean(r[1] for r in rows), 2)}


def thread_means(sample):
    """{thread name: mean CPU %} from a thread_cpu_sample.py result; threads sharing a name are added up."""
    out = {}
    for name, stats in sample.get('summary', {}).items():
        base = name.split('#', 1)[0]
        out[base] = round(out.get(base, 0.0) + float(stats.get('mean', 0.0)), 2)
    return out


def aggregate(pairs, label):
    runs = [p['runs'][label] for p in pairs if label in p['runs'] and p['runs'][label]['valid']]
    threads = {}
    for r in runs:
        for name, value in r['threads'].items():
            threads.setdefault(name, []).append(value)
    fps = [r['fps']['game_fps'] for r in runs if r['fps']['game_fps'] is not None]
    return {
        'valid_runs': len(runs),
        'threads': {k: {'mean': round(statistics.mean(v), 2), 'runs': v}
                    for k, v in sorted(threads.items(), key=lambda kv: -statistics.mean(kv[1]))},
        'game_fps': round(statistics.mean(fps), 2) if fps else None,
    }


def deltas(sum_a, sum_b):
    """B relative to A per thread, in percent of A's CPU (negative: B needs less CPU)."""
    out = {}
    for name, a in sum_a['threads'].items():
        b = sum_b['threads'].get(name)
        if b and a['mean'] > 0:
            out[name] = round(100.0 * (b['mean'] - a['mean']) / a['mean'], 2)
    return out


# ----------------------------------------------------------------------------------------------- Windows parts

class Limiter:
    """A Job Object holding one process: affinity always, an optional hard CPU-rate cap, both read back."""

    _cpu_cap = None

    def __init__(self, pid, cpus):
        if Limiter._cpu_cap is None:
            Limiter._cpu_cap = load('cpu_cap', HERE / 'cpu_cap.py')  # Windows only: kernel32 at import
        cc = Limiter._cpu_cap
        self.cc, self.k32 = cc, cc.k32
        self.mask = sum(1 << c for c in cpus)
        self.logical = os.cpu_count() or 1
        self.job = self.k32.CreateJobObjectW(None, None)
        cc.check(self.job, 'CreateJobObjectW')
        # SET_QUOTA | TERMINATE | SUSPEND_RESUME | SYNCHRONIZE
        self.proc = self.k32.OpenProcess(0x0100 | 0x0001 | 0x0800 | 0x00100000, False, pid)
        cc.check(self.proc, f'OpenProcess({pid})')
        cc.check(self.k32.AssignProcessToJobObject(self.job, self.proc), 'AssignProcessToJobObject')
        self.rate_active = False
        self.apply(0.0)

    def apply(self, cap):
        cc, k32 = self.cc, self.k32
        basic = cc.BASIC_LIMIT()
        basic.LimitFlags = cc.JOB_OBJECT_LIMIT_AFFINITY
        basic.Affinity = self.mask
        cc.check(k32.SetInformationJobObject(self.job, cc.JobObjectBasicLimitInformation, ctypes.byref(basic),
                                             ctypes.sizeof(basic)), 'SetInformationJobObject(affinity)')
        rate = cc.CPU_RATE()
        want = 0
        if cap > 0:
            rate.ControlFlags = cc.JOB_OBJECT_CPU_RATE_CONTROL_ENABLE | cc.JOB_OBJECT_CPU_RATE_CONTROL_HARD_CAP
            rate.CpuRate = want = max(1, min(10000, round(cap / self.logical * 10000)))
        if cap > 0 or self.rate_active:
            cc.check(k32.SetInformationJobObject(self.job, cc.JobObjectCpuRateControlInformation, ctypes.byref(rate),
                                                 ctypes.sizeof(rate)), 'SetInformationJobObject(cpu rate)')
            self.rate_active = cap > 0
        q_basic, q_rate, n = cc.BASIC_LIMIT(), cc.CPU_RATE(), ctypes.c_ulong(0)
        cc.check(k32.QueryInformationJobObject(self.job, cc.JobObjectBasicLimitInformation, ctypes.byref(q_basic),
                                               ctypes.sizeof(q_basic), ctypes.byref(n)), 'Query(affinity)')
        cc.check(k32.QueryInformationJobObject(self.job, cc.JobObjectCpuRateControlInformation, ctypes.byref(q_rate),
                                               ctypes.sizeof(q_rate), ctypes.byref(n)), 'Query(cpu rate)')
        if not (q_basic.LimitFlags & cc.JOB_OBJECT_LIMIT_AFFINITY) or q_basic.Affinity != self.mask:
            raise RuntimeError(f'affinity read back 0x{q_basic.Affinity:x}, wanted 0x{self.mask:x}')
        active = bool(q_rate.ControlFlags & cc.JOB_OBJECT_CPU_RATE_CONTROL_ENABLE)
        if active != (cap > 0) or (cap > 0 and q_rate.CpuRate != want):
            raise RuntimeError(f'CPU rate read back {q_rate.CpuRate if active else 0}, wanted {want}')
        return {'affinity': hex(self.mask), 'cpu_rate': want}

    def resume(self):
        ctypes.WinDLL('ntdll').NtResumeProcess(ctypes.c_void_p(self.proc))

    def close(self):
        self.k32.CloseHandle(ctypes.c_void_p(self.proc))
        self.k32.CloseHandle(self.job)


def run_pair(index, builds, train, w, a):
    pair_dir = Path(a.out) / f'pair_{index + 1}'
    runs = {}
    for label, exe, cpus in builds:
        run_dir = pair_dir / label
        run_dir.mkdir(parents=True, exist_ok=True)
        env = pgo.workload_env(dict(os.environ), train, w, None, run_dir)
        if a.fps_env:
            env.setdefault('PS2_FPS', '1')
        cmd = [exe] + [pgo.expand(x, run_dir) for x in train['args'] + w['args']]
        cwd = w['cwd'] or train['cwd'] or str(Path(exe).parent)
        so, se = open(run_dir / 'stdout.log', 'wb'), open(run_dir / 'stderr.log', 'wb')
        proc = subprocess.Popen(cmd, cwd=cwd, env=env, stdin=subprocess.DEVNULL, stdout=so, stderr=se,
                                creationflags=CREATE_NO_WINDOW | CREATE_SUSPENDED)
        try:
            limiter = Limiter(proc.pid, cpus)
        except Exception:
            proc.kill()
            raise
        old = label in a.no_exit_after_labels
        runs[label] = {'proc': proc, 'files': (so, se), 'dir': run_dir, 'cpus': cpus, 'limiter': limiter,
                       'caps': [], 'offsets': [0, 0], 'old': old, 'stopped': False,
                       'stop_at': (w['exit_after_seconds'] or w['timeout']) if old else None}
    for r in runs.values():
        r['limiter'].resume()
    t0 = time.monotonic()

    def wait_until(t):
        while time.monotonic() - t0 < t and any(r['proc'].poll() is None for r in runs.values()):
            time.sleep(0.2)

    capped = False
    if a.cap and a.cap_at <= a.sample_at:
        wait_until(a.cap_at)
        for r in runs.values():
            r['caps'].append({'t': round(time.monotonic() - t0, 2), **r['limiter'].apply(a.cap)})
        capped = True
    wait_until(a.sample_at)
    samplers = {}
    for label, r in runs.items():
        r['offsets'][0] = (r['dir'] / 'stderr.log').stat().st_size
        if r['proc'].poll() is None:
            samplers[label] = subprocess.Popen(
                [sys.executable, str(HERE / 'thread_cpu_sample.py'), str(r['proc'].pid), str(a.sample_seconds),
                 str(r['dir'] / 'thread_cpu.json'), '--interval', '1.0'],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, creationflags=CREATE_NO_WINDOW)
    if a.cap and not capped:
        wait_until(a.cap_at)
        for r in runs.values():
            r['caps'].append({'t': round(time.monotonic() - t0, 2), **r['limiter'].apply(a.cap)})
    for s in samplers.values():
        s.wait()
    for r in runs.values():
        r['offsets'][1] = (r['dir'] / 'stderr.log').stat().st_size
    deadline = w['timeout']
    while time.monotonic() - t0 < deadline and any(r['proc'].poll() is None for r in runs.values()):
        now = time.monotonic() - t0
        for r in runs.values():
            if r['old'] and now >= r['stop_at'] and r['proc'].poll() is None:
                pgo.kill_tree(r['proc'])  # --no-exit-after: the build cannot stop itself
                r['stopped'] = True
        time.sleep(0.2)
    out = {}
    for label, r in runs.items():
        killed = r['proc'].poll() is None
        if killed:
            pgo.kill_tree(r['proc'])
        for f in r['files']:
            f.close()
        r['limiter'].close()
        log = (r['dir'] / 'stderr.log').read_bytes()
        sample_path = r['dir'] / 'thread_cpu.json'
        sample = json.loads(sample_path.read_text(encoding='utf-8')) if sample_path.is_file() else {}
        rows = len(sample.get('rows', []))
        exit_line = pgo.EXIT_LINE.encode() in log
        fps = fps_window(log, *r['offsets'])
        problems = []
        if rows < max(1, int(0.8 * a.sample_seconds)):
            problems.append(f'only {rows} CPU samples (the run ended or was not running during the window)')
        if r['old']:
            if not fps['fps_lines']:
                problems.append('no [fps] lines in the window (a build stopped from outside needs them to show it ran)')
        elif w['require_exit_after'] and not exit_line:
            problems.append('no clean exit-after stop')
        if killed:
            problems.append('killed at the timeout')
        out[label] = {
            'exe': str(next(e for l, e, _ in builds if l == label)),
            'cpus': r['cpus'],
            'caps': r['caps'],
            'exit_code': r['proc'].returncode,
            'threads': thread_means(sample),
            'fps': fps,
            'stopped_from_outside': r['stopped'],
            'valid': not problems,
            'problems': problems,
        }
    return {'pair': index + 1, 'runs': out}


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    p.add_argument('--workloads', required=True, help='workload file (tools/pgo/pgo_train.py format)')
    p.add_argument('--workload', required=True, help='the workload id to run')
    p.add_argument('--a', required=True, help='baseline exe')
    p.add_argument('--b', default='', help='candidate exe (leave out for a single-build weak-host run)')
    p.add_argument('--label-a', default='A')
    p.add_argument('--label-b', default='B')
    p.add_argument('--pairs', type=int, default=4, help='pairs (cores swap on every other pair)')
    p.add_argument('--cpus-a', default='', help='logical CPUs for A on odd pairs, e.g. 0-5 (default: first half)')
    p.add_argument('--cpus-b', default='', help='logical CPUs for B on odd pairs (default: second half)')
    p.add_argument('--sample-at', type=float, default=60.0, help='host seconds after start')
    p.add_argument('--sample-seconds', type=float, default=30.0)
    p.add_argument('--cap', type=float, default=0.0, help='hard CPU-rate cap in logical CPUs (0: none)')
    p.add_argument('--cap-at', type=float, default=0.0, help='host seconds after start for --cap')
    p.add_argument('--no-fps-env', dest='fps_env', action='store_false', help='do not set PS2_FPS=1')
    p.add_argument('--no-exit-after', action='append', choices=('a', 'b'), default=[],
                   help='this build predates ps2_exit_after and cannot stop itself (see above)')
    p.add_argument('--out', default='ab-out')
    a = p.parse_args(argv)
    if os.name != 'nt':
        print('ab_cpu.py needs Windows (Job Objects)', file=sys.stderr)
        return 2
    try:
        train, workloads = pgo.load_workloads(a.workloads)
    except pgo.TrainError as e:
        print(f'ab_cpu.py: {e}', file=sys.stderr)
        return 2
    w = next((x for x in workloads if x['id'] == a.workload), None)
    if w is None:
        print(f'ab_cpu.py: no workload "{a.workload}" in {a.workloads}', file=sys.stderr)
        return 2
    if a.sample_at + a.sample_seconds >= w['timeout']:
        print(f"ab_cpu.py: the sampling window ends after the workload's timeout ({w['timeout']:g} s)", file=sys.stderr)
        return 2
    a.no_exit_after_labels = {a.label_a if x == 'a' else a.label_b for x in a.no_exit_after}
    if a.no_exit_after:
        stop_at = w['exit_after_seconds'] or w['timeout']
        if a.sample_at + a.sample_seconds >= stop_at:
            print(f'ab_cpu.py: the sampling window ends after the {stop_at:g} s at which a --no-exit-after build is '
                  'stopped', file=sys.stderr)
            return 2
        if 'b' in a.no_exit_after and not a.b:
            print('ab_cpu.py: --no-exit-after b without --b', file=sys.stderr)
            return 2
    logical = os.cpu_count() or 1
    half_a, half_b = default_halves(logical)
    cpus_a = parse_cpus(a.cpus_a) if a.cpus_a else half_a
    cpus_b = parse_cpus(a.cpus_b) if a.cpus_b else half_b
    if set(cpus_a) & set(cpus_b):
        print('ab_cpu.py: --cpus-a and --cpus-b overlap', file=sys.stderr)
        return 2
    exe_a = str(Path(a.a).resolve())
    exe_b = str(Path(a.b).resolve()) if a.b else ''
    Path(a.out).mkdir(parents=True, exist_ok=True)
    pairs = []
    for i in range(a.pairs):
        sa, sb = (cpus_a, cpus_b) if i % 2 == 0 else (cpus_b, cpus_a)
        builds = [(a.label_a, exe_a, sa)] + ([(a.label_b, exe_b, sb)] if exe_b else [])
        pair = run_pair(i, builds, train, w, a)
        pairs.append(pair)
        line = '; '.join(f"{label} GameThread {r['threads'].get('GameThread', '?')}% fps {r['fps']['game_fps']}"
                         + ('' if r['valid'] else f" INVALID ({'; '.join(r['problems'])})")
                         for label, r in pair['runs'].items())
        print(f'pair {i + 1}/{a.pairs}: {line}', flush=True)
    summary = {a.label_a: aggregate(pairs, a.label_a)}
    if exe_b:
        summary[a.label_b] = aggregate(pairs, a.label_b)
        summary['cpu_delta_pct_b_vs_a'] = deltas(summary[a.label_a], summary[a.label_b])
    result = {'workload': w['id'], 'logical_cpus': logical, 'cpus': [cpus_a, cpus_b], 'cap': a.cap,
              'cap_at': a.cap_at, 'sample_at': a.sample_at, 'sample_seconds': a.sample_seconds,
              'summary': summary, 'pairs': pairs}
    (Path(a.out) / 'ab-summary.json').write_text(json.dumps(result, indent=2), encoding='utf-8')
    print(json.dumps(summary, indent=2))
    valid = [summary[k]['valid_runs'] for k in (a.label_a, a.label_b) if k in summary]
    return 0 if min(valid) == a.pairs else 1


if __name__ == '__main__':
    sys.exit(main())
