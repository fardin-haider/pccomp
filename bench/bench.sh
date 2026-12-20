#!/bin/sh
# Phase 6 benchmark: compress one input with the serial baseline and with
# 1, 2, 4 and 8 worker threads, RUNS times each, and report the median.
# Every run's output is checked with cmp against the serial output.
#
# Usage (from the repo root):  make bench            # 200 MiB, 3 runs
#                              sh bench/bench.sh [SIZE_MiB] [RUNS] [THREADS...]
# Env: BENCH_DIR  where the input and outputs go (default /tmp)
#      CHUNKS     chunk sizes (KiB) for the second table (default "16 64 256 1024")
#      SWEEP_T    threads used for the chunk-size table (default 4)
#      WINDOWS    window sizes for the slow-writer table (default "1 4 16 64 1024")
# Writes the table to stdout and to bench/results.md.
set -u
SIZE=${1:-200}
RUNS=${2:-3}
shift 2 2>/dev/null || shift $#
THREADS=${*:-1 2 4 8}
DIR=${BENCH_DIR:-/tmp}
BIN=./pressline
GEN=./build/gen_input
IN=$DIR/pressline-bench-${SIZE}M.bin
OUT=$DIR/pressline-bench.pcc
REF=$DIR/pressline-bench-ref.pcc
RESULTS=bench/results.md

[ -x "$BIN" ] && [ -x "$GEN" ] || { echo "run 'make bench' (builds ./pressline and $GEN)"; exit 1; }

if [ ! -f "$IN" ] || [ "$(wc -c < "$IN")" -ne $((SIZE * 1024 * 1024)) ]; then
    echo "generating $SIZE MiB input in $IN ..."
    "$GEN" "$SIZE" | head -c $((SIZE * 1024 * 1024)) > "$IN" || exit 1
fi

# One run: prints "elapsed_s peak_MiB" from pressline -v.
run() { # options...
    "$BIN" compress -v "$@" "$IN" "$OUT" 2> "$DIR/pressline-bench.log" || {
        echo "pressline failed:"; cat "$DIR/pressline-bench.log"; exit 1; }
    awk '/elapsed/ { t = $3 } /peak memory/ { m = $4 } END { print t, m }' \
        "$DIR/pressline-bench.log"
}

median() { # values on stdin, one per line
    sort -n | awk '{ v[NR] = $1 } END { print v[int((NR + 1) / 2)] }'
}

# Warm-up: puts the input in the page cache so run 1 is not a disk read.
"$BIN" compress -s "$IN" "$REF" || exit 1
ratio=$(awk -v a="$(wc -c < "$REF")" -v b="$(wc -c < "$IN")" 'BEGIN { printf "%.3f", a / b }')

cpu=$(awk -F': ' '/model name/ { print $2; exit }' /proc/cpuinfo 2>/dev/null)
[ -n "$cpu" ] || cpu=$(sysctl -n machdep.cpu.brand_string 2>/dev/null || echo unknown)
cores=$(getconf _NPROCESSORS_ONLN)

{
echo "# pressline benchmark"
echo
echo "- Date: $(date -u '+%Y-%m-%d %H:%M UTC')"
echo "- Machine: $cpu, $cores online CPUs, $(uname -sm)"
echo "- Input: $SIZE MiB from bench/gen_input.c (deterministic), compressed ratio $ratio"
echo "- Chunk 64 KiB, window 2 x threads, median of $RUNS runs, outputs checked with cmp"
echo
echo "| Mode | Median time (s) | Throughput (MiB/s) | Speedup vs 1 thread | Peak memory (MiB) |"
echo "|---|---:|---:|---:|---:|"
} > "$RESULTS.tmp"

base=""
for mode in serial $THREADS; do
    : > "$DIR/pressline-bench.times"
    : > "$DIR/pressline-bench.mem"
    i=1
    while [ $i -le "$RUNS" ]; do
        if [ "$mode" = serial ]; then set -- -s; else set -- -t "$mode"; fi
        r=$(run "$@")
        echo "${r% *}" >> "$DIR/pressline-bench.times"
        echo "${r#* }" >> "$DIR/pressline-bench.mem"
        cmp -s "$REF" "$OUT" || { echo "FAIL: output of $mode differs from serial"; exit 1; }
        i=$((i + 1))
    done
    t=$(median < "$DIR/pressline-bench.times")
    m=$(sort -n "$DIR/pressline-bench.mem" | tail -1)
    [ "$mode" = 1 ] && base=$t
    if [ "$mode" = serial ]; then label="serial (-s, no threads)"; else label="$mode thread(s)"; fi
    if [ -n "$base" ]; then
        sp=$(awk -v b="$base" -v t="$t" 'BEGIN { printf "%.2fx", b / t }')
    else
        sp="-"
    fi
    mbs=$(awk -v s="$SIZE" -v t="$t" 'BEGIN { printf "%.0f", s / t }')
    printf '| %s | %.3f | %s | %s | %.1f |\n' "$label" "$t" "$mbs" "$sp" "$m" >> "$RESULTS.tmp"
    printf '  %-24s median %.3f s  (%s runs: %s)\n' "$label" "$t" "$RUNS" \
        "$(tr '\n' ' ' < "$DIR/pressline-bench.times")"
