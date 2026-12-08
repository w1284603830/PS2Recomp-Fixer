"""Download the pinned LLVM for the clang-cl release route (build_all.ps1 -Toolchain clang, docs/PGO.md).

  python tools/fetch_llvm.py [--dest third_party/_llvm/llvm-23.1.5] [--full] [--archive <local .tar.xz>] [--force]

Fetches the official LLVM 23.1.5 Windows package from the LLVM GitHub release, checks its size and SHA-256, and
extracts what the build needs (about 270 MB of the 3.5 GB package): clang-cl, lld-link, llvm-lib, llvm-rc,
llvm-profdata, llvm-undname, llvm-symbolizer and clang's own headers and runtime libraries (profile, sanitizers).
--full extracts everything. build_all.ps1 and tools/pgo/pgo_train.py find the default folder by themselves; for
another folder pass -LlvmDir / --llvm-dir or set PS2X_LLVM_DIR.

The ports' release builds were made with this version. A profile (.profraw / .profdata) only works with the LLVM
version that wrote it, so record the version with the profile (pgo_train.py merge does) and retrain after upgrading.
Windows' own tar.exe cannot read .tar.xz on Windows 10; this script uses Python's tarfile and lzma instead.
"""
import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tarfile
import time
import urllib.request
from pathlib import Path, PurePosixPath

VERSION = '23.1.5'
NAME = f'clang+llvm-{VERSION}-x86_64-pc-windows-msvc'
URL = f'https://github.com/llvm/llvm-project/releases/download/llvmorg-{VERSION}/{NAME}.tar.xz'
SHA256 = '62fdada7f6fa2b73856486dfbbdba3d2c1882991621615bcb55c60207611c6d4'
SIZE = 901309624
ROOT = Path(__file__).resolve().parents[1]
DEFAULT_DEST = ROOT / 'third_party' / '_llvm' / f'llvm-{VERSION}'
DOWNLOADS = ROOT / 'third_party' / '_downloads'
MARKER = '.fetch_llvm.json'
BIN = {'clang-cl.exe', 'lld-link.exe', 'llvm-lib.exe', 'llvm-rc.exe', 'llvm-profdata.exe', 'llvm-undname.exe',
       'llvm-symbolizer.exe'}
CLANG_DIRS = ('include', 'lib', 'share')   # under lib/clang/<major>/


def wanted(rel, full):
    """rel: the member path without the package's top folder (POSIX)."""
    if full:
        return True
    parts = PurePosixPath(rel).parts
    if len(parts) == 2 and parts[0] == 'bin':
        return parts[1] in BIN
    return len(parts) >= 4 and parts[0] == 'lib' and parts[1] == 'clang' and parts[3] in CLANG_DIRS


def safe_relative(name, top):
    """The member's path below the top folder, or None for the top folder itself. Rejects anything that escapes."""
    p = PurePosixPath(name.replace('\\', '/'))
    if p.is_absolute() or '..' in p.parts or (p.parts and ':' in p.parts[0]):
        raise ValueError(f'unsafe path in archive: {name}')
    if not p.parts or p.parts[0] != top:
        raise ValueError(f'unexpected layout in archive: {name}')
    rest = p.parts[1:]
    return str(PurePosixPath(*rest)) if rest else None


