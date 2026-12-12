#!/bin/sh
# diff_awk.sh - differential onetrue-awk suite (Fastix awk vs host awk).
# Usage: diff_awk.sh <path-to-awk-binary> <workdir>
set -eu
AWK="$1"
WD="$2"
rm -rf "$WD"
mkdir -p "$WD"

echo "=== 1. fields, FS, OFS, NR, NF ==="
printf 'alice:10:eng\nbob:25:ops\ncarol:15:eng\ndave:30:ops\n' >"$WD/people"
"$AWK" -F: 'BEGIN{OFS=","} {sum[$3]+=$2; cnt[$3]++} END{print "eng", sum["eng"], cnt["eng"]; print "ops", sum["ops"], cnt["ops"]}' "$WD/people"

echo "=== 2. regex, sub, gsub, match, split ==="
printf 'foo 123 bar 456\nbaz 789\n' | "$AWK" '
{
    s = $0
    n = gsub(/[0-9]+/, "NUM", s)
    match($0, /[0-9]+/)
    print NR, n, s, RSTART, RLENGTH
}'
"$AWK" 'BEGIN {
    n = split("a:b::c:d", arr, ":")
    out = n
    for (i = 1; i <= n; i++) out = out "|" arr[i]
    print out
}'

echo "=== 3. user functions, recursion, math, sprintf ==="
"$AWK" '
function fib(n) { return n <= 1 ? n : fib(n-1) + fib(n-2) }
function gcd(a, b) { return b == 0 ? a : gcd(b, a % b) }
BEGIN {
    printf "fib10=%d gcd=%d sqrt=%.4f sin=%.4f\n", fib(10), gcd(1071, 462), sqrt(2), sin(0.5)
    printf "hex=%x oct=%o str=%-6s!\n", 255, 64, "hi"
}'

echo "=== 4. associative arrays, delete, in, sorting via pipe ==="
printf 'x 3\ny 1\nx 4\nz 2\ny 5\n' | "$AWK" '
{ a[$1] += $2 }
END {
    delete a["z"]
    print ("x" in a), ("z" in a)
    for (k in a) print k, a[k] | "sort"
    close("sort")
}'

echo "=== 5. getline from file and command, output redirection ==="
printf 'alpha\nbeta\ngamma\n' >"$WD/lines"
"$AWK" -v f="$WD/lines" -v o="$WD/out" '
BEGIN {
    while ((getline line < f) > 0) print toupper(line) > o
    close(f)
    close(o)
    "printf \"from_pipe\\n\"" | getline p
    close("printf \"from_pipe\\n\"")
    print "pipe=" p
}'
cat "$WD/out"

echo "=== 6. CSV mode and UTF-8 (2025 onetrue-awk features) ==="
printf 'a,"b,c","d""e"\n' | "$AWK" --csv '{print NF, $1, $2, $3}'
"$AWK" 'BEGIN { s = "café"; print length(s), substr(s, 1, 3), index(s, "é") }'

echo "=== 7. multi-file FNR vs NR, RS paragraph mode ==="
printf 'p1a\np1b\n\np2a\np2b\n' | "$AWK" 'BEGIN{RS=""} {gsub(/\n/, "/"); print NR, $0}'
"$AWK" '{print (FILENAME == ARGV[1] ? "F1" : "F2"), FNR, NR, $1}' "$WD/lines" "$WD/lines"

rm -rf "$WD"
echo "AWK_DIFF_DONE"
