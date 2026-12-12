#!/bin/sh
# diff_dash.sh - POSIX shell conformance corpus for differential comparison (Fastix dash vs host dash).
set -u

echo "=== 1. quoting and expansion ==="
a="hello world"
echo "[$a]" '[$a]' "$a"
unset uvar
echo "def=${uvar:-fallback} alt=${a:+present} len=${#a}"
p="/usr/local/bin/fastix.tar.gz"
echo "h1=${p#*/} h2=${p##*/} t1=${p%.*} t2=${p%%.*}"

echo "=== 2. arithmetic ==="
i=0; sum=0
while [ "$i" -lt 10 ]; do
    i=$((i + 1))
    sum=$((sum + i * i))
done
echo "sum_sq=$sum hex=$((0x1f & 0x0f)) shift=$((1 << 5)) tern=$((sum > 300 ? 42 : 0))"

echo "=== 3. control flow and case ==="
for x in alpha 123 foo.c bar.h; do
    case "$x" in
        [0-9]*) echo "num:$x" ;;
        *.c|*.h) echo "src:$x" ;;
        *) echo "other:$x" ;;
    esac
done

echo "=== 4. functions, recursion, local, shift ==="
fact() {
    local n=$1
    if [ "$n" -le 1 ]; then
        echo 1
    else
        local sub
        sub=$(fact $((n - 1)))
        echo $((n * sub))
    fi
}
echo "fact6=$(fact 6)"
show_args() {
    shift 2
    echo "rem=$# first=$1"
}
show_args a b c d e

echo "=== 5. subshells, pipes, redirections, heredocs ==="
wd="${TMPDIR:-/tmp}/dash_diff_$$"
mkdir -p "$wd"
cat <<EOF >"$wd/h1"
line1:$a
line2:$((6 * 7))
EOF
cat <<'EOF' >"$wd/h2"
literal:$a:$((1+1))
EOF
cat "$wd/h1" "$wd/h2"
(
    x=inner
    echo "sub=$x"
)
echo "outer=${x:-unset}"
(exit 7)
echo "subrc=$?"

echo "=== 6. pipes, and/or lists, traps ==="
printf 'c\na\nb\na\n' | sort | uniq -c | awk '{print $1 ":" $2}'
false || echo "or_ok"
true && echo "and_ok"
sh_trap_out=$(sh -c 'trap "echo EXIT_TRAPPED" EXIT; echo BODY')
echo "$sh_trap_out"

echo "=== 7. eval, getopts, IFS splitting ==="
vname=dynvar
eval "$vname=99"
echo "dyn=$dynvar"
parse_opts() {
    OPTIND=1
    while getopts "ab:c" opt; do
        echo "opt=$opt arg=${OPTARG:-}"
    done
}
parse_opts -a -b val -c
OLDIFS=$IFS
IFS=:
str="one:two:three"
set -- $str
IFS=$OLDIFS
echo "split=$#:$1|$2|$3"

echo "=== 8. fd duplication and stderr redirect ==="
(
    echo "to_out"
    echo "to_err" >&2
) 2>&1 >"$wd/o.txt" | awk '{print "E:" $0}'
cat "$wd/o.txt"

echo "=== 9. exec redirections, read -r, until ==="
exec 3>"$wd/fd3.txt"
echo "line_a" >&3
echo 'back\slash' >&3
exec 3>&-
exec 4<"$wd/fd3.txt"
read -r r1 <&4
read -r r2 <&4
exec 4<&-
printf 'r1=%s r2=%s\n' "$r1" "$r2"
u=3
until [ "$u" -eq 0 ]; do
    printf '%d ' "$u"
    u=$((u - 1))
done
echo "done"

echo "=== 10. parameter assign/empty, globbing, set -f, set -e ==="
evar=""
unset nvar
echo "colon=${evar:-X} nocolon=${evar-X} assign=${nvar:=Y} now=$nvar"
mkdir -p "$wd/glob"
touch "$wd/glob/a1" "$wd/glob/a2" "$wd/glob/b1"
(
    cd "$wd/glob"
    echo a*
    set -f
    echo a*
)
set +e
sh -ec 'false; echo NEVER'
echo "errexit_rc=$?"

echo "=== 11. background wait, umask, readonly, export ==="
(exit 19) &
bg1=$!
(exit 23) &
bg2=$!
wait "$bg1"; rc1=$?
wait "$bg2"; rc2=$?
echo "wait=$rc1,$rc2"
(umask 0077; touch "$wd/secret"; ls -l "$wd/secret" | awk '{print substr($1, 1, 10)}')
(export EXPVAR=ok123; sh -c 'echo exp=$EXPVAR')

rm -rf "$wd"
echo "DASH_DIFF_DONE"
