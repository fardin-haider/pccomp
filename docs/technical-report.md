# Technical Report: pressline, a parallel chunked run-length file compressor

I built this project for CSE323 Operating Systems, Option 1.

## 1. Overview

I built `pressline` to compress files by splitting them into fixed-size chunks
and run-length encoding (RLE) those chunks on several threads at once.
Decompression restores the exact original bytes. I made the compressor's
output byte-identical at every thread count, so output from 8 threads matches
output from 1 thread.

My goal was a correct, bounded, deadlock-free parallel pipeline: ordered
output, bounded memory, and clean failure handling. I chose run-length
encoding because it is a simple workload, keeping the focus on the operating
system side: threads, a bounded buffer protected by semaphores and a mutex,
and a condition variable for ordered output. In the project phases, Phase 1
establishes the single-threaded correctness baseline, and Phase 4 adds the
command-line interface, verbose statistics, and error handling.

| Course topic | Where it is in the code |
|---|---|
| Threads (Ch. 4) | One producer thread, N worker threads, the main thread as the ordered writer (`src/pipeline.c`) |
| Producer-consumer, semaphores, mutex (Ch. 6) | `src/bounded_buffer.c`: `empty`/`full` semaphores and a mutex around `in`/`out` |
| Condition variables (Ch. 6) | Writer waits on `results_cv` until the next chunk in order is ready |
| Critical sections (Ch. 6) | Results table, error flag and end-of-file flag are only touched under `results_mutex` |
| Deadlock avoidance (Ch. 7) | Poison pills, drain-on-error, and a window that always lets the writer make progress |
| Memory management (Ch. 9) | Sliding-window semaphore bounds how many chunks are in memory |
| File systems and I/O (Ch. 11-12) | Sequential `fread`/`fwrite`, `stat` checks, errno reporting |

## 2. Design

I organized compression as this producer-worker-writer pipeline:

```
input --> producer --(bounded buffer, N slots)--> N workers --(results ring, W slots)--> writer --> output
             ^                                                                              |
             +----------------------------- window semaphore (W) ---------------------------+
```

1. I made the **producer** wait on the `window` semaphore, read one chunk, and put
   it into the bounded buffer (`bb_put`: wait `empty`, lock, insert, unlock,
   post `full`).
2. I made each **worker** take a chunk (`bb_get`), RLE-encode it, or store it RAW
   if RLE would not be smaller, then store the result in slot `id % W` of the
   results ring under `results_mutex` and signals `results_cv`.
3. I made the **writer** (main thread) wait on `results_cv` until the result for
   chunk `next` is ready, then write it, free it, and post `window` so the
   producer can read one more chunk.
4. At end of file, I have the producer publish the chunk count and send one
   **poison pill** per worker. Each worker exits on its pill.

The file format (§5 of `docs/ARCHITECTURE.md`) is a 4-byte magic `PCC2`, one
record per chunk (method, raw length, payload length, payload), and an end
record holding the chunk count and total size.

## 3. Testing

I used these checks to validate the pipeline and file handling:

| Command | What it checks |
|---|---|
| `make test` | Unit tests (RLE, container parsing, bounded buffer, pipeline) and end-to-end round trips of 12 inputs at 1, 2, 4 and 8 threads |
| `make tsan` | All unit tests under ThreadSanitizer |
| `make stress` | The pipeline test 50 times under ThreadSanitizer, with a timeout to catch hangs |
| `make asan` | End-to-end tests under AddressSanitizer and UBSan, including every truncation and 1,260 single-byte corruptions of a `.pcc` file |
| `make valgrind` | Memcheck with full leak checking on every unit test and each CLI mode |
| `make bench` | The benchmark in §6 |

I ran all of these successfully. ThreadSanitizer reported no data races in 50
stress runs, and valgrind reported no errors or leaks.

## 4. Challenges (STAR)

### 4.1 Keeping shutdown from hanging when something fails

**Situation.** I found that three kinds of thread wait on each other. The
producer blocks when the buffer is full, workers block when it is empty, and
the writer blocks until the next chunk's result arrives. If a worker stopped on an error,
the producer could block forever on a full buffer and the writer forever on a
result that never comes.

**Task.** I needed every failure (out of memory in a worker, a read error, a
full disk) to end with an error code, never a hang, and no leaked memory.

**Action.**
- I made a failing worker publish a result for its chunk marked as an error,
  then keep taking chunks until it gets a poison pill.
- I made the writer record the first error, free results instead of writing
  them, and keep posting the window.
- I made the producer check the error flag before each read, stop early, then
  publish the final chunk count and send the pills as usual.
- I added a test hook (`fail_chunk`) to make a chosen chunk fail. The tests fail the
  first chunk, a middle chunk, the last chunk, and a middle chunk with window 1.
  They also cover a full disk (`/dev/full`) and a read error.

