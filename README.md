# Fastix

**Fastix** is a small, fast, POSIX-compatible Unix operating system built on the
[seL4](https://sel4.systems) microkernel, written in C. The idea is something like QNX, but open
source: a tiny kernel, with everything else in small isolated programs called servers.

> **Phase 7 is in progress.** Fastix boots to an interactive shell on AArch64 in QEMU.
> Programs can use threads, files, pipes, local Unix sockets and `poll`, `select` or
> `epoll`. The network driver can exchange Ethernet frames. TCP/IP is still ahead.
> See [progress and known issues](PROGRESS.md).

## Goals

- **Small:** keep the complete boot image under 4 MB.
- **Fast:** fast paths that skip IPC (the clock and `getpid` read shared pages), seL4's IPC fast
  path, copy-on-write `fork`, and shared-memory pipes.
- **POSIX:** run ordinary C programs unchanged using the Fastix port of musl.
- **Isolated:** each server and driver runs in its own seL4 protection domain.

The full design and roadmap is in [`AGENTS.md`](AGENTS.md).

## What works now

| Phase | Area | State |
| :--- | :--- | :--- |
| 0 | Toolchain, build, seL4 boots in QEMU | Done |
| 1 | Untyped/capability allocators, isolated processes, IPC, zero-leak teardown | Done |
| 2 | Virtual memory (`mmap`, copy-on-write, demand paging), ELF + PIE loader, VDSO clock | Done |
| 3 | `execve`, `vfork`/`posix_spawn`, signals, timers, threads, futex, pipes, `eventfd` | Done |
| 4 | `devd` + isolated drivers (4A–4B), `vfsd` + `tmpfs` (4C), `cpiofs`/`devfs`/`procfs` + file-backed `execve` (4D), page cache + `ext2` (4E–4F) | Done |
| 5 | Static musl libc, `fastix-cc`, Lua and SQLite tests | Done |
| 6 | Terminal server, PID 1, dash shell, toybox, awk | Done |
| 7 | VirtIO network driver, local sockets and event handling. TCP/IP and multi-user boot remain | In progress |
| 8–13 | Shared libraries, ext4, SMP, platform ports, tuning, native compiler and driver hosts | Planned |

`tools/check.sh` runs 18 host tests with address and undefined behavior sanitizers
and 100 QEMU tests across five boots. The disk tests check persistence after reboot.
The separate shell suite checks interactive use and compares command output with host builds.

## Architecture

```text
 user programs  (one address space each; caps only to their servers)
 ─────────────────────────────────────────────────────────────────────
 procd   process manager and seL4 root task: processes, threads, memory,
         signals, timers, futex, pipes                       [done]
 devd    device manager & supervisor + isolated drivers
         (uart_pl011, rtc_pl031, virtio_rng, virtio_blk, virtio_net,
          virtio_gpu, virtio_keyboard)
 vfsd    files: FD tables, paths, mounts, page cache,
         tmpfs, cpiofs, devfs, procfs, ext2                  [done]
 ttyd    console, pseudo-terminals and job control          [done]
 netd    Unix sockets and readiness for poll/select/epoll   [in progress]
 ─────────────────────────────────────────────────────────────────────
 seL4 microkernel 17.0.0 (MCS, AArch64), unmodified
```

## Building and running

The host is macOS on Apple Silicon with [Homebrew](https://brew.sh). The target is AArch64 on
QEMU's `virt` machine.

```sh
brew install llvm lld cmake ninja qemu dtc cpio python
git clone --recursive https://github.com/gg6789t/fastix.git
cd fastix

tools/build.sh                                   # builds build/fastix-image.elf
tools/test_host.sh                               # host unit tests (ASan + UBSan)
python3 tests/run_qemu_tests.py                  # boot the test image in QEMU
tools/check.sh                                   # clean build, rules, sizes, host and QEMU tests
python3 tests/run_shell_tests.py                 # build and test the interactive shell separately
```

`tools/build.sh` creates a Python virtual environment with seL4's build dependencies
(`tools/requirements.txt`). The first build also fetches compiler-rt's builtins (2.6 MB, pinned)
into `.deps/` and builds musl; `build/bin/fastix-cc` then compiles C programs for Fastix. GNU
`cpio` is required; macOS's built-in `cpio` will not work.

### Program directories

| Directory | Contents |
| --- | --- |
| `/bin` | Fastix commands such as `sh`, `ls` and `awk` |
| `/sbin` | Fastix administration tools such as `init`, `mount` and `poweroff` |
| `/usr/bin` | Manually installed commands |
| `/usr/sbin` | Manually installed administration tools |

Fastix makes `/bin` and `/sbin` read-only at boot, even for root. To change
a built-in command, rebuild the image. Root can install programs in
`/usr/bin` and `/usr/sbin`.

Boot and login shells search these directories in the order shown. Programs
that install under `/usr/local` can still use `bin`, `sbin`, `lib` and `include`.
Each is a symbolic link to its counterpart under `/usr`. The old
`/usr/bin/awk` path also links to `/bin/awk`.

The default root filesystem lives in RAM. To keep a program across boots,
include it in the image with `tools/build_shell.sh --file usr/bin/myapp=/path/to/myapp`
using an executable built for Fastix.

### Run the native text console

```sh
tools/build_shell.sh
tools/run_console.py
```

Focus the QEMU window and press **Ctrl+Alt+F1** through **Ctrl+Alt+F6** to
switch terminals. Each has its own screen and login shell. Run `tty` to see
the current terminal name. TTY1 shares `/dev/console` with the serial port.
The others report `/dev/tty2` through `/dev/tty6`. Running `exit` starts a
fresh shell on that terminal.

For a headless check, run `python3 tests/run_console_tests.py` after the
shell build. It sends keyboard events to QEMU and checks the display pixels.
The console uses a US keyboard layout, an 80×24 ASCII display and a subset
of ANSI escape sequences.

## Repository layout

| Path | Contents |
| :--- | :--- |
| `include/fastix/` | Shared ABI and constants (syscalls, memory layout, errno, signals, driver protocols) |
| `servers/procd/` | The process manager and root task ([README](servers/procd/README.md)) |
| `servers/devd/` | Device manager, DTB parser, and isolated driver supervisor ([README](servers/devd/README.md)) |
| `servers/vfsd/` | The file server: FD tables, path walk, mounts, page cache, tmpfs, ext2 ([README](servers/vfsd/README.md)) |
| `servers/ttyd/` | Console and terminal server ([README](servers/ttyd/README.md)) |
| `servers/netd/` | Local sockets and I/O readiness ([README](servers/netd/README.md)) |
| `drivers/` | Isolated hardware drivers (`uart_pl011`, `rtc_pl031`, `virtio_rng`, `virtio_blk`, `virtio_net`, `virtio_gpu`, `virtio_keyboard`, `fault_test`) |
| `libs/libos/` | Small freestanding library for servers (allocators, trees, hash/radix, ELF reader, rings) |
| `libs/libdriver/` | Shared driver SDK (FDT/DTB parser, MMIO, DMA, IRQ, VirtIO-MMIO) |
| `libc/` | musl + compiler-rt build into `build/sysroot` and the `fastix-cc` compiler command ([README](libc/README.md)) |
| `libs/libfastix_sys/` | User-side system call router (`libfastix_sys.a`, used by musl) and VDSO helpers |
| `arch/aarch64/` | CPU-specific code |
| `tests/` | Host unit tests and QEMU test programs |
| `third_party/` | seL4, seL4_tools, util_libs, musl (pinned git submodules, unmodified) |
| `docs/adr/` | Design decision records |

## Contributing

Read [`AGENTS.md`](AGENTS.md) (the plan and rules) and [`FORMAT.md`](FORMAT.md) (code style,
tests, reports) first. Every change must build with zero warnings and keep all tests passing.

## A note on verification

seL4 is formally verified, but only in specific configurations. Fastix currently uses a debug,
MCS configuration on QEMU, which is **not** one of them, so Fastix is "built on seL4", not a
formally verified system. See [`docs/adr/0001-sel4-config.md`](docs/adr/0001-sel4-config.md).

## License

Fastix's own code is licensed under the [BSD 2-Clause License](LICENSE). Third-party code under
`third_party/` keeps its own licenses (the seL4 kernel is GPL-2.0-only).
