"""One C++ compiler for the headless fixtures: g++ (Linux) or clang-cl (Windows), sanitizers kept.

The suites write their compile commands in g++ form, starting with "g++":

    cxx.run(["g++", "-std=c++20", "-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
             "-I", include_dir, source, "-o", exe], capture_output=True, text=True)

With g++ the command runs unchanged. With clang-cl it is translated: /std:, /EHsc, /utf-8, the same -fsanitize
checks (LLVM's AddressSanitizer and UBSan runtimes for Windows), -lname as name.lib and /Fe for the output. The C
runtime follows the sanitizer runtime: /MD with ASan (a DLL) or without sanitizers, /MT with UBSan alone (LLVM builds
its stand-alone UBSan runtime static). LLVM's runtime libraries are named by full path, so the older copies in Visual
Studio's lib folder are never linked. An executable built with AddressSanitizer gets the ASan runtime DLL copied next
to it, so it runs without changing PATH. The output keeps the name the suite gave it; Windows finds "name.exe" when a
suite starts "name". With text=True, run() decodes compiler output as UTF-8.

clang-cl comes from PS2X_LLVM_DIR, third_party/_llvm/llvm-23.1.5 (tools/fetch_llvm.py), PATH, then
C:\\Program Files\\LLVM. It finds Visual Studio's headers and libraries by itself; no developer prompt is needed.
PS2X_TEST_CXX=g++ or PS2X_TEST_CXX=clang-cl picks one when both exist. Neither found: the suites skip with REASON.

UBSan on Windows: clang-cl takes -fsanitize=undefined and leaves out the checks the Windows target lacks (vptr,
which needs the Itanium C++ ABI); everything else, float-cast-overflow included, is the same as with g++. tests/README.md
lists what differs.
"""
import os
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
PINNED_LLVM = ROOT / 'third_party' / '_llvm' / 'llvm-23.1.5'
REASON = 'requires g++, or clang-cl on Windows (PS2X_LLVM_DIR or python tools/fetch_llvm.py)'

_found = None


def _clang_cl():
    if os.name != 'nt':
        return None
    for root in (os.environ.get('PS2X_LLVM_DIR', ''), str(PINNED_LLVM)):
        if root and (Path(root) / 'bin' / 'clang-cl.exe').is_file():
            return str(Path(root) / 'bin' / 'clang-cl.exe')
    on_path = shutil.which('clang-cl')
    if on_path:
        return on_path
    default = Path(r'C:\Program Files\LLVM\bin\clang-cl.exe')
    return str(default) if default.is_file() else None


def compiler():
    """('g++' | 'clang-cl', executable) or (None, None)."""
    global _found
    if _found is None:
        want = os.environ.get('PS2X_TEST_CXX', '').strip().lower()
        if want not in ('', 'g++', 'clang-cl'):
            raise RuntimeError(f'cxx.py: PS2X_TEST_CXX must be g++ or clang-cl, not {want!r}')
        # Windows is the maintained target: clang-cl (MSVC ABI and headers) comes first there.
        order = [want] if want else (['clang-cl', 'g++'] if os.name == 'nt' else ['g++'])
        _found = (None, None)
        for kind in order:
            exe = _clang_cl() if kind == 'clang-cl' else shutil.which('g++')
            if exe:
                _found = (kind, exe)
                break
    return _found


def available():
    """True when a compiler was found. PS2X_REQUIRE_TEST_CXX=1 (CTest, CI) makes a missing compiler fail the suite
    (command() raises) instead of skipping it."""
    return compiler()[0] is not None or os.environ.get('PS2X_REQUIRE_TEST_CXX') == '1'


def is_clang_cl():
    return compiler()[0] == 'clang-cl'


_runtime_dir = []


def runtime_dir():
    """clang's Windows runtime folder (sanitizer runtimes, clang_rt.builtins), or None."""
    kind, exe = compiler()
    if kind != 'clang-cl':
        return None
    if not _runtime_dir:
        result = subprocess.run([exe, '/clang:-print-resource-dir'], capture_output=True, text=True)
        path = Path(result.stdout.strip()) / 'lib' / 'windows'
        _runtime_dir.append(path if result.returncode == 0 and path.is_dir() else None)
    return _runtime_dir[0]


_DROP = {'-pthread', '-fno-pie', '-no-pie', '-lm', '-ldl', '-lpthread', '-lrt'}
_SAME = ('-fsanitize=', '-fno-sanitize-recover', '-fsanitize-recover', '-m')
# clang-cl's /W3 is exactly -Wall (/W4 would add -Wextra).
_OPT = {'-O0': '/Od', '-O1': '/clang:-O1', '-O2': '/O2', '-O3': '/O2', '-Os': '/O1', '-g': '/Z7',
        '-Wall': '/W3', '-Wextra': '/clang:-Wextra', '-Werror': '/WX', '-fsyntax-only': '/Zs', '-c': '/c',
        '-fno-elide-constructors': '/clang:-fno-elide-constructors'}


