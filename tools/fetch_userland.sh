#!/bin/sh
# fetch_userland.sh - fetch pinned permissive base userland (dash 0.5.12, toybox 0.8.11,
# onetrue-awk 20250116) and pjdfstest into .deps/userland/ with SHA-256/commit verification.
set -eu

root=$(cd "$(dirname "$0")/.." && pwd)
dest="$root/.deps/userland"
mkdir -p "$dest"

DASH_URL=http://gondor.apana.org.au/~herbert/dash/files/dash-0.5.12.tar.gz
DASH_SHA=6a474ac46e8b0b32916c4c60df694c82058d3297d8b385b74508030ca4a8f28a

TOYBOX_URL=https://github.com/landley/toybox/archive/refs/tags/0.8.11.tar.gz
TOYBOX_SHA=83a3a88cbe1fa30f099c2f58295baef4637aaf988085aaea56e03aa29168175d

AWK_URL=https://github.com/onetrueawk/awk/archive/refs/tags/20250116.tar.gz
AWK_SHA=e031b1e1d2b230f276f975bffb923f0ea15f798c839d15a3f26a1a39448e32d7

PJDFS_URL=https://github.com/pjd/pjdfstest.git
PJDFS_COMMIT=85a8aea9e685999ef0540392fd80535f873d7ff7

check_sha() {
    got=$(shasum -a 256 "$1" | awk '{print $1}')
    if [ "$got" != "$2" ]; then
        echo "fetch_userland.sh: SHA-256 mismatch for $1: got $got, want $2" >&2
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

fetch_file dash-0.5.12-rel.tar.gz "$DASH_URL" "$DASH_SHA"
fetch_file toybox-0.8.11.tar.gz "$TOYBOX_URL" "$TOYBOX_SHA"
fetch_file onetrue-awk.tar.gz "$AWK_URL" "$AWK_SHA"

[ -d "$dest/dash-0.5.12" ] || tar -xzf "$dest/dash-0.5.12-rel.tar.gz" -C "$dest"
[ -d "$dest/toybox-0.8.11" ] || tar -xzf "$dest/toybox-0.8.11.tar.gz" -C "$dest"
[ -d "$dest/awk-20250116" ] || tar -xzf "$dest/onetrue-awk.tar.gz" -C "$dest"

if [ ! -d "$dest/pjdfstest/.git" ] ||
    [ "$(git -C "$dest/pjdfstest" rev-parse HEAD 2>/dev/null)" != "$PJDFS_COMMIT" ]; then
    rm -rf "$dest/pjdfstest"
    mkdir -p "$dest/pjdfstest"
    git -C "$dest/pjdfstest" init -q
    git -C "$dest/pjdfstest" remote add origin "$PJDFS_URL"
    git -C "$dest/pjdfstest" fetch -q --depth 1 origin "$PJDFS_COMMIT"
    git -C "$dest/pjdfstest" checkout -q FETCH_HEAD
    [ "$(git -C "$dest/pjdfstest" rev-parse HEAD)" = "$PJDFS_COMMIT" ]
fi

echo "fetch_userland.sh: all pins verified in $dest"
