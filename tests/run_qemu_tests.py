#!/usr/bin/env python3
"""Boot a Fastix image headless in QEMU and check its test markers.

A boot passes only if: at least one "[FASTIX-TEST PASS]", no "[FASTIX-TEST FAIL]",
"[FASTIX-SUITE DONE rc=0]" was printed, and QEMU then exited by itself with status 0.

The main boot gets a blank scratch disk. Then, unless --disk or --no-ext2 is given, each
ext2 block size gets a fresh image from tools/ext2img.py and two boots (vmtest sees the ext2
disk and runs only its ext2 tests); after each boot the image must pass `ext2img.py check
--expect-clean` and hold exactly the bytes the boot wrote.

Usage: tests/run_qemu_tests.py [--build DIR] [--disk FILE] [--no-ext2] [--timeout SECONDS]
                               [--log FILE] [--quiet]
"""
import argparse
import json
import os
import re
import select
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                                "tools"))
import ext2img  # noqa: E402  (tools/ext2img.py)

PASS_RE = re.compile(r"\[FASTIX-TEST PASS\] ([^\s:]+)")
FAIL_RE = re.compile(r"\[FASTIX-TEST FAIL\] ([^\s:]+)")
DONE_RE = re.compile(r"\[FASTIX-SUITE DONE rc=(-?\d+)\]")
EXIT_GRACE_S = 5.0  # time QEMU gets to exit by itself after the DONE marker
# seL4 debug kernel messages that mean the system cannot finish; stop at once.
FATAL_RE = re.compile(r"has no fault handler|KERNEL PANIC|halting\.\.\.")


def qemu_command(build_dir, disk_path=None):
    with open(os.path.join(build_dir, "qemu.json")) as f:
        cfg = json.load(f)
    cmd = [
        cfg["binary"],
        "-machine", cfg["machine"],
        "-cpu", cfg["cpu"],
        "-m", str(cfg["memory_mib"]),
        "-display", "none",
        "-serial", "stdio",
        "-monitor", "none",
        "-semihosting-config", "enable=on,target=native,userspace=on",
        "-kernel", cfg["image"],
    ]
    if cfg.get("virtio_rng"):
        cmd += ["-device", "virtio-rng-device"]
    if cfg.get("virtio_net"):
        cmd += [
            "-netdev", "user,id=net0,restrict=on",
            "-device", "virtio-net-device,netdev=net0",
        ]
    temp_disk = None
    if cfg.get("virtio_blk") or disk_path is not None:
        if disk_path is None:
            fd, temp_disk = tempfile.mkstemp(prefix="fastix-blk-", suffix=".img")
            os.ftruncate(fd, 1024 * 1024)  # 1 MiB raw test disk
            os.close(fd)
            disk_path = temp_disk
        cmd += [
            "-drive", f"file={disk_path},if=none,format=raw,id=hd0",
            "-device", "virtio-blk-device,drive=hd0",
        ]
    return cmd, temp_disk


def run(cmd, timeout_s, stall_s, quiet):
    """Run QEMU, return (lines, exit_code_or_None, why_stopped_or_None, done_after_s, fatal_line).

    why_stopped is "timeout" (whole run too long) or "stall" (no output for stall_s seconds).
    """
    start = time.monotonic()
    proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT)
    lines, pending = [], b""
    done_at = None
    fatal = None
    why_stopped = None
    last_output = start
    while True:
        now = time.monotonic()
        if done_at is None:
            deadline = min(start + timeout_s, last_output + stall_s)
        else:
            deadline = done_at + EXIT_GRACE_S
        if now >= deadline:
            if done_at is None:
                why_stopped = "timeout" if now >= start + timeout_s else "stall"
            break
        ready, _, _ = select.select([proc.stdout], [], [], deadline - now)
        if not ready:
            continue
        chunk = os.read(proc.stdout.fileno(), 4096)
        if not chunk:  # QEMU exited and closed its output
            break
        pending += chunk
        last_output = time.monotonic()
        while b"\n" in pending:
            raw, pending = pending.split(b"\n", 1)
            line = raw.decode("utf-8", "replace").rstrip("\r")
            lines.append(line)
            if not quiet:
                print(line, flush=True)
            if done_at is None and DONE_RE.search(line):
                done_at = time.monotonic()
            if fatal is None and FATAL_RE.search(line):
                fatal = line
                done_at = time.monotonic()  # collect a few more lines, then stop
    if pending:
        lines.append(pending.decode("utf-8", "replace").rstrip("\r"))
    try:
        exit_code = proc.wait(timeout=1.0)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait()
        exit_code = None  # did not exit by itself
    done_after = None if done_at is None else done_at - start
    return lines, exit_code, why_stopped, done_after, fatal


EXT2_BLOCK_SIZES = (1024, 4096)
EXT2_IMAGE_BYTES = 32 * 1024 * 1024
BIG_SIZE, BIG_SEED = 3 * 1024 * 1024 + 123, 41  # tests/vm/test_ext2.c
MM_SIZE, MM_SEED = 3 * 4096, 13


