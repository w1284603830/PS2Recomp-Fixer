"""Stop a port's build when regenerated sources lost hand-reviewed edits.

A port that edits generated or vendored files by hand (a hook in a recompiled function, a patched stub) lists those
files in a manifest with the SHA-256 each must have. With the CMake cache variable PS2X_REQUIRED_HOOKS set to the
manifest, this check runs before every build of ps2EntryRunner. A file that changed or went missing stops the build
and is named, so a regeneration that silently dropped an edit is caught before the runner is linked.

  python ps2x_required_hooks.py check <manifest.json>
  python ps2x_required_hooks.py record <manifest.json> [--root DIR] <file> [<file> ...]

record writes (or updates) the entries of the given files with their current SHA-256; paths are taken relative to the
manifest's root. The root is stored relative to the manifest's folder; --root sets it when the manifest is new.

Manifest: {"root": "<folder relative to the manifest>", "files": {"<path under root, with />": "<sha256 hex>"}}

Exit status: 0 all match, 1 a file changed or is missing, 2 a bad manifest or command line.
Taken from the Onimusha 3 port (its generated-source integration check); the manifest's content is per port.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import sys


class ManifestError(Exception):
    pass


def sha256(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as stream:
        for block in iter(lambda: stream.read(1 << 20), b''):
            digest.update(block)
    return digest.hexdigest()


def entry_path(root, name):
    """The file a manifest key names; keys are relative, use /, and stay inside the root."""
    pure = PurePosixPath(name)
    if not name or '\\' in name or pure.is_absolute() or ':' in pure.parts[0] or '..' in pure.parts:
        raise ManifestError(f'entry {name!r}: use a relative path under the root, with /')
    return root / Path(*pure.parts)


def load(manifest):
    try:
        data = json.loads(manifest.read_text(encoding='utf-8'))
    except FileNotFoundError:
        raise ManifestError(f'{manifest}: not found') from None
    except (OSError, ValueError) as error:
        raise ManifestError(f'{manifest}: {error}') from None
    if not isinstance(data, dict) or not isinstance(data.get('files'), dict) or not isinstance(data.get('root', '.'), str):
        raise ManifestError(f'{manifest}: expected {{"root": "...", "files": {{"path": "sha256"}}}}')
    for name, digest in data['files'].items():
        if not isinstance(digest, str) or len(digest) != 64 or any(c not in '0123456789abcdef' for c in digest):
            raise ManifestError(f'{manifest}: entry {name!r}: expected a lowercase SHA-256 hex digest')
    return data


def check(manifest):
    data = load(manifest)
    root = (manifest.parent / data.get('root', '.')).resolve()
    if not data['files']:
        raise ManifestError(f'{manifest}: lists no files')
    problems = []
    for name, expected in sorted(data['files'].items()):
        path = entry_path(root, name)
        if not path.is_file():
            problems.append(f'missing: {name}')
        elif sha256(path) != expected:
            problems.append(f'changed: {name}')
    for line in problems:
        print(f'[required-hooks] {line}', file=sys.stderr)
    if problems:
        print(f'[required-hooks] {len(problems)} of {len(data["files"])} reviewed files differ from {manifest}. '
              'Re-apply the port\'s edits after regenerating (or review the change and run "record"); '
              'do not bypass this check.', file=sys.stderr)
        return 1
    print(f'[required-hooks] {len(data["files"])} reviewed files match {manifest.name}')
    return 0


def record(manifest, files, root_arg):
    if manifest.exists():
        data = load(manifest)
        if root_arg is not None:
            raise ManifestError(f'{manifest}: exists; --root only applies to a new manifest')
    else:
        data = {'root': root_arg if root_arg is not None else '.', 'files': {}}
    root = (manifest.parent / data['root']).resolve()
    for file in files:
        path = Path(file).resolve()
        try:
            name = path.relative_to(root).as_posix()
        except ValueError:
            raise ManifestError(f'{file}: not under the manifest root {root}') from None
        if not path.is_file():
            raise ManifestError(f'{file}: not a file')
        entry_path(root, name)
        data['files'][name] = sha256(path)
    data['files'] = dict(sorted(data['files'].items()))
    temporary = manifest.with_name(manifest.name + '.tmp')
    temporary.write_text(json.dumps(data, indent=2) + '\n', encoding='utf-8', newline='\n')
    os.replace(temporary, manifest)
    print(f'[required-hooks] {manifest}: {len(files)} recorded, {len(data["files"])} listed')
    return 0


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    commands = parser.add_subparsers(dest='command', required=True)
    check_parser = commands.add_parser('check')
    check_parser.add_argument('manifest', type=Path)
    record_parser = commands.add_parser('record')
    record_parser.add_argument('manifest', type=Path)
    record_parser.add_argument('--root')
    record_parser.add_argument('files', nargs='+')
    args = parser.parse_args(argv)
    try:
        if args.command == 'check':
            return check(args.manifest)
        return record(args.manifest, args.files, args.root)
    except ManifestError as error:
        print(f'[required-hooks] {error}', file=sys.stderr)
        return 2


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
