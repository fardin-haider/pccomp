# pccomp Makefile. Targets: all, test, tsan, stress, clean.
CC      := gcc
CSTD    := -std=c11 -D_POSIX_C_SOURCE=200809L
WARN    := -Wall -Wextra -Werror -pedantic
CFLAGS  ?= -O2 -g
LDLIBS  := -pthread

BUILD   := build
SRC     := src/rle.c src/container.c src/log.c src/bounded_buffer.c src/pipeline.c
MAIN    := src/main.c
TESTS   := test_rle test_bounded_buffer test_pipeline

OBJ      := $(SRC:src/%.c=$(BUILD)/%.o)
TSAN_OBJ := $(SRC:src/%.c=$(BUILD)/tsan/%.o)
TSAN_FL  := -fsanitize=thread -O1 -g

.PHONY: all test tsan stress clean
.SECONDARY:

all: pccomp

pccomp: $(OBJ) $(BUILD)/main.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD)/%.o: src/%.c src/*.h | $(BUILD)
	$(CC) $(CSTD) $(WARN) $(CFLAGS) -pthread -c -o $@ $<

$(BUILD)/test_%: tests/test_%.c $(OBJ) | $(BUILD)
	$(CC) $(CSTD) $(WARN) $(CFLAGS) -pthread -Isrc -o $@ $^ $(LDLIBS)

test: pccomp $(TESTS:%=$(BUILD)/%)
	@for t in $(TESTS); do echo "== $$t"; ./$(BUILD)/$$t || exit 1; done
	@echo "== integration"; sh tests/integration.sh ./pccomp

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

$(BUILD) $(BUILD)/tsan:
	mkdir -p $@

clean:
	rm -rf $(BUILD) pccomp
