#!/usr/bin/env python3
"""Phase 6 verification harness:
1. Cold-boot interactive /bin/sh prompt time (<= 1.5 s TCG) & RAM (<= 16 MB).
2. Automated interactive console/PTY session: canonical editing, pipes,
   redirections, Ctrl-C (SIGINT), Ctrl-Z (SIGTSTP), jobs, bg, fg, poweroff.
3. Byte-for-byte differential tests of dash, toybox, and onetrue-awk against
   host builds of the exact same pinned upstreams.
4. Upstream pjdfstest core VFS compliance suite on both tmpfs and ext2.
"""

import difflib
import glob
import hashlib
import json
import os
import re
import select
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
SHELL_BUILD = os.path.join(BUILD, "shell-img")
USERLAND = os.path.join(BUILD, "userland")
PJDFS_SRC = os.path.join(ROOT, ".deps", "userland", "pjdfstest")
AWK_TESTDIR = os.path.join(ROOT, ".deps", "userland", "awk-20250116", "testdir")
TOYBOX_TESTS = os.path.join(ROOT, ".deps", "userland", "toybox-0.8.11", "tests")

# Unmodified upstream toybox 0.8.11 tests/*.test suites that are POSIX-sh clean
# (no bash-only [[ / $'...' / <<< / txpect) and enabled in fastix.config.
# Excludes date (requires /usr/share/zoneinfo tzdata) and timeout (requires Phase 7 poll()).
TOYBOX_UPSTREAM_SUITES = [
    "base64",
    "basename",
    "cat",
    "cmp",
    "cpio",
    "dd",
    "dirname",
    "echo",
    "expand",
    "expr",
    "gunzip",
    "head",
    "id",
    "kill",
    "link",
    "md5sum",
    "mkdir",
    "mkfifo",
    "mv",
    "nl",
    "pwd",
    "rm",
    "rmdir",
    "seq",
    "sha256sum",
    "sort",
    "split",
    "stat",
    "strings",
    "tee",
    "touch",
    "tr",
    "truncate",
    "zcat",
]

# Upstream awk REGRESS tests that call rand() without fixed PRNG algorithm
# (musl random() differs from macOS BSD random(), so byte-for-byte hash differs).
AWK_REGRESS_PRNG_EXCLUDE = {"t.randk", "p.48b"}

# Core upstream pjdfstest TAP scripts exercising POSIX VFS semantics on tmpfs & ext2.
# Excludes scripts requiring features outside Phase 6: AF_UNIX bind() (Phase 7 netd),
# FreeBSD chflags/O_SHLOCK, EROFS mounts, ETXTBSY, >2GB files, 65000-link EMLINK, and
# 4096-byte shell dirgen_max loops.
PJDFS_SCRIPTS = [
    "chmod/02.t",
    "chmod/04.t",
    "chmod/05.t",
    "chmod/06.t",
    "chmod/07.t",
    "chmod/12.t",
    "chown/02.t",
    "chown/04.t",
    "chown/05.t",
    "chown/06.t",
    "ftruncate/00.t",
    "ftruncate/01.t",
    "ftruncate/02.t",
    "ftruncate/04.t",
    "ftruncate/05.t",
    "ftruncate/06.t",
    "ftruncate/07.t",
    "ftruncate/09.t",
    "ftruncate/13.t",
    "link/02.t",
    "link/04.t",
    "link/06.t",
    "link/07.t",
    "link/08.t",
    "link/11.t",
    "mkdir/00.t",
    "mkdir/02.t",
    "mkdir/04.t",
    "mkdir/05.t",
    "mkdir/06.t",
    "mkdir/07.t",
    "mkfifo/00.t",
    "mkfifo/02.t",
    "mkfifo/04.t",
    "mkfifo/05.t",
    "mkfifo/06.t",
    "mkfifo/07.t",
    "mknod/00.t",
    "mknod/02.t",
    "mknod/04.t",
    "mknod/05.t",
    "mknod/06.t",
    "mknod/07.t",
    "mknod/11.t",
    "open/00.t",
    "open/02.t",
    "open/04.t",
    "open/05.t",
    "open/06.t",
    "open/07.t",
    "open/08.t",
    "open/12.t",
    "open/13.t",
    "open/16.t",
    "open/23.t",
    "open/26.t",
    "rename/01.t",
    "rename/03.t",
    "rename/04.t",
    "rename/05.t",
    "rename/11.t",
    "rename/18.t",
    "rename/19.t",
    "rename/21.t",
    "rename/24.t",
    "rmdir/00.t",
    "rmdir/01.t",
    "rmdir/02.t",
    "rmdir/04.t",
    "rmdir/05.t",
    "rmdir/07.t",
    "rmdir/08.t",
    "rmdir/11.t",
    "rmdir/12.t",
    "symlink/00.t",
    "symlink/01.t",
    "symlink/02.t",
    "symlink/04.t",
    "symlink/05.t",
    "symlink/06.t",
    "symlink/07.t",
    "truncate/00.t",
    "truncate/01.t",
    "truncate/02.t",
    "truncate/04.t",
    "truncate/05.t",
    "truncate/06.t",
    "truncate/07.t",
    "truncate/09.t",
    "truncate/13.t",
    "unlink/01.t",
    "unlink/02.t",
    "unlink/04.t",
    "unlink/05.t",
    "unlink/06.t",
    "unlink/07.t",
    "unlink/08.t",
    "unlink/14.t",
    "utimensat/01.t",
    "utimensat/02.t",
    "utimensat/04.t",
    "utimensat/05.t",
    "utimensat/06.t",
    "utimensat/07.t",
]


