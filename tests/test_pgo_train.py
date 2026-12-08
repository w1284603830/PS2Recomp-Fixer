"""tools/pgo/pgo_train.py and tools/fetch_llvm.py without a compiler, an LLVM install or a game."""
import contextlib
import importlib.util
import io
import json
import os
import struct
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


pgo = load('pgo_train', ROOT / 'tools/pgo/pgo_train.py')
fetch = load('fetch_llvm', ROOT / 'tools/fetch_llvm.py')
ab = load('ab_cpu', ROOT / 'tools/perf/ab_cpu.py')   # its Windows-only parts load on first use

# Stands in for an instrumented port: honours PS2_EXIT_AFTER_SECONDS and LLVM_PROFILE_FILE like a Fixer runner.
FAKE_PORT = r'''
import os, sys, time
mode = sys.argv[1] if len(sys.argv) > 1 else 'ok'
if mode == 'hang':
    time.sleep(60)
if mode == 'crash':
    sys.stderr.write('boom\n')
    sys.exit(3)
limit = os.environ.get('PS2_EXIT_AFTER_SECONDS') or os.environ.get('PS2_EXIT_AFTER_FIELDS')
if limit:
    sys.stderr.write('[run] exit-after: %s reached, stopping cleanly\n' % limit)
sys.stderr.write('seen PS2_STALE=%s DOD_STALE=%s SAVE=%s\n' % (os.environ.get('PS2_STALE'), os.environ.get('DOD_STALE'),
                                                              os.environ.get('PS2_SAVE_DIR')))
path = os.environ['LLVM_PROFILE_FILE'].replace('%p', str(os.getpid()))
with open(path, 'wb') as f:
    f.write(b'\x81rforpl\xff' + mode.encode())
sys.stderr.write('[pgo] training profile written\n')
'''


def workload_data(**overrides):
    w = {'id': 'boot', 'exit_after_seconds': 30}
    w.update(overrides)
    return {'workload': [w]}


class ValidateTests(unittest.TestCase):
    def test_defaults_and_timeouts(self):
        train, ws = pgo.validate({'train': {'exe': 'bin/port.exe', 'timeout_margin': 20},
                                  'workload': [{'id': 'a', 'exit_after_seconds': 30},
                                               {'id': 'b', 'exit_after_fields': 1000},
                                               {'id': 'c', 'exit_after_seconds': 10, 'timeout': 99, 'weight': 3}]},
                                 Path('/base'))
        self.assertEqual(Path(train['exe']), Path('/base/bin/port.exe'))
        self.assertEqual(train['clear_env_prefixes'], ['PS2_', 'DOD_'])
        self.assertEqual([w['timeout'] for w in ws], [50.0, 1000 / 50 * 2 + 20, 99.0])
        self.assertEqual([w['weight'] for w in ws], [1, 1, 3])

    def test_rejections(self):
        bad = [
            ({'workload': []}, 'at least one'),
            ({'workload': [{'id': '../x', 'exit_after_seconds': 1}]}, 'id must be'),
            ({'workload': [{'id': 'a', 'exit_after_seconds': 1}, {'id': 'a', 'exit_after_seconds': 2}]}, 'duplicate'),
            ({'workload': [{'id': 'a'}]}, 'exit_after_seconds or exit_after_fields'),
            ({'workload': [{'id': 'a', 'require_exit_after': False}]}, 'needs a timeout'),
            ({'workload': [{'id': 'a', 'exit_after_seconds': 1, 'weight': 0}]}, 'greater than'),
            ({'workload': [{'id': 'a', 'exit_after_seconds': 1, 'weight': 1.5}]}, 'integer'),
            ({'workload': [{'id': 'a', 'exit_after_fields': 10.5}]}, 'integer'),
            ({'workload': [{'id': 'a', 'exit_after_seconds': 1, 'exitafter': 2}]}, 'unknown keys'),
            ({'train': {'exe': 'x', 'cmd': 'y'}, 'workload': [{'id': 'a', 'exit_after_seconds': 1}]}, 'unknown keys'),
            ({'workloads': []}, 'unknown top-level'),
            ({'workload': [{'id': 'a', 'exit_after_seconds': 1, 'env': {'A': ['x']}}]}, 'table of strings'),
        ]
        for data, message in bad:
            with self.subTest(message=message):
                with self.assertRaisesRegex(pgo.TrainError, message):
                    pgo.validate(data, Path('.'))

    def test_toml_and_json_files(self):
        with tempfile.TemporaryDirectory() as d:
            j = Path(d) / 'w.json'
            j.write_text(json.dumps({'train': {'exe': 'port.exe'}, **workload_data()}), encoding='utf-8')
            train, ws = pgo.load_workloads(j)
            self.assertEqual(Path(train['exe']), Path(d).resolve() / 'port.exe')
            self.assertEqual(ws[0]['id'], 'boot')
            t = Path(d) / 'w.toml'
            t.write_text('[train]\nexe = "port.exe"\n[[workload]]\nid = "boot"\nexit_after_fields = 600\n',
                         encoding='utf-8')
            if sys.version_info >= (3, 11):
                self.assertEqual(pgo.load_workloads(t)[1][0]['exit_after_fields'], 600)
            else:
                with self.assertRaisesRegex(pgo.TrainError, 'Python 3.11'):
                    pgo.load_workloads(t)

    def test_example_workload_files_are_valid(self):
        if sys.version_info < (3, 11):
            self.skipTest('TOML needs Python 3.11')
        for f in sorted((ROOT / 'examples/pgo').glob('*.toml')):
            with self.subTest(file=f.name):
                train, ws = pgo.load_workloads(f)
                self.assertTrue(ws)


