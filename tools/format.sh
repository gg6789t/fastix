#!/bin/sh
# format.sh - apply .clang-format to all Fastix-authored C files (never third_party/).
# Usage: tools/format.sh            format every Fastix .c/.h file in place
#        tools/format.sh FILE...    format only these files
set -eu

root=$(cd "$(dirname "$0")/.." && pwd)
cd "$root"
clang_format="${LLVM_BIN:-/opt/homebrew/opt/llvm/bin}/clang-format"
[ -x "$clang_format" ] || { echo "format.sh: clang-format not found at $clang_format" >&2; exit 1; }

if [ $# -gt 0 ]; then
    exec "$clang_format" -i "$@"
fi
git ls-files --cached --others --exclude-standard -- '*.c' '*.h' ':!third_party' |
    xargs "$clang_format" -i
