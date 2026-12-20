# pressline: Parallel Chunked Run-Length File Compressor

Architecture and phased build plan for the CSE323 Operating Systems project (Option 1).

Language: **C11 with POSIX threads and semaphores** (matches the pthreads examples in the course slides).
Build tooling: `make`, `gcc`, optional `valgrind` and ThreadSanitizer.

---

## 1. Goals and non-goals

**Goals**

- Compress and decompress a file using several worker threads.
- Use the OS concepts from the course explicitly: threads, a bounded buffer with semaphores, mutexes, condition variables, ordered output, and clean shutdown.
- Produce output that is byte-identical no matter how many threads are used.
- Provide measurable results (timing, speedup, chunks per worker) for the report's "Result" section.

**Non-goals**

- Beating real compressors (gzip, zstd). The codec is run-length encoding (RLE) on purpose, so the OS part stays the focus.
- Networking, GUI, or cross-platform support beyond Linux (POSIX).
- Parallel decompression in the first version (a stretch goal only).

---

## 2. OS concepts mapped to the code

| Course topic (chapter) | Where it appears in pressline |
|---|---|
| Threads (Ch4) | One producer thread, N worker threads, main thread acts as the ordered writer |
| Process synchronization (Ch6) | Bounded buffer with `empty`/`full` semaphores and a mutex |
| Critical section (Ch6) | `in`/`out` indices and the results table are only touched under a lock |
| Condition variables (Ch6, monitors) | Writer waits on `results_cv` until the next chunk is ready |
| Bounded-buffer / producer-consumer (Ch6) | Reader → buffer → workers pipeline |
| Starvation / shutdown (Ch6) | Poison-pill records stop workers; error path keeps the pipeline draining |
| File I/O (Ch10, Ch11) | Sequential `fread` of input, ordered `fwrite` of output |
| Memory management (Ch8, Ch9) | Bounded memory via a sliding window; chunk buffers allocated and freed per chunk |
| Scheduling (Ch5) | Work distribution across threads; per-worker statistics show load balance |

---

## 3. Architecture overview

### 3.1 Pipeline

```
                 +-----------------------+
 input file ---> |  Producer thread      |  reads fixed-size chunks (fread)
                 |  (window-limited)     |
                 +----------+------------+
                            |  bb_put(Chunk*)
                            v
                 +-----------------------+
                 |  Bounded buffer       |  N slots
                 |  empty / full / mutex |
                 +----+-------+-------+--+
                      |       |       |
                      v       v       v
                 +--------+ +--------+ +--------+
                 |Worker 0| |Worker 1| |Worker k|  RLE-encode each chunk
                 +----+---+ +----+---+ +----+---+  (raw fallback if not smaller)
                      |          |          |
                      +----------+----------+
                                 | store_result(id, payload)
                                 v
                 +-----------------------+
                 |  Results table        |  indexed by chunk id
                 |  results_mutex + cv   |
                 +----------+------------+
                            |  wait for result[next]
                            v
                 +-----------------------+
 output file <-- |  Ordered writer       |  main thread writes records in order
                 |  (main thread)        |  and releases window slots
                 +-----------------------+
```

### 3.2 Threads

| Thread | Count | Responsibility |
|---|---|---|
| main | 1 | Parse CLI, set up resources, run the ordered writer, join threads, report stats |
| producer | 1 | Read input in chunks, wrap each in a `Chunk`, put into the buffer, then add poison pills |
| worker | N (default = online CPUs) | Take a chunk, compress, publish result, repeat until poison pill |

### 3.3 Synchronization primitives

| Object | Type | Protects / signals |
|---|---|---|
| `bb.empty` | `sem_t`, initial = capacity | Producer waits for a free slot |
| `bb.full` | `sem_t`, initial = 0 | Workers wait for a filled slot |
| `bb.mutex` | `pthread_mutex_t` | `in`, `out`, and the slot array |
| `window` | `sem_t`, initial = W | Limits how far the producer may run ahead of the writer |
| `results_mutex` | `pthread_mutex_t` | The results table and the error flag |
| `results_cv` | `pthread_cond_t` | Writer waits until `results[next].ready` is set |
| `stats[i]` | plain `size_t` | Written only by worker i, read after join (no lock needed) |

### 3.4 Why the design is deadlock-free

1. **Producer → workers:** the buffer always has `N` slots. Workers keep consuming even after an error, so the producer never blocks forever.
2. **Workers → writer:** every chunk id gets exactly one result, even on failure (the result is marked `error`). The writer therefore never waits for a result that will not come.
3. **Writer → producer:** the window semaphore is released each time the writer finishes a chunk. The producer never runs more than `W` chunks ahead, so memory is bounded and the writer can always make progress.
4. **Shutdown:** the producer sends `N` poison pills (`id = -1`), one per worker. Each worker exits after receiving one.