class EnvironmentTests(unittest.TestCase):
    def test_caller_switches_are_cleared_and_layers_apply_in_order(self):
        train, ws = pgo.validate({'train': {'env': {'PS2_MUTE': '1', 'PS2_SAVE_DIR': '{run_dir}/save'}},
                                  'workload': [{'id': 'a', 'exit_after_fields': 900,
                                                'env': {'PS2_MUTE': '0', 'PS2_PAD_SCRIPT': '20:START'}}]},
                                 Path('.'))
        base = {'PATH': 'p', 'PS2_STALE': '1', 'dod_stale': '1', 'LLVM_PROFILE_FILE': 'old', 'MY_PORT_X': '1',
                'PS2_EXIT_AFTER_SECONDS': '5'}
        env = pgo.workload_env(base, train, ws[0], 'raw/a-%p.profraw', Path('runs/a'))
        self.assertEqual(env['PATH'], 'p')
        self.assertEqual(env['MY_PORT_X'], '1')
        for gone in ('PS2_STALE', 'dod_stale', 'PS2_EXIT_AFTER_SECONDS'):
            self.assertNotIn(gone, env)
        self.assertEqual(env['PS2_MUTE'], '0')
        self.assertEqual(env['PS2_PAD_SCRIPT'], '20:START')
        self.assertEqual(env['PS2_SAVE_DIR'], str(Path('runs/a')) + '/save')
        self.assertEqual(env['PS2_EXIT_AFTER_FIELDS'], '900')
        self.assertEqual(env['LLVM_PROFILE_FILE'], 'raw/a-%p.profraw')

    def test_port_prefixes_can_be_cleared_too(self):
        train, ws = pgo.validate({'train': {'clear_env_prefixes': ['PS2_', 'DOD_', 'MYPORT_']}, **workload_data()},
                                 Path('.'))
        env = pgo.workload_env({'MYPORT_CHEATS': '1', 'OTHER': '1'}, train, ws[0], 'x', Path('r'))
        self.assertNotIn('MYPORT_CHEATS', env)
        self.assertEqual(env['PS2_EXIT_AFTER_SECONDS'], '30')


