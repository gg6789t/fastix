#!/bin/sh
# diff_toybox.sh - differential toybox utility suite (Fastix toybox vs host toybox).
# Usage: diff_toybox.sh <path-to-toybox-binary> <workdir>
set -eu
TB="$1"
rm -rf "$2"
mkdir -p "$2"
WD=$(cd "$2" && pwd -P)

echo "=== text tools ==="
printf 'banana\napple\ncherry\napple\ndate\n' >"$WD/fruits"
"$TB" cat "$WD/fruits"
"$TB" tac "$WD/fruits"
"$TB" head -n 2 "$WD/fruits"
"$TB" tail -n 2 "$WD/fruits"
"$TB" sort "$WD/fruits" | "$TB" uniq -c | "$TB" sed 's/^ *//'
"$TB" wc -l -w -c <"$WD/fruits" | "$TB" tr -s ' ' | "$TB" sed 's/^ *//'
"$TB" grep -n '^a' "$WD/fruits"
"$TB" grep -v 'a' "$WD/fruits"
"$TB" grep -E '^(ch|da)' "$WD/fruits"
"$TB" sed -e 's/apple/APRICOT/g' -e '/date/d' "$WD/fruits"
"$TB" cut -c 1-3 "$WD/fruits"
"$TB" nl -ba "$WD/fruits" | "$TB" sed 's/^ *//'
"$TB" rev "$WD/fruits"

echo "=== tr, diff, expr, hexdump (pending allowlist) ==="
printf 'Hello, World! 123\n' | "$TB" tr 'a-z' 'A-Z'
printf 'aaabbbccc\n' | "$TB" tr -s 'abc'
printf 'abc123def\n' | "$TB" tr -d '0-9'
echo "expr1=$("$TB" expr 17 + 25 \* 2)"
echo "expr2=$("$TB" expr 100 / 4 - 5)"
echo "expr3=$("$TB" expr "fastix-os" : "fastix")"
printf 'one\ntwo\nthree\n' >"$WD/d1"
printf 'one\nTWO\nthree\nfour\n' >"$WD/d2"
"$TB" diff -u "$WD/d1" "$WD/d2" | "$TB" grep -v -E '^(---|\+\+\+)' || true
printf 'ABCD\n' | "$TB" hexdump -C

echo "=== paste, comm, cmp, fold, expand, od, seq, split, xargs ==="
printf '1\n2\n3\n' >"$WD/c1"
printf 'a\nb\nc\n' >"$WD/c2"
"$TB" paste -d ':' "$WD/c1" "$WD/c2"
printf 'a\nb\nc\n' >"$WD/m1"
printf 'b\nc\nd\n' >"$WD/m2"
"$TB" comm "$WD/m1" "$WD/m2"
"$TB" cmp -s "$WD/m1" "$WD/m1" && echo "cmp_eq=0"
"$TB" cmp -s "$WD/m1" "$WD/m2" || echo "cmp_ne=1"
printf 'abcdefghij\n' | "$TB" fold -w 4
printf 'a\tb\n' | "$TB" expand -t 4
printf 'Hi\n' | "$TB" od -An -tx1 | "$TB" tr -s ' ' | "$TB" sed 's/^ *//'
"$TB" seq 1 2 9
"$TB" seq 1 6 | "$TB" xargs -n 2 echo pair:
printf 'l1\nl2\nl3\nl4\n' | "$TB" split -l 2 - "$WD/sp_"
"$TB" cat "$WD/sp_aa" "$WD/sp_ab"

echo "=== file ops, links, find, dd, truncate ==="
mkdir -p "$WD/tree/sub"
printf 'payload-12345' >"$WD/tree/a.txt"
"$TB" cp "$WD/tree/a.txt" "$WD/tree/sub/b.txt"
"$TB" ln "$WD/tree/a.txt" "$WD/tree/a.hard"
"$TB" ln -s "a.txt" "$WD/tree/a.sym"
echo "rl=$("$TB" readlink "$WD/tree/a.sym")"
echo "bn=$("$TB" basename /a/b/c.txt .txt) dn=$("$TB" dirname /a/b/c.txt)"
"$TB" find "$WD/tree" | "$TB" sed "s|$WD/||" | "$TB" sort
"$TB" dd if="$WD/tree/a.txt" of="$WD/dd.out" bs=4 count=2 2>/dev/null
"$TB" cat "$WD/dd.out"; echo ""
"$TB" truncate -s 5 "$WD/dd.out"
"$TB" cat "$WD/dd.out"; echo ""
"$TB" mv "$WD/dd.out" "$WD/dd.moved"
"$TB" rm "$WD/dd.moved"

echo "=== checksums, base64, gzip, tar, cpio ==="
printf 'fastix-archive-test\n' >"$WD/arc.txt"
"$TB" cksum <"$WD/arc.txt"
"$TB" md5sum <"$WD/arc.txt" | "$TB" cut -d' ' -f1
"$TB" sha256sum <"$WD/arc.txt" | "$TB" cut -d' ' -f1
"$TB" base64 <"$WD/arc.txt"
"$TB" base64 <"$WD/arc.txt" | "$TB" base64 -d
"$TB" gzip -c "$WD/arc.txt" | "$TB" gunzip -c
(cd "$WD/tree" && "$TB" tar -cf "$WD/t.tar" a.txt sub/b.txt)
"$TB" tar -tf "$WD/t.tar" | "$TB" sort
mkdir -p "$WD/untar"
(cd "$WD/untar" && "$TB" tar -xf "$WD/t.tar" 2>/dev/null || tar -xf "$WD/t.tar")
"$TB" cmp -s "$WD/tree/a.txt" "$WD/untar/a.txt" && echo "tar_ok=1"
(cd "$WD/tree" && printf 'a.txt\nsub/b.txt\n' | "$TB" cpio -o -H newc >"$WD/t.cpio" 2>/dev/null)
mkdir -p "$WD/uncpio"
(cd "$WD/uncpio" && "$TB" cpio -i -d <"$WD/t.cpio" 2>/dev/null)
"$TB" cmp -s "$WD/tree/sub/b.txt" "$WD/uncpio/sub/b.txt" && echo "cpio_ok=1"

rm -rf "$WD"
echo "TOYBOX_DIFF_DONE"
