#!/bin/sh
# End-to-end round trips: compress, decompress, cmp.
# Phase 1 subset; Phase 5 adds thread counts and more corruption cases.
# Usage: sh tests/integration.sh ./pccomp
set -u
BIN=${1:-./pccomp}
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
fail=0
CK=4                      # chunk KiB used for boundary tests
CB=$((CK * 1024))

gen() { # name, then a command whose stdout is the file content
    name=$1; shift
    "$@" > "$TMP/$name"
}

rt() { # name [compress options]
    name=$1; shift
    if "$BIN" compress "$@" "$TMP/$name" "$TMP/$name.pcc" &&
       "$BIN" decompress "$TMP/$name.pcc" "$TMP/$name.out" &&
       cmp -s "$TMP/$name" "$TMP/$name.out"; then
        printf '  ok  %-22s %9s -> %9s bytes\n' "$name" \
            "$(wc -c < "$TMP/$name")" "$(wc -c < "$TMP/$name.pcc")"
    else
        echo "  FAIL round trip: $name"; fail=1
    fi
}

expect_exit() { # expected-code description command...
    want=$1; what=$2; shift 2
    "$@" 2>/dev/null; got=$?
    if [ "$got" -eq "$want" ]; then echo "  ok  exit $want: $what"
    else echo "  FAIL $what: exit $got, wanted $want"; fail=1; fi
}

gen empty        true
gen one          printf 'x'
gen chunk_m1     head -c $((CB - 1)) /dev/zero
gen chunk_eq     head -c $CB /dev/zero
gen chunk_p1     head -c $((CB + 1)) /dev/zero
gen run255       sh -c 'head -c 255 /dev/zero | tr "\0" a'
gen run256       sh -c 'head -c 256 /dev/zero | tr "\0" a'
gen allbytes     sh -c 'i=0; while [ $i -lt 256 ]; do printf "\\$(printf %o $i)"; i=$((i+1)); done'
gen zeros_10m    head -c 10485760 /dev/zero
gen random_1m    head -c 1048576 /dev/urandom
# 1 MiB text file: the architecture doc repeated (the Phase 1 check input).
DOC=$(dirname "$0")/../docs/ARCHITECTURE.md
i=0; : > "$TMP/text_src"
while [ $i -lt 80 ]; do cat "$DOC" >> "$TMP/text_src"; i=$((i+1)); done
gen text_1m      head -c 1048576 "$TMP/text_src"
[ "$(wc -c < "$TMP/text_1m")" -eq 1048576 ] || { echo "  FAIL could not build 1 MiB text input"; fail=1; }

for f in empty one run255 run256 allbytes zeros_10m random_1m text_1m; do rt $f; done
for f in chunk_m1 chunk_eq chunk_p1; do rt $f -c $CK; done

# Empty input -> magic only.
[ "$(wc -c < "$TMP/empty.pcc")" -eq 4 ] && echo "  ok  empty input is 4-byte magic only" \
    || { echo "  FAIL empty .pcc size"; fail=1; }
# Random data grows by at most 9 bytes per chunk (+4 magic). 1 MiB / 64 KiB = 16 chunks.
[ "$(wc -c < "$TMP/random_1m.pcc")" -le $((1048576 + 4 + 16 * 9)) ] \
    && echo "  ok  random growth <= 9 bytes/chunk" || { echo "  FAIL random growth"; fail=1; }

# Corrupt inputs exit 3.
printf 'NOPE' > "$TMP/badmagic.pcc"
expect_exit 3 "bad magic" "$BIN" decompress "$TMP/badmagic.pcc" "$TMP/x"
head -c 20 "$TMP/random_1m.pcc" > "$TMP/trunc.pcc"
expect_exit 3 "truncated record" "$BIN" decompress "$TMP/trunc.pcc" "$TMP/x"
printf 'PCC1\001\004\000\000\000\002\000\000\000\000a' > "$TMP/zerocount.pcc"
expect_exit 3 "zero RLE count" "$BIN" decompress "$TMP/zerocount.pcc" "$TMP/x"
printf 'PCC1\001\004\000\000\000\002\000\000\000\005a' > "$TMP/toolong.pcc"
expect_exit 3 "RLE longer than raw_len" "$BIN" decompress "$TMP/toolong.pcc" "$TMP/x"
printf 'PCC1\007\001\000\000\000\001\000\000\000a' > "$TMP/method.pcc"
expect_exit 3 "unknown method" "$BIN" decompress "$TMP/method.pcc" "$TMP/x"
expect_exit 1 "usage error" "$BIN" compress
expect_exit 2 "missing input file" "$BIN" compress "$TMP/does-not-exist" "$TMP/x"

[ $fail -eq 0 ] && echo "integration: all passed" || echo "integration: FAILED"
exit $fail