**Result.** I verified that all failure tests return the right error code.
`make stress` ran 50 times under ThreadSanitizer with no races or hangs, and
valgrind showed no leaks on the error paths.

### 4.2 Writing chunks in order when threads finish in any order

**Situation.** I needed to handle workers finishing chunks in an unpredictable
order while keeping records in chunk order.

**Task.** I needed output to be byte-identical to the single-threaded version
for every thread count.

**Action.** I put results into a table indexed by chunk id. The writer waits
on a condition variable (in a `while` loop, to handle spurious wakeups) until
the result for `next` is ready. I kept the Phase 1 single-threaded baseline as
`pressline compress -s` so I can compare threaded output with `cmp`.

**Result.** I compared threaded output with serial output for
1, 2, 4 and 8 threads, with windows of 1, 2, 2 × threads and 1024. Every
comparison is byte-identical, and every benchmark run is checked with `cmp`
too.

### 4.3 Bounding memory when the writer is slow

**Situation.** I found that if the output device is slow, the producer and
workers can run far ahead of the writer. Every chunk read but not yet written
stays in memory.

**Task.** I needed to keep memory bounded no matter how fast the reader and
writer are.

**Action.** I used a counting semaphore `window`, initialised to W, taken by the
producer for each chunk and given back by the writer after each write. At
most W chunks are ever in flight. Because those W chunk ids are consecutive,
the results table only needs W slots (`id % W`) instead of one per chunk. That
removed the need to know the file size in advance.

**Result.** I measured peak memory with output going to a pipe drained at
about 50 MiB/s. It grew with W and stayed bounded: 3.8 MiB at W = 1, 8.6 MiB at W = 4,
13.0 MiB at W = 16 and 24.7 MiB at W = 64. With W = 1024, which is effectively
no window for this 200-chunk file, it reaches 49.1 MiB: the whole compressed
file sits in memory. Run time barely changes from W = 4 upward (1.08 s vs
1.06 s), so a small window costs almost nothing.

### 4.4 Random data getting bigger

**Situation.** I found that RLE stores every byte of non-repetitive data as a
(count, value) pair, so random data would double in size.

**Task.** I needed to cap the growth on data that does not compress.

**Action.** I made each chunk store RAW when RLE would not be smaller. Each
record's method byte says which form it uses.

**Result.** I measured 10 MiB of random bytes compressing to 10,487,221 bytes,
exactly 160 chunks × 9 bytes of record header plus 21 bytes of file header
and end record.

### 4.5 A truncated file that decompressed "successfully"

**Situation.** While writing the Phase 4 command-line and error-path tests, I
cut a `.pcc` file exactly between two records. Decompression exited 0 and
silently produced a shorter file, because the original format had no way to
know more records were expected.

**Task.** I needed every truncated file to be rejected with exit code 3.

**Action.** I changed the format first in the design document (§5), then in
the code. The format now ends with an end record holding the chunk count and
the total original size, and the magic went from `PCC1` to `PCC2`. The
decompressor rejects a missing end record, an end record that does not match
the data, and any bytes after it. Error messages now name the record number
and byte offset.

**Result.** I tested all 630 truncation lengths of a 3-record file and got
exit code 3 every time. I also set each byte to
two different values (1,260 corruptions): every run exits with 0 or 3, and
none crash under AddressSanitizer.

### 4.6 Speedup stopping at about 1.6×

**Situation.** I measured compression on the 4-vCPU development machine: it
got faster from 1 to 2 threads, then stopped improving. One thread was also
slightly slower than the plain serial loop.

**Task.** I needed to measure where the time goes and explain the limit.

**Action.** I added a chunk-size sweep to the benchmark to show its trade-off
alongside the thread-count results, and kept the documented default at 64 KiB.
I also measured with `make bench` (200 MiB input, median of 3 runs), counted
system calls with `strace -f -c`, and compared voluntary context switches
with `getrusage`.

**Result.**
- The serial loop already runs at about 900 MiB/s. RLE costs about one
  comparison per byte, so this is close to memory speed, and extra threads
  mostly compete for the same memory bandwidth.
- Every chunk costs several semaphore and condition-variable hand-offs. On a
  50 MiB input with 1 worker, `strace` counted 3,565 `futex` calls, and the
  process made 1,629 voluntary context switches, against 3 for the serial
  loop. That overhead explains why 1 thread (0.234 s) is slower than serial
  (0.219 s).
- Bigger chunks mean fewer hand-offs. With 4 threads, the speedup over serial
  rises from 0.97× at 16 KiB chunks to 1.55× at 64 KiB and 1.90× at 256 KiB.
- The single writer thread, and only 4 vCPUs shared with the producer and the
  writer, set the ceiling: 2, 4 and 8 workers all land at 0.145 to 0.155 s.

