#!/usr/bin/env python3
"""Exercise the real VirtIO keyboard and compare text cells in QEMU display captures."""
import json
import re
import socket
import subprocess
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HEADER = (ROOT / "include/fastix/console.h").read_text()


def constant(name):
    return int(re.search(r"#define FASTIX_" + name + r"\s+(\d+)", HEADER)[1])


COLS, ROWS = constant("VT_COLS"), constant("VT_ROWS")
W, H = constant("GLYPH_W"), constant("GLYPH_H")
COUNT = constant("VT_COUNT")
STRIDE = COLS * W * 3


def cells(image, row, col, n):
    start = row * H * STRIDE + col * W * 3
    return b"".join(image[p:p+n*W*3] for p in range(start, start+H*STRIDE, STRIDE))


class Display:
    def __init__(self, directory, conn, vm):
        self.vm = vm
        self.dump = directory / "screen.ppm"
        self.conn = conn
        self.stream = conn.makefile("rb")
        assert "QMP" in json.loads(self.stream.readline())
        self.command("qmp_capabilities")

    def command(self, name, **args):
        request = {"execute": name, "arguments": args}
        self.conn.sendall(json.dumps(request).encode() + b"\n")
        while True:
            reply = json.loads(self.stream.readline())
            if "event" not in reply:
                assert "return" in reply, reply
                return reply["return"]

    def capture(self):
        self.command("screendump", filename=str(self.dump))
        magic, size, depth, pixels = self.dump.read_bytes().split(b"\n", 3)
        assert magic == b"P6" and depth == b"255"
        if size != f"{COLS*W} {ROWS*H}".encode():
            return b""
        assert len(pixels) == ROWS * H * STRIDE
        return pixels

    def expect(self, name, check):
        end = time.monotonic() + 8
        while time.monotonic() < end:
            image = self.capture()
            if image and check(image):
                return image
            time.sleep(0.05)
        failure = ROOT / "build/console-failure.png"
        self.command("screendump", filename=str(failure), format="png")
        raise AssertionError(f"display timeout waiting for {name}, see {failure}")

    def keys(self, *codes):
        for code in codes:
            output = self.command("human-monitor-command", **{"command-line": f"sendkey {code} 25"})
            assert not output, output
            time.sleep(0.065)

    def serial(self, line):
        self.vm.stdin.write(line + b"\n")
        self.vm.stdin.flush()


def test_vts(d, log):
    boot = d.expect("serial and display prompt", lambda p: b"fastix# " in log.read_bytes()
                    and len(set(cells(p, 2, 0, 7))) > 3)
    prompt = cells(boot, 2, 0, 8)
    blank = cells(boot, 3, 0, 1)
    d.keys("e", "c", "h", "o", "spc", "x", "backspace", "shift-a", "ret")
    one = d.expect("uppercase A after erase", lambda p: b"\r\nA\r\nfastix# " in log.read_bytes()
                   and cells(p, 4, 0, 8) == prompt)
    assert cells(one, 3, 0, 1) == cells(one, 2, 13, 1) != blank
    d.serial(b"echo 0123456789")
    ref = d.expect("reference digits", lambda p: cells(p, 6, 0, 8) == prompt)
    saved = {1: ref}
    for i in range(2, COUNT+1):
        d.keys(f"ctrl-alt-f{i}")
        d.expect(f"tty{i} prompt", lambda p: cells(p, 1, 0, 8) == prompt
                 and cells(p, 0, 8, 1) == cells(ref, 5, i, 1)
                 and cells(p, 2, 0, 1) == blank)
        d.keys("e", "c", "h", "o", "spc", str(i), "ret")
        saved[i] = d.expect(f"tty{i} output", lambda p: cells(p, 3, 0, 8) == prompt
                            and cells(p, 2, 0, 1) == cells(ref, 5, i, 1))
    for i in reversed(range(1, COUNT)):
        d.keys(f"ctrl-alt-f{i}")
        d.expect(f"restored tty{i}", lambda p: p == saved[i])
    assert b"echo 2" not in log.read_bytes()
    return prompt, ref


