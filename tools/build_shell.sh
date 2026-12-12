#!/bin/sh
# build_shell.sh - build the interactive Fastix shell OS image (PID 1 /sbin/init + dash + toybox + awk).
# Extra arguments are forwarded to rootfs/mkrootfs.py (e.g. --rc path --file ...).
set -eu

root=$(cd "$(dirname "$0")/.." && pwd)
build="$root/build"
shell_build="$build/shell-img"
rootfs="$build/rootfs.cpio"

"$root/tools/build.sh" "$build"
"$root/userland/build_userland.sh" "$build"
python3 "$root/rootfs/mkrootfs.py" --build "$build" --out "$rootfs" "$@"

llvm_bin=${LLVM_BIN:-/opt/homebrew/opt/llvm/bin}
cpio_bin=${CPIO_BIN:-/opt/homebrew/opt/cpio/bin}
export PATH="$llvm_bin:$cpio_bin:$root/.venv/bin:$PATH"

if [ ! -f "$shell_build/build.ninja" ]; then
    cmake -G Ninja -S "$root" -B "$shell_build" \
        -DCMAKE_TOOLCHAIN_FILE="$root/third_party/seL4/llvm.cmake" \
        -DTRIPLE=aarch64-none-elf \
        -DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=lld \
        -DFASTIX_CUSTOM_INITRAMFS="$rootfs"
fi
ninja -C "$shell_build"
echo "build_shell.sh: image at $shell_build/fastix-image.elf"
ls -lh "$rootfs" "$shell_build/fastix-image.elf"
