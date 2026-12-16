# ADR 0014: PID 1 `init`, Rootfs Assembly, and Pinned Permissive Base Userland

- **Status:** Accepted
- **Date:** 2026-12-12
- **Phase:** 6 (Interactive Shell, Base Userland, and `pjdfstest`)

## Context

Phase 6 brings Fastix from running isolated test programs to cold-booting a real interactive POSIX system with PID 1 `/sbin/init`, `/etc/*` configuration, `/bin/sh`, core POSIX utilities, and `awk`, verified against host builds and upstream compliance suites (`AGENTS.md` Sections 8 and 12).

## Decisions

### 1. PID 1 `/sbin/init` and Boot Auto-Detection
- `vfsd` mounts `/dev`, `/dev/shm` and `/proc` before PID 1 starts. PID 1 uses those mounts. Mounting a second `devfs` would hide the writable `/dev/shm` and give terminal paths a different filesystem ID from open terminal descriptors. The difference causes musl's `ttyname_r` to return `ENODEV`.
- The static C17 supervisor in `userland/init/init.c` performs these steps.
  1. Open `/dev/console` for standard input, output and error and prepare `/tmp` and `/root`.
  2. Run `/etc/rc` through `/bin/sh` if present and wait for it to exit.
  3. Start a login shell on the console and each available extra virtual terminal. Each child starts a session with `setsid()` and attaches its own controlling terminal with `TIOCSCTTY`.
  4. Reap orphaned children and restart each login shell when it exits. Handle shutdown and restart signals by stopping processes, syncing filesystems and calling `reboot()`.
- `procd` (`servers/procd/images.c` / `servers/procd/main.c`) checks `initramfs.cpio` for `/sbin/init` at boot: shell images (`tools/build_shell.sh`) embed `/sbin/init` and boot into the interactive system, while `tools/build.sh` builds the `vmtest` image without `/sbin/init` so `tools/check.sh` keeps running the automated kernel/server suite.

### 2. Pinned Permissive Base Userland (Zero GPL)
All base userland sources are fetched and verified by SHA-256 / commit hash into `.deps/userland/` via `tools/fetch_userland.sh` (never modifying `third_party/`):
- **`dash 0.5.12`** (BSD-3-Clause, SHA-256 `6a474ac4...`) as `/bin/sh` — zero patches.
- **`toybox 0.8.11`** (0BSD, SHA-256 `83a3a88c...`) as `/bin/toybox` + applets allowlisted in `userland/toybox/fastix.config` (117 commands) — one 2-line patch (`userland/toybox/patches/0001-stty-drop-unused-linux-tty-h.patch`) replacing unused `<linux/tty.h>` with `#ifndef NR_LDISCS #define NR_LDISCS 30`.
- **`onetrue-awk 20250116`** (BWK / MIT-style, SHA-256 `e031b1e1...`) as `/bin/awk` with an alias at `/usr/bin/awk`. No patches.
- **`pjdfstest`** (commit `85a8aea9...`, test tool only, never in the normal rootfs) — compiled unmodified with `fastix-cc`.

#### Program layout decision (2026-12-16)

Fastix ships commands in `/bin` and administration tools in `/sbin`. Manual
installs use the corresponding directories under `/usr`. This replaces the
separate local hierarchy planned in Phase 7. PID 1, the boot script and
login shells all use `PATH=/bin:/sbin:/usr/bin:/usr/sbin`.

The file server mounts separate filesystems at `/bin` and `/sbin` before
unpacking the boot archive. It then makes both read-only for the entire
boot. Even root cannot unmount or cover them. Symbolic links resolve to
the target filesystem, so updates through `/usr/bin/awk` also fail.
Hard links cannot cross these filesystem boundaries. Use symbolic links
for aliases. Manual install directories remain writable by root.

The four directories `/usr/local/{bin,sbin,lib,include}` link to their
counterparts under `/usr`. The image builder translates these prefixes in
`--dir` and `--file` destinations because the boot archive unpacker requires
real parent directories. Other paths under `/usr/local` remain independent.

