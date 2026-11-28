#!/usr/bin/env python3
"""mkpkg.py - build / inspect a minimal UMDos application package (.umpkg).

Format (little endian, see docs/p20.md):

  header, 192 bytes:
    off  size  field
      0     8  magic         "UMPKG1\\0\\0"
      8     2  format        1
     10     2  header_size  192
     12     4  flags         must be 0 for now
     16     4  file_count    1..16
     20     4  payload_size  bytes after the file table
     24     4  payload_crc   CRC32 of the payload bytes
     28    24  name          install directory name, [a-z0-9_-]
     52    40  title         display name (ASCII)
     92    20  app_version   e.g. 1.0.0
    112    24  exec          file table entry launched on click
    136    24  icon          ico resource file name (or empty)
    160    32  deps          comma-separated app names, may be empty
  file table at 192, one 40-byte entry per file:
      0    24  name
     24     4  size
     28     4  offset (relative to payload start)
     32     4  crc32
     36     4  reserved (0)
  payload starts at align16(192 + 40*file_count), entries concatenated.

The output is deterministic (no timestamps): the same inputs always produce
byte-identical packages, so build.py keeps reproducible images.

Usage:
  python tools/mkpkg.py --name hello --title "Hello UMPkg" --app-version 1.0.0 \\
      --exec HELLO.ELF --file HELLO.ELF=bin/hello.elf \\
      --file README.TXT=apps/hello/README.TXT -o packages/hello.umpkg
  python tools/mkpkg.py --inspect packages/hello.umpkg
"""
import argparse
import os
import re
import struct
import sys
import zlib

MAGIC = b"UMPKG1\x00\x00"
FORMAT = 1
HEADER_SIZE = 192
ENTRY_SIZE = 40
MAX_FILES = 16
MAX_FILE_SIZE = 64 * 1024
MAX_PACKAGE_SIZE = 64 * 1024        # UMDFS single-file limit (fs_write)
NAME_RE = re.compile(r"^[a-z0-9][a-z0-9_-]{0,22}$")
FILE_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]{0,22}$")
VER_RE = re.compile(r"^[0-9A-Za-z][0-9A-Za-z._-]{0,19}$")

HEADER_FMT = "<8sHHIIII24s40s20s24s24s32s"
ENTRY_FMT = "<24sIIII"
assert struct.calcsize(HEADER_FMT) == HEADER_SIZE
assert struct.calcsize(ENTRY_FMT) == ENTRY_SIZE

DEFAULT_ICON = "ICON.RAW"


class PkgError(Exception):
    pass


def _field(text, size, what):
    raw = text.encode("ascii", "strict")
    if len(raw) >= size:
        raise PkgError("%s too long for header (%d >= %d)" % (what, len(raw), size))
    return raw


def _check_name(name):
    if not NAME_RE.match(name):
        raise PkgError("bad app name %r (want [a-z0-9][a-z0-9_-]{0,22})" % name)
    return name


def _check_file_name(name):
    if not FILE_RE.match(name) or name in (".", ".."):
        raise PkgError("bad file name %r (want [A-Za-z0-9][A-Za-z0-9._-]{0,22})" % name)
    return name


def _check_deps(deps):
    out = []
    for part in deps.split(","):
        part = part.strip()
        if not part:
            continue
        out.append(_check_name(part))
    return ",".join(out)


def default_icon():
    """Deterministic 16x16 0x00RRGGBB icon (1 KB) used when none is supplied."""
    px = []
    for y in range(16):
        for x in range(16):
            # dark blue frame, blue gradient face, small white window glyph
            r = 0x20 + (x * 8) // 16
            g = 0x40 + (y * 10) // 16
            b = 0x90 + ((x + y) * 8) // 32
            c = (r << 16) | (g << 8) | b
            if x == 0 or y == 0 or x == 15 or y == 15:
                c = 0x00102038
            elif 4 <= x <= 11 and 4 <= y <= 11:
                if x in (4, 11) or y in (4, 11):
                    c = 0x00E8F0FF
                elif y == 5 and x in (5, 6, 7):
                    c = 0x00FFD860
                else:
                    c = 0x00184070
            px.append(c & 0xFFFFFFFF)
    return b"".join(struct.pack("<I", c) for c in px)


def read_icon(path):
    data = open(path, "rb").read()
    if len(data) != 16 * 16 * 4:
        raise PkgError("icon %s must be 16x16 raw 0x00RRGGBB (1024 bytes), got %d"
                       % (path, len(data)))
    return data


