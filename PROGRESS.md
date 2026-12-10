# Fastix Progress

## Current Phase
**Phase 4: Drivers, VFS & Storage (`devd`, `vfsd`, Unified Page Cache, `ext2`).** Steps 4A–4D are complete and verified (2026-11-30). Next: Step 4E (Unified page cache + file-backed `mmap` + `virtio_blk` DMA into page-cache frames).

## Phase 4 Checklist
- [x] 4A Foundations: `libs/libos` hash table (`hashtab.{h,c}`) and 16-way sparse radix tree (`radix.{h,c}`) with 200-seed model-checked host tests (`test_hashtab`, `test_radix`), plus `libs/libdriver` (bounds-checked FDT/DTB parser tested on `build/qemu-arm-virt.dtb` + 200 fuzz seeds in `test_dtb`, MMIO barriers, DMA cache maintenance, IRQ handler wrapper, shared VirtIO-MMIO v1/v2 split-virtqueue helper).
- [x] 4B `devd` & isolated drivers: `procd` (`devboot.c`) spawns isolated `devd` (Rank 20) with runtime DTB (`SEL4_BOOTINFO_HEADER_FDT`), Device Untypeds, `IRQControl`, `SchedControl`, `ASIDPool`, and a 4 MB RAM untyped. `devd` parses the DTB, carves MMIO frames by binary-splitting Device Untypeds, probes VirtIO-MMIO slots, and launches isolated `uart_pl011`, `rtc_pl031`, `virtio_rng`, `virtio_blk`, and `fault_test` (3 consecutive mid-call crashes recovered with `-EIO` and 0 leaks). Timer decision documented in `docs/adr/0002-timer.md`.
- [x] 4C `vfsd` core (+ `tmpfs`, moved from 4D): `vfsd` runs as a system process (PID 2); mount table, path walker (`.`/`..` across mounts, symlinks with ELOOP at 40, trailing slashes, permissions), per-process FD tables and OFDs per AGENTS.md 6.4, exported FD table read by `procd` for pipes/eventfds, fork/exec/spawn wait for vfsd (`docs/adr/0003-vfsd-core.md`).
- [x] 4D Filesystems I (`cpiofs`, `devfs`, `procfs`) + file-backed `execve`: deterministic `initramfs.cpio` (`tools/mkinitramfs.py`) shared read-only with `devd` (loads `/lib/drivers/*` via `libos/cpio`, no embedded drivers) and `vfsd` (unpacks into root `tmpfs` via `cpiofs.c`); `execve`/`posix_spawn_fast` load real files and `#!` scripts from `vfsd` asynchronously (`FASTIX_VFSW_EXEC_LOAD`, `elf_open_reader`, `S_ISUID`/`S_ISGID`, `docs/adr/0004-initramfs-and-exec.md`); `devfs` (`/dev/{null,zero,full,random,urandom,console,vda,pts,shm}`); `procfs` (`/proc/{self,version,uptime,mounts,meminfo,cpuinfo,loadavg,stat,kmsg}`, `/proc/<pid>/{stat,status,cmdline,environ,maps,exe,cwd,fd/}`). Verified: clean build 0 Fastix warnings; `tools/test_host.sh` 12/12 (new `test_cpio` 200-seed fuzz + unpack leak check, extended `test_elf`); `tests/run_qemu_tests.py` 55/55 (5 new tests, 0 leaks); 4 planted bugs caught.
- [ ] 4E Unified page cache: shared frames for `read`/`write` and `procd` file-backed `mmap` faults + `fsync`/`sync`; `virtio_blk` DMA directly into page-cache frames.
- [ ] 4F `ext2`: read/write `ext2` on `virtio_blk`, reboot persistence verified across two QEMU boots, unlinked-but-open files freed on last close.