def sha256_of(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for block in iter(lambda: f.read(1 << 20), b''):
            h.update(block)
    return h.hexdigest()


def replace_retrying(src, dst, attempts=20, delay=0.5):
    """os.replace, tried again for up to about 10 s on PermissionError. On Windows a virus scanner or the search indexer
    briefly holds files that were just written (clang-cl.exe in particular), and renaming them or their folder then
    fails with error 5; giving up would throw away a 900 MB download."""
    for attempt in range(attempts):
        try:
            os.replace(src, dst)
            return
        except PermissionError:
            if attempt == attempts - 1:
                raise
            time.sleep(delay)


def download(dest):
    tmp = dest.with_suffix(dest.suffix + '.part')
    print(f'downloading {URL}\n  -> {dest} ({SIZE / 1e6:.0f} MB)', flush=True)
    with urllib.request.urlopen(URL) as r, open(tmp, 'wb') as f:
        done, step = 0, SIZE // 10
        mark = step
        while True:
            block = r.read(1 << 20)
            if not block:
                break
            f.write(block)
            done += len(block)
            if done >= mark:
                print(f'  {100 * done // SIZE}%', flush=True)
                mark += step
    replace_retrying(tmp, dest)


def extract(archive, dest, full):
    """Streams the .tar.xz once; hard links and symbolic links become copies of their (extracted) targets."""
    staging = dest.with_name(dest.name + '.partial')
    if staging.exists():
        shutil.rmtree(staging)
    staging.mkdir(parents=True)
    written, links = {}, []
    count = 0
    with tarfile.open(archive, mode='r|xz') as tar:
        for m in tar:
            rel = safe_relative(m.name, NAME)
            if rel is None or not wanted(rel, full):
                continue
            target = staging / rel
            if m.isdir():
                target.mkdir(parents=True, exist_ok=True)
            elif m.isfile():
                target.parent.mkdir(parents=True, exist_ok=True)
                with tar.extractfile(m) as src, open(target, 'wb') as out:
                    shutil.copyfileobj(src, out, 1 << 20)
                written[rel] = target
                count += 1
            elif m.islnk() or m.issym():
                link = m.linkname
                if m.issym():
                    link = str(PurePosixPath(m.name).parent / link)
                links.append((rel, safe_relative(os.path.normpath(link).replace('\\', '/'), NAME)))
    missing = []
    for rel, src in links:
        if src in written:
            target = staging / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(written[src], target)
            count += 1
        else:
            missing.append((rel, src))
    if missing:
        # A link to a file the minimal set left out: read the package again for just those targets.
        need = {src for _, src in missing}
        with tarfile.open(archive, mode='r|xz') as tar:
            for m in tar:
                rel = safe_relative(m.name, NAME)
                if rel in need and m.isfile():
                    for link_rel, src in missing:
                        if src == rel:
                            target = staging / link_rel
                            target.parent.mkdir(parents=True, exist_ok=True)
                            with tar.extractfile(m) as data, open(target, 'wb') as out:
                                shutil.copyfileobj(data, out, 1 << 20)
                            count += 1
                    need.discard(rel)
        if need:
            raise RuntimeError(f'links to files missing from the package: {sorted(need)}')
    if dest.exists():
        shutil.rmtree(dest)
    replace_retrying(staging, dest)
    return count


def check_tools(dest):
    clang = dest / 'bin' / 'clang-cl.exe'
    missing = [n for n in sorted(BIN) if not (dest / 'bin' / n).is_file()]
    if missing:
        raise RuntimeError(f'missing after extraction: {", ".join(missing)}')
    if os.name == 'nt':
        r = subprocess.run([str(clang), '--version'], capture_output=True, text=True)
        first = (r.stdout.splitlines() or [''])[0]
        if VERSION not in first:
            raise RuntimeError(f'unexpected clang-cl version: {first!r}')
        return first
    return f'clang-cl {VERSION} (not run on this OS)'


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    p.add_argument('--dest', default=str(DEFAULT_DEST), help='LLVM folder to create (its bin\\ holds clang-cl.exe)')
    p.add_argument('--full', action='store_true', help='extract the whole package (about 3.5 GB)')
    p.add_argument('--archive', default='', help='use this already downloaded .tar.xz (still SHA-256 checked)')
    p.add_argument('--force', action='store_true', help='extract again even when the folder is already there')
    a = p.parse_args(argv)
    dest = Path(a.dest).resolve()
    marker = dest / MARKER
    if marker.is_file() and not a.force:
        info = json.loads(marker.read_text(encoding='utf-8'))
        if info.get('sha256') == SHA256 and (info.get('full') or not a.full):
            print(f'LLVM {VERSION} already in {dest} ({"full" if info.get("full") else "build subset"})')
            return 0
    archive = Path(a.archive).resolve() if a.archive else DOWNLOADS / f'{NAME}.tar.xz'
    if not archive.is_file():
        if a.archive:
            print(f'{archive} not found', file=sys.stderr)
            return 1
        DOWNLOADS.mkdir(parents=True, exist_ok=True)
        download(archive)
    size = archive.stat().st_size
    digest = sha256_of(archive)
    if size != SIZE or digest != SHA256:
        print(f'{archive}: {size} bytes, SHA-256 {digest}\n  expected {SIZE} bytes, SHA-256 {SHA256}\n'
              'delete it and run again (an interrupted or substituted download)', file=sys.stderr)
        return 1
    print(f'verified {archive.name} (SHA-256 {SHA256[:16]}...), extracting {"everything" if a.full else "the build subset"}',
          flush=True)
    count = extract(archive, dest, a.full)
    version = check_tools(dest)
    marker.write_text(json.dumps({'version': VERSION, 'sha256': SHA256, 'full': a.full, 'files': count}, indent=2),
                      encoding='utf-8')
    print(f'{count} files in {dest}\n{version}')
    if dest != DEFAULT_DEST:
        print(f'build_all.ps1 -Toolchain clang -LlvmDir "{dest}"   (or set PS2X_LLVM_DIR)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