def fake_pe(sections):
    pe = 0x80
    data = bytearray(pe + 24 + 0xF0 + 40 * len(sections))
    data[0:2] = b'MZ'
    struct.pack_into('<I', data, 0x3C, pe)
    data[pe:pe + 4] = b'PE\0\0'
    struct.pack_into('<H', data, pe + 6, len(sections))
    struct.pack_into('<H', data, pe + 20, 0xF0)
    for i, name in enumerate(sections):
        off = pe + 24 + 0xF0 + 40 * i
        data[off:off + len(name)] = name
    return bytes(data)


class InstrumentedTests(unittest.TestCase):
    def test_section_detection(self):
        with tempfile.TemporaryDirectory() as d:
            cases = {'plain.exe': (fake_pe([b'.text', b'.rdata', b'.data']), False),
                     'gen.exe': (fake_pe([b'.text', b'.lprfc', b'.lprfd', b'.lprfn']), True),
                     'gen.elf': (b'\x7fELF' + b'\0' * 32 + b'__llvm_prf_cnts', True),
                     'plain.elf': (b'\x7fELF' + b'\0' * 64, False)}
            for name, (data, expected) in cases.items():
                with self.subTest(name=name):
                    p = Path(d) / name
                    p.write_bytes(data)
                    self.assertEqual(pgo.instrumented(p), expected)


BUILD_LOG = '''\ufeff[1/4] Building CXX object ps2xRuntime\\CMakeFiles\\ps2_runtime.dir\\src\\lib\\ps2_memory.cpp.obj
warning: profile data may be out of date: of 120 functions, 3 have mismatched data that will be ignored [-Wprofile-instr-out-of-date]
1 warning generated.
[2/4] Building CXX object ps2xRuntime\\CMakeFiles\\ps2_runtime.dir\\src\\lib\\ps2_pgo.cpp.obj
warning: profile data may be out of date: of 2 functions, 1 has mismatched data that will be ignored [-Wprofile-instr-out-of-date]
[3/4] Building C object rabbitizer\\CMakeFiles\\rabbitizer.dir\\src\\Foo.c.obj
warning: no profile data available for file "Foo.c" [-Wprofile-instr-unprofiled]
[4/4] Linking CXX executable game.exe
'''


class CheckTests(unittest.TestCase):
    def test_log_parsing(self):
        r = pgo.check_log(BUILD_LOG)
        self.assertEqual(r['compiled_units'], 3)
        self.assertEqual((r['functions_in_warned_units'], r['mismatched']), (122, 4))
        self.assertEqual(r['stale_units']['ps2xRuntime\\CMakeFiles\\ps2_runtime.dir\\src\\lib\\ps2_memory.cpp.obj'], 3)
        self.assertEqual(r['unprofiled_files'], ['Foo.c'])
        self.assertEqual(r['errors'], [])
        self.assertEqual(pgo.check_log('error: could not read profile x.profdata: no such file')['errors'],
                         ['error: could not read profile x.profdata: no such file'])

    def run_check(self, text, *extra):
        with tempfile.TemporaryDirectory() as d:
            log = Path(d) / 'build.log'
            log.write_bytes(text if isinstance(text, bytes) else text.encode('utf-8'))
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                code = pgo.main(['check', '--build-log', str(log), *extra])
            return code, out.getvalue()

    def test_exit_codes_and_threshold(self):
        code, out = self.run_check(BUILD_LOG)
        self.assertEqual(code, 0)
        self.assertIn('4 function(s) in 2 unit(s)', out)
        self.assertEqual(self.run_check(BUILD_LOG, '--fail-above', '5')[0], 0)   # 4/122 = 3.3%
        self.assertEqual(self.run_check(BUILD_LOG, '--fail-above', '3')[0], 1)
        self.assertEqual(self.run_check('error in reading profile p.profdata: malformed')[0], 1)
        code, out = self.run_check('ninja: no work to do.\n')
        self.assertEqual(code, 0)
        self.assertIn('nothing was compiled', out)
        self.assertEqual(self.run_check(BUILD_LOG.encode('utf-16'))[1].count('4 function(s)'), 1)


