#!/usr/bin/env python3
"""Launch the Fastix text console in a QEMU display window."""
import json
import os
from pathlib import Path
import sys


def main():
    config = Path(__file__).resolve().parents[1] / "build/shell-img/qemu.json"
    if not config.exists():
        sys.exit("Build the console image with tools/build_shell.sh first.")
    cfg = json.loads(config.read_text())
    cmd = [cfg["binary"], "-machine", cfg["machine"], "-cpu", cfg["cpu"],
           "-m", str(cfg["memory_mib"]), "-serial", "stdio", "-monitor", "none",
           "-semihosting-config", "enable=on,target=native,userspace=on",
           "-kernel", cfg["image"], "-global", "virtio-mmio.force-legacy=false",
           "-device", "virtio-gpu-device", "-device", "virtio-keyboard-device"]
    if cfg.get("virtio_rng"):
        cmd += ["-device", "virtio-rng-device"]
    if cfg.get("virtio_net"):
        cmd += ["-netdev", "user,id=net0,restrict=on", "-device", "virtio-net-device,netdev=net0"]
    os.execvp(cmd[0], cmd + sys.argv[1:])


if __name__ == "__main__":
    main()