---

## 4. Data structures

```c
/* bounded_buffer.h (Phase 2) */
typedef struct Chunk {
    long           id;     /* sequence number, -1 = poison pill */
    size_t         len;    /* valid bytes in data */
    unsigned char *data;   /* raw input bytes */
} Chunk;

typedef struct BoundedBuffer {
    Chunk **slots; size_t capacity, in, out;
    sem_t empty, full;
    pthread_mutex_t mutex;
} BoundedBuffer;

/* pipeline.h (Phase 3) */
typedef struct Result {
    int            ready;   /* 0/1, guarded by results_mutex */
    int            error;   /* 0 ok, nonzero = worker failed  */
    unsigned char  method;  /* 0 = RAW, 1 = RLE              */
    size_t         raw_len; /* original chunk length         */
    size_t         out_len; /* payload length                */
    unsigned char *payload; /* malloc'd, freed by writer     */
} Result;

typedef struct Pipeline {
    const char    *in_path;
    FILE          *out;
    size_t         chunk_size;
    size_t         total_chunks;    /* set by the producer at EOF */
    int            nworkers;
    BoundedBuffer  bb;
    sem_t          window;
    Result        *results;         /* ring of W slots, chunk id -> id % W */
    pthread_mutex_t results_mutex;
    pthread_cond_t  results_cv;
    size_t        *per_worker;      /* chunks handled per worker */
    int            error;           /* first error, guarded by results_mutex */
    int            eof;             /* producer done, total_chunks final */
} Pipeline;
```

Phase 3 change: `results` is a ring of `W` slots instead of one slot per chunk.
The window semaphore keeps at most `W` consecutive chunk ids in flight, so
`id % W` never collides, memory stays bounded for any file size, and the
file size does not have to be known up front (pipes work too). The producer
publishes `total_chunks` and `eof` under `results_mutex` when it stops, and
the writer finishes when `next == total_chunks`. The real definitions are in
`src/pipeline.h`.

---

## 5. Container file format (`.pcc`)

All integers are **little-endian, fixed width**.

```
File header
  magic        4 bytes   "PCC2"

Record (repeated once per chunk, in chunk order)
  method       1 byte    0 = RAW (payload is the original bytes)
                         1 = RLE (payload is (count, value) pairs)
  raw_len      4 bytes   uint32, original chunk length (1 .. chunk_size)
  payload_len  4 bytes   uint32, bytes that follow
  payload      payload_len bytes

End record (exactly once, last thing in the file)
  method       1 byte    0xFF = END
  chunk_count  4 bytes   uint32, number of chunk records before it
  payload_len  4 bytes   uint32, always 8
  total_bytes  8 bytes   uint64, sum of all raw_len (original file size)
```

Rules:

- The compressor writes RAW when RLE would not be smaller. Random data therefore grows by at most 9 bytes per chunk, plus 21 bytes per file (magic + end record).
- An empty input produces the magic followed by an end record with `chunk_count = 0`, `total_bytes = 0` (21 bytes).
- `chunk_size` is not stored, because each record carries its own `raw_len`. This lets the decompressor handle any chunk size.
- The decompressor rejects: a bad magic, an unknown method, `payload_len` past end of file, RLE with an odd payload length or a zero count, output longer than `raw_len`, a missing end record, an end record whose `chunk_count` or `total_bytes` does not match what was decoded, and any bytes after the end record.

Phase 4 change (format v2, magic `PCC1` -> `PCC2`): the end record was added because a file cut exactly between two records used to decompress "successfully" to a shorter output. Every truncation now exits with code 3.

### RLE codec (`rle.c`)

- Encode: runs of identical bytes become `(count, value)` with `count` in `1..255`. A run longer than 255 is split.
- Worst case output: `2 * n` bytes (the caller allocates that much).
- Decode: reads pairs, expands them, and checks the output length against `raw_len`.

---

## 6. Command-line interface

```
pressline compress   [-t THREADS] [-c CHUNK_KiB] [-w WINDOW] [-s] [-v] [--events] INPUT OUTPUT
pressline decompress [-v] INPUT OUTPUT
pressline --help | --version
```

| Option | Default | Range | Meaning |
|---|---|---|---|
| `-t` | number of online CPUs | 1–64 | Worker threads |
| `-c` | 64 KiB | 4–65536 KiB | Chunk size |
| `-w` | 2 × threads | 1–1024 | Window size (max chunks in flight) |
| `-s` | off | | Single-threaded baseline, no pipeline |
| `-v` | off | | Print per-worker counts, timings, and ratio to stderr |
| `--events` | off | | Report threaded pipeline progress events to stderr |