SHOW = '''Instrumentation level: Front-end
Total functions: 144450
Maximum function count: 12598650917
Maximum internal block count: 12598650917
Top 3 functions with the largest internal block counts:
  unity_259_cxx.cxx:?Ps2ExtractEpi64@@YA_JT__m128i@@H@Z, max count = 12598650917
  ?isSpecialAddress@PS2Runtime@@SA_NI@Z, max count = 6354457093
  main, max count = 12
Detailed summary:
2 blocks (0.00%) with count >= 12598650917 account for 1% of the total counts.
'''


class ReportTests(unittest.TestCase):
    def test_show_parsing(self):
        self.assertEqual(pgo.parse_summary(SHOW), {'functions': '144450', 'max function count': '12598650917',
                                                   'max block count': '12598650917'})
        top = pgo.parse_topn(SHOW)
        self.assertEqual([c for _, c in top], [12598650917, 6354457093, 12])
        self.assertEqual(pgo.split_profile_name(top[0][0]), ('unity_259_cxx.cxx', '?Ps2ExtractEpi64@@YA_JT__m128i@@H@Z'))
        self.assertEqual(pgo.split_profile_name(top[1][0]), ('', '?isSpecialAddress@PS2Runtime@@SA_NI@Z'))
        self.assertEqual(pgo.split_profile_name('main'), ('', 'main'))


class MergeInputTests(unittest.TestCase):
    def receipt(self, d, ok=(True, True), min_workloads=1):
        rows = []
        for i, good in enumerate(ok):
            p = Path(d) / f'w{i}-1.profraw'
            if good:
                p.write_bytes(b'x')
            rows.append({'id': f'w{i}', 'ok': good, 'weight': i + 1, 'profraw': [str(p)] if good else []})
        return {'workloads': rows, 'min_workloads': min_workloads}

    def test_weights_partial_and_minimum(self):
        with tempfile.TemporaryDirectory() as d:
            args, used, left = pgo.merge_inputs(self.receipt(d), False)
            self.assertEqual(args, [f'-weighted-input=1,{Path(d) / "w0-1.profraw"}',
                                    f'-weighted-input=2,{Path(d) / "w1-1.profraw"}'])
            self.assertEqual((used, left), (['w0', 'w1'], []))
            with self.assertRaisesRegex(pgo.TrainError, 'w1'):
                pgo.merge_inputs(self.receipt(d, (True, False)), False)
            self.assertEqual(pgo.merge_inputs(self.receipt(d, (True, False)), True)[2], ['w1'])
            with self.assertRaisesRegex(pgo.TrainError, 'at least 3'):
                pgo.merge_inputs(self.receipt(d, min_workloads=3), False)


