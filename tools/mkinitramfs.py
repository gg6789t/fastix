#!/usr/bin/env python3
"""Build a deterministic SVR4 newc ("070701") CPIO initramfs archive.

Usage:
  mkinitramfs.py --out initramfs.cpio \\
      --dir bin:0755 --dir dev:0755 --dir proc:0555 --dir tmp:01777 \\
      --file bin/vmtest=build/vmtest.stripped:0755 \\
      --text etc/hostname='fastix\\n':0644 \\
      --symlink bin/hello_link=hello_static
"""

import argparse
import os
import sys

S_IFDIR = 0o040000
S_IFREG = 0o100000
S_IFLNK = 0o120000


def pad4(buf: bytearray) -> None:
    rem = len(buf) & 3
    if rem:
        buf.extend(b"\x00" * (4 - rem))


def append_entry(
    out: bytearray,
    ino: int,
    mode: int,
    nlink: int,
    name: str,
    data: bytes,
) -> None:
    name_b = name.lstrip("/").encode("utf-8") + b"\x00"
    hdr = (
        f"070701"
        f"{ino:08X}{mode:08X}{0:08X}{0:08X}{nlink:08X}{0:08X}"
        f"{len(data):08X}{0:08X}{0:08X}{0:08X}{0:08X}"
        f"{len(name_b):08X}{0:08X}"
    ).encode("ascii")
    assert len(hdr) == 110
    out.extend(hdr)
    out.extend(name_b)
    pad4(out)
    if data:
        out.extend(data)
        pad4(out)


def parse_mode(text: str, default: int) -> tuple[str, int]:
    if ":" in text:
        head, mode_s = text.rsplit(":", 1)
        if mode_s and all(c in "01234567" for c in mode_s):
            return head, int(mode_s, 8)
    return text, default


def unescape_text(raw: str) -> bytes:
    out = []
    i = 0
    while i < len(raw):
        if raw[i] == "\\" and i + 1 < len(raw):
            nxt = raw[i + 1]
            if nxt == "n":
                out.append("\n")
            elif nxt == "t":
                out.append("\t")
            elif nxt == "r":
                out.append("\r")
            elif nxt == "\\":
                out.append("\\")
            else:
                out.append("\\" + nxt)
            i += 2
        else:
            out.append(raw[i])
            i += 1
    return "".join(out).encode("utf-8")


def main() -> int:
    ap = argparse.ArgumentParser(description="Build a deterministic newc CPIO initramfs.")
    ap.add_argument("--out", required=True, help="Output CPIO archive path")
    ap.add_argument("--dir", action="append", default=[], help="path[:octal_mode]")
    ap.add_argument("--file", action="append", default=[], help="archive_path=host_path[:octal_mode]")
    ap.add_argument("--text", action="append", default=[], help="archive_path=text[:octal_mode]")
    ap.add_argument("--symlink", action="append", default=[], help="archive_path=target")
    args = ap.parse_args()

    out = bytearray()
    ino = 1

    for spec in args.dir:
        path, mode = parse_mode(spec, 0o755)
        append_entry(out, ino, S_IFDIR | mode, 2, path, b"")
        ino += 1

    for spec in args.file:
        if "=" not in spec:
            print(f"mkinitramfs: bad --file spec: {spec}", file=sys.stderr)
            return 2
        dst, rest = spec.split("=", 1)
        src, mode = parse_mode(rest, 0o755)
        with open(src, "rb") as f:
            data = f.read()
        append_entry(out, ino, S_IFREG | mode, 1, dst, data)
        ino += 1

    for spec in args.text:
        if "=" not in spec:
            print(f"mkinitramfs: bad --text spec: {spec}", file=sys.stderr)
            return 2
        dst, rest = spec.split("=", 1)
        raw, mode = parse_mode(rest, 0o644)
        data = unescape_text(raw)
        append_entry(out, ino, S_IFREG | mode, 1, dst, data)
        ino += 1

    for spec in args.symlink:
        if "=" not in spec:
            print(f"mkinitramfs: bad --symlink spec: {spec}", file=sys.stderr)
            return 2
        dst, target = spec.split("=", 1)
        append_entry(out, ino, S_IFLNK | 0o777, 1, dst, target.encode("utf-8"))
        ino += 1

    append_entry(out, 0, 0, 1, "TRAILER!!!", b"")

    tmp = args.out + ".tmp"
    with open(tmp, "wb") as f:
        f.write(out)
    os.replace(tmp, args.out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
