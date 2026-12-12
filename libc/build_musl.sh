#!/bin/sh
# build_musl.sh - build musl into the Fastix sysroot (run by libc/CMakeLists.txt).
# third_party/musl is never edited: it is copied into the build directory, the Fastix port
# (libc/musl_port/, when present) is laid over the copy, and the copy is built and installed.
# Usage: build_musl.sh <musl-src> <port-dir> <work-dir> <prefix> <llvm-bin> <cflags>
#   <cflags>: extra compiler flags, such as -I for the Fastix headers the port includes
set -eu

src=$1
port=$2
work=$3
prefix=$4
llvm=$5
cflags=$6

# Start again from nothing when the pin or the set of port files changes. A port file that
# was removed would otherwise leave behind objects built from it. Edits to port files only
# need make: they are newer than their objects.
port_files() {
    [ -d "$port" ] || return 0
    (cd "$port" && find . -type f ! -name README.md | LC_ALL=C sort)
}
key=$( (git -C "$src" rev-parse HEAD && echo "$cflags" && port_files) | cksum)
if [ "$(cat "$work/key" 2>/dev/null)" != "$key" ]; then
    rm -rf "$work"
fi
mkdir -p "$work/src" "$work/obj"

rsync -a --delete --exclude .git "$src/" "$work/src/"
if [ -d "$port" ]; then
    rsync -a --exclude README.md "$port/" "$work/src/"
fi

if [ ! -f "$work/obj/config.mak" ]; then
    (cd "$work/obj" && "$work/src/configure" --target=aarch64 --prefix="$prefix" \
        --disable-shared --enable-optimize=size \
        CC="$llvm/clang --target=aarch64-none-elf" CFLAGS="-Os $cflags" \
        AR="$llvm/llvm-ar" RANLIB="$llvm/llvm-ranlib" LIBCC= >"$work/configure.log" 2>&1) ||
        { tail -20 "$work/configure.log"; exit 1; }
fi
echo "$key" >"$work/key"

# musl prints every command; keep that in a log, but show any warning so the
# check.sh warning scan still sees it.
jobs=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)
make -C "$work/obj" -j"$jobs" install >"$work/make.log" 2>&1 || { tail -40 "$work/make.log"; exit 1; }
grep 'warning:' "$work/make.log" || true