I expect a codec that costs more CPU per byte (for example LZ77 or Huffman
coding) to scale better, because the per-chunk synchronisation cost would be
small next to the compression work.

### 4.7 Making pipeline replay controls work

**Situation.** I found while testing the UI that events were discarded after
display, the Play/Pause buttons showed no active state, and the speed slider
had no effect on small files because of a 30 ms minimum delay.

**Task.** I needed replay, step back, and speed controls to work as expected.

**Action.** I changed the UI to store events and scale both the delay and
animation by the selected speed.

**Result.** I verified that replay, step back, and speed all work.

## 5. Web UI and live pipeline view

I built a local Flask web UI to run `pressline` and show its pipeline.
It supports both compression and decompression.
The benchmark chart compares serial compression with threaded runs.
For compression, an animated pipeline view shows chunks moving through the
producer, workers, and ordered writer.
Replay controls let me play, pause, replay, step back, and change speed.
The UI starts the C program with `--events` to receive pipeline progress.
With that flag, `pressline` reports progress events to stderr.
The events stream does not replace the compressed output.

The File Inspector parses the PCC2 header, chunk records, and end record in Python.
It reports the original and stored sizes and the storage method of each chunk.
A method-coloured chunk map and a scrollable table make record details easy to review.
The corruption lab submits temporary damaged copies to the existing decompressor.
The browser limits the displayed chunk details to the first 500 records.

## 6. Benchmark results

I reproduce the benchmark with `make bench` (or `make bench SIZE=200 RUNS=3`).
The script generates a deterministic 200 MiB input (`bench/gen_input.c`),
checks every output with `cmp`, and writes `bench/results.md`.

- Machine: Intel(R) Xeon(R) Processor @ 2.10GHz, 4 online CPUs, Linux x86_64
- Input: 200 MiB from bench/gen_input.c (deterministic), compressed ratio 0.198
- Chunk 64 KiB, window 2 × threads, median of 3 runs

| Mode | Median time (s) | Throughput (MiB/s) | Speedup vs 1 thread | Peak memory (MiB) |
|---|---:|---:|---:|---:|
| serial (-s, no threads) | 0.219 | 913 | - | 1.8 |
| 1 thread | 0.234 | 855 | 1.00× | 1.9 |
| 2 threads | 0.145 | 1379 | 1.61× | 2.5 |
| 4 threads | 0.151 | 1325 | 1.55× | 2.7 |
| 8 threads | 0.155 | 1290 | 1.51× | 3.1 |

Chunk size vs time, 4 threads:

I ran this sweep separately from the thread-count table, so its 64 KiB result
is a separate measurement from the 4-thread result above.

| Chunk (KiB) | Chunks | Serial (s) | 4 threads (s) | Speedup vs serial |
|---:|---:|---:|---:|---:|
| 16 | 12800 | 0.244 | 0.252 | 0.97× |
| 64 | 3200 | 0.248 | 0.160 | 1.55× |
| 256 | 800 | 0.220 | 0.116 | 1.90× |
| 1024 | 200 | 0.222 | 0.118 | 1.88× |

Window size vs peak memory with a slow writer (output drained at about
50 MiB/s, 4 threads, 1024 KiB chunks):

| Window W | Peak memory (MiB) | Time (s) |
|---:|---:|---:|
| 1 | 3.8 | 1.326 |
| 4 | 8.6 | 1.082 |
| 16 | 13.0 | 1.076 |
| 64 | 24.7 | 1.074 |
| 1024 | 49.1 | 1.062 |

The context-switch figures in §4.6 come from my separate measurement on a
50 MiB input:
`strace -f -c ./pressline compress -t 1 IN OUT` for the `futex` count, and the
voluntary context switches (`ru_nvcsw`) of `pressline compress -s` vs `-t 1`.

## 7. Limitations and future work

I chose RLE as a deliberately simple codec, not as a general replacement for
modern compressors. It only helps data with long runs of identical bytes and
barely shrinks already-compressed formats such as PDF, JPG, PNG, video, and
ZIP. Because I do not use entropy coding, compression ratios are far below
gzip or WinRAR.

- I keep decompression single-threaded; per-chunk LZ77 or Huffman coding and
  parallel decompression are possible future work.
- I allocate and free buffers for each chunk; a per-worker buffer pool could
  remove that cost.
- I require POSIX unnamed semaphores (`sem_init`), so I support Linux and WSL,
  but not macOS.

## 8. How to build and run

I build, test, and check a round trip with:

```
make                  # build ./pressline
make test             # all tests
pressline compress -v -t 4 INPUT OUTPUT.pcc
pressline decompress OUTPUT.pcc RESTORED
cmp INPUT RESTORED
```

## 9. Links

- Source code: https://github.com/fardin-haider/pressline
- Demo video: VIDEO_URL_HERE