done

# Second table: how chunk size changes the cost of synchronisation. Each chunk
# costs a fixed number of semaphore/condition-variable hand-offs, so small
# chunks spend relatively more time in the kernel (futex) than in RLE.
SWEEP_T=${SWEEP_T:-4}
{
echo
echo "Chunk size vs time, $SWEEP_T threads (median of $RUNS runs; serial baseline at the same chunk size):"
echo
echo "| Chunk (KiB) | Chunks | Serial (s) | $SWEEP_T threads (s) | Speedup vs serial |"
echo "|---:|---:|---:|---:|---:|"
} >> "$RESULTS.tmp"
for c in ${CHUNKS:-16 64 256 1024}; do
    "$BIN" compress -s -c "$c" "$IN" "$REF" || exit 1
    for mode in serial threads; do
        : > "$DIR/pressline-bench.times"
        i=1
        while [ $i -le "$RUNS" ]; do
            if [ $mode = serial ]; then set -- -s -c "$c"; else set -- -t "$SWEEP_T" -c "$c"; fi
            r=$(run "$@")
            echo "${r% *}" >> "$DIR/pressline-bench.times"
            cmp -s "$REF" "$OUT" || { echo "FAIL: -c $c $mode output differs"; exit 1; }
            i=$((i + 1))
        done
        eval "t_$mode=\$(median < \"\$DIR/pressline-bench.times\")"
    done
    n=$(( (SIZE * 1024 + c - 1) / c ))
    sp=$(awk -v a="$t_serial" -v b="$t_threads" 'BEGIN { printf "%.2fx", a / b }')
    printf '| %s | %s | %.3f | %.3f | %s |\n' "$c" "$n" "$t_serial" "$t_threads" "$sp" >> "$RESULTS.tmp"
    printf '  chunk %-5s KiB          serial %.3f s, %s threads %.3f s\n' "$c" "$t_serial" "$SWEEP_T" "$t_threads"
done

# Third table: the sliding window bounds memory when the writer is slow.
# Output goes to a FIFO drained at about 50 MiB/s, so the producer and
# workers get ahead of the writer and only the window semaphore stops them.
# Needs GNU dd (iflag=fullblock); skipped elsewhere.
if dd if=/dev/zero of=/dev/null bs=1 count=1 iflag=fullblock 2>/dev/null; then
    FIFO=$DIR/pressline-bench.fifo
    {
    echo
    echo "Window size vs peak memory with a slow writer (output drained at ~50 MiB/s, $SWEEP_T threads, 1024 KiB chunks, one run each):"
    echo
    echo "| Window W | Peak memory (MiB) | Time (s) |"
    echo "|---:|---:|---:|"
    } >> "$RESULTS.tmp"
    for w in ${WINDOWS:-1 4 16 64 1024}; do
        rm -f "$FIFO"; mkfifo "$FIFO" || break
        ( while [ "$(dd bs=1048576 count=1 iflag=fullblock 2>/dev/null | wc -c)" -gt 0 ]; do
              sleep 0.02; done < "$FIFO" ) &
        "$BIN" compress -v -t "$SWEEP_T" -c 1024 -w "$w" "$IN" "$FIFO" 2> "$DIR/pressline-bench.log" ||
            { echo "pressline failed:"; cat "$DIR/pressline-bench.log"; exit 1; }
        wait
        r=$(awk '/elapsed/ { t = $3 } /peak memory/ { m = $4 } END { print t, m }' "$DIR/pressline-bench.log")
        printf '| %s | %.1f | %.3f |\n' "$w" "${r#* }" "${r% *}" >> "$RESULTS.tmp"
        printf '  window %-5s slow writer  peak %s MiB\n' "$w" "${r#* }"
    done
    rm -f "$FIFO"
fi

mv "$RESULTS.tmp" "$RESULTS"
echo
cat "$RESULTS"
rm -f "$OUT" "$REF" "$DIR/pressline-bench.log" "$DIR/pressline-bench.times" "$DIR/pressline-bench.mem"