`--events` is available only for the threaded pipeline and cannot be combined
with `-s`.

Exit codes: `0` success, `1` usage error, `2` I/O error, `3` corrupt input (decompress), `4` internal error.

Verbose output example (what the report will quote):

```
pressline: 10485760 bytes -> 1331200 bytes (ratio 0.127), 160 chunks
pressline: threads=4 chunk=64KiB window=8
pressline: worker 0: 41 chunks   worker 1: 40 chunks   worker 2: 40 chunks   worker 3: 39 chunks
pressline: elapsed 0.214 s
```

---

## 7. Source layout

```
pressline/
├── CLAUDE.md                  # instructions for Claude Code (see §9)
├── README.md                  # build, usage, example output
├── Makefile                   # targets: all, test, tsan, clean
├── src/
│   ├── main.c                 # CLI parsing, dispatch to compress/decompress
│   ├── rle.c / rle.h          # RLE encode/decode (pure functions, no threads)
│   ├── bounded_buffer.c / .h  # semaphores + mutex producer-consumer buffer
│   ├── pipeline.c / .h        # producer, workers, ordered writer, shutdown
│   ├── container.c / .h       # file header, record read/write, validation
│   └── log.c / .h             # verbose logging to stderr
├── tests/
│   ├── test_rle.c             # round-trip and edge cases
│   ├── test_bounded_buffer.c  # FIFO order, capacity 1, multi-thread stress
│   ├── test_container.c       # bad magic, truncated records, corrupt RLE
│   └── integration.sh         # end-to-end round trips over many inputs
├── bench/
│   └── bench.sh               # timing table for 1, 2, 4, 8 threads
└── docs/
    ├── ARCHITECTURE.md        # this document
    └── technical-report.md    # STAR-format technical report
```

---

## 8. Phased build plan

Each phase ends with a **check** that must pass before the next phase starts. Commit after every phase.

### Phase 0: Setup (≈30 min)

- Create the repository and the layout in §7. Write `Makefile` with `all`, `test`, `tsan`, `clean`.
- Write `CLAUDE.md` (see §9).
- **Check:** `make` builds an empty `pressline` binary without warnings (`-Wall -Wextra -Werror`).

### Phase 1: Single-threaded baseline (≈2 h)

- `rle.c`: encode and decode.
- `container.c`: write header and records; read and validate them.
- `main.c`: `compress` and `decompress` with **one** thread (a plain loop, no threads yet).
- **Check:** `tests/test_rle.c` passes; a 1 MB text file round-trips with `cmp`. This phase is the correctness baseline that every later phase is compared against.

### Phase 2: Bounded buffer (≈1.5 h)

- `bounded_buffer.c`: `bb_init`, `bb_put`, `bb_get`, `bb_destroy` using `empty`, `full`, and `mutex`.
- `test_bounded_buffer.c`:
  - one producer, one consumer, 10 000 items arrive in FIFO order;
  - capacity 1 works;
  - several producers and consumers, every item is received exactly once.
- **Check:** all buffer tests pass under `make tsan` with no reported races.

### Phase 3: Threaded pipeline (≈3 h), the core of the project

- `pipeline.c`:
  - producer thread: reads chunks, respects `window`, sends poison pills at EOF;
  - worker threads: encode, store results (under `results_mutex`), signal `results_cv`;
  - main thread: ordered writer that waits on `results_cv` and writes records in order, then posts `window`.
- Error handling: a worker that fails marks its result `error` and keeps draining the buffer. The writer stops and reports the first error.
- **Check:** for threads = 1, 2, 4, 8, the output file is byte-identical to the Phase 1 output (`cmp`). Run 50 times with `tsan`: no races, no hangs.

### Phase 4: CLI, verbose stats, and error paths (≈1.5 h)

- Full option parsing (`-t`, `-c`, `-w`, `-v`, `--help`, `--version`).
- Per-worker counters and timing (`clock_gettime`), verbose output in the format of §6.
- Exit codes from §6. Clear messages for missing files, unwritable outputs, and corrupt input.
- **Check:** `pressline decompress` on a truncated or corrupted `.pcc` exits with code 3 and never crashes.

### Phase 5: Testing and hardening (≈2 h)

- `tests/integration.sh` round-trips these inputs at several thread counts:
  - empty file, 1 byte, chunk size −1, exactly chunk size, chunk size +1;
  - 10 MB of zeros, 10 MB of random bytes (`/dev/urandom`), a text file, a file of all 256 byte values;
  - runs of exactly 255 and 256 identical bytes.