def translate(args):
    """A g++ argument list (without "g++") as clang-cl arguments, and the output path (or None)."""
    sanitizers = set()
    for arg in args:
        if str(arg).startswith('-fsanitize='):
            sanitizers.update(str(arg)[len('-fsanitize='):].split(','))
    ubsan_only = bool(sanitizers) and 'address' not in sanitizers
    # The C runtime each sanitizer runtime is built for: the ASan runtime is a DLL for /MD; the stand-alone UBSan
    # runtime is static and its C++ part is built /MT (lld-link's /failifmismatch rejects a mix). Without sanitizers,
    # /MD, the runtime the ports ship with.
    out_args = ['/nologo', '/EHsc', '/utf-8', '/MT' if ubsan_only else '/MD', '/D_CRT_SECURE_NO_WARNINGS']
    output = None
    compile_only = '-c' in args or '-fsyntax-only' in args
    i = 0
    while i < len(args):
        arg = str(args[i])
        nxt = str(args[i + 1]) if i + 1 < len(args) else None
        if arg in ('-I', '-D', '-include', '-o', '-x') and nxt is None:
            raise ValueError(f'cxx.py: {arg} needs a value')
        if arg == '-I':
            out_args += ['/I', nxt]
            i += 2
            continue
        if arg == '-D':
            out_args.append('/D' + nxt)
            i += 2
            continue
        if arg == '-include':
            out_args.append('/FI' + nxt)
            i += 2
            continue
        if arg == '-o':
            output = nxt
            out_args.append(('/Fo' if compile_only else '/Fe') + nxt)
            i += 2
            continue
        if arg == '-x':
            if nxt not in ('c++', 'c'):
                raise ValueError(f'cxx.py: -x {nxt} is not supported')
            out_args.append('/TP' if nxt == 'c++' else '/TC')  # g++ -x c builds C sources (e.g. ps2_ipu.c) as C
            i += 2
            continue
        if arg.startswith('-std='):
            out_args.append('/std:' + arg[len('-std='):])
        elif arg.startswith('-I'):
            out_args += ['/I', arg[2:]]
        elif arg.startswith('-D'):
            out_args.append('/D' + arg[2:])
        elif arg in _OPT:
            out_args.append(_OPT[arg])
        elif arg.startswith('-fno-builtin'):
            out_args.append('/clang:' + arg)
        elif arg in _DROP or arg.startswith('-Wl,'):
            pass
        elif arg.startswith('-l'):
            out_args.append(arg[2:] + '.lib')  # -luser32 -> user32.lib (the POSIX-only -lm, -ldl ... are in _DROP)
        elif arg.startswith(_SAME):
            out_args.append(arg)
        elif arg.startswith('-'):
            raise ValueError(f'cxx.py: no clang-cl equivalent for {arg}')
        else:
            out_args.append(arg)  # a source file
        i += 1
    if not compile_only and runtime_dir():
        # By full path: Visual Studio's own lib\x64 also has clang_rt.builtins and clang_rt.ubsan_standalone (an older
        # LLVM's), and its folder comes before clang's on the link line. A library named on the command line makes
        # lld-link skip the same name when an object asks for it (UBSan objects ask for ubsan_standalone by name;
        # the ASan runtime the driver already passes by full path, and it contains UBSan).
        names = ['clang_rt.builtins-x86_64.lib']  # __builtin_cpu_supports and friends, which g++ takes from libgcc
        if ubsan_only:
            names += ['clang_rt.ubsan_standalone-x86_64.lib', 'clang_rt.ubsan_standalone_cxx-x86_64.lib']
        out_args += [str(runtime_dir() / name) for name in names if (runtime_dir() / name).is_file()]
    return out_args, output


def command(gxx_command):
    """The compile command for this machine's compiler. gxx_command starts with "g++"."""
    args = [str(a) for a in gxx_command]
    if args and Path(args[0]).name in ('g++', 'g++.exe'):
        args = args[1:]
    kind, exe = compiler()
    if kind is None:
        raise RuntimeError(f'cxx.py: {REASON}')
    if kind == 'g++':
        return [exe] + args
    return [exe] + translate(args)[0]


def run(gxx_command, **kwargs):
    """subprocess.run for a compile command in g++ form; copies the ASan runtime next to an ASan executable.
    With text=True the diagnostics are decoded as UTF-8 (both compilers quote UTF-8 source lines; Windows would
    otherwise use the locale's code page and lose stderr)."""
    if kwargs.get('text') or kwargs.get('universal_newlines'):
        kwargs.setdefault('encoding', 'utf-8')
        kwargs.setdefault('errors', 'replace')
    cmd = command(gxx_command)
    result = subprocess.run(cmd, **kwargs)
    if result.returncode == 0 and is_clang_cl():
        args = [str(a) for a in gxx_command]
        _, output = translate(args[1:] if args and Path(args[0]).name in ('g++', 'g++.exe') else args)
        if output and '-c' not in args and any(a.startswith('-fsanitize=') and 'address' in a for a in args):
            runtime = runtime_dir()
            if runtime:
                for dll in runtime.glob('clang_rt.asan_dynamic-*.dll'):
                    shutil.copy2(dll, Path(output).parent / dll.name)
    return result
