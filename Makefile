# pressline Makefile. Targets: all, test, tsan, stress, asan, valgrind, bench, clean.
CC      := gcc
CSTD    := -std=c11 -D_POSIX_C_SOURCE=200809L
WARN    := -Wall -Wextra -Werror -pedantic
CFLAGS  ?= -O2 -g
LDLIBS  := -pthread

BUILD   := build
SRC     := src/rle.c src/container.c src/log.c src/bounded_buffer.c src/pipeline.c
MAIN    := src/main.c
TESTS   := test_rle test_container test_bounded_buffer test_pipeline

OBJ      := $(SRC:src/%.c=$(BUILD)/%.o)
TSAN_OBJ := $(SRC:src/%.c=$(BUILD)/tsan/%.o)
TSAN_FL  := -fsanitize=thread -O1 -g

.PHONY: all test tsan stress asan valgrind bench clean
.SECONDARY:

all: pressline

pressline: $(OBJ) $(BUILD)/main.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

# Phase 6: benchmark table (bench/results.md). SIZE in MiB, RUNS per mode.
SIZE ?= 200
RUNS ?= 3
$(BUILD)/gen_input: bench/gen_input.c | $(BUILD)
	$(CC) $(CSTD) $(WARN) -O2 -o $@ $<

bench: pressline $(BUILD)/gen_input
	sh bench/bench.sh $(SIZE) $(RUNS)

$(BUILD)/%.o: src/%.c src/*.h | $(BUILD)
	$(CC) $(CSTD) $(WARN) $(CFLAGS) -pthread -c -o $@ $<

$(BUILD)/test_%: tests/test_%.c $(OBJ) | $(BUILD)
	$(CC) $(CSTD) $(WARN) $(CFLAGS) -pthread -Isrc -o $@ $^ $(LDLIBS)

test: pressline $(TESTS:%=$(BUILD)/%)
	@for t in $(TESTS); do echo "== $$t"; ./$(BUILD)/$$t || exit 1; done
	@echo "== integration"; sh tests/integration.sh ./pressline

# ThreadSanitizer build of every unit test (matters from Phase 2 on).
$(BUILD)/tsan/%.o: src/%.c src/*.h | $(BUILD)/tsan
	$(CC) $(CSTD) $(WARN) $(TSAN_FL) -pthread -c -o $@ $<

$(BUILD)/tsan/test_%: tests/test_%.c $(TSAN_OBJ) | $(BUILD)/tsan
	$(CC) $(CSTD) $(WARN) $(TSAN_FL) -pthread -Isrc -o $@ $^ $(LDLIBS)

tsan: $(TESTS:%=$(BUILD)/tsan/%)
	@for t in $(TESTS); do echo "== tsan $$t"; ./$(BUILD)/tsan/$$t || exit 1; done

# Phase 3 check: the pipeline test 50 times under tsan; a hang fails via timeout.
STRESS_RUNS ?= 50
stress: $(BUILD)/tsan/test_pipeline
	@i=1; while [ $$i -le $(STRESS_RUNS) ]; do \
	    timeout 120 ./$(BUILD)/tsan/test_pipeline > /dev/null || \
	        { echo "stress: run $$i FAILED or hung"; exit 1; }; \
	    i=$$((i+1)); done; echo "stress: $(STRESS_RUNS) tsan runs, no races, no hangs"

# Phase 4 check: end-to-end tests (incl. every truncation and byte flip of a
# .pcc) against an AddressSanitizer build, so any invalid read is a failure.
$(BUILD)/pressline_asan: $(SRC) $(MAIN) src/*.h | $(BUILD)
	$(CC) $(CSTD) $(WARN) -fsanitize=address,undefined -fno-sanitize-recover=all -O1 -g -pthread -o $@ $(SRC) $(MAIN) $(LDLIBS)

asan: $(BUILD)/pressline_asan
	@echo "== integration (ASan + UBSan)"; sh tests/integration.sh ./$(BUILD)/pressline_asan

# Phase 5 check: memcheck on every unit test and on one run of each CLI mode
# (threaded compress, serial compress, decompress, corrupt input, write error).
VG := valgrind -q --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=all --error-exitcode=99
VGTMP := $(BUILD)/vg
valgrind: pressline $(TESTS:%=$(BUILD)/%)
	@mkdir -p $(VGTMP)
	@head -c 3000000 /dev/zero > $(VGTMP)/in; head -c 1000000 /dev/urandom >> $(VGTMP)/in
	@set -e; for t in $(TESTS); do echo "== valgrind $$t"; $(VG) ./$(BUILD)/$$t > /dev/null; done
	@set -e; echo "== valgrind compress -t 4"; $(VG) ./pressline compress -t 4 -c 16 $(VGTMP)/in $(VGTMP)/a.pcc
	@set -e; echo "== valgrind compress -s"; $(VG) ./pressline compress -s -c 16 $(VGTMP)/in $(VGTMP)/b.pcc
	@cmp $(VGTMP)/a.pcc $(VGTMP)/b.pcc
	@set -e; echo "== valgrind decompress"; $(VG) ./pressline decompress $(VGTMP)/a.pcc $(VGTMP)/out
	@cmp $(VGTMP)/in $(VGTMP)/out
	@head -c 500000 $(VGTMP)/a.pcc > $(VGTMP)/cut.pcc
	@echo "== valgrind decompress (truncated, expect exit 3)"; \
	    $(VG) ./pressline decompress $(VGTMP)/cut.pcc $(VGTMP)/x 2>/dev/null; rc=$$?; \
	    [ $$rc -eq 3 ] || { echo "valgrind: exit $$rc, wanted 3"; exit 1; }
	@if [ -w /dev/full ]; then echo "== valgrind compress to /dev/full (expect exit 2)"; \
	    $(VG) ./pressline compress -t 4 $(VGTMP)/in /dev/full 2>/dev/null; rc=$$?; \
	    [ $$rc -eq 2 ] || { echo "valgrind: exit $$rc, wanted 2"; exit 1; }; fi
	@echo "valgrind: no errors, no leaks"

$(BUILD) $(BUILD)/tsan:
	mkdir -p $@

clean:
	rm -rf $(BUILD) pressline
