# Fastix Base Userland Inventory (`AGENTS.md` Section 8.4)

Every base userland component is built statically with `fastix-cc` from pinned, permissively licensed upstream sources verified by `tools/fetch_userland.sh` (zero GPL code in the base image).

## Pinned Upstreams

| Package | Version / Pin | License | Installed As | Patches |
| :--- | :--- | :--- | :--- | :--- |
| **Fastix `init`** | in-tree (`userland/init/init.c`) | MIT / Fastix | `/sbin/init` | — |
| **`dash`** | `0.5.12` (SHA-256 `6a474ac4...`) | BSD-3-Clause | `/bin/sh` | none |
| **`toybox`** | `0.8.11` (SHA-256 `83a3a88c...`) | 0BSD | `/bin/toybox` + symlinks | `0001-stty-drop-unused-linux-tty-h.patch` |
| **`onetrue-awk`** | `20250116` (SHA-256 `e031b1e1...`) | BWK / MIT-style | `/bin/awk` with a compatibility link at `/usr/bin/awk` | none |

Toybox commands live in `/bin` except for `chroot`, `halt`, `mount`, `poweroff`,
`reboot` and `umount`, which live in `/sbin`. See the [program directories](../README.md#program-directories)
for manual installs.

## Command Inventory

| Category | Command(s) | Source | Status | Verification |
| :--- | :--- | :--- | :--- | :--- |
| **Init / Shell** | `/sbin/init` | Fastix C17 | Enabled | `tests/run_shell_tests.py` (cold boot, `/etc/rc`, poweroff) |
| **Init / Shell** | `sh` | `dash 0.5.12` | Enabled | `tests/run_shell_tests.py` (PTY job control + 11-section POSIX shell corpus vs host `dash`) |
| **AWK** | `awk` | `onetrue-awk 20250116` | Enabled | `tests/run_shell_tests.py` (differential `awk` suite + 223/223 deterministic upstream `REGRESS` `Compare.t`/`Compare.p` vs host `awk`) |
| **Filesystem & File Ops** | `ls`, `cp`, `mv`, `rm`, `mkdir`, `rmdir`, `ln`, `link`, `unlink`, `chmod`, `chown`, `chgrp`, `touch`, `stat`, `readlink`, `realpath`, `basename`, `dirname`, `pwd`, `mktemp`, `mkfifo`, `mknod`, `dd`, `df`, `du`, `find`, `sync`, `truncate`, `install`, `fsync`, `flock` | `toybox 0.8.11` | Enabled | `tests/run_shell_tests.py` (differential vs host `toybox` + 34 upstream `toybox/tests/*.test` suites, 496 checks) |
| **Text & Stream Processing** | `cat`, `tac`, `head`, `tail`, `tee`, `wc`, `cut`, `paste`, `tr`*, `sort`, `uniq`, `grep`, `egrep`, `fgrep`, `sed`, `diff`*, `cmp`, `comm`, `fold`, `fmt`, `expand`, `nl`, `od`, `hexdump`*, `strings`, `printf`, `echo`, `expr`*, `seq`, `yes`, `split`, `xargs`, `rev`, `true`, `false`, `test`, `[` | `toybox 0.8.11` | Enabled (*pending, differential-tested) | `tests/run_shell_tests.py` (differential vs host `toybox` + upstream `toybox/tests/*.test`) |
| **Process & System Control** | `ps`, `top`, `kill`, `killall`, `pgrep`, `pkill`, `pidof`, `nice`, `renice`, `nohup`, `timeout`, `env`, `printenv`, `id`, `whoami`, `groups`, `uname`, `hostname`, `uptime`, `free`, `date`, `sleep`, `usleep`, `time`, `chroot`, `stty`*, `tty`, `clear`, `reset`, `setsid`, `nproc`, `which` | `toybox 0.8.11` | Enabled (*pending, patched & tested) | `tests/run_shell_tests.py` (`timeout` needs Phase 7 `poll()`; `date` TZ tests need tzdata) |
| **Power Control** | `reboot`, `poweroff`, `halt` | `toybox 0.8.11` | Enabled | `tests/run_shell_tests.py` (clean `reboot(RB_POWER_OFF)` exit) |
| **Archiving & Integrity** | `tar`, `cpio`, `gzip`, `gunzip`, `zcat`, `cksum`, `md5sum`, `sha1sum`, `sha256sum`, `base64`, `xxd` | `toybox 0.8.11` | Enabled | `tests/run_shell_tests.py` (differential vs host `toybox` + upstream `toybox/tests/*.test`) |
| **Deferred to Phase 7** | `ip`, `ping`, `nc`, `dhcpc`, `wget`, `host`/`nslookup`, `su`, `login`, `passwd` | `toybox` / `netd` | Deferred (Phase 7) | Phase 7 |
| **Deferred / Optional** | `unexpand`, `join`, `watch`, `dmesg`, `vi` | `toybox` / ports | Deferred (not required for Phase 6 shell boot; `vi` needs Phase 7 `poll()`) | Phase 7/8 |
