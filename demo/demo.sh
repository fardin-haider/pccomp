#!/bin/sh
# Guided demo of pressline (about 2-3 minutes). Run from the repo root:
#     sh demo/demo.sh            # pauses before each step (press Enter)
#     sh demo/demo.sh --no-pause # runs straight through
# Every command is printed before it runs, so the screen recording shows it.
# Files go to $DEMO_DIR (default /tmp/pressline-demo); nothing in the repo changes
# except the build/ folder and ./pressline.
set -u
PAUSE=1
[ "${1:-}" = "--no-pause" ] && PAUSE=0
D=${DEMO_DIR:-/tmp/pressline-demo}
SIZE=100                                    # MiB of demo input

step() { # title
    printf '\n\033[1m=== %s ===\033[0m\n' "$1"
    if [ $PAUSE -eq 1 ]; then printf '(press Enter)'; read -r _; fi
}
run() { # command... : print it, then run it
    printf '\033[36m$ %s\033[0m\n' "$*"
    "$@"
}
die() { echo "demo: $*"; exit 1; }

[ -f src/pipeline.c ] || die "run this from the pressline folder (where the Makefile is)"
mkdir -p "$D" || die "cannot create $D"

step "1. Build (warnings are errors: -Wall -Wextra -Werror -pedantic)"
run make || die "build failed"
run make build/gen_input >/dev/null || die "build of the input generator failed"
run ./pressline --version

step "2. Make a ${SIZE} MiB test file (runs + noise, same bytes on every machine)"
printf '\033[36m$ ./build/gen_input %s | head -c %s > %s\033[0m\n' $SIZE $((SIZE * 1024 * 1024)) "$D/input.bin"
./build/gen_input $SIZE | head -c $((SIZE * 1024 * 1024)) > "$D/input.bin"
run ls -lh "$D/input.bin"

step "3. Compress with 1 worker thread (-v prints the stats)"
run ./pressline compress -v -t 1 "$D/input.bin" "$D/t1.pcc" || die "compress failed"

step "4. Compress with 4 worker threads: work spreads over the workers"
run ./pressline compress -v -t 4 "$D/input.bin" "$D/t4.pcc" || die "compress failed"

step "5. Same output whatever the thread count (ordered writer)"
run cmp "$D/t1.pcc" "$D/t4.pcc" && echo "identical: 1 thread and 4 threads give the same bytes"

step "6. Round trip: decompress and compare with the original"
run ./pressline decompress -v "$D/t4.pcc" "$D/restored.bin" || die "decompress failed"
run cmp "$D/input.bin" "$D/restored.bin" && echo "round trip OK: restored file is byte-identical"
run ls -lh "$D/input.bin" "$D/t4.pcc"

step "7. Corrupt input is rejected with exit code 3, never a crash"
head -c 1000000 "$D/t4.pcc" > "$D/truncated.pcc"
run ./pressline decompress "$D/truncated.pcc" "$D/x.bin"
echo "exit code: $?"

step "8. Thread safety: the pipeline tests under ThreadSanitizer"
run make -s build/tsan/test_pipeline || die "tsan build failed"
run ./build/tsan/test_pipeline || die "tsan run failed (see README, Troubleshooting)"
echo "No ThreadSanitizer warnings above means no data races were found."
echo "(make tsan runs every unit test this way; make stress repeats this one 50 times.)"

step "Done"
echo "Demo files are in $D. Remove them with: rm -r $D"