## Done Log
- 2026-12-10: Added post-v1.0 Phase 12 (foreign driver hosts) to `AGENTS.md`: NetBSD rump drivers in the base image, DDE Linux as an optional package never in the base image; each driver isolated and speaking the native driver protocol; seL4-ecosystem drivers (`util_libs`, sDDF; BSD files only in base) come first as the first users of the driver host framework; license, DMA/IOMMU, and new image budget decisions go in ADRs. Phases 11–12 are required (not optional) and come after the v1.0 tag. Plan only, no code.
- 2026-12-10: Added post-v1.0 Phase 11 (native Clang/LLVM toolchain) to `AGENTS.md` Section 12, with prerequisites, steps 11A–11F, and exit criteria; Section 8.6 now points to it. Step 11A adds a real `aarch64-unknown-fastix` target to LLVM/Clang (no pretending to be Linux). Plan only, no code.
- 2026-12-10: Added `.clang-format` (FORMAT.md style: 4 spaces, 100 columns, function braces on their own line, braces always, aligned `#define`s) and `tools/format.sh`, and formatted all Fastix C code (99 files; 3 hand-aligned tables kept with `clang-format off`). `tools/check_rules.py` now fails on unformatted code. `t_links` test split (`symlink_chain_limit`) to stay under 50 lines. Verified: `tools/check.sh` passed; a planted badly formatted line was caught.
- 2026-12-10: Added `tools/check.sh` (the one gate: clean build, rules, size budgets, host + QEMU tests) and `tools/check_rules.py` (function/file length, file header comments, seL4 includes in pure-C dirs, ARM code outside `arch/`, `FASTIX_*` defines outside `include/fastix/`, TODOs, server READMEs, `third_party/` untouched, `PROGRESS.md` updated, size budgets from `config.h`, build warnings). Existing exceptions are listed with reasons in `tools/rules_allow.txt`. Added `AGENTS.md` Section 0 (Quick Rules), `GEMINI.md` and `CLAUDE.md`, `.DS_Store` in `.gitignore`; replaced the outdated `AGENTS.md` Section 15. Verified: planted violations of each source rule, a size budget, a warning and a stale exception were all caught; `tools/check.sh` passed.
- 2026-12-10: Fixed two flaky QEMU tests (`threads_tls_cleartid_zero_leak` failed ~1 in 8 runs, `pipe_eof_epipe_sigpipe_nonblock_zero_leak` ~1 in 40); both were test bugs, not OS bugs. The thread test's warm-up batch did not always reach the peak of live threads, so procd's thread-record pool grew by one 4 KB page in the measured batch; workers now wait at a start gate (spinning with `sched_yield`, so no extra reply objects are held), and a failed thread create no longer makes the join wait forever. The pipe test let the child write before the parent closed its read end, so no SIGPIPE; the read end is now closed before `fork`. `vmtest_same_stats` now prints every differing counter. Verified: clean build, 0 Fastix warnings; host 12/12; QEMU 55/55 in 80 of 80 runs; a planted thread-exit leak is still caught; forcing the child to run first now passes (failed before the fix).
- 2026-11-30: **Phase 4D done**: added `libos/cpio`, `tools/mkinitramfs.py`, `vfsd/{cpiofs,devfs,procfs}.c`, `elf_open_reader()`, async file-backed `execve`/`posix_spawn_fast` via `FASTIX_VFSW_EXEC_LOAD`, shared read-only `initramfs.cpio` frames for `devd` and `vfsd`, and ADR 0004. Verified: clean build (`rm -rf build build-host && tools/build.sh`) 0 Fastix warnings; host 12/12 under ASan+UBSan (`test_cpio` 200 seeds); QEMU 55/55 (5 new tests, 0 leaks); 4 planted bugs caught.
- 2026-11-19: **Phase 4C done** (`d049064`): `servers/vfsd/` (FD tables, OFDs, mount table, path walker, tmpfs, ~30 file calls), `procd/vfslink.c`, pipes/eventfds moved onto vfsd's FD table, ADR 0003; host 11/11, QEMU 50/50.
- 2026-11-19: Added `waitid` and `rt_sigtimedwait` (+ thread-directed wake fix) to `procd` (`df4c405`, `16d92a3`).
- 2026-11-19: **Phase 4A & 4B done** (`b9915a4`, fixes `d10ac17`): `libos` `hashtab` + `radix` + shared `kalloc`, `libdriver`, `servers/devd/`, isolated drivers (`uart_pl011`, `rtc_pl031`, `virtio_rng`, `virtio_blk`, `fault_test`), ADR 0002; host 10/10, QEMU 39/39.
- 2026-11-19: Phase 3 done (`d374e19`, cleanup `140cb42`): POSIX process lifecycle, VDSO signals + FPU, MCS timers, threads + futex, SPSC pipes + `eventfd2`; 7/7 host + 34/34 QEMU tests.
- 2026-11-19: Phase 2 done: VMA/COW virtual memory, static+PIE ELF64 loader, VDSO clock/procinfo; 6/6 host + 14/14 QEMU tests.
- 2026-11-19: Phase 1 done (`b7cd478`): buddy allocator, process spawn/destroy, zero-leak test.
- 2026-11-19: Phase 0 done (`54fe7c5`): seL4 17.0.0 boots procd in QEMU.

