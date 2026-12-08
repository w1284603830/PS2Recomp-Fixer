"""Profile-guided optimisation (PGO) training for a PS2Recomp-Fixer port: run the workloads, merge, report, check.

  pgo_train.py run    --workloads pgo_workloads.toml [--exe <instrumented exe>] [--out <dir>] [--only id,id]
  pgo_train.py merge  --out <dir> [--profdata <file>] [--allow-partial]
  pgo_train.py report --profdata <file> [--topn 30]
  pgo_train.py check  --build-log <log> [--fail-above <percent>]

The whole loop (docs/PGO.md):
  1. build_all.ps1 -Toolchain clang -Pgo generate      instrumented build (writes counters at exit)
  2. pgo_train.py run                                  play each workload hidden, one .profraw per workload
  3. pgo_train.py merge                                one .profdata, weighted per workload
  4. build_all.ps1 -Toolchain clang -Pgo use -PgoProfile <dir>\\merged.profdata
  5. pgo_train.py check (build_all.ps1 runs it)        how much of the profile still matches the source

`run` reads a TOML workload file (examples/pgo/pgo_workloads.example.toml; Python 3.11+, or the same keys as JSON on
older Python). Each workload is one hidden run of the instrumented port that ends by itself through
PS2_EXIT_AFTER_SECONDS / PS2_EXIT_AFTER_FIELDS, so the runner's exit path writes the profile (ps2x::pgoFlush). A run
that has to be killed leaves no profile and is reported as failed. `run` writes <out>/pgo-train-receipt.json, which
`merge` reads. Nothing here changes the game's own files: give every workload its own save and cache folders through
its arguments or environment (the {run_dir} placeholder expands to the workload's run folder).

llvm-profdata comes from --llvm-dir, $PS2X_LLVM_DIR, PATH, then C:\\Program Files\\LLVM. It must be the same LLVM
version as the clang-cl that built the instrumented exe: .profraw files are version-specific.
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import time
from pathlib import Path

RECEIPT = 'pgo-train-receipt.json'
CREATE_NO_WINDOW = 0x08000000 if os.name == 'nt' else 0
# Cleared from the inherited environment unless a workload sets them: a run must not pick up the caller's switches.
DEFAULT_CLEAR_PREFIXES = ('PS2_', 'DOD_')
EXIT_LINE = '[run] exit-after:'
PGO_WRITTEN = '[pgo] training profile written'
PGO_NOT_WRITTEN = '[pgo] training profile NOT written'


class TrainError(Exception):
    pass


# ---------------------------------------------------------------------------------------------------------------- input

def load_workloads(path):
    """Returns (train settings, [workloads]) from a .toml (Python 3.11+) or .json file, validated."""
    path = Path(path)
    text = path.read_text(encoding='utf-8')
    if path.suffix.lower() == '.json':
        data = json.loads(text)
    else:
        try:
            import tomllib
        except ImportError:
            raise TrainError(f'{path}: reading TOML needs Python 3.11 or later (or write the same keys as .json)')
        try:
            data = tomllib.loads(text)
        except tomllib.TOMLDecodeError as e:
            raise TrainError(f'{path}: {e}')
    return validate(data, path.parent.resolve())


def _str_list(value, where):
    if value is None:
        return []
    if not isinstance(value, list) or not all(isinstance(v, (str, int, float)) for v in value):
        raise TrainError(f'{where}: expected a list of strings')
    return [str(v) for v in value]


def _str_map(value, where):
    if value is None:
        return {}
    if not isinstance(value, dict) or not all(isinstance(v, (str, int, float)) for v in value.values()):
        raise TrainError(f'{where}: expected a table of strings')
    return {str(k): str(v) for k, v in value.items()}


def _number(value, where, integer=False, minimum=0.0):
    if value is None:
        return None
    if isinstance(value, bool) or not isinstance(value, (int, float)) or (integer and not isinstance(value, int)):
        raise TrainError(f'{where}: expected {"an integer" if integer else "a number"}')
    if value <= minimum:
        raise TrainError(f'{where}: must be greater than {minimum:g}')
    return value


def validate(data, base):
    if not isinstance(data, dict):
        raise TrainError('the workload file must be a table')
    unknown = set(data) - {'train', 'workload'}
    if unknown:
        raise TrainError(f'unknown top-level keys: {", ".join(sorted(unknown))}')
    t = data.get('train', {})
    if not isinstance(t, dict):
        raise TrainError('[train] must be a table')
    known_train = {'exe', 'cwd', 'args', 'env', 'timeout_margin', 'min_workloads', 'clear_env_prefixes'}
    unknown = set(t) - known_train
    if unknown:
        raise TrainError(f'[train]: unknown keys: {", ".join(sorted(unknown))}')
    train = {
        'exe': str(base / t['exe']) if t.get('exe') else '',
        'cwd': str(base / t['cwd']) if t.get('cwd') else '',
        'args': _str_list(t.get('args'), '[train] args'),
        'env': _str_map(t.get('env'), '[train.env]'),
        'timeout_margin': _number(t.get('timeout_margin', 60), '[train] timeout_margin', minimum=-1e-9),
        'min_workloads': _number(t.get('min_workloads', 1), '[train] min_workloads', integer=True, minimum=0),
        'clear_env_prefixes': _str_list(t.get('clear_env_prefixes', list(DEFAULT_CLEAR_PREFIXES)),
                                        '[train] clear_env_prefixes'),
    }
    items = data.get('workload')
    if not isinstance(items, list) or not items:
        raise TrainError('at least one [[workload]] is required')
    known = {'id', 'description', 'exit_after_seconds', 'exit_after_fields', 'timeout', 'weight', 'args', 'env', 'cwd',
             'require_exit_after'}
    seen = set()
    workloads = []
    for i, w in enumerate(items):
        where = f'[[workload]] #{i + 1}'
        if not isinstance(w, dict):
            raise TrainError(f'{where}: must be a table')
        unknown = set(w) - known
        if unknown:
            raise TrainError(f'{where}: unknown keys: {", ".join(sorted(unknown))}')
        wid = w.get('id')
        if not isinstance(wid, str) or not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9_.-]{0,63}', wid):
            raise TrainError(f'{where}: id must be 1-64 letters, digits, "_", "-" or "." (it names files)')
        where = f'workload "{wid}"'
        if wid in seen:
            raise TrainError(f'{where}: duplicate id')
        seen.add(wid)
        seconds = _number(w.get('exit_after_seconds'), f'{where} exit_after_seconds')
        fields = _number(w.get('exit_after_fields'), f'{where} exit_after_fields', integer=True)
        timeout = _number(w.get('timeout'), f'{where} timeout')
        require_exit = w.get('require_exit_after', True)
        if not isinstance(require_exit, bool):
            raise TrainError(f'{where}: require_exit_after must be true or false')
        if require_exit and not (seconds or fields):
            raise TrainError(f'{where}: set exit_after_seconds or exit_after_fields (or require_exit_after = false '
                             'for a program that ends by itself, with a timeout)')
        if not (seconds or fields or timeout):
            raise TrainError(f'{where}: a run without an exit-after limit needs a timeout')
        if timeout is None:
            # Guest fields advance more slowly than real time when an instrumented build cannot keep up.
            timeout = (seconds if seconds else fields / 50.0 * 2.0) + train['timeout_margin']
        workloads.append({
            'id': wid,
            'description': str(w.get('description', '')),
            'exit_after_seconds': seconds,
            'exit_after_fields': fields,
            'timeout': float(timeout),
            'weight': _number(w.get('weight', 1), f'{where} weight', integer=True, minimum=0),
            'args': _str_list(w.get('args'), f'{where} args'),
            'env': _str_map(w.get('env'), f'{where} env'),
            'cwd': str(base / w['cwd']) if w.get('cwd') else '',
            'require_exit_after': require_exit,
        })
    return train, workloads


# ---------------------------------------------------------------------------------------------------------------- tools

PINNED_LLVM = Path(__file__).resolve().parents[2] / 'third_party' / '_llvm' / 'llvm-23.1.5'  # tools/fetch_llvm.py


def find_llvm_tool(name, llvm_dir=''):
    exe = name + ('.exe' if os.name == 'nt' else '')
    roots = [llvm_dir, os.environ.get('PS2X_LLVM_DIR', ''), str(PINNED_LLVM)]
    for root in roots:
        if root:
            p = Path(root) / 'bin' / exe
            if p.is_file():
                return str(p)
    found = shutil.which(name)
    if found:
        return found
    if os.name == 'nt':
        p = Path(r'C:\Program Files\LLVM\bin') / exe
        if p.is_file():
            return str(p)
    raise TrainError(f'{name} not found: run python tools/fetch_llvm.py, or pass --llvm-dir <LLVM root> or set '
                     'PS2X_LLVM_DIR')


def tool_version(tool):
    r = subprocess.run([tool, '--version'], capture_output=True, text=True, creationflags=CREATE_NO_WINDOW)
    m = re.search(r'LLVM version (\S+)', r.stdout) or re.search(r'version (\S+)', r.stdout)
    return m.group(1) if m else (r.stdout.strip().splitlines() or ['?'])[0]


def instrumented(exe):
    """True when exe carries LLVM instrumentation counters: COFF section .lprfc (PE), else the ELF/Mach-O names."""
    data = Path(exe).read_bytes()
    if data[:2] == b'MZ' and len(data) >= 0x40:
        pe = struct.unpack_from('<I', data, 0x3C)[0]
        if data[pe:pe + 4] == b'PE\0\0':
            count = struct.unpack_from('<H', data, pe + 6)[0]
            opt = struct.unpack_from('<H', data, pe + 20)[0]
            table = pe + 24 + opt
            names = {data[table + 40 * i:table + 40 * i + 8].rstrip(b'\0') for i in range(count)}
            return b'.lprfc' in names
    return b'__llvm_prf_cnts' in data


def sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for block in iter(lambda: f.read(1 << 20), b''):
            h.update(block)
    return h.hexdigest()


# ----------------------------------------------------------------------------------------------------------------- run

def expand(value, run_dir):
    return value.replace('{run_dir}', str(run_dir))


def workload_env(base_env, train, w, profile_pattern, run_dir):
    """The environment of one run: the caller's minus the cleared prefixes, then [train.env], the workload's env and
    its exit-after limit. profile_pattern None: no LLVM_PROFILE_FILE (tools/perf/ab_cpu.py runs normal builds)."""
    prefixes = tuple(train['clear_env_prefixes'])
    env = {k: v for k, v in base_env.items()
           if not (prefixes and k.upper().startswith(tuple(p.upper() for p in prefixes)))
           and k.upper() != 'LLVM_PROFILE_FILE'}
    for source in (train['env'], w['env']):
        env.update({k: expand(v, run_dir) for k, v in source.items()})
    for name in ('PS2_EXIT_AFTER_SECONDS', 'PS2_EXIT_AFTER_FIELDS', 'DOD_EXIT_AFTER_SECONDS', 'DOD_EXIT_AFTER_FIELDS'):
        env.pop(name, None)
    if w['exit_after_seconds']:
        env['PS2_EXIT_AFTER_SECONDS'] = f"{w['exit_after_seconds']:g}"
    if w['exit_after_fields']:
        env['PS2_EXIT_AFTER_FIELDS'] = str(w['exit_after_fields'])
    if profile_pattern is not None:
        env['LLVM_PROFILE_FILE'] = profile_pattern
    return env


def kill_tree(proc):
    if os.name == 'nt':
        subprocess.call(['taskkill', '/T', '/F', '/PID', str(proc.pid)], stdout=subprocess.DEVNULL,
                        stderr=subprocess.DEVNULL, creationflags=CREATE_NO_WINDOW)
    else:
        proc.kill()
    try:
        proc.wait(timeout=30)
    except subprocess.TimeoutExpired:
        pass


def run_workload(exe, train, w, out):
    run_dir = out / 'runs' / w['id']
    if run_dir.exists():
        shutil.rmtree(run_dir)
    run_dir.mkdir(parents=True)
    raw_dir = out / 'profraw'
    raw_dir.mkdir(parents=True, exist_ok=True)
    for old in raw_dir.glob(f"{w['id']}-*.profraw"):
        old.unlink()
    env = workload_env(dict(os.environ), train, w, str(raw_dir / f"{w['id']}-%p.profraw"), run_dir)
    cmd = [exe] + [expand(a, run_dir) for a in train['args'] + w['args']]
    cwd = w['cwd'] or train['cwd'] or str(Path(exe).parent)
    started = time.monotonic()
    with open(run_dir / 'stdout.log', 'wb') as so, open(run_dir / 'stderr.log', 'wb') as se:
        proc = subprocess.Popen(cmd, cwd=cwd, env=env, stdin=subprocess.DEVNULL, stdout=so, stderr=se,
                                creationflags=CREATE_NO_WINDOW)
        try:
            rc = proc.wait(timeout=w['timeout'])
            timed_out = False
        except subprocess.TimeoutExpired:
            kill_tree(proc)
            rc = proc.returncode
            timed_out = True
    wall = time.monotonic() - started
    log = (run_dir / 'stderr.log').read_text(encoding='utf-8', errors='replace')
    log += (run_dir / 'stdout.log').read_text(encoding='utf-8', errors='replace')
    raws = sorted(p for p in raw_dir.glob(f"{w['id']}-*.profraw") if p.stat().st_size > 0)
    reached = next((line.strip() for line in log.splitlines() if EXIT_LINE in line and 'reached' in line), '')
    problems = []
    if timed_out:
        problems.append(f"killed after the {w['timeout']:g} s timeout (no clean exit, so no profile)")
    if w['require_exit_after'] and not timed_out and not reached:
        problems.append('ended before its exit-after limit (crash, error, or the port does not support '
                        'PS2_EXIT_AFTER_*: see stderr.log)')
    if PGO_NOT_WRITTEN in log:
        problems.append('the runner could not write the profile (LLVM_PROFILE_FILE folder?)')
    if not raws:
        problems.append('no profile written: is the exe a -Pgo generate build, and does its runner call '
                        'ps2x::pgoFlush() before std::_Exit?')
    return {
        'id': w['id'],
        'description': w['description'],
        'weight': w['weight'],
        'ok': not problems,
        'problems': problems,
        'exit_code': rc,
        'timed_out': timed_out,
        'wall_seconds': round(wall, 2),
        'exit_after': reached,
        'pgo_flush_line': PGO_WRITTEN in log,
        'profraw': [str(p) for p in raws],
        'profraw_bytes': sum(p.stat().st_size for p in raws),
        'run_dir': str(run_dir),
    }


def cmd_run(a):
    train, workloads = load_workloads(a.workloads)
    exe = a.exe or train['exe']
    if not exe:
        raise TrainError('no exe: set [train] exe in the workload file or pass --exe')
    exe = str(Path(exe).resolve())
    if not Path(exe).is_file():
        raise TrainError(f'exe not found: {exe}')
    if not a.skip_instrumented_check and not instrumented(exe):
        raise TrainError(f'{exe} has no instrumentation counters: build it with build_all.ps1 -Toolchain clang '
                         '-Pgo generate (or PS2X_PGO=GENERATE), not a normal or -Pgo use build')
    if a.only:
        wanted = [s.strip() for s in a.only.split(',') if s.strip()]
        missing = sorted(set(wanted) - {w['id'] for w in workloads})
        if missing:
            raise TrainError(f'--only: unknown workload(s): {", ".join(missing)}')
        workloads = [w for w in workloads if w['id'] in wanted]
    out = Path(a.out).resolve()
    out.mkdir(parents=True, exist_ok=True)
    if a.dry_run:
        for w in workloads:
            env = workload_env({}, train, w, str(out / 'profraw' / f"{w['id']}-%p.profraw"), out / 'runs' / w['id'])
            print(json.dumps({'id': w['id'], 'cmd': [exe] + train['args'] + w['args'], 'timeout': w['timeout'],
                              'env': env}, indent=2))
        return 0
    receipt_path = out / RECEIPT
    previous = {}
    if a.only and receipt_path.is_file():
        previous = {r['id']: r for r in json.loads(receipt_path.read_text(encoding='utf-8')).get('workloads', [])}
    results = dict(previous)
    for w in workloads:
        print(f"== {w['id']}: {w['description'] or 'workload'} (timeout {w['timeout']:g} s)", flush=True)
        r = run_workload(exe, train, w, out)
        results[w['id']] = r
        state = 'ok' if r['ok'] else 'FAILED'
        print(f"   {state}: exit {r['exit_code']}, {r['wall_seconds']:g} s, {r['exit_after'] or 'no exit-after line'}, "
              f"{len(r['profraw'])} profile(s) {r['profraw_bytes']} bytes", flush=True)
        for p in r['problems']:
            print(f'   - {p}', flush=True)
    receipt = {
        'tool': 'pgo_train.py',
        'created': time.strftime('%Y-%m-%dT%H:%M:%S'),
        'workload_file': str(Path(a.workloads).resolve()),
        'exe': exe,
        'exe_sha256': sha256(exe),
        'min_workloads': train['min_workloads'],
        'workloads': list(results.values()),
    }
    receipt_path.write_text(json.dumps(receipt, indent=2), encoding='utf-8')
    failed = [r['id'] for r in results.values() if not r['ok']]
    print(f'receipt: {receipt_path}')
    if failed:
        print(f'{len(failed)} workload(s) failed: {", ".join(failed)}', file=sys.stderr)
        return 1
    return 0


# --------------------------------------------------------------------------------------------------------------- merge

def merge_inputs(receipt, allow_partial):
    good = [r for r in receipt['workloads'] if r['ok'] and r['profraw']]
    bad = [r['id'] for r in receipt['workloads'] if not (r['ok'] and r['profraw'])]
    if bad and not allow_partial:
        raise TrainError(f'workload(s) without a usable profile: {", ".join(bad)} (rerun them with run --only, or '
                         'merge --allow-partial to leave them out)')
    if len(good) < max(1, receipt.get('min_workloads', 1)):
        raise TrainError(f'{len(good)} usable workload(s), the workload file asks for at least '
                         f'{receipt.get("min_workloads", 1)}')
    args = []
    for r in good:
        for p in r['profraw']:
            if not Path(p).is_file():
                raise TrainError(f'profile missing: {p}')
            args.append(f"-weighted-input={r['weight']},{p}")
    return args, [r['id'] for r in good], bad


def cmd_merge(a):
    out = Path(a.out).resolve()
    receipt_path = out / RECEIPT
    if not receipt_path.is_file():
        raise TrainError(f'{receipt_path} not found: run "pgo_train.py run" first')
    receipt = json.loads(receipt_path.read_text(encoding='utf-8'))
    inputs, used, left_out = merge_inputs(receipt, a.allow_partial)
    profdata = Path(a.profdata).resolve() if a.profdata else out / 'merged.profdata'
    tool = find_llvm_tool('llvm-profdata', a.llvm_dir)
    r = subprocess.run([tool, 'merge', '-o', str(profdata)] + inputs, capture_output=True, text=True,
                       creationflags=CREATE_NO_WINDOW)
    if r.returncode != 0:
        raise TrainError(f'llvm-profdata merge failed:\n{r.stdout}{r.stderr}')
    summary = subprocess.run([tool, 'show', '--detailed-summary', str(profdata)], capture_output=True, text=True,
                             creationflags=CREATE_NO_WINDOW)
    (out / 'merged-summary.txt').write_text(summary.stdout, encoding='utf-8')
    receipt['merge'] = {
        'created': time.strftime('%Y-%m-%dT%H:%M:%S'),
        'llvm_profdata': tool,
        'llvm_version': tool_version(tool),
        'profdata': str(profdata),
        'profdata_bytes': profdata.stat().st_size,
        'profdata_sha256': sha256(profdata),
        'workloads': used,
        'left_out': left_out,
    }
    receipt_path.write_text(json.dumps(receipt, indent=2), encoding='utf-8')
    print(f'merged {len(used)} workload(s) into {profdata} ({profdata.stat().st_size} bytes)'
          + (f'; left out: {", ".join(left_out)}' if left_out else ''))
    totals = parse_summary(summary.stdout)
    if totals:
        print('  ' + ', '.join(f'{k}: {v}' for k, v in totals.items()))
    print(f'next: build_all.ps1 -Part ps2recomp -Toolchain clang -Pgo use -PgoProfile "{profdata}"')
    return 0


# -------------------------------------------------------------------------------------------------------------- report

def parse_summary(text):
    keys = {'Total functions': 'functions', 'Maximum function count': 'max function count',
            'Maximum internal block count': 'max block count'}
    found = {}
    for line in text.splitlines():
        k, _, v = line.partition(':')
        if k.strip() in keys and v.strip():
            found[keys[k.strip()]] = v.strip()
    return found


def parse_topn(text):
    """[(name, max count)] from the "Top N functions with the largest internal block counts" list of show --topn."""
    return [(m.group(1), int(m.group(2))) for m in re.finditer(r'^\s+(\S+), max count = (\d+)\s*$', text, re.M)]


def split_profile_name(name):
    """'unit.cpp:?f@@YAXXZ' (a file-local function) -> ('unit.cpp', '?f@@YAXXZ'); global names have no unit."""
    m = re.match(r'^([^:?]+):(\?.*)$', name)
    return (m.group(1), m.group(2)) if m else ('', name)


def demangle(names, llvm_dir):
    """{mangled: readable} for MSVC-mangled names (?...) through llvm-undname when it is there."""
    msvc = sorted({n for n in names if n.startswith('?')})
    if not msvc:
        return {}
    try:
        tool = find_llvm_tool('llvm-undname', llvm_dir)
    except TrainError:
        return {}
    r = subprocess.run([tool], input='\n'.join(msvc) + '\n', capture_output=True, text=True,
                       creationflags=CREATE_NO_WINDOW)
    # llvm-undname echoes each input line, then prints its demangled form (or "error: ...") and a blank line.
    lines = [l.strip() for l in r.stdout.splitlines() if l.strip()]
    wanted = set(msvc)
    pairs = {}
    for i, line in enumerate(lines[:-1]):
        if line in wanted and lines[i + 1] not in wanted and not lines[i + 1].startswith('error'):
            pairs[line] = lines[i + 1]
    return pairs


def cmd_report(a):
    profdata = Path(a.profdata)
    if not profdata.is_file():
        raise TrainError(f'{profdata} not found')
    tool = find_llvm_tool('llvm-profdata', a.llvm_dir)
    r = subprocess.run([tool, 'show', '--detailed-summary', f'--topn={a.topn}', str(profdata)], capture_output=True,
                       text=True, creationflags=CREATE_NO_WINDOW)
    if r.returncode != 0:
        raise TrainError(f'llvm-profdata show failed:\n{r.stdout}{r.stderr}')
    totals = parse_summary(r.stdout)
    print(f'{profdata} ({profdata.stat().st_size} bytes, LLVM {tool_version(tool)})')
    for k, v in totals.items():
        print(f'  {k}: {v}')
    hot = parse_topn(r.stdout)
    if hot:
        names = demangle([split_profile_name(n)[1] for n, _ in hot], a.llvm_dir)
        print(f'  hottest {len(hot)} functions (largest block count):')
        for name, count in hot:
            unit, mangled = split_profile_name(name)
            print(f'    {count:>16,}  {names.get(mangled, mangled)}' + (f'  [{unit}]' if unit else ''))
    else:
        print(r.stdout)
    print('See docs/PGO.md, "Reading the report": the hot list should match what the workloads played.')
    return 0


# --------------------------------------------------------------------------------------------------------------- check

OUT_OF_DATE = re.compile(r'profile data may be out of date: of (\d+) functions?, (\d+) (?:has|have) mismatched data')
MISSING = re.compile(r'profile data may be incomplete: of (\d+) functions?, (\d+) (?:has|have) no data')
UNPROFILED = re.compile(r'no profile data available for file "([^"]+)"')
BUILDING = re.compile(r'Building (?:CXX|C) object (\S+)')
CANNOT_READ = re.compile(r"error in reading profile|could not read profile|cannot open file .*\.profdata", re.I)


def check_log(text):
    current = ''
    stale = {}
    total = mismatched = 0
    missing_total = missing = 0
    unprofiled = []
    errors = []
    for line in text.splitlines():
        m = BUILDING.search(line)
        if m:
            current = m.group(1)
            continue
        m = OUT_OF_DATE.search(line)
        if m:
            n, bad = int(m.group(1)), int(m.group(2))
            total += n
            mismatched += bad
            stale[current or '?'] = stale.get(current or '?', 0) + bad
            continue
        m = MISSING.search(line)
        if m:
            missing_total += int(m.group(1))
            missing += int(m.group(2))
            continue
        m = UNPROFILED.search(line)
        if m:
            unprofiled.append(m.group(1))
            continue
        if CANNOT_READ.search(line):
            errors.append(line.strip())
    return {'functions_in_warned_units': total, 'mismatched': mismatched, 'stale_units': stale,
            'missing_functions': missing, 'unprofiled_files': unprofiled, 'errors': errors,
            'compiled_units': len(set(BUILDING.findall(text)))}


def cmd_check(a):
    log = Path(a.build_log)
    if not log.is_file():
        raise TrainError(f'{log} not found')
    raw = log.read_bytes()
    text = raw.decode('utf-16') if raw[:2] in (b'\xff\xfe', b'\xfe\xff') else raw.decode('utf-8', errors='replace')
    r = check_log(text)
    if r['errors']:
        print('PGO check: the profile could not be used:')
        for e in r['errors'][:10]:
            print(f'  {e}')
        return 1
    units = r['compiled_units']
    print(f"PGO check ({log.name}): {units} translation unit(s) compiled in this log")
    if units == 0:
        print('  nothing was compiled, so there is nothing to check: this profile is already built in (build_all.ps1 '
              'rebuilds everything when the profile content changes; plain CMake + Ninja does not)')
    if r['mismatched']:
        pct = 100.0 * r['mismatched'] / max(1, r['functions_in_warned_units'])
        print(f"  {r['mismatched']} function(s) in {len(r['stale_units'])} unit(s) do not match their profile data "
              f"and get none ({pct:.1f}% of the functions in those units): code changed since the profile was "
              'recorded, or a same-named function of another program (each program\'s main, docs/PGO.md)')
        for unit, count in sorted(r['stale_units'].items(), key=lambda kv: -kv[1])[:15]:
            print(f'    {count:>6}  {unit}')
    elif units:
        print('  no function with out-of-date profile data')
    if r['unprofiled_files']:
        print(f"  {len(r['unprofiled_files'])} file(s) with no profile data at all (new files, or code the training "
              'never ran)')
        for f in r['unprofiled_files'][:10]:
            print(f'    {f}')
    if r['mismatched'] and a.fail_above is not None:
        pct_all = 100.0 * r['mismatched'] / max(1, r['functions_in_warned_units'])
        if pct_all > a.fail_above:
            print(f'  more than {a.fail_above:g}% out of date: record a new profile (docs/PGO.md, "When to retrain")')
            return 1
    if r['mismatched']:
        print('  a few stale functions are harmless; retrain after large changes to hot code (docs/PGO.md)')
    return 0


# ---------------------------------------------------------------------------------------------------------------- main

def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    sub = p.add_subparsers(dest='command', required=True)
    r = sub.add_parser('run', help='run each workload with the instrumented exe')
    r.add_argument('--workloads', required=True, help='workload file (.toml, or .json)')
    r.add_argument('--exe', default='', help='instrumented exe (default: [train] exe)')
    r.add_argument('--out', default='pgo-train', help='output folder (profraw\\, runs\\, receipt)')
    r.add_argument('--only', default='', help='comma-separated workload ids to (re)run; others stay in the receipt')
    r.add_argument('--dry-run', action='store_true', help='print each command and environment, run nothing')
    r.add_argument('--skip-instrumented-check', action='store_true', help=argparse.SUPPRESS)
    m = sub.add_parser('merge', help='merge the workload profiles into one .profdata')
    m.add_argument('--out', default='pgo-train', help='the folder "run" wrote')
    m.add_argument('--profdata', default='', help='output file (default: <out>\\merged.profdata)')
    m.add_argument('--allow-partial', action='store_true', help='leave failed workloads out instead of stopping')
    m.add_argument('--llvm-dir', default='')
    s = sub.add_parser('report', help='summary and hottest functions of a .profdata')
    s.add_argument('--profdata', required=True)
    s.add_argument('--topn', type=int, default=30)
    s.add_argument('--llvm-dir', default='')
    c = sub.add_parser('check', help='count out-of-date profile warnings in a -Pgo use build log')
    c.add_argument('--build-log', required=True)
    c.add_argument('--fail-above', type=float, default=None, metavar='PERCENT',
                   help='exit 1 when more than this share of the functions in warned units is out of date')
    a = p.parse_args(argv)
    try:
        return {'run': cmd_run, 'merge': cmd_merge, 'report': cmd_report, 'check': cmd_check}[a.command](a)
    except TrainError as e:
        print(f'pgo_train.py {a.command}: {e}', file=sys.stderr)
        return 2


if __name__ == '__main__':
    sys.exit(main())
