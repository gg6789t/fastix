#!/usr/bin/env python3
"""Build a deterministic Fastix boot rootfs CPIO archive (rootfs.cpio).

Packs /sbin/init, /bin/sh (dash), /bin/awk (onetrue-awk), /bin/toybox +
all enabled applet symlinks, /etc/{rc,passwd,group,fstab,profile,hostname},
isolated driver ELFs (/lib/drivers/*), and optional extra files or scripts.
"""

import argparse
import os
from pathlib import PurePosixPath
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import mkinitramfs as cpio  # noqa: E402

SBIN_LINKS = {"reboot", "poweroff", "halt", "mount", "umount", "chroot"}
INSTALL_DIRS = ("bin", "sbin", "lib", "include")


def install_path(path: str) -> str:
    """The boot unpacker requires real parent directories for archive entries."""
    parts = PurePosixPath(path.lstrip("/")).parts
    if len(parts) >= 3 and parts[:2] == ("usr", "local") and parts[2] in INSTALL_DIRS:
        return "/".join(("usr", *parts[2:]))
    return path


def toybox_applets(toybox_build: str) -> list[str]:
    cfg_h = open(os.path.join(toybox_build, "generated", "config.h"), encoding="utf-8").read()
    newtoys = open(os.path.join(toybox_build, "generated", "newtoys.h"), encoding="utf-8").read()
    enabled = set(re.findall(r"#define CFG_(\w+)\s+1\b", cfg_h))
    names = []
    for m in re.finditer(r"USE_(\w+)\((?:NEWTOY|OLDTOY)\(([^,\s]+)", newtoys):
        name = m.group(2)
        if m.group(1) in enabled and name not in ("toybox", "sh", "init", ":"):
            names.append(name)
    return sorted(set(names))


def main() -> int:
    ap = argparse.ArgumentParser(description="Build deterministic Fastix rootfs.cpio.")
    ap.add_argument("--build", default=os.path.join(ROOT, "build"), help="Fastix build dir")
    ap.add_argument("--out", required=True, help="Output CPIO archive path")
    ap.add_argument("--rc", default=None, help="Override /etc/rc with host file")
    ap.add_argument("--file", action="append", default=[], help="Extra archive_path=host_path[:mode]")
    ap.add_argument("--dir", action="append", default=[], help="Extra dir[:mode]")
    args = ap.parse_args()

    ul = os.path.join(args.build, "userland")
    etc_dir = os.path.join(ROOT, "rootfs", "etc")
    out = bytearray()
    ino = 1

    def add_dir(path: str, mode: int) -> None:
        nonlocal ino
        cpio.append_entry(out, ino, cpio.S_IFDIR | mode, 2, path, b"")
        ino += 1

    def add_file(dst: str, src: str, mode: int) -> None:
        nonlocal ino
        with open(src, "rb") as f:
            data = f.read()
        cpio.append_entry(out, ino, cpio.S_IFREG | mode, 1, dst, data)
        ino += 1

    def add_text(dst: str, text: str, mode: int) -> None:
        nonlocal ino
        cpio.append_entry(out, ino, cpio.S_IFREG | mode, 1, dst, text.encode("utf-8"))
        ino += 1

    def add_link(dst: str, target: str) -> None:
        nonlocal ino
        cpio.append_entry(out, ino, cpio.S_IFLNK | 0o777, 1, dst, target.encode("utf-8"))
        ino += 1

    base_dirs = [
        ("bin", 0o755),
        ("sbin", 0o755),
        ("usr", 0o755),
        ("usr/local", 0o755),
        ("dev", 0o755),
        ("proc", 0o555),
        ("tmp", 0o1777),
        ("root", 0o700),
        ("mnt", 0o755),
        ("lib", 0o755),
        ("lib/drivers", 0o755),
        ("etc", 0o755),
    ]
    for path, mode in base_dirs:
        add_dir(path, mode)
    for name in INSTALL_DIRS:
        add_dir(f"usr/{name}", 0o755)
        add_link(f"usr/local/{name}", f"/usr/{name}")
    for spec in args.dir:
        path, mode = cpio.parse_mode(spec, 0o755)
        add_dir(install_path(path), mode)

    # Core userland binaries
    add_file("sbin/init", os.path.join(ul, "init.stripped"), 0o755)
    add_file("bin/sh", os.path.join(ul, "dash", "src", "dash.stripped"), 0o755)
    add_file("bin/toybox", os.path.join(ul, "toybox", "toybox.stripped"), 0o755)
    add_file("bin/awk", os.path.join(ul, "awk", "awk.stripped"), 0o755)
    add_link("usr/bin/awk", "/bin/awk")

    # Toybox symlinks
    for name in toybox_applets(os.path.join(ul, "toybox")):
        if name in SBIN_LINKS:
            add_link(f"sbin/{name}", "../bin/toybox")
        else:
            add_link(f"bin/{name}", "toybox")

    # /etc configuration files
    add_text("etc/hostname", "fastix\n", 0o644)
    add_file("etc/rc", args.rc if args.rc else os.path.join(etc_dir, "rc"), 0o755)
    for cfg in ("passwd", "group", "fstab", "profile"):
        add_file(f"etc/{cfg}", os.path.join(etc_dir, cfg), 0o644)

    # Isolated Rank 20 driver ELFs
    for drv in ("uart_pl011", "rtc_pl031", "virtio_rng", "virtio_blk", "fault_test", "virtio_net",
                "virtio_gpu", "virtio_keyboard"):
        add_file(f"lib/drivers/{drv}", os.path.join(args.build, f"{drv}.stripped"), 0o755)

    # Optional extra files
    for spec in args.file:
        dst, rest = spec.split("=", 1)
        src, mode = cpio.parse_mode(rest, 0o755)
        add_file(install_path(dst), src, mode)

    cpio.append_entry(out, 0, 0, 1, "TRAILER!!!", b"")
    tmp = args.out + ".tmp"
    with open(tmp, "wb") as f:
        f.write(out)
    os.replace(tmp, args.out)
    print(f"mkrootfs: wrote {args.out} ({len(out)} bytes, {ino - 1} entries)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
