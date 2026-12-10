#!/bin/sh
# check.sh - the one gate every task must pass before it is reported as done.
# Usage: tools/check.sh           clean build + rules + size budgets + host tests + QEMU tests
#        tools/check.sh --quick   rules only (seconds; use while working, not to finish a task)
set -eu

root=$(cd "$(dirname "$0")/.." && pwd)
cd "$root"
log="$root/build/check-build.log"

if [ "${1:-}" = "--quick" ]; then
    exec python3 tools/check_rules.py
fi
[ $# -eq 0 ] || { echo "usage: tools/check.sh [--quick]" >&2; exit 2; }

step() { printf '\n=== check.sh: %s ===\n' "$1"; }
fail() { printf '\ncheck.sh: FAIL at step "%s"\n' "$1" >&2; exit 1; }

step "clean build (log: build/check-build.log)"
rm -rf build build-host
mkdir build
tools/build.sh >"$log" 2>&1 || { tail -30 "$log"; fail "build"; }
echo "build OK"

step "rules, warnings and size budgets"
python3 tools/check_rules.py --build build --warnings "$log" || fail "rules"

step "host unit tests (ASan + UBSan)"
tools/test_host.sh || fail "host tests"

step "QEMU tests"
python3 tests/run_qemu_tests.py --quiet || fail "QEMU tests"

printf '\ncheck.sh: ALL CHECKS PASSED\n'