def test_session(d, log, prompt, ref):
    d.keys("ctrl-alt-f2")
    d.expect("tty2 restored", lambda p: cells(p, 3, 0, 8) == prompt)
    d.serial(b"echo 7 >/dev/tty2")
    d.expect("background write from tty1", lambda p: cells(p, 3, 8, 1) == cells(ref, 5, 7, 1))
    d.keys("e", "x", "i", "t", "ret")
    d.expect("tty2 respawn", lambda p: cells(p, 6, 0, 8) == prompt)
    d.keys("c", "a", "t", "ret", "ctrl-c")
    d.expect("interrupt foreground cat", lambda p: cells(p, 8, 0, 8) == prompt)
    d.keys("t", "t", "y", "ret")
    d.expect("tty name matches device", lambda p: cells(p, 10, 0, 8) == prompt
             and cells(p, 9, 0, 9) == cells(p, 0, 0, 9))
    d.keys("e", "c", "h", "o", "spc", "5", "spc", "shift-dot", "slash",
           "d", "e", "v", "slash", "t", "t", "y", "ret")
    d.expect("controlling terminal", lambda p: cells(p, 12, 0, 8) == prompt
             and cells(p, 11, 0, 1) == cells(ref, 5, 5, 1))
    d.keys("ctrl-alt-f1")
    d.expect("tty1", lambda p: cells(p, 7, 0, 8) == prompt)
    d.serial(b"i=0; while [ $i -lt 30 ]; do echo $i; i=$((i+1)); done")
    last = d.expect("scroll", lambda p: cells(p, ROWS-1, 0, 8) == prompt)
    assert cells(last, ROWS-2, 0, 1) == cells(ref, 5, 2, 1)
    assert cells(last, ROWS-2, 1, 1) == cells(ref, 5, 9, 1)
    d.serial(b"cat /proc/meminfo")
    d.expect("memory report", lambda p: b"MemFree:" in log.read_bytes())
    total, free = [int(re.search(k+rb":\s+(\d+)", log.read_bytes())[1])
                   for k in (b"MemTotal", b"MemFree")]
    d.serial(br"printf '\033[2J\033[H\033[31m22\033[0m\n'")
    ansi = d.expect("clear and home", lambda p: cells(p, 1, 0, 8) == prompt
                    and cells(p, ROWS-1, 0, 8) == cells(ref, 9, 0, 8))
    digit = cells(ansi, 0, 0, 1)
    assert digit == cells(ansi, 0, 1, 1) and digit != cells(ref, 5, 2, 1)
    assert any(r > g and r > b for r, g, b in zip(digit[::3], digit[1::3], digit[2::3]))
    print(f"RAM used with {COUNT} terminals: {(total-free)/1024:.2f} MiB")


def test_terminal_names(d, log, prompt, ref):
    # TTY2 was checked after respawn. Check the remaining sessions in place.
    d.keys("t", "t", "y", "ret")
    d.expect("console name", lambda p: b"fastix# tty\r\n/dev/console\r\nfastix# " in log.read_bytes()
             and cells(p, 3, 0, 8) == prompt)
    for i in range(3, COUNT + 1):
        d.keys(f"ctrl-alt-f{i}")
        d.expect(f"tty{i} restored prompt", lambda p: cells(p, 3, 0, 8) == prompt
                 and cells(p, 0, 8, 1) == cells(ref, 5, i, 1))
        d.keys("t", "t", "y", "ret")
        d.expect(f"tty{i} name matches device", lambda p: cells(p, 5, 0, 8) == prompt
                 and cells(p, 4, 0, 9) == cells(p, 0, 0, 9))


def main():
    with tempfile.TemporaryDirectory() as tmp, socket.socket(socket.AF_UNIX) as conn:
        directory = Path(tmp)
        log = directory / "serial"
        path = directory / "qmp"
        cmd = [ROOT / "tools/run_console.py", "-display", "none",
               "-qmp", f"unix:{path},server=on,wait=off"]
        with log.open("wb") as out, subprocess.Popen(cmd, stdin=subprocess.PIPE,
                                                    stdout=out, stderr=out) as vm:
            try:
                conn.settimeout(5)
                for _ in range(100):
                    if path.exists() or vm.poll() is not None:
                        break
                    time.sleep(0.05)
                conn.connect(str(path))
                d = Display(directory, conn, vm)
                prompt, ref = test_vts(d, log)
                test_session(d, log, prompt, ref)
                test_terminal_names(d, log, prompt, ref)
                d.command("quit")
            except Exception:
                print(log.read_text(errors="replace")[-800:])
                raise
            finally:
                if vm.poll() is None:
                    vm.terminate()
                vm.wait(timeout=5)
    print(f"PASS: {COUNT} virtual consoles, tty names, keyboard, session restart, Ctrl-C and scroll")


if __name__ == "__main__":
    main()