- `tests/test_container.c`: bad magic, truncated record, `payload_len` too large, zero RLE count.
- Run `valgrind --leak-check=full` on one run of each mode. Fix all leaks and invalid reads.
- **Check:** `make test` is green; valgrind reports no errors.

### Phase 6: Benchmark and report (≈2 h)

- `bench/bench.sh`: run compress with 1, 2, 4, and 8 threads on a 200 MB file, three runs each, record the median.
- Put the results table and speedup into `docs/technical-report.md`. Be honest: on a 2-core machine the speedup will flatten, and that is a finding worth explaining (I/O bound, memory bandwidth, context switches).
- Write `docs/technical-report.md` in STAR format (see §10).
- **Check:** every number in the report can be reproduced by running `bench/bench.sh`.

### Phase 7: Demo and submission (user task, ≈2 h)

- README: build steps and the example output from §6.
- Push to GitHub under your account (I cannot create or push to your account).
- Record a 2–5 minute demo video: show the build, a compression with `-v` at 1 and 4 threads, a round trip with `cmp`, and the tsan run. Upload it and embed it in the submission page.
- **Check:** the GitHub link opens for someone who is not logged in, and the video plays in the submission page.

---

## 9. Working with Claude Code

Put this in `CLAUDE.md` at the repo root so every session starts with the same rules:

```
# pressline: project rules
- Language: C11, POSIX threads. Compile with -std=c11 -Wall -Wextra -Werror -pedantic.
- Do not add dependencies. Only libc and pthreads.
- Each phase in docs/ARCHITECTURE.md §8 must pass its check before the next phase starts.
- Never change the .pcc format in §5 without updating that section first.
- Every public function has a one-line comment stating its locking rules.
- Run `make test` and `make tsan` before saying a phase is done.
- Keep commits small: one per phase or sub-step, with the phase number in the message.
```

Suggested first prompt for Claude Code: *"Read docs/ARCHITECTURE.md. Do Phase 0 and Phase 1 only. Stop after Phase 1's check passes and show me the test output."*

Work one phase per session, and review the diff before starting the next one. The synchronization code (Phases 2 and 3) is the part to review most carefully, because that is where the course marks are.

---

## 10. Report plan (STAR format)

Each challenge in `docs/technical-report.md` follows Situation, Task, Action, Result. Plan these challenges in advance; you will hit them while building:

1. **Deadlock or hang at shutdown:** the producer blocked forever on a full buffer after a worker failed. *Action:* workers keep draining on error; poison pills. *Result:* no hangs in 50 runs under tsan.
2. **Out-of-order output:** threads finish chunks in any order. *Action:* results table indexed by chunk id plus an ordered writer. *Result:* output is byte-identical for every thread count.
3. **Unbounded memory:** a slow chunk makes the writer wait while the producer keeps reading. *Action:* sliding window semaphore. *Result:* peak memory stays at about W × chunk size (measure it with `/usr/bin/time -v`).
4. **Random data expands:** RLE doubles small non-repetitive input. *Action:* RAW fallback per chunk. *Result:* growth capped at 9 bytes per chunk.
5. **Speedup stops at core count:** measured results on the benchmark machine. *Action:* per-worker stats and explanation. *Result:* the numbers in your table.

Use your own bugs where they happen. Real debugging stories score better than generic ones.

---

## 11. Risks and mitigations

| Risk | Mitigation |
|---|---|
| Time: the deadline is Sun 20 Dec, 11:59 pm | Phases 0–2 on the first day; Phase 3 on the second; 5–6 on the third; 7 on the last day. Stop feature work at Phase 4 if you are behind. |
| Race conditions that appear once in a hundred runs | Run `make tsan` and a stress loop of 50 runs before calling Phase 3 done. |
| Claude Code writes code that compiles but breaks the protocol | Review the diff against §3.4; run the tests after every change. |
| Video takes longer than expected | Script the demo first. Keep it to 2–3 minutes; the requirement is 2–5. |
| The GitHub page is private | Check the link in a private browser window before submitting. |

---

## 12. Definition of done

- [ ] `make` and `make test` pass with no warnings.
- [ ] `make tsan` run 50 times: no races.
- [ ] Byte-identical output for 1, 2, 4, and 8 threads on every test input.
- [ ] Corrupt input exits with code 3 and does not crash (valgrind clean).
- [ ] `docs/technical-report.md` in STAR format, with a benchmark table reproducible by `bench/bench.sh`.
- [ ] README with build steps and example output.
- [ ] GitHub repository linked from the report; video demo 2–5 minutes, embedded in the submission.