class RunTests(unittest.TestCase):
    """End to end with a Python script standing in for the instrumented port."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.d = Path(self.tmp.name).resolve()  # resolve(): on GitHub runners TEMP is an 8.3 short path (RUNNER~1); the tools print resolved paths
        (self.d / 'port.py').write_text(FAKE_PORT, encoding='utf-8')

    def write_workloads(self, workloads):
        data = {'train': {'exe': sys.executable, 'args': [str(self.d / 'port.py')], 'timeout_margin': 30,
                          'env': {'PS2_SAVE_DIR': '{run_dir}/save'}},
                'workload': workloads}
        path = self.d / 'w.json'
        path.write_text(json.dumps(data), encoding='utf-8')
        return path

    def run_tool(self, *args):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = pgo.main(list(args))
        return code, out.getvalue() + err.getvalue()

    def test_good_crashed_and_hung_workloads(self):
        w = self.write_workloads([
            {'id': 'menu', 'exit_after_seconds': 5, 'weight': 2},
            {'id': 'crash', 'exit_after_seconds': 5, 'args': ['crash']},
            {'id': 'hang', 'exit_after_seconds': 5, 'args': ['hang'], 'timeout': 2},
            {'id': 'tests', 'require_exit_after': False, 'timeout': 30, 'args': ['selftest']},
        ])
        out = self.d / 'out'
        os.environ['PS2_STALE'] = 'from caller'
        self.addCleanup(os.environ.pop, 'PS2_STALE', None)
        code, text = self.run_tool('run', '--workloads', str(w), '--out', str(out), '--skip-instrumented-check')
        self.assertEqual(code, 1, text)
        receipt = json.loads((out / pgo.RECEIPT).read_text(encoding='utf-8'))
        rows = {r['id']: r for r in receipt['workloads']}
        self.assertTrue(rows['menu']['ok'], rows['menu'])
        self.assertTrue(rows['menu']['pgo_flush_line'])
        self.assertIn('reached', rows['menu']['exit_after'])
        self.assertEqual(len(rows['menu']['profraw']), 1)
        log = (Path(rows['menu']['run_dir']) / 'stderr.log').read_text(encoding='utf-8')
        self.assertIn('PS2_STALE=None', log)
        self.assertIn(str(out / 'runs' / 'menu') + '/save', log)
        self.assertFalse(rows['crash']['ok'])
        self.assertTrue(any('before its exit-after limit' in p for p in rows['crash']['problems']))
        self.assertTrue(rows['hang']['timed_out'])
        self.assertFalse(rows['hang']['ok'])
        self.assertTrue(rows['tests']['ok'], rows['tests'])
        self.assertEqual(receipt['exe_sha256'], pgo.sha256(sys.executable))

        # Rerunning one workload keeps the others in the receipt.
        w2 = self.write_workloads([
            {'id': 'menu', 'exit_after_seconds': 5},
            {'id': 'crash', 'exit_after_seconds': 5},
            {'id': 'hang', 'exit_after_seconds': 5},
            {'id': 'tests', 'require_exit_after': False, 'timeout': 30},
        ])
        code, text = self.run_tool('run', '--workloads', str(w2), '--out', str(out), '--only', 'crash,hang',
                                   '--skip-instrumented-check')
        self.assertEqual(code, 0, text)
        receipt = json.loads((out / pgo.RECEIPT).read_text(encoding='utf-8'))
        self.assertEqual(sorted(r['id'] for r in receipt['workloads'] if r['ok']), ['crash', 'hang', 'menu', 'tests'])
        self.assertEqual(self.run_tool('run', '--workloads', str(w2), '--out', str(out), '--only', 'nope',
                                       '--skip-instrumented-check')[0], 2)

    def test_uninstrumented_exe_is_refused(self):
        exe = self.d / 'plain.exe'
        exe.write_bytes(fake_pe([b'.text']))
        w = self.write_workloads([{'id': 'menu', 'exit_after_seconds': 5}])
        code, text = self.run_tool('run', '--workloads', str(w), '--exe', str(exe), '--out', str(self.d / 'o'))
        self.assertEqual(code, 2)
        self.assertIn('no instrumentation counters', text)

    def test_dry_run_prints_commands(self):
        w = self.write_workloads([{'id': 'menu', 'exit_after_seconds': 5}])
        code, text = self.run_tool('run', '--workloads', str(w), '--out', str(self.d / 'o'), '--dry-run',
                                   '--skip-instrumented-check')
        self.assertEqual(code, 0)
        self.assertIn('"PS2_EXIT_AFTER_SECONDS": "5"', text)
        self.assertFalse((self.d / 'o' / pgo.RECEIPT).exists())


class AbCpuHelperTests(unittest.TestCase):
    def test_cpu_lists(self):
        self.assertEqual(ab.parse_cpus('0-3,8, 10-11'), [0, 1, 2, 3, 8, 10, 11])
        for bad in ('', '3-1', '64', '-1'):
            with self.subTest(bad=bad):
                with self.assertRaises(ValueError):
                    ab.parse_cpus(bad)
        self.assertEqual(ab.default_halves(12), ([0, 1, 2, 3, 4, 5], [6, 7, 8, 9, 10, 11]))
        self.assertEqual(ab.default_halves(5), ([0, 1], [2, 3]))

    def test_fps_window_and_threads(self):
        log = (b'[fps] field 60: 10.0 game frames/s, 59.9 fields/s, EE clock 1 MHz\n'
               b'[fps] field 120: 30.0 game frames/s, 59.9 fields/s, EE clock 1 MHz\n'
               b'[fps] field 180: 50.0 game frames/s, 50.0 fields/s, EE clock 1 MHz\n')
        start = log.index(b'[fps] field 120')
        self.assertEqual(ab.fps_window(log, start, len(log)),
                         {'fps_lines': 2, 'game_fps': 40.0, 'fields_per_s': 54.95})
        self.assertEqual(ab.fps_window(log, 0, 0)['game_fps'], None)
        sample = {'summary': {'GameThread': {'mean': 40.0}, 'GS worker#1': {'mean': 10.5},
                              'GS worker#2': {'mean': 9.5}}}
        self.assertEqual(ab.thread_means(sample), {'GameThread': 40.0, 'GS worker': 20.0})

    def test_aggregate_and_deltas(self):
        def run(game, valid=True):
            return {'threads': {'GameThread': game}, 'fps': {'game_fps': 30.0}, 'valid': valid}
        pairs = [{'runs': {'A': run(40.0), 'B': run(30.0)}}, {'runs': {'A': run(44.0), 'B': run(32.0)}},
                 {'runs': {'A': run(99.0, valid=False), 'B': run(1.0)}}]
        a, b = ab.aggregate(pairs, 'A'), ab.aggregate(pairs, 'B')
        self.assertEqual((a['valid_runs'], a['threads']['GameThread']['mean']), (2, 42.0))
        self.assertEqual(b['threads']['GameThread']['mean'], 21.0)
        self.assertEqual(ab.deltas(a, b), {'GameThread': -50.0})

    @unittest.skipUnless(os.name == 'nt', 'ab_cpu.py runs on Windows only')
    def test_no_exit_after_argument_checks(self):
        with tempfile.TemporaryDirectory() as d:
            toml = Path(d) / 'w.toml'
            toml.write_text('[[workload]]\nid = "battle"\nexit_after_seconds = 50\n', encoding='utf-8')
            base = ['--workloads', str(toml), '--workload', 'battle', '--a', 'a.exe', '--sample-at', '40',
                    '--out', str(Path(d) / 'out')]
            err = io.StringIO()
            with contextlib.redirect_stderr(err):
                # The window (40 + 20 s) fits the 110 s timeout but not the 50 s at which the old build is stopped.
                self.assertEqual(ab.main(base + ['--b', 'b.exe', '--sample-seconds', '20', '--no-exit-after', 'a']), 2)
                self.assertEqual(ab.main(base + ['--sample-seconds', '5', '--no-exit-after', 'b']), 2)
            self.assertIn('--no-exit-after build is stopped', err.getvalue())
            self.assertIn('--no-exit-after b without --b', err.getvalue())
            self.assertFalse((Path(d) / 'out').exists())


class FetchLlvmTests(unittest.TestCase):
    def test_build_subset(self):
        for rel, expected in [('bin/clang-cl.exe', True), ('bin/clang.exe', False), ('bin/llvm-profdata.exe', True),
                              ('lib/clang/23/include/immintrin.h', True),
                              ('lib/clang/23/lib/windows/clang_rt.profile-x86_64.lib', True),
                              ('lib/clang/23/share/asan_ignorelist.txt', True), ('lib/clang/23/finclude/x', False),
                              ('lib/libclang.lib', False), ('include/llvm/IR/Value.h', False)]:
            with self.subTest(rel=rel):
                self.assertEqual(fetch.wanted(rel, False), expected)
                self.assertTrue(fetch.wanted(rel, True))

    def test_unsafe_paths(self):
        top = fetch.NAME
        self.assertEqual(fetch.safe_relative(f'{top}/bin/x.exe', top), 'bin/x.exe')
        self.assertIsNone(fetch.safe_relative(f'{top}/', top))
        for bad in [f'{top}/../evil', '/etc/passwd', 'other/bin/x', 'C:/x/y', f'{top}/bin/../../x']:
            with self.subTest(bad=bad):
                with self.assertRaises(ValueError):
                    fetch.safe_relative(bad, top)

    def test_replace_waits_out_a_briefly_held_file(self):
        calls = []

        def flaky(src, dst):
            calls.append((src, dst))
            if len(calls) < 3:
                raise PermissionError(5, 'Access is denied')

        original = fetch.os.replace
        fetch.os.replace = flaky
        try:
            fetch.replace_retrying('a', 'b', attempts=5, delay=0)
            self.assertEqual(len(calls), 3)
            calls.clear()
            with self.assertRaises(PermissionError):
                fetch.replace_retrying('a', 'b', attempts=2, delay=0)
            self.assertEqual(len(calls), 2)
        finally:
            fetch.os.replace = original

    def test_extract_with_links(self):
        top = fetch.NAME
        with tempfile.TemporaryDirectory() as d:
            archive = Path(d) / 'llvm.tar.xz'
            with tarfile.open(archive, 'w:xz') as tar:
                def add(name, data=None, kind=None, link=''):
                    info = tarfile.TarInfo(f'{top}/{name}')
                    if kind:
                        info.type, info.linkname = kind, link
                        tar.addfile(info)
                    elif data is None:
                        info.type = tarfile.DIRTYPE
                        tar.addfile(info)
                    else:
                        info.size = len(data)
                        tar.addfile(info, io.BytesIO(data))
                add('bin')
                add('bin/clang.exe', b'CLANG')                                  # left out of the subset...
                add('bin/clang-cl.exe', kind=tarfile.LNKTYPE, link=f'{top}/bin/clang.exe')  # ...but linked to
                add('bin/lld.exe', b'LLD')
                add('bin/lld-link.exe', kind=tarfile.SYMTYPE, link='lld.exe')
                add('bin/llvm-ar.exe', b'AR')
                add('bin/llvm-lib.exe', kind=tarfile.LNKTYPE, link=f'{top}/bin/llvm-ar.exe')
                for tool in ('llvm-rc.exe', 'llvm-profdata.exe', 'llvm-undname.exe', 'llvm-symbolizer.exe'):
                    add(f'bin/{tool}', tool.encode())
                add('lib/clang/23/include/immintrin.h', b'intrinsics')
                add('lib/clang/23/lib/windows/clang_rt.profile-x86_64.lib', b'rt')
                add('include/llvm/IR/Value.h', b'not needed')
            dest = Path(d) / 'llvm'
            count = fetch.extract(archive, dest, False)
            self.assertEqual((dest / 'bin/clang-cl.exe').read_bytes(), b'CLANG')
            self.assertEqual((dest / 'bin/lld-link.exe').read_bytes(), b'LLD')
            self.assertEqual((dest / 'bin/llvm-lib.exe').read_bytes(), b'AR')
            self.assertFalse((dest / 'bin/clang.exe').exists())
            self.assertFalse((dest / 'include').exists())
            self.assertTrue((dest / 'lib/clang/23/lib/windows/clang_rt.profile-x86_64.lib').is_file())
            self.assertEqual(count, 9)
            self.assertFalse(dest.with_name('llvm.partial').exists())


if __name__ == '__main__':
    unittest.main()
