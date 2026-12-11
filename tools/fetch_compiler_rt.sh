#!/bin/sh
# fetch_compiler_rt.sh - get compiler-rt's builtins (soft-float and integer helpers that clang
# calls, such as __multf3 for 128-bit long double) for the musl sysroot (docs/adr/0007).
# Fetches only compiler-rt/lib/builtins/ of llvm-project, pinned to one commit, into .deps/.
# Usage: tools/fetch_compiler_rt.sh   (does nothing if the pinned copy is already there)
set -eu

# llvmorg-23.1.6, the LLVM version of the Homebrew clang that builds Fastix.
tag=llvmorg-23.1.6
commit=5b10d2d74929eae78912771222c9855af97496f4
url=https://github.com/llvm/llvm-project.git

root=$(cd "$(dirname "$0")/.." && pwd)
dest="$root/.deps/llvm-project-$tag"

if [ -f "$dest/compiler-rt/lib/builtins/CMakeLists.txt" ] &&
    [ "$(git -C "$dest" rev-parse HEAD 2>/dev/null)" = "$commit" ]; then
    exit 0
fi

echo "fetch_compiler_rt.sh: fetching compiler-rt builtins ($tag) into $dest"
rm -rf "$dest"
mkdir -p "$dest"
git -C "$dest" init -q
git -C "$dest" remote add origin "$url"
git -C "$dest" sparse-checkout set --no-cone /compiler-rt/lib/builtins/
git -C "$dest" fetch -q --depth 1 --filter=blob:none origin "$commit"
git -C "$dest" checkout -q FETCH_HEAD

if [ "$(git -C "$dest" rev-parse HEAD)" != "$commit" ]; then
    echo "fetch_compiler_rt.sh: got $(git -C "$dest" rev-parse HEAD), expected $commit" >&2
    exit 1
fi