def build(name, title, app_version, exec_name, deps, files,
          icon_name=DEFAULT_ICON, icon_data=None, out_path=None):
    """Assemble a package. ``files`` is [(NAME, bytes)] in payload order."""
    _check_name(name)
    if not title:
        title = name
    if any(ord(c) < 32 or ord(c) > 126 for c in title):
        raise PkgError("title must be printable ASCII (no newlines/control chars)")
    ver = app_version or "1.0.0"
    if not VER_RE.match(ver):
        raise PkgError("bad app_version %r" % app_version)
    _check_file_name(exec_name)
    deps_s = _check_deps(deps or "")

    files = [(str(n), bytes(d)) for n, d in files]
    if icon_data is not None and icon_name:
        if any(n.upper() == icon_name.upper() for n, _ in files):
            raise PkgError("file table already contains %s" % icon_name)
        files.append((icon_name, icon_data))
    if not files:
        raise PkgError("package has no files")
    if len(files) > MAX_FILES:
        raise PkgError("too many files (%d > %d)" % (len(files), MAX_FILES))

    seen = set()
    total = 0
    for fname, data in files:
        _check_file_name(fname)
        if fname.upper() in seen:
            raise PkgError("duplicate file name %s" % fname)
        seen.add(fname.upper())
        if len(data) > MAX_FILE_SIZE:
            raise PkgError("%s is %d bytes, UMDFS limit is %d"
                           % (fname, len(data), MAX_FILE_SIZE))
        total += len(data)
    if exec_name.upper() not in seen:
        raise PkgError("exec %s is not in the file table" % exec_name)
    if icon_name and icon_name.upper() not in seen:
        raise PkgError("icon %s is not in the file table" % icon_name)

    payload_off = (HEADER_SIZE + ENTRY_SIZE * len(files) + 15) & ~15
    payload = bytearray()
    entries = []
    for fname, data in files:
        entries.append((fname, len(data), len(payload), zlib.crc32(data) & 0xFFFFFFFF))
        payload += data
    if payload_off + len(payload) > MAX_PACKAGE_SIZE:
        raise PkgError("package is %d bytes, UMDFS single-file limit is %d"
                       % (payload_off + len(payload), MAX_PACKAGE_SIZE))

    hdr = struct.pack(
        HEADER_FMT, MAGIC, FORMAT, HEADER_SIZE, 0, len(files), len(payload),
        zlib.crc32(payload) & 0xFFFFFFFF,
        _field(name, 24, "name"), _field(title, 40, "title"),
        _field(ver, 20, "app_version"), _field(exec_name, 24, "exec"),
        _field(icon_name, 24, "icon"), _field(deps_s, 32, "deps"))
    table = b"".join(
        struct.pack(ENTRY_FMT, _field(fname, 24, "file name"), size, off, crc, 0)
        for fname, size, off, crc in entries)
    blob = bytearray(payload_off)
    blob[:HEADER_SIZE] = hdr
    blob[HEADER_SIZE:HEADER_SIZE + len(table)] = table
    blob[payload_off:payload_off + len(payload)] = payload

    if out_path:
        d = os.path.dirname(os.path.abspath(out_path))
        if d:
            os.makedirs(d, exist_ok=True)
        open(out_path, "wb").write(blob)
    return bytes(blob)


def inspect(path):
    data = open(path, "rb").read()
    if len(data) < HEADER_SIZE:
        raise PkgError("short file (%d bytes)" % len(data))
    (magic, fmt, hsize, flags, count, psize, pcrc, name, title, ver,
     exec_name, icon, deps) = struct.unpack_from(HEADER_FMT, data, 0)
    if magic != MAGIC:
        raise PkgError("bad magic %r" % magic)
    if fmt != FORMAT or hsize != HEADER_SIZE:
        raise PkgError("unsupported format %d / header %d" % (fmt, hsize))
    if count < 1 or count > MAX_FILES:
        raise PkgError("bad file count %d" % count)
    p_off = (HEADER_SIZE + ENTRY_SIZE * count + 15) & ~15
    if p_off + psize > len(data):
        raise PkgError("payload out of bounds")
    payload = data[p_off:p_off + psize]
    if (zlib.crc32(payload) & 0xFFFFFFFF) != pcrc:
        raise PkgError("payload CRC mismatch")
    print("%s  (%d bytes)" % (path, len(data)))
    print("  name=%s version=%s exec=%s icon=%s deps=%s"
          % (name.decode(errors="replace").rstrip("\0"),
             ver.decode(errors="replace").rstrip("\0"),
             exec_name.decode(errors="replace").rstrip("\0"),
             icon.decode(errors="replace").rstrip("\0"),
             deps.decode(errors="replace").rstrip("\0")))
    print("  title=%s" % title.decode(errors="replace").rstrip("\0"))
    for i in range(count):
        fn, size, off, crc, _ = struct.unpack_from(ENTRY_FMT, data,
                                                   HEADER_SIZE + i * ENTRY_SIZE)
        got = zlib.crc32(payload[off:off + size]) & 0xFFFFFFFF
        print("  %-24s %6d bytes @ %-6d crc32=%08x %s"
              % (fn.decode(errors="replace").rstrip("\0"), size, off, crc,
                 "OK" if got == crc else "BAD"))
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description="build/inspect a .umpkg package")
    ap.add_argument("--inspect", metavar="PKG", help="print package contents and exit")
    ap.add_argument("--name", help="app name (also /apps/<name> directory)")
    ap.add_argument("--title", default="", help="display title")
    ap.add_argument("--app-version", default="1.0.0", help="application version")
    ap.add_argument("--exec", help="executable file name inside the package")
    ap.add_argument("--icon", default=DEFAULT_ICON,
                    help="icon file name (default ICON.RAW, empty to disable)")
    ap.add_argument("--icon-file", help="16x16 raw icon file to embed")
    ap.add_argument("--deps", default="", help="comma separated dependency names")
    ap.add_argument("--file", action="append", default=[], metavar="NAME=PATH",
                    help="payload file (repeatable)")
    ap.add_argument("-o", "--out", help="output .umpkg")
    args = ap.parse_args(argv)

    try:
        if args.inspect:
            return inspect(args.inspect)
        if not args.name or not args.exec or not args.out:
            ap.error("--name, --exec and --out are required to build")
        files = []
        for spec in args.file:
            if "=" not in spec:
                raise PkgError("--file wants NAME=PATH, got %r" % spec)
            fname, path = spec.split("=", 1)
            files.append((fname, open(path, "rb").read()))
        icon_data = None
        if args.icon:
            if args.icon_file:
                icon_data = read_icon(args.icon_file)
            else:
                icon_data = default_icon()
        blob = build(args.name, args.title, args.app_version, args.exec,
                     args.deps, files, args.icon, icon_data, args.out)
        print("  %s: %d bytes, %d files" % (args.out, len(blob), len(files) + (1 if icon_data else 0)))
        return 0
    except (PkgError, OSError) as e:
        print("mkpkg: %s" % e, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
