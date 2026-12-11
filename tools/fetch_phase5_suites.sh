#!/bin/sh
# fetch_phase5_suites.sh - fetch pinned upstream libc-test, Lua 5.4.7 (+ official test suite),
# and SQLite 3.47.2 (+ speedtest1.c) into .deps/phase5/ with commit/SHA-256 verification.
set -eu

root=$(cd "$(dirname "$0")/.." && pwd)
dest="$root/.deps/phase5"
mkdir -p "$dest"

LIBC_TEST_URL=https://repo.or.cz/libc-test.git
LIBC_TEST_COMMIT=63e36e934e8f2bedf645303a90b64098e2af6c8f

LUA_URL=https://www.lua.org/ftp/lua-5.4.7.tar.gz
LUA_SHA=9fbf5e28ef86c69858f6d3d34eccc32e911c1a28b4120ff3e84aaa70cfbf1e30

LUA_TESTS_URL=https://www.lua.org/tests/lua-5.4.7-tests.tar.gz
LUA_TESTS_SHA=8a4898ffe4c7613c8009327a0722db7a41ef861d526c77c5b46114e59ebf811e

SQLITE_URL=https://www.sqlite.org/2024/sqlite-amalgamation-3470200.zip
SQLITE_SHA=aa73d8748095808471deaa8e6f34aa700e37f2f787f4425744f53fdd15a89c40

SPEEDTEST_URL=https://raw.githubusercontent.com/sqlite/sqlite/version-3.47.2/test/speedtest1.c
SPEEDTEST_SHA=9e5633e6374543f9828638d2b91d2fe03ccb6e7178785dc605393239aa8a1ae0

check_sha() {
    got=$(shasum -a 256 "$1" | awk '{print $1}')
    if [ "$got" != "$2" ]; then
        echo "fetch_phase5_suites.sh: SHA-256 mismatch for $1: got $got, want $2" >&2
        exit 1
    fi
}

fetch_file() {
    file="$dest/$1"
    if [ ! -f "$file" ]; then
        echo "fetching $1..."
        curl -fsSL -o "$file" "$2"
    fi
    check_sha "$file" "$3"
}

if [ ! -d "$dest/libc-test/.git" ] ||
    [ "$(git -C "$dest/libc-test" rev-parse HEAD 2>/dev/null)" != "$LIBC_TEST_COMMIT" ]; then
    rm -rf "$dest/libc-test"
    mkdir -p "$dest/libc-test"
    git -C "$dest/libc-test" init -q
    git -C "$dest/libc-test" remote add origin "$LIBC_TEST_URL"
    git -C "$dest/libc-test" fetch -q --depth 1 origin "$LIBC_TEST_COMMIT"
    git -C "$dest/libc-test" checkout -q FETCH_HEAD
    [ "$(git -C "$dest/libc-test" rev-parse HEAD)" = "$LIBC_TEST_COMMIT" ]
fi

fetch_file lua-5.4.7.tar.gz "$LUA_URL" "$LUA_SHA"
fetch_file lua-5.4.7-tests.tar.gz "$LUA_TESTS_URL" "$LUA_TESTS_SHA"
fetch_file sqlite-amalgamation-3470200.zip "$SQLITE_URL" "$SQLITE_SHA"
fetch_file speedtest1.c "$SPEEDTEST_URL" "$SPEEDTEST_SHA"

[ -d "$dest/lua-5.4.7" ] || tar -xzf "$dest/lua-5.4.7.tar.gz" -C "$dest"
[ -d "$dest/lua-5.4.7-tests" ] || tar -xzf "$dest/lua-5.4.7-tests.tar.gz" -C "$dest"
[ -d "$dest/sqlite-amalgamation-3470200" ] ||
    unzip -qo "$dest/sqlite-amalgamation-3470200.zip" -d "$dest"

echo "fetch_phase5_suites.sh: all pins verified in $dest"
