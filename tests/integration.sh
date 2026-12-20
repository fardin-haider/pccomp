#!/bin/sh
# End-to-end round trips: compress, decompress, cmp.
# Phase 5 input list round-tripped at 1, 2, 4 and 8 threads, the Phase 3
# serial-equality check, and the Phase 4 error paths.
# Usage: sh tests/integration.sh ./pressline
set -u
BIN=${1:-./pressline}
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
fail=0
CK=4                      # chunk KiB used for boundary tests
CB=$((CK * 1024))

gen() { # name, then a command whose stdout is the file content
    name=$1; shift
    "$@" > "$TMP/$name"
}

rt() { # name [compress options]: round trip at 1, 2, 4 and 8 threads
    name=$1; shift
    ok=1
    for t in 1 2 4 8; do
        if ! { "$BIN" compress -t $t "$@" "$TMP/$name" "$TMP/$name.pcc" &&
               "$BIN" decompress "$TMP/$name.pcc" "$TMP/$name.out" &&
               cmp -s "$TMP/$name" "$TMP/$name.out"; }; then
            echo "  FAIL round trip: $name at -t $t"; ok=0; fail=1
        fi
    done
    [ $ok -eq 1 ] && printf '  ok  %-14s t=1,2,4,8 %9s -> %9s bytes\n' "$name" \
        "$(wc -c < "$TMP/$name")" "$(wc -c < "$TMP/$name.pcc")"
}