def qemu_cmd(image_path: str, disk_path: str | None = None) -> list[str]:
    cfg = json.load(open(os.path.join(SHELL_BUILD, "qemu.json"), encoding="utf-8"))
    cmd = [
        cfg["binary"],
        "-machine",
        cfg["machine"],
        "-cpu",
        cfg["cpu"],
        "-m",
        str(cfg["memory_mib"]),
        "-display",
        "none",
        "-serial",
        "stdio",
        "-monitor",
        "none",
        "-semihosting-config",
        "enable=on,target=native,userspace=on",
        "-kernel",
        image_path,
    ]
    if cfg.get("virtio_rng"):
        cmd += ["-device", "virtio-rng-device"]
    if cfg.get("virtio_net"):
        cmd += [
            "-netdev",
            "user,id=net0,restrict=on",
            "-device",
            "virtio-net-device,netdev=net0",
        ]
    if disk_path is not None:
        cmd += [
            "-drive",
            f"file={disk_path},if=none,format=raw,id=hd0",
            "-device",
            "virtio-blk-device,drive=hd0",
        ]
    return cmd


class QemuSession:
    def __init__(self, image_path: str, disk_path: str | None = None):
        self.t0 = time.monotonic()
        self.proc = subprocess.Popen(
            qemu_cmd(image_path, disk_path),
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
        )
        self.buf = bytearray()
        self.cursor = 0

    def read_until(self, needle: bytes, timeout: float = 15.0) -> tuple[bool, bytes]:
        deadline = time.monotonic() + timeout
        start = self.cursor
        while time.monotonic() < deadline:
            idx = self.buf.find(needle, start)
            if idx != -1:
                end = idx + len(needle)
                chunk = bytes(self.buf[start:end])
                self.cursor = end
                return True, chunk
            r, _, _ = select.select([self.proc.stdout], [], [], 0.05)
            if r:
                data = os.read(self.proc.stdout.fileno(), 4096)
                if not data:
                    break
                self.buf.extend(data)
        chunk = bytes(self.buf[start:])
        self.cursor = len(self.buf)
        return False, chunk

    def send(self, data: bytes) -> None:
        assert self.proc.stdin is not None
        self.proc.stdin.write(data)
        self.proc.stdin.flush()

    def read_to_eof(self, timeout: float = 180.0, stream_prefixes: tuple[str, ...] = ()) -> int | None:
        assert self.proc.stdout is not None
        deadline = time.monotonic() + timeout
        fd = self.proc.stdout.fileno()
        line_pos = 0
        while time.monotonic() < deadline:
            rem = max(0.05, min(0.25, deadline - time.monotonic()))
            r, _, _ = select.select([self.proc.stdout], [], [], rem)
            if r:
                data = os.read(fd, 16384)
                if not data:
                    break
                self.buf.extend(data)
                if stream_prefixes:
                    while True:
                        nl = self.buf.find(b"\n", line_pos)
                        if nl == -1:
                            break
                        line = self.buf[line_pos:nl].decode("utf-8", errors="replace").rstrip("\r")
                        line_pos = nl + 1
                        if any(line.startswith(p) for p in stream_prefixes):
                            print(f"  [qemu] {line}", flush=True)
            elif self.proc.poll() is not None:
                while True:
                    data = os.read(fd, 16384)
                    if not data:
                        break
                    self.buf.extend(data)
                break
        return self.close(wait_s=5.0)

    def close(self, wait_s: float = 5.0) -> int | None:
        try:
            rc = self.proc.wait(timeout=wait_s)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            rc = self.proc.wait(timeout=5.0)
        return rc


