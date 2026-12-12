#!/bin/sh
# build_userland.sh - build Fastix base userland (init, dash, onetrue-awk, toybox)
# plus matching host reference binaries for Section 8.4 differential testing.
set -eu

root=$(cd "$(dirname "$0")/.." && pwd)
build=$(cd "${1:-$root/build}" && pwd)
deps="$root/.deps/userland"
out="$build/userland"
cc="$build/bin/fastix-cc"
llvm_bin="/opt/homebrew/opt/llvm/bin"
objcopy="$llvm_bin/llvm-objcopy"
bison="/Library/Developer/CommandLineTools/usr/bin/bison"
gsed="/opt/homebrew/bin/gsed"
jobs=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)

if [ ! -x "$cc" ]; then
    echo "build_userland.sh: $cc missing; run tools/build.sh first" >&2
    exit 1
fi
if [ ! -d "$deps/dash-0.5.12" ] || [ ! -d "$deps/toybox-0.8.11" ] || [ ! -d "$deps/awk-20250116" ] ||
    [ ! -f "$deps/pjdfstest/pjdfstest.c" ]; then
    "$root/tools/fetch_userland.sh"
fi
[ -x "$bison" ] || bison=$(command -v bison)
[ -x "$gsed" ] || gsed=$(command -v gsed || command -v sed)

mkdir -p "$out"