expect_exit() { # expected-code description command...
    want=$1; what=$2; shift 2
    "$@" >/dev/null 2>&1; got=$?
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
gen random_10m   head -c 10485760 /dev/urandom
# Runs and noise mixed, so one file has both RLE and RAW records.
gen mixed        sh -c 'for k in 1 2 3 4 5 6 7 8; do head -c 300000 /dev/zero | tr "\0" "\\$k"; head -c 100000 /dev/urandom; done'
# 1 MiB text file: the architecture doc repeated (the Phase 1 check input).
DOC=$(dirname "$0")/../docs/ARCHITECTURE.md
i=0; : > "$TMP/text_src"
while [ $i -lt 80 ]; do cat "$DOC" >> "$TMP/text_src"; i=$((i+1)); done
gen text_1m      head -c 1048576 "$TMP/text_src"
[ "$(wc -c < "$TMP/text_1m")" -eq 1048576 ] || { echo "  FAIL could not build 1 MiB text input"; fail=1; }

for f in empty one run255 run256 allbytes zeros_10m random_10m text_1m mixed; do rt $f; done
for f in chunk_m1 chunk_eq chunk_p1; do rt $f -c $CK; done

# Phase 3 check: threaded output is byte-identical to the serial baseline (-s)
# for 1, 2, 4 and 8 threads, with the default window and with window 1.
same=1
for f in empty one run255 run256 allbytes zeros_10m random_10m text_1m mixed chunk_m1 chunk_eq chunk_p1; do
    "$BIN" compress -s -c $CK "$TMP/$f" "$TMP/$f.ref" || same=0
    for t in 1 2 4 8; do
        for w in "" "-w 1"; do
            # $w is unquoted on purpose: empty means "no option".
            if ! { "$BIN" compress -t $t $w -c $CK "$TMP/$f" "$TMP/$f.t" &&
                   cmp -s "$TMP/$f.ref" "$TMP/$f.t"; }; then
                echo "  FAIL $f differs from baseline at -t $t $w"; same=0; fail=1
            fi
        done
    done
done
[ $same -eq 1 ] && echo "  ok  threaded output == serial baseline (t=1,2,4,8; w=default,1)"

# Empty input -> magic + end record (format v2, docs/ARCHITECTURE.md §5).
[ "$(wc -c < "$TMP/empty.pcc")" -eq 21 ] && echo "  ok  empty input is magic + end record (21 bytes)" \
    || { echo "  FAIL empty .pcc size"; fail=1; }
# Random data grows by at most 9 bytes per chunk + 21 per file. 10 MiB / 64 KiB = 160 chunks.
[ "$(wc -c < "$TMP/random_10m.pcc")" -le $((10485760 + 21 + 160 * 9)) ] \
    && echo "  ok  random growth <= 9 bytes/chunk + 21" || { echo "  FAIL random growth"; fail=1; }

# Corrupt inputs exit 3.
printf 'NOPE' > "$TMP/badmagic.pcc"
expect_exit 3 "bad magic" "$BIN" decompress "$TMP/badmagic.pcc" "$TMP/x"
printf 'PC' > "$TMP/short.pcc"
expect_exit 3 "shorter than header" "$BIN" decompress "$TMP/short.pcc" "$TMP/x"
head -c 20 "$TMP/random_10m.pcc" > "$TMP/trunc.pcc"
expect_exit 3 "truncated record" "$BIN" decompress "$TMP/trunc.pcc" "$TMP/x"
printf 'PCC2\001\004\000\000\000\002\000\000\000\000a' > "$TMP/zerocount.pcc"
expect_exit 3 "zero RLE count" "$BIN" decompress "$TMP/zerocount.pcc" "$TMP/x"
printf 'PCC2\001\004\000\000\000\002\000\000\000\005a' > "$TMP/toolong.pcc"
expect_exit 3 "RLE longer than raw_len" "$BIN" decompress "$TMP/toolong.pcc" "$TMP/x"
printf 'PCC2\007\001\000\000\000\001\000\000\000a' > "$TMP/method.pcc"
expect_exit 3 "unknown method" "$BIN" decompress "$TMP/method.pcc" "$TMP/x"
printf 'PCC1' > "$TMP/v1.pcc"
expect_exit 3 "old format v1 magic" "$BIN" decompress "$TMP/v1.pcc" "$TMP/x"
{ cat "$TMP/one.pcc"; printf 'x'; } > "$TMP/trailing.pcc"
expect_exit 3 "bytes after end record" "$BIN" decompress "$TMP/trailing.pcc" "$TMP/x"
# End record that disagrees with the data: chunk count 2 instead of 1.
{ head -c $(( $(wc -c < "$TMP/one.pcc") - 17 )) "$TMP/one.pcc"
  printf '\377\002\000\000\000\010\000\000\000\001\000\000\000\000\000\000\000'; } > "$TMP/badend.pcc"
expect_exit 3 "end record count mismatch" "$BIN" decompress "$TMP/badend.pcc" "$TMP/x"
[ -e "$TMP/x" ] && { echo "  FAIL output left behind after corrupt input"; fail=1; } \
    || echo "  ok  no partial output left after an error"

# Phase 4 check: every truncation and every single-byte change of a small
# multi-record file exits 0 or 3 and never crashes (exit >= 128 = signal).
{ head -c 4096 /dev/zero; cat "$TMP/allbytes"; head -c 4096 /dev/zero | tr '\0' a; } > "$TMP/multi"
"$BIN" compress -t 2 -c 4 "$TMP/multi" "$TMP/multi.pcc"
size=$(wc -c < "$TMP/multi.pcc")
bad=0; i=0
while [ $i -lt "$size" ]; do
    head -c $i "$TMP/multi.pcc" > "$TMP/cut.pcc"
    "$BIN" decompress "$TMP/cut.pcc" "$TMP/cut.out" 2>/dev/null; got=$?
    [ $got -eq 3 ] || { echo "  FAIL truncated to $i bytes: exit $got"; bad=1; }
    i=$((i + 1))
done
[ $bad -eq 0 ] && echo "  ok  all $size truncations of a 3-record file exit 3" || fail=1
bad=0; i=0
while [ $i -lt "$size" ]; do
    for b in '\377' '\000'; do
        { head -c $i "$TMP/multi.pcc"; printf "$b"; tail -c +$((i + 2)) "$TMP/multi.pcc"; } > "$TMP/flip.pcc"
        "$BIN" decompress "$TMP/flip.pcc" "$TMP/flip.out" 2>/dev/null; got=$?
        [ $got -eq 0 ] || [ $got -eq 3 ] || { echo "  FAIL byte $i set to $b: exit $got"; bad=1; }
    done
    i=$((i + 1))
done
[ $bad -eq 0 ] && echo "  ok  $((size * 2)) single-byte corruptions exit 0 or 3, no crash" || fail=1

# Usage and I/O errors.
expect_exit 0 "--help" "$BIN" --help
expect_exit 0 "--version" "$BIN" --version
expect_exit 0 "compress -h" "$BIN" compress -h
expect_exit 1 "no command" "$BIN"
expect_exit 1 "unknown command" "$BIN" squash "$TMP/one" "$TMP/x"
expect_exit 1 "usage error" "$BIN" compress
expect_exit 1 "unknown option" "$BIN" compress -q "$TMP/one" "$TMP/x"
expect_exit 1 "-t out of range" "$BIN" compress -t 0 "$TMP/one" "$TMP/x"
expect_exit 1 "-t not a number" "$BIN" compress -t four "$TMP/one" "$TMP/x"
expect_exit 1 "-c out of range" "$BIN" compress -c 2 "$TMP/one" "$TMP/x"
expect_exit 1 "-w out of range" "$BIN" compress -w 2000 "$TMP/one" "$TMP/x"
expect_exit 1 "-t on decompress" "$BIN" decompress -t 2 "$TMP/one.pcc" "$TMP/x"
expect_exit 1 "--events with serial mode" "$BIN" compress -s --events "$TMP/one" "$TMP/x"
"$BIN" compress -t 2 -c 4 -w 2 --events "$TMP/one" "$TMP/events.pcc" 2>"$TMP/events.log"
cmp -s "$TMP/one.pcc" "$TMP/events.pcc" &&
    grep -q 'PRESSLINE_EVENT .*"event":"chunk_read".*"buffer_used".*"window_used"' "$TMP/events.log" &&
    grep -q 'PRESSLINE_EVENT .*"event":"worker_started"' "$TMP/events.log" &&
    grep -q 'PRESSLINE_EVENT .*"event":"worker_finished"' "$TMP/events.log" &&
    grep -q 'PRESSLINE_EVENT .*"event":"chunk_written"' "$TMP/events.log" &&
    echo "  ok  --events reports pipeline activity without changing output" ||
    { echo "  FAIL --events output or compressed bytes"; fail=1; }
"$BIN" compress "$TMP/one" "$TMP/noevents.pcc" 2>"$TMP/noevents.log"
if grep -q 'PRESSLINE_EVENT' "$TMP/noevents.log"; then
    echo "  FAIL events printed without --events"; fail=1
else
    echo "  ok  pipeline events are silent by default"
fi
cp "$TMP/one" "$TMP/same"
expect_exit 1 "input == output" "$BIN" compress "$TMP/same" "$TMP/same"
cmp -s "$TMP/one" "$TMP/same" && echo "  ok  input left intact when input == output" \
    || { echo "  FAIL input was overwritten"; fail=1; }
expect_exit 2 "missing input file" "$BIN" compress "$TMP/does-not-exist" "$TMP/x"
expect_exit 2 "input is a directory" "$BIN" compress "$TMP" "$TMP/x"
expect_exit 2 "output dir missing" "$BIN" compress "$TMP/one" "$TMP/no/such/dir/x"
if [ -w /dev/full ]; then
    expect_exit 2 "disk full (/dev/full)" "$BIN" compress -c 4 "$TMP/zeros_10m" /dev/full
    [ -c /dev/full ] && echo "  ok  /dev/full not removed on error" || { echo "  FAIL /dev/full removed"; fail=1; }
fi
head -c $((size - 17)) "$TMP/multi.pcc" > "$TMP/cut.pcc"   # cut exactly before the end record
msg=$("$BIN" decompress "$TMP/cut.pcc" "$TMP/x" 2>&1)
case $msg in *"missing end record"*) echo "  ok  truncation message: ${msg#pressline: }";;
             *) echo "  FAIL unclear truncation message: $msg"; fail=1;; esac

[ $fail -eq 0 ] && echo "integration: all passed" || echo "integration: FAILED"
exit $fail