def boot(name, build, disk, args):
    """One QEMU boot; returns (passed test names, problems)."""
    cmd, temp_disk = qemu_command(build, disk)
    try:
        lines, exit_code, why_stopped, done_after, fatal = run(cmd, args.timeout,
                                                               args.stall, args.quiet)
    finally:
        if temp_disk is not None and os.path.exists(temp_disk):
            os.unlink(temp_disk)
    if args.log:
        with open(args.log, "a") as f:
            f.write(f"=== boot: {name} ===\n" + "\n".join(lines) + "\n")
    passed = [m.group(1) for line in lines for m in [PASS_RE.search(line)] if m]
    failed = [m.group(1) for line in lines for m in [FAIL_RE.search(line)] if m]
    done = [int(m.group(1)) for line in lines for m in [DONE_RE.search(line)] if m]
    problems = []
    if fatal:
        problems.append("seL4 reported a fatal error: " + fatal.strip())
    if why_stopped == "timeout":
        problems.append(f"timed out after {args.timeout:.0f}s without a DONE marker")
    elif why_stopped == "stall":
        last = passed[-1] if passed else "(none)"
        problems.append(f"hung: no output for {args.stall:.0f}s; the test after '{last}' is stuck")
    if not done:
        problems.append("no [FASTIX-SUITE DONE] marker")
    elif done[-1] != 0:
        problems.append(f"suite reported rc={done[-1]}")
    if failed:
        problems.append("failed tests: " + ", ".join(failed))
    if not passed:
        problems.append("no passing tests")
    if exit_code is None:
        problems.append("QEMU did not exit by itself (semihosting exit not reached)")
    elif exit_code != 0:
        problems.append(f"QEMU exited with status {exit_code}")
    print(f"boot {name}: {len(passed)} passed, {len(failed)} failed" +
          (f", DONE after {done_after:.3f}s" if done_after is not None else ""))
    return passed, [f"{name}: {p}" for p in problems]


def ext2_host_check(path, second):
    """Checks the disk after a boot on the host; returns a list of problems."""
    with open(path, "rb") as f:
        img = ext2img.Image(f.read())
    problems = ext2img.Checker(img).run(expect_clean=True)

    def content(p):
        try:
            return img.read(img.lookup(p))
        except (FileNotFoundError, ValueError):
            return None

    small = b"boot one\nboot two\n" if second else b"boot one\n"
    if content("/w/small") != small:
        problems.append(f"/w/small is {content('/w/small')!r}, expected {small!r}")
    if content("/w/mm") != ext2img.pattern(MM_SEED, MM_SIZE):
        problems.append("/w/mm does not hold the bytes written through MAP_SHARED")
    piped = content("/w/piped")
    want = b"through a pipe into a mapped hole\n"
    if piped is None or piped[1000:1000 + len(want)] != want:
        problems.append("/w/piped lacks the bytes procd wrote into the mapping")
    if content("/w/child") != b"from the child\n":
        problems.append("/w/child lacks the bytes of a child that exited without close")
    big = content("/w/big")
    if second and big is not None:
        problems.append("/w/big still exists after boot 2 deleted it")
    if not second and big != ext2img.pattern(BIG_SEED, BIG_SIZE):
        problems.append("/w/big does not hold the pattern boot 1 wrote")
    return problems


def ext2_boots(build, args):
    """Two boots per block size on a fresh ext2 image; returns (passed, problems)."""
    passed, problems = [], []
    for bs in EXT2_BLOCK_SIZES:
        fd, path = tempfile.mkstemp(prefix=f"fastix-ext2-{bs}-", suffix=".img")
        os.close(fd)
        try:
            raw = ext2img.Builder(EXT2_IMAGE_BYTES, bs, 256).build(populate=True)
            with open(path, "wb") as f:
                f.write(raw)
            for second in (False, True):
                name = f"ext2-{bs}-{'second' if second else 'first'}"
                p, probs = boot(name, build, path, args)
                passed += p
                problems += probs
                if probs:
                    break
                problems += [f"{name}: host check: {x}" for x in ext2_host_check(path, second)]
        finally:
            os.unlink(path)
    return passed, problems


def main():
    repo = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--build", default=os.path.join(repo, "build"), help="build directory")
    ap.add_argument("--disk", help="attach this raw disk image as virtio-blk (one boot only)")
    ap.add_argument("--no-ext2", action="store_true", help="skip the ext2 two-boot runs")
    ap.add_argument("--timeout", type=float, default=60.0, help="seconds before giving up")
    ap.add_argument("--stall", type=float, default=90.0,
                    help="seconds without any output before treating a test as hung")
    ap.add_argument("--log", help="also write the serial log to this file")
    ap.add_argument("--quiet", action="store_true", help="do not echo serial output")
    args = ap.parse_args()
    if args.log:
        open(args.log, "w").close()

    passed, problems = boot("main", args.build, args.disk, args)
    if args.disk is None and not args.no_ext2:
        p, probs = ext2_boots(args.build, args)
        passed += p
        problems += probs

    print("---")
    print(f"tests passed: {len(passed)} ({', '.join(passed) or '-'})")
    if problems:
        print("RESULT: FAIL - " + "; ".join(problems))
        return 1
    print("RESULT: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