def build_image_with_extras(extra_args: list[str]) -> str:
    cmd = [os.path.join(ROOT, "tools", "build_shell.sh")] + extra_args
    subprocess.run(cmd, check=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    libdir = os.path.join(BUILD, "sysroot", "usr", "lib")
    for name in ("dash/src/dash.stripped", "awk/awk.stripped", "toybox/toybox.stripped"):
        binary = os.stat(os.path.join(USERLAND, name))
        for archive in ("libc.a", "libfastix_sys.a"):
            if binary.st_mtime_ns < os.stat(os.path.join(libdir, archive)).st_mtime_ns:
                raise RuntimeError(f"stale userland binary {name} predates {archive}")
    return os.path.join(SHELL_BUILD, "fastix-image.elf")


def check_console_mounts(sess: QemuSession) -> list[str]:
    failures = []
    sess.send(b"cat /proc/mounts\n")
    ok, out = sess.read_until(b"fastix# ", timeout=5.0)
    mounts = [line.split()[1:3] for line in out.splitlines() if len(line.split()) >= 3]
    for path, fs in [(b"/dev", b"devfs"), (b"/proc", b"procfs"), (b"/dev/shm", b"tmpfs")]:
        if not ok or [kind for target, kind in mounts if target == path] != [fs]:
            failures.append(f"FAIL: expected one {fs!r} mount at {path!r}, got {out!r}")

    sess.send(b"tty && tty </dev/tty1 && tty </dev/tty\n")
    ok, out = sess.read_until(b"fastix# ", timeout=5.0)
    if not ok or out.splitlines().count(b"/dev/console") != 3:
        failures.append(f"FAIL: console, alias or controlling terminal lookup {out!r}")

    sess.send(b"echo shm-ok >/dev/shm/probe && cat /dev/shm/probe && rm /dev/shm/probe && echo removed\n")
    ok, out = sess.read_until(b"fastix# ", timeout=5.0)
    if not ok or b"\nshm-ok\nremoved\n" not in out.replace(b"\r\n", b"\n"):
        failures.append(f"FAIL: /dev/shm write, read or unlink {out!r}")
    return failures


def check_install_paths(sess: QemuSession) -> list[str]:
    failures = []
    for name in (b"bin", b"sbin", b"lib", b"include"):
        path = b"/usr/" + name
        alias = b"/usr/local/" + name
        sess.send(b"test -d " + alias + b" && readlink " + alias + b"\n")
        ok, out = sess.read_until(b"fastix# ", timeout=5.0)
        if not ok or path not in out.splitlines():
            failures.append(f"FAIL: expected {alias!r} to link to {path!r}, got {out!r}")

    for path in (b"/bin/new", b"/sbin/new", b"/sbin/init", b"/usr/bin/awk"):
        sess.send(b"echo x >>" + path + b"\n")
        ok, out = sess.read_until(b"fastix# ", timeout=5.0)
        if not ok or b"Read-only file system" not in out:
            failures.append(f"FAIL: expected read-only error for {path!r}, got {out!r}")

    # Exercise both install spellings and confirm lookup in a fresh child shell.
    sess.send(
        b"ln -s /bin/sh /usr/local/bin/localcmd && ln -s /bin/sh /usr/local/sbin/localadmin && "
        b"/bin/sh -c 'localcmd -c \"echo user\" && localadmin -c \"echo admin\" && echo \"$PATH\"'\n"
    )
    ok, out = sess.read_until(b"fastix# ", timeout=5.0)
    expected = b"user\nadmin\n/bin:/sbin:/usr/bin:/usr/sbin\n"
    if not ok or expected not in out.replace(b"\r\n", b"\n"):
        failures.append(f"FAIL: compatibility lookup or exported PATH {out!r}")

    sess.send(
        b"ln -s /bin/sh /usr/bin/manual && ln -s /bin/sh /usr/sbin/admin && "
        b"ln -s /bin/false /usr/bin/ls && ln -s /bin/false /usr/sbin/mount && "
        b"/bin/sh -c 'for c in manual admin ls mount awk; do command -v $c; done'\n"
    )
    ok, out = sess.read_until(b"fastix# ", timeout=5.0)
    expected = b"/usr/bin/manual\n/usr/sbin/admin\n/bin/ls\n/sbin/mount\n/bin/awk\n"
    if not ok or expected not in out.replace(b"\r\n", b"\n"):
        failures.append(f"FAIL: manual install or base command priority {out!r}")

    sess.send(b"test ! -L /bin/awk && readlink /usr/bin/awk && /usr/bin/awk 'BEGIN {print 7}'\n")
    ok, out = sess.read_until(b"fastix# ", timeout=5.0)
    if not ok or b"\n/bin/awk\n7\n" not in out.replace(b"\r\n", b"\n"):
        failures.append(f"FAIL: base awk or compatibility link {out!r}")
    return failures


def test_interactive_boot_and_jobctl() -> tuple[bool, list[str]]:
    notes = []
    image = build_image_with_extras([])
    img_bytes = os.path.getsize(image)
    notes.append(f"shell image size = {img_bytes} B ({img_bytes / (1024 * 1024):.2f} MiB)")

    sess = QemuSession(image)
    ok, _ = sess.read_until(b"fastix# ", timeout=10.0)
    boot_s = time.monotonic() - sess.t0
    notes.append(f"cold boot to /bin/sh prompt = {boot_s:.3f} s (budget <= 1.500 s)")
    if not ok or boot_s > 1.5:
        sess.close(1.0)
        return False, notes + [f"FAIL: prompt_ok={ok} boot_s={boot_s:.3f}"]

    # Check idle RAM usage from /proc/meminfo
    sess.send(b"cat /proc/meminfo\n")
    ok, out = sess.read_until(b"fastix# ", timeout=5.0)
    m_tot = re.search(rb"MemTotal:\s+(\d+)", out)
    m_free = re.search(rb"MemFree:\s+(\d+)", out)
    if not (ok and m_tot and m_free):
        sess.close(1.0)
        return False, notes + ["FAIL: could not parse /proc/meminfo"]
    used_mib = (int(m_tot.group(1)) - int(m_free.group(1))) / 1024.0
    notes.append(f"idle shell RAM used = {used_mib:.2f} MiB (budget <= 16.0 MiB)")
    if used_mib > 16.0:
        sess.close(1.0)
        return False, notes + [f"FAIL: RAM {used_mib:.2f} MiB > 16 MiB"]

    failures = check_console_mounts(sess)
    if failures:
        sess.close(1.0)
        return False, notes + failures
    notes.append("boot mounts, console names and writable /dev/shm: PASS")

    failures = check_install_paths(sess)
    if failures:
        sess.close(1.0)
        return False, notes + failures
    notes.append("read-only system commands, manual installs, local links and PATH priority: PASS")

    # Canonical line editing (VERASE \x7f + VWERASE \x17)
    sess.send(b"ecxx\x7f\x7fho bogus\x17EDIT_OK\n")
    ok, out = sess.read_until(b"fastix# ", timeout=5.0)
    if not ok or b"EDIT_OK\r\n" not in out:
        sess.close(1.0)
        return False, notes + [f"FAIL: line editing output={out!r}"]

    # Pipes and redirections
    sess.send(b"printf 'c\\na\\nb\\n' | sort > /tmp/p.out && tr '\\n' ',' < /tmp/p.out && echo ''\n")
    ok, out = sess.read_until(b"fastix# ", timeout=5.0)
    if not ok or b"a,b,c," not in out:
        sess.close(1.0)
        return False, notes + [f"FAIL: pipes/redirection output={out!r}"]

    # Ctrl-C (SIGINT) interrupts foreground sleep immediately
    sess.send(b"sleep 30\n")
    time.sleep(0.25)
    sess.send(b"\x03")
    ok, _ = sess.read_until(b"fastix# ", timeout=5.0)
    if not ok:
        sess.close(1.0)
        return False, notes + ["FAIL: Ctrl-C did not return to prompt"]
    sess.send(b"echo SIGINT_RC=$?\n")
    ok, out = sess.read_until(b"fastix# ", timeout=5.0)
    if not ok or b"SIGINT_RC=130" not in out:
        sess.close(1.0)
        return False, notes + [f"FAIL: Ctrl-C exit code output={out!r}"]

    # Ctrl-Z (SIGTSTP), jobs, bg, fg, then Ctrl-C
    sess.send(b"sleep 30\n")
    time.sleep(0.25)
    sess.send(b"\x1a")
    ok, out = sess.read_until(b"fastix# ", timeout=5.0)
    if not ok or b"Stopped" not in out:
        sess.close(1.0)
        return False, notes + [f"FAIL: Ctrl-Z did not stop job: {out!r}"]

    sess.send(b"jobs\n")
    ok, out = sess.read_until(b"fastix# ", timeout=5.0)
    if not ok or b"Stopped" not in out:
        sess.close(1.0)
        return False, notes + [f"FAIL: jobs did not list Stopped: {out!r}"]

    sess.send(b"bg %1 && jobs\n")
    ok, out = sess.read_until(b"fastix# ", timeout=5.0)
    if not ok or b"Running" not in out:
        sess.close(1.0)
        return False, notes + [f"FAIL: bg %1 did not resume Running: {out!r}"]

    sess.send(b"fg %1\n")
    ok, fg_out = sess.read_until(b"sleep 30\r\n", timeout=5.0)
    time.sleep(0.20)
    sess.send(b"\x03")
    ok, c_out = sess.read_until(b"fastix# ", timeout=5.0)
    if not ok:
        sess.close(1.0)
        return False, notes + [f"FAIL: fg %1 + Ctrl-C: fg_out={fg_out!r} c_out={c_out!r}"]

    # stty check
    sess.send(b"stty size\n")
    ok, out = sess.read_until(b"fastix# ", timeout=5.0)
    if not ok or b"24 80" not in out:
        sess.close(1.0)
        return False, notes + [f"FAIL: stty size output={out!r} (prev fg={fg_out!r} c={c_out!r})"]

    # Clean poweroff
    sess.send(b"poweroff -f\n")
    rc = sess.close(wait_s=5.0)
    if rc != 0:
        return False, notes + [f"FAIL: poweroff exit code={rc}"]
    notes.append("interactive PTY/console editing, Ctrl-C, Ctrl-Z, jobs/bg/fg, stty, poweroff: PASS")
    return True, notes


def normalize_crlf(raw: bytes) -> str:
    return raw.decode("utf-8", errors="replace").replace("\r\n", "\n")


def run_host_diff_refs() -> dict[str, str]:
    refs = {}
    dash_host = os.path.join(USERLAND, "dash-host", "src", "dash")
    awk_host = os.path.join(USERLAND, "awk-host", "awk")
    tb_host = os.path.join(USERLAND, "toybox-host", "toybox")

    with tempfile.TemporaryDirectory(prefix="fastix-host-diff-") as tmp:
        env = dict(os.environ, TMPDIR=tmp, LC_ALL="C")
        r = subprocess.run(
            [dash_host, os.path.join(ROOT, "tests", "phase6", "diff_dash.sh")],
            capture_output=True,
            check=True,
            env=env,
        )
        refs["dash"] = r.stdout.decode("utf-8")

        r = subprocess.run(
            [
                dash_host,
                os.path.join(ROOT, "tests", "phase6", "diff_toybox.sh"),
                tb_host,
                os.path.join(tmp, "tb"),
            ],
            capture_output=True,
            check=True,
            env=env,
        )
        refs["toybox"] = r.stdout.decode("utf-8")

        r = subprocess.run(
            [
                dash_host,
                os.path.join(ROOT, "tests", "phase6", "diff_awk.sh"),
                awk_host,
                os.path.join(tmp, "awk"),
            ],
            capture_output=True,
            check=True,
            env=env,
        )
        refs["awk"] = r.stdout.decode("utf-8")
    return refs


def extract_between(text: str, start_mark: str, end_mark: str) -> str | None:
    i = text.find(start_mark)
    if i == -1:
        return None
    i += len(start_mark)
    j = text.find(end_mark, i)
    if j == -1:
        return None
    return text[i:j]


def test_differential() -> tuple[bool, list[str]]:
    notes = []
    refs = run_host_diff_refs()

    with tempfile.TemporaryDirectory(prefix="fastix-p6-diff-") as tmp:
        rc_path = os.path.join(tmp, "diff_rc")
        with open(rc_path, "w", encoding="utf-8") as f:
            f.write(
                """#!/bin/sh
export PATH=/bin:/sbin:/usr/bin:/usr/sbin
export HOME=/root
export LC_ALL=C

echo "@@BEGIN_DASH@@"
/bin/sh /tests/diff_dash.sh
echo "@@END_DASH@@"

echo "@@BEGIN_TOYBOX@@"
/bin/sh /tests/diff_toybox.sh /bin/toybox /tmp/tb_diff
echo "@@END_TOYBOX@@"

echo "@@BEGIN_AWK@@"
/bin/sh /usr/lib/fastix-tests/diff_awk.sh /bin/awk /tmp/awk_diff
echo "@@END_AWK@@"

poweroff -f
"""
            )
        extra = [
            "--rc",
            rc_path,
            "--dir",
            "tests:0755",
            "--file",
            f"tests/diff_dash.sh={os.path.join(ROOT, 'tests', 'phase6', 'diff_dash.sh')}:0755",
            "--file",
            f"tests/diff_toybox.sh={os.path.join(ROOT, 'tests', 'phase6', 'diff_toybox.sh')}:0755",
            # Legacy archive destinations must land in real directories before boot.
            "--dir",
            "usr/local/lib/fastix-tests:0755",
            "--file",
            f"usr/local/lib/fastix-tests/diff_awk.sh={os.path.join(ROOT, 'tests', 'phase6', 'diff_awk.sh')}:0755",
        ]
        image = build_image_with_extras(extra)
        sess = QemuSession(image)
        rc = sess.read_to_eof(timeout=30.0)
        text = normalize_crlf(bytes(sess.buf))

    if rc != 0:
        return False, [f"FAIL: differential QEMU exit code={rc}", text[-1500:]]

    all_ok = True
    for name in ("dash", "toybox", "awk"):
        got = extract_between(text, f"@@BEGIN_{name.upper()}@@\n", f"@@END_{name.upper()}@@")
        if got is None:
            all_ok = False
            notes.append(f"FAIL: missing {name} marker in output")
            continue
        if got != refs[name]:
            all_ok = False
            diff = "".join(
                difflib.unified_diff(
                    refs[name].splitlines(True),
                    got.splitlines(True),
                    fromfile=f"host-{name}",
                    tofile=f"fastix-{name}",
                )
            )
            notes.append(f"FAIL: differential mismatch for {name}:\n{diff[:2000]}")
        else:
            notes.append(f"differential {name}: EXACT BYTE-FOR-BYTE MATCH ({len(got)} bytes)")
    return all_ok, notes


def test_pjdfstest() -> tuple[bool, list[str]]:
    notes = []
    with tempfile.TemporaryDirectory(prefix="fastix-p6-pjdfs-") as tmp:
        disk = os.path.join(tmp, "ext2.img")
        subprocess.run(
            [
                sys.executable,
                os.path.join(ROOT, "tools", "ext2img.py"),
                "mkfs",
                "--size",
                "4194304",
                "--block-size",
                "4096",
                disk,
            ],
            check=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
        )

        pjdfs_conf = os.path.join(tmp, "pjdfs.conf")
        with open(pjdfs_conf, "w", encoding="utf-8") as f:
            f.write('os="Linux"\nGREP=grep\nfs="${PJDFS_FS:-TMPFS}"\n')

        openssl_shim = os.path.join(tmp, "openssl")
        with open(openssl_shim, "w", encoding="utf-8") as f:
            f.write("#!/bin/sh\nset -- $(md5sum)\necho \"$1\"\n")

        pjdfs_list = " ".join(PJDFS_SCRIPTS)
        rc_path = os.path.join(tmp, "pjdfs_rc")
        with open(rc_path, "w", encoding="utf-8") as f:
            f.write(
                f"""#!/bin/sh
export PATH=/bin:/sbin:/usr/bin:/usr/sbin
export HOME=/root
export LC_ALL=C

run_pjdfs() {{
    fs_name="$1"
    dir="$2"
    mkdir -p "$dir"
    pass=0
    fail=0
    for t in {pjdfs_list}; do
        sub="$dir/$(echo "$t" | tr '/.' '__')"
        mkdir -p "$sub"
        out=$(cd "$sub" && PJDFS_FS="$fs_name" /bin/sh "/pjdfstest/tests/$t" 2>&1)
        # TAP: "not ok N # ..." is an expected failure (real ones have no "#" there). A script that stops early
        # (fewer results than its "1..N" plan) must not count as a pass.
        bad=$(echo "$out" | grep '^not ok' | grep -v '^not ok [0-9]* # ')
        plan=$(echo "$out" | sed -n 's/^1\\.\\.\\([0-9]*\\).*/\\1/p' | head -n 1)
        ran=$(echo "$out" | grep -E -c '^(not )?ok ')
        if [ -n "$bad" ] || [ "$ran" != "$plan" ]; then
            fail=$((fail + 1))
            echo "PJDFS_FAIL $fs_name $t: ran $ran of ${{plan:-?}}"
            echo "$bad" | head -n 5
        else
            pass=$((pass + 1))
            echo "PJDFS_PASS $fs_name $t"
        fi
        rm -rf "$sub"
    done
    echo "PJDFS_SUMMARY $fs_name pass=$pass fail=$fail"
}}

echo "@@BEGIN_PJDFS@@"
run_pjdfs TMPFS /tmp/pjdfs_tmp
mkdir -p /mnt/ext2
mount -t ext2 /dev/vda /mnt/ext2
run_pjdfs EXT2 /mnt/ext2/pjdfs_ext2
umount /mnt/ext2
echo "@@END_PJDFS@@"

poweroff -f
"""
            )

        extra = [
            "--rc",
            rc_path,
            "--dir",
            "pjdfstest:0755",
            "--dir",
            "pjdfstest/tests:0755",
            "--file",
            f"pjdfstest/pjdfstest={os.path.join(USERLAND, 'pjdfs', 'pjdfstest.stripped')}:0755",
            "--file",
            f"pjdfstest/tests/misc.sh={os.path.join(PJDFS_SRC, 'tests', 'misc.sh')}:0644",
            "--file",
            f"pjdfstest/tests/conf={pjdfs_conf}:0644",
            "--file",
            f"bin/openssl={openssl_shim}:0755",
        ]
        seen_dirs = set()
        for rel in PJDFS_SCRIPTS:
            d = os.path.dirname(rel)
            if d not in seen_dirs:
                seen_dirs.add(d)
                extra += ["--dir", f"pjdfstest/tests/{d}:0755"]
            extra += [
                "--file",
                f"pjdfstest/tests/{rel}={os.path.join(PJDFS_SRC, 'tests', rel)}:0755",
            ]

        image = build_image_with_extras(extra)
        sess = QemuSession(image, disk_path=disk)
        rc = sess.read_to_eof(timeout=600.0, stream_prefixes=("PJDFS_", "not ok"))
        text = normalize_crlf(bytes(sess.buf))

    if rc != 0:
        notes.append(f"FAIL: pjdfstest QEMU exit code={rc}")
        notes.append(text[-1500:])
        return False, notes

    all_ok = True
    pj = extract_between(text, "@@BEGIN_PJDFS@@\n", "@@END_PJDFS@@")
    if pj is None:
        all_ok = False
        notes.append("FAIL: missing PJDFS marker")
    else:
        for line in pj.splitlines():
            if line.startswith("PJDFS_FAIL") or line.startswith("PJDFS_SUMMARY") or line.startswith("not ok"):
                notes.append(line)
        for fs in ("TMPFS", "EXT2"):
            m = re.search(rf"PJDFS_SUMMARY {fs} pass=(\d+) fail=(\d+)", pj)
            if not m or int(m.group(2)) != 0 or int(m.group(1)) != len(PJDFS_SCRIPTS):
                all_ok = False
                notes.append(f"FAIL: pjdfstest {fs} had failures")
    return all_ok, notes


def run_host_awk_regress(t_files: list[str], p_files: list[str]) -> dict[str, tuple[int, str]]:
    awk_host = os.path.join(USERLAND, "awk-host", "awk")
    refs: dict[str, tuple[int, str]] = {}
    with tempfile.TemporaryDirectory(prefix="fastix-awk-reg-") as tmp:
        shutil.copy2(os.path.join(AWK_TESTDIR, "test.data"), os.path.join(tmp, "test.data"))
        shutil.copy2(
            os.path.join(AWK_TESTDIR, "test.countries"), os.path.join(tmp, "test.countries")
        )
        env = dict(os.environ, LC_ALL="C")
        for f in t_files:
            r = subprocess.run(
                [awk_host, "-f", os.path.join(AWK_TESTDIR, f), "test.data"],
                cwd=tmp,
                env=env,
                capture_output=True,
                timeout=10,
            )
            refs[f] = (r.returncode, hashlib.md5(r.stdout).hexdigest())
        for f in p_files:
            r = subprocess.run(
                [awk_host, "-f", os.path.join(AWK_TESTDIR, f), "test.countries", "test.countries"],
                cwd=tmp,
                env=env,
                capture_output=True,
                timeout=10,
            )
            refs[f] = (r.returncode, hashlib.md5(r.stdout).hexdigest())
    return refs


def test_upstream_userland() -> tuple[bool, list[str]]:
    notes = []
    t_files = sorted(
        os.path.basename(p)
        for p in glob.glob(os.path.join(AWK_TESTDIR, "t.*"))
        if os.path.basename(p) not in AWK_REGRESS_PRNG_EXCLUDE
    )
    p_files = sorted(
        os.path.basename(p)
        for p in glob.glob(os.path.join(AWK_TESTDIR, "p.*"))
        if os.path.basename(p) not in AWK_REGRESS_PRNG_EXCLUDE
    )
    awk_refs = run_host_awk_regress(t_files, p_files)

    t_list = " ".join(t_files)
    p_list = " ".join(p_files)
    tb_list = " ".join(TOYBOX_UPSTREAM_SUITES)

    with tempfile.TemporaryDirectory(prefix="fastix-p6-up-") as tmp:
        rc_path = os.path.join(tmp, "up_rc")
        with open(rc_path, "w", encoding="utf-8") as f:
            f.write(
                f"""#!/bin/sh
export PATH=/bin:/sbin:/usr/bin:/usr/sbin
export HOME=/root
export LC_ALL=C

echo "@@BEGIN_AWK_REGRESS@@"
mkdir -p /tmp/awk_reg
cp /awk_test/test.data /awk_test/test.countries /tmp/awk_reg/
cd /tmp/awk_reg
for f in {t_list}; do
    /usr/bin/awk -f "/awk_test/$f" test.data >/tmp/awk.out 2>/dev/null
    rc=$?
    set -- $(md5sum /tmp/awk.out)
    echo "AWK_RES $f $rc $1"
done
for f in {p_list}; do
    /usr/bin/awk -f "/awk_test/$f" test.countries test.countries >/tmp/awk.out 2>/dev/null
    rc=$?
    set -- $(md5sum /tmp/awk.out)
    echo "AWK_RES $f $rc $1"
done
echo "@@END_AWK_REGRESS@@"

echo "@@BEGIN_TOYBOX_UPSTREAM@@"
for cmd in {tb_list}; do
    w="/tmp/tb_$cmd"
    mkdir -p "$w"
    (
        cd "$w"
        CMDNAME="$cmd"
        C="/bin/$cmd"
        TESTDIR="$w"
        FILES="/tb_test/files"
        export CMDNAME C TESTDIR FILES
        . /tb_test/testing.sh
        . "/tb_test/$cmd.test"
        echo "TB_SUM $cmd pass=$PASSCOUNT fail=$FAILCOUNT skip=$SKIPCOUNT"
    )
    rm -rf "$w"
done
echo "@@END_TOYBOX_UPSTREAM@@"

poweroff -f
"""
            )
        extra = [
            "--rc",
            rc_path,
            "--dir",
            "awk_test:0755",
            "--dir",
            "tb_test:0755",
            "--dir",
            "tb_test/files:0755",
            "--file",
            f"awk_test/test.data={os.path.join(AWK_TESTDIR, 'test.data')}:0644",
            "--file",
            f"awk_test/test.countries={os.path.join(AWK_TESTDIR, 'test.countries')}:0644",
            "--file",
            f"tb_test/testing.sh={os.path.join(ROOT, 'tests', 'phase6', 'toybox_testing.sh')}:0644",
        ]
        for f in t_files + p_files:
            extra += ["--file", f"awk_test/{f}={os.path.join(AWK_TESTDIR, f)}:0644"]
        for cmd in TOYBOX_UPSTREAM_SUITES:
            extra += ["--file", f"tb_test/{cmd}.test={os.path.join(TOYBOX_TESTS, cmd + '.test')}:0644"]
        # Copy small fixture files under toybox/tests/files/ if any test references $FILES
        files_root = os.path.join(TOYBOX_TESTS, "files")
        if os.path.isdir(files_root):
            for dirpath, dirnames, filenames in os.walk(files_root):
                rel_dir = os.path.relpath(dirpath, files_root)
                if rel_dir != ".":
                    extra += ["--dir", f"tb_test/files/{rel_dir}:0755"]
                for fn in sorted(filenames):
                    src = os.path.join(dirpath, fn)
                    if os.path.isfile(src) and not os.path.islink(src) and os.path.getsize(src) <= 32768:
                        rel_f = fn if rel_dir == "." else f"{rel_dir}/{fn}"
                        extra += ["--file", f"tb_test/files/{rel_f}={src}:0644"]

        image = build_image_with_extras(extra)
        sess = QemuSession(image)
        rc = sess.read_to_eof(timeout=180.0, stream_prefixes=("TB_SUM", "TB_FAIL"))
        text = normalize_crlf(bytes(sess.buf))

    if rc != 0:
        return False, [f"FAIL: upstream userland QEMU exit code={rc}", text[-1500:]]

    all_ok = True
    awk_sec = extract_between(text, "@@BEGIN_AWK_REGRESS@@\n", "@@END_AWK_REGRESS@@")
    if awk_sec is None:
        all_ok = False
        notes.append("FAIL: missing AWK_REGRESS marker")
    else:
        got_awk = {}
        for line in awk_sec.splitlines():
            parts = line.split()
            if len(parts) == 4 and parts[0] == "AWK_RES":
                got_awk[parts[1]] = (int(parts[2]), parts[3])
        mismatches = []
        for f in t_files + p_files:
            if got_awk.get(f) != awk_refs[f]:
                mismatches.append((f, awk_refs[f], got_awk.get(f)))
        if mismatches:
            all_ok = False
            notes.append(f"FAIL: upstream onetrue-awk REGRESS mismatches ({len(mismatches)}/{len(awk_refs)}): {mismatches[:10]}")
        else:
            notes.append(
                f"upstream onetrue-awk REGRESS (Compare.t + Compare.p): "
                f"{len(awk_refs)}/{len(awk_refs)} EXACT BYTE-FOR-BYTE MATCH vs host awk"
            )

    tb_sec = extract_between(text, "@@BEGIN_TOYBOX_UPSTREAM@@\n", "@@END_TOYBOX_UPSTREAM@@")
    if tb_sec is None:
        all_ok = False
        notes.append("FAIL: missing TOYBOX_UPSTREAM marker")
    else:
        tb_pass_suites = 0
        tb_total_checks = 0
        tb_fail_suites = []
        for line in tb_sec.splitlines():
            if line.startswith("TB_FAIL:"):
                notes.append(line)
            m = re.match(r"TB_SUM (\S+) pass=(\d+) fail=(\d+) skip=(\d+)", line)
            if m:
                cmd, p, fl = m.group(1), int(m.group(2)), int(m.group(3))
                tb_total_checks += p
                if fl == 0 and p > 0:
                    tb_pass_suites += 1
                else:
                    tb_fail_suites.append((cmd, p, fl))
        if tb_fail_suites or tb_pass_suites != len(TOYBOX_UPSTREAM_SUITES):
            all_ok = False
            notes.append(
                f"FAIL: upstream toybox tests: {tb_pass_suites}/{len(TOYBOX_UPSTREAM_SUITES)} suites passed "
                f"(failed={tb_fail_suites[:10]})"
            )
        else:
            notes.append(
                f"upstream toybox tests: {tb_pass_suites}/{len(TOYBOX_UPSTREAM_SUITES)} suites "
                f"({tb_total_checks} checks, 0 failures)"
            )
    return all_ok, notes


def main() -> int:
    only = sys.argv[2] if len(sys.argv) == 3 and sys.argv[1] == "--only" else "all"
    ok = True
    if only in ("all", "interactive"):
        ok1, notes1 = test_interactive_boot_and_jobctl()
        for n in notes1:
            print(n)
        ok = ok and ok1
    if only in ("all", "diff"):
        ok2, notes2 = test_differential()
        for n in notes2:
            print(n)
        ok = ok and ok2
    if only in ("all", "upstream"):
        ok_u, notes_u = test_upstream_userland()
        for n in notes_u:
            print(n)
        ok = ok and ok_u
    if only in ("all", "pjdfs"):
        ok3, notes3 = test_pjdfstest()
        for n in notes3:
            print(n)
        ok = ok and ok3
    # Restore clean interactive shell image after tests
    build_image_with_extras([])
    if ok:
        print("PHASE 6 SHELL + DIFFERENTIAL + UPSTREAM + PJDFSTEST: ALL PASS")
        return 0
    print("PHASE 6 SHELL TESTS: FAIL")
    return 1


if __name__ == "__main__":
    sys.exit(main())