## Next Steps
1. Step 4E: unified page cache (file data in shared frames; file-backed `mmap` + `fsync`/`sync`); upgrade `virtio_blk` to DMA directly into page-cache frames. First evaluate reusing the seL4 Device Driver Framework (sDDF) VirtIO block driver and its shared-memory queue design; record the decision in an ADR.
2. Step 4F: read/write `ext2` on `virtio_blk` with reboot persistence across two QEMU boots.
3. Phase 5: static `musl` libc port + `fastix-cc` sysroot (`libc-test`, Lua, SQLite3).

## Known Issues & Open Questions
- `tools/rules_allow.txt` lists 54 functions over 50 lines, `servers/vfsd/procfs.c` (876 lines), and 4 files with ARM-only code outside `arch/` (must move before the x86_64 port). Split/move them when next touched and delete their entries.
- `procd` keeps thread records, reply objects, and other slab pages at their peak size (warm pools, never shrunk). Zero-leak tests must warm them to the same peak before the "before" snapshot, or pool growth looks like a leak.
- `virtio_blk` moves one 512-byte sector per message (slow). Before `ext2` (4F), Step 4E must upgrade its data path to DMA directly into `vfsd` page-cache frames (AGENTS.md 6.3 D).
- On QEMU `virt`, 512-byte VirtIO-MMIO slots pack 8 per 4 KB page (`0x0a003000..0x0a003fff`), so `virtio_rng` and `virtio_blk` share a copy of that 4 KB MMIO page cap (isolated from PL011, PL031, GIC, and all RAM/DMA).
- `vfsd` memory is never returned to `procd` (slab caches and the client table keep their pages); 1024 FDs per process (no `RLIMIT_NOFILE` yet).
- Permission checks ignore supplementary groups; no `chown`, `utimensat`, `mknod`/FIFOs, `O_TMPFILE`/`O_PATH` yet; atime is not updated.
- `read`/`write` on pipes ask `vfsd` first and then `procd` (one extra IPC) until Phase 5's FD-owner cache in `libfastix_sys`.
- If `vfsd` crashes, all files are gone (no restart yet); `/proc/<pid>/environ` and `/proc/kmsg` currently read as empty (0 bytes).
- `servers/procd/ticker.c` stays active on `qemu-arm-virt` per `docs/adr/0002-timer.md` (no safe isolated MMIO timer on `qemu-arm-virt`).
- `timerfd_*` and `signalfd4` are not implemented yet (they can use `vfsd`'s FD table); `ITIMER_VIRTUAL`/`ITIMER_PROF` need CPU-time accounting (Phase 5–7).

## Key Numbers (QEMU TCG on Apple Silicon, debug kernel, Fastix code -O2)
| Item | Measured | Budget |
| :--- | :--- | :--- |
| seL4 kernel `.text` + `.rodata` | 225,652 B | <= 250 KB |
| `procd` own `.text` + `.rodata` (excl. embedded `devd`, `vfsd`, `initramfs.cpio`) | 86,028 B (260,780 B total) | <= 192 KB |
| `devd` `.text` + `.rodata` (pure code; drivers live in `initramfs.cpio`) | 19,175 B | <= 32 KB |
| `vfsd` `.text` + `.rodata` (`tmpfs` + `cpiofs` + `devfs` + `procfs`) | 48,956 B | <= 160 KB |
| Isolated drivers (`.text` + `.rodata`) | `uart_pl011` 2.2 KB, `rtc_pl031` 0.2 KB, `virtio_rng` 3.7 KB, `virtio_blk` 3.4 KB, `fault_test` 0.2 KB | <= 32 KB each |
| `initramfs.cpio` (4 user ELFs + 5 driver ELFs + scripts) | 105,216 B (103 KB) | — |
| Full boot image (`fastix-image.elf`) | 631,272 B (616 KB) | <= 4 MB |
| Pipe 4 MiB stream (QEMU TCG, not a benchmark) | ~112 MB/s | hardware target >= 4 GB/s |
| All QEMU tests (55 tests), start to finish | ~9.8 s | whole run incl. QEMU start |