# Static programs contain a copy of the Fastix syscall bridge and libc.
needs_relink() {
    [ -f "$1" ] || return 0
    for input in "$cc" "$build"/sysroot/usr/lib/*.a "$build"/sysroot/usr/lib/*.o; do
        if [ "$input" -nt "$1" ]; then
            return 0
        fi
    done
    return 1
}

# 1. PID 1 /sbin/init (Fastix-authored C17)
"$cc" -std=c17 -Oz -Wall -Wextra -Werror -Wpedantic -Wshadow -Wformat=2 -Wundef \
    -Wstrict-prototypes -Wmissing-prototypes -Wcast-qual -fno-common -fno-strict-aliasing \
    -ffunction-sections -fdata-sections -Wl,--gc-sections -Wl,--icf=all -Wl,-z,noseparate-code \
    -I"$root/include" -o "$out/init" "$root/userland/init/init.c"
"$objcopy" --strip-all "$out/init" "$out/init.stripped"

# 2. dash 0.5.12 (/bin/sh) - Fastix + host reference
if needs_relink "$out/dash/src/dash.stripped"; then
    rm -rf "$out/dash"
    mkdir -p "$out/dash"
    (cd "$out/dash" && "$deps/dash-0.5.12/configure" --host=aarch64-linux-musl \
        CC="$cc" CC_FOR_BUILD=cc \
        CFLAGS="-Oz -flto=thin -ffunction-sections -fdata-sections" \
        LDFLAGS="-flto=thin -Wl,--gc-sections -Wl,--icf=all -Wl,-z,noseparate-code" \
        >"$out/dash.cfg.log" 2>&1 &&
        make -j"$jobs" >"$out/dash.make.log" 2>&1)
    "$objcopy" --strip-all "$out/dash/src/dash" "$out/dash/src/dash.stripped"
fi
if [ ! -x "$out/dash-host/src/dash" ]; then
    rm -rf "$out/dash-host"
    mkdir -p "$out/dash-host"
    (cd "$out/dash-host" && "$deps/dash-0.5.12/configure" CC=cc CFLAGS="-O2" \
        >"$out/dash-host.cfg.log" 2>&1 &&
        make -j"$jobs" >"$out/dash-host.make.log" 2>&1)
fi

# 3. onetrue-awk 20250116 (/usr/bin/awk) - Fastix + host reference
if needs_relink "$out/awk/awk.stripped"; then
    rm -rf "$out/awk"
    cp -R "$deps/awk-20250116" "$out/awk"
    (cd "$out/awk" && "$bison" -d awkgram.y >/dev/null 2>&1 &&
        cc -O2 -o maketab maketab.c && ./maketab awkgram.tab.h >proctab.c &&
        "$cc" -Oz -flto=thin -ffunction-sections -fdata-sections \
            -Wl,--gc-sections -Wl,--icf=all -Wl,-z,noseparate-code \
            -o awk awkgram.tab.c b.c main.c parse.c proctab.c tran.c lib.c run.c lex.c -lm)
    "$objcopy" --strip-all "$out/awk/awk" "$out/awk/awk.stripped"
fi
if [ ! -x "$out/awk-host/awk" ]; then
    rm -rf "$out/awk-host"
    cp -R "$deps/awk-20250116" "$out/awk-host"
    (cd "$out/awk-host" && "$bison" -d awkgram.y >/dev/null 2>&1 &&
        cc -O2 -o maketab maketab.c && ./maketab awkgram.tab.h >proctab.c &&
        cc -O2 -o awk awkgram.tab.c b.c main.c parse.c proctab.c tran.c lib.c run.c lex.c -lm)
fi

# 4. toybox 0.8.11 (/bin/toybox) - Fastix + host reference
if needs_relink "$out/toybox/toybox.stripped"; then
    rm -rf "$out/toybox"
    cp -R "$deps/toybox-0.8.11" "$out/toybox"
    for p in "$root/userland/toybox/patches/"*.patch; do
        [ -f "$p" ] && patch -d "$out/toybox" -p1 <"$p" >/dev/null
    done
    (cd "$out/toybox" &&
        make HOSTCC=cc KCONFIG_ALLCONFIG="$root/userland/toybox/fastix.config" \
            allnoconfig >"$out/toybox.cfg.log" 2>&1 &&
        CC="$cc" HOSTCC=cc SED="$gsed" \
            CFLAGS="-D__linux__ -Oz -ffunction-sections -fdata-sections -Wno-unused-command-line-argument" \
            LDOPTIMIZE="-Wl,--gc-sections -Wl,--icf=all -Wl,-z,noseparate-code" \
            NOSTRIP=1 CPUS="$jobs" make >"$out/toybox.make.log" 2>&1)
    "$objcopy" --strip-all "$out/toybox/toybox" "$out/toybox/toybox.stripped"
fi
if [ ! -x "$out/toybox-host/toybox" ]; then
    rm -rf "$out/toybox-host"
    cp -R "$deps/toybox-0.8.11" "$out/toybox-host"
    (cd "$out/toybox-host" &&
        make HOSTCC=cc macos_defconfig >"$out/toybox-host.cfg.log" 2>&1 &&
        "$gsed" -i \
            -e 's/^# CONFIG_TR is not set/CONFIG_TR=y/' \
            -e 's/^# CONFIG_DIFF is not set/CONFIG_DIFF=y/' \
            -e 's/^# CONFIG_EXPR is not set/CONFIG_EXPR=y/' \
            -e 's/^# CONFIG_HEXDUMP is not set/CONFIG_HEXDUMP=y/' \
            -e 's/^# CONFIG_DD is not set/CONFIG_DD=y/' \
            -e 's/^# CONFIG_GZIP is not set/CONFIG_GZIP=y/' \
            -e 's/^# CONFIG_GUNZIP is not set/CONFIG_GUNZIP=y/' \
            -e 's/^# CONFIG_ZCAT is not set/CONFIG_ZCAT=y/' .config &&
        SED="$gsed" NOSTRIP=1 CPUS="$jobs" make >"$out/toybox-host.make.log" 2>&1)
fi

# 5. pjdfstest (test tool only, never in the normal image); quick, so always rebuilt
mkdir -p "$out/pjdfs"
cp "$root/tests/phase6/pjdfs_config.h" "$out/pjdfs/config.h"
"$cc" -O2 -w -I"$out/pjdfs" -o "$out/pjdfs/pjdfstest" "$deps/pjdfstest/pjdfstest.c"
"$objcopy" --strip-all "$out/pjdfs/pjdfstest" "$out/pjdfs/pjdfstest.stripped"

echo "build_userland.sh: stripped sizes:"
ls -l "$out/init.stripped" "$out/dash/src/dash.stripped" \
    "$out/awk/awk.stripped" "$out/toybox/toybox.stripped"
