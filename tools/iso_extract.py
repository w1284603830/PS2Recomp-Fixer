"""Read-only ISO9660 extractor: copy selected files out of a PS2 disc image.

Usage: python -I iso_extract.py <disc> <dest_dir> <max_bytes> [path_prefix ...]
Files are written under dest_dir with their ISO paths (";1" version suffix removed).
Only files no larger than max_bytes are copied; with no prefixes, every such file is copied.
"""
import importlib.util
from pathlib import Path
import struct
import sys

SECTOR = 2048


def walk(f, lba, size, prefix, out):
    f.seek(lba * SECTOR)
    data = f.read(size)
    pos = 0
    while pos < len(data):
        rec_len = data[pos]
        if rec_len == 0:
            pos = (pos // SECTOR + 1) * SECTOR
            continue
        rec = data[pos:pos + rec_len]
        pos += rec_len
        ext_lba = struct.unpack_from("<I", rec, 2)[0]
        ext_size = struct.unpack_from("<I", rec, 10)[0]
        flags = rec[25]
        name = rec[33:33 + rec[32]]
        if name in (b"\x00", b"\x01"):
            continue
        name = name.decode("ascii").split(";")[0]
        path = prefix + name
        if flags & 0x02:
            walk(f, ext_lba, ext_size, path + "/", out)
        else:
            out.append((path, ext_lba, ext_size))


def disc_toolkit():
    # Isolated Python omits the script directory. Bind the sibling package and its
    # relative imports to a private name without changing the module search path.
    name = "_ps2fixer_disc_toolkit"
    if name not in sys.modules:
        path = Path(__file__).resolve().parent / "ps2_disc_toolkit" / "__init__.py"
        spec = importlib.util.spec_from_file_location(name, path)
        module = importlib.util.module_from_spec(spec)
        sys.modules[name] = module
        try:
            spec.loader.exec_module(module)
        except BaseException:
            del sys.modules[name]
            raise
    return sys.modules[name]


def _parents(path):
    while "/" in path:
        path = path.rsplit("/", 1)[0]
        yield path


def main(argv=None):
    args = sys.argv[1:] if argv is None else argv
    if len(args) < 3:
        raise SystemExit("usage: iso_extract.py <disc> <dest_dir> <max_bytes> [path_prefix ...]")
    image, dest, limit, *prefixes = args
    try:
        max_bytes = int(limit)
        prefixes = tuple(p.upper() for p in prefixes)
        disc = disc_toolkit()
        with disc.open_disc_device(image) as device:
            fs = disc.IsoFileSystem(device)
            entries = fs.list_files()
            # Preserve ordinary ISO paths. A duplicate on layer 1 gets a separate directory.
            top = {entry.path.partition("/")[0].upper() for entry in entries}
            layer_dir = "layer1"
            while layer_dir.upper() in top:
                layer_dir += "_"
            layer0 = {entry.path.upper() for entry in entries if entry.layer == 0}
            layer0_dirs = {parent for path in layer0 for parent in _parents(path)}
            for entry in entries:
                path = "/" + entry.path
                if entry.size > max_bytes or (prefixes and not path.upper().startswith(prefixes)):
                    continue
                relative = entry.path
                if entry.layer:
                    key = relative.upper()
                    if key in layer0 or key in layer0_dirs or any(parent in layer0 for parent in _parents(key)):
                        relative = f"{layer_dir}/{relative}"
                if not disc.iso9660.is_inside_directory(dest, relative):
                    raise ValueError(f"file outside extraction directory: {relative}")
                fs.copy_file_to_disk(entry, Path(dest) / relative)
                print(f"{path}\tlba={entry.sector}\tsize={entry.size}")
    except (ValueError, OSError) as error:
        raise SystemExit(str(error)) from error


if __name__ == "__main__":
    main()