### 3. OS Fixes Uncovered by Real Userland & Compliance Suites
Running unmodified `dash`, `toybox`, `onetrue-awk`, and `pjdfstest` uncovered six real OS edge cases, all fixed cleanly:
- **64-bit `ioctl` sign-extension:** Masked `req` to `(uint32_t)` in `libfastix_sys/vfs_call.c`, `ttyd/tty.c`, and `vfsd/fs_attr.c` (fixes `TIOCGPTLCK` `0x80045439`).
- **STOP signals during blocking `ttyd` IPC:** `procd/signal.c` now defers `DEF_STOP` while inside a `fastix_win_enter` section so `ttyd` replies `-EINTR` cleanly before the thread suspends, and `continue_process()` kicks threads with pending signals (`SIGWINCH`) on `SIGCONT`.
- **`vfork()` child `getpid()` + zombie process groups:** `proc_sync_info()` updates the root `vfork` owner's `procinfo` page during `vfork()` (restored on wake), fixing `dash`'s `vforkexec()` `pgrp = getpid(); setpgid(0, pgrp);`; `pgid_exists_in_session()` includes unreaped zombies so pipeline stage 2 can join a fast-exiting leader's pgrp.
- **`mknodat`, supplementary groups, and `S_ISUID`/`S_ISGID` clearing:** Added `fs_mknodat` (`tmpfs` + `ext2`, including ext2 `rdev` persistence), full `getgroups`/`setgroups` (`FASTIX_NGROUPS_MAX=32` synced through `procinfo` to `vfsd`'s `struct cred`), and `client_clear_suid()` on non-root `write`/`pwrite`/`writev`/`truncate`/`ftruncate`/`O_TRUNC`.
- **`socket()` returning `-EAFNOSUPPORT` before Phase 7 `netd`:** Lets musl's `__nscd_query()` fall back cleanly to `/etc/group` instead of failing `getgrouplist()` / `id root`.

### 4. Static Binary Sizes vs Section 1.4 Budgets
Measured stripped static AArch64 sizes (with `-Oz`, `-flto=thin` on `dash`/`awk`, `--gc-sections`, `--icf=all`, `-z noseparate-code`):
- `toybox`: **428,640 B (418.6 KB)** — passes `<= 600 KB` budget with 181 KB headroom.
- Shell boot image (`fastix-image.elf`): **~1.34 MiB** — passes `<= 4 MB` budget (and `<= 2.5 MB` stretch).
- `dash`: **157,872 B (154.2 KB)** vs `<= 128 KB` budget (+26.2 KB). Link-map breakdown shows `dash`'s own code is ~68 KB, while static AArch64 `musl libc.a` (~73 KB incl. 128-bit software `long double` `fmt_fp`/`__floatscan` + Unicode tables) + `libfastix_sys.a` (~9.6 KB) + compiler-rt `*tf3` (~5 KB) account for the rest.
- `onetrue-awk`: **178,904 B (174.7 KB)** vs `<= 160 KB` budget (+14.7 KB) for the same static-libc reason plus 18.8 KB of Bison LALR tables and libm.
- `init`: **17,744 B (17.3 KB)** vs Section 8.2 ~15 KB target (+2.3 KB), of which ~9.6 KB is static `libfastix_sys.a`.

**Owner decision (2026-12-12):** Keep the original `AGENTS.md` budgets unchanged and accept this temporary static overage until Phase 8 introduces shared `libc.so`, when `dash`, `awk`, and `init` are expected to drop to ~68 KB, ~80 KB, and ~4 KB respectively.

## Verification
- Cold boot to `fastix# ` prompt: **0.225 s** (QEMU TCG, budget `<= 1.5 s`), idle RAM **12.68 MiB** (budget `<= 16 MiB`).
- Interactive console/PTY session (canonical editing, pipes/redirects, `Ctrl-C`, `Ctrl-Z`, `jobs`/`bg`/`fg`, `stty`, `poweroff -f`): **PASS**.
- Differential suites vs host builds: `dash` (11-section POSIX corpus, 1070 B), `toybox` (1067 B), `awk` (668 B) — **100% byte-for-byte match**.
- Upstream `onetrue-awk` `REGRESS` (`Compare.t` + `Compare.p`): **223/223** deterministic tests **exact byte-for-byte match** vs host `awk` (2 `rand()` tests excluded due to musl vs BSD PRNG difference).
- Upstream `toybox 0.8.11` `tests/*.test`: **34/34** POSIX-clean enabled suites (**496 checks, 0 failures**; `date` requires tzdata and `timeout` requires Phase 7 `poll()`).
- Upstream `pjdfstest` core VFS suite: **104/104 PASS on `tmpfs`** and **104/104 PASS on `ext2`** (0 failures; scripts requiring Phase 7 `AF_UNIX` `bind()`, FreeBSD `chflags`, `EROFS`, `ETXTBSY`, >2 GB files, 65k links, or 4096-byte shell `dirgen_max` loops excluded).
