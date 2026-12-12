# toybox_testing.sh - POSIX sh harness for unmodified upstream toybox tests/*.test.
FAILCOUNT=0
PASSCOUNT=0
SKIP=0
SKIPCOUNT=0

optional()
{
    SKIP=0
}

skipnot()
{
    eval "$@" >/dev/null 2>&1 || SKIP=$((SKIP + 1))
}

toyonly()
{
    "$@"
}

testing()
{
    name="${1:-$2}"
    if [ "$SKIP" -gt 0 ]; then
        SKIP=$((SKIP - 1))
        SKIPCOUNT=$((SKIPCOUNT + 1))
        return 0
    fi
    printf "%b" "$3" >"$TESTDIR/expected"
    if [ -n "$4" ]; then
        printf "%b" "$4" >input
    else
        rm -f input
    fi
    printf "%b" "$5" | eval "$2" >"$TESTDIR/actual"
    if [ -n "${NOSPACE:-}" ]; then
        tr -s " \t" " " <"$TESTDIR/expected" >"$TESTDIR/e2"
        tr -s " \t" " " <"$TESTDIR/actual" >"$TESTDIR/a2"
        cmp -s "$TESTDIR/e2" "$TESTDIR/a2"
    else
        cmp -s "$TESTDIR/expected" "$TESTDIR/actual"
    fi
    if [ $? -eq 0 ]; then
        PASSCOUNT=$((PASSCOUNT + 1))
    else
        FAILCOUNT=$((FAILCOUNT + 1))
        echo "TB_FAIL: $CMDNAME $name"
    fi
    rm -f input
}

testcmd()
{
    name="$1"
    shift
    testing "$name" "\"$C\" $1" "$2" "$3" "$4"
}
