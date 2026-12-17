# pccomp: a parallel chunked run-length file compressor

CSE323 Operating Systems, Option 1. Technical report.

> **Before you submit:** the numbers in §5 were measured on the development
> container (4 vCPUs, Intel Xeon @ 2.10 GHz, Linux). Re-run `make bench` on the
> machine you demo on (Linux or WSL), then replace §5 with the new
> `bench/results.md` and update the numbers quoted in §4. Fill in the
> placeholders in §8.

## 1. Overview

`pccomp` compresses a file by splitting it into fixed-size chunks and
run-length encoding (RLE) the chunks on several threads at once. Decompression
restores the exact original bytes. The compressor's output is byte-identical
whatever the thread count, so a file compressed with 8 threads equals one
compressed with 1 thread.

The codec is deliberately simple. The point of the project is the operating
system side: threads, a bounded buffer protected by semaphores and a mutex, a
condition variable for ordered output, bounded memory, and clean shutdown when
something fails.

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

```
input --> producer --(bounded buffer, N slots)--> N workers --(results ring, W slots)--> writer --> output
             ^                                                                              |
             +----------------------------- window semaphore (W) ---------------------------+
```

1. The **producer** waits on the `window` semaphore, reads one chunk, and puts
   it into the bounded buffer (`bb_put`: wait `empty`, lock, insert, unlock,
   post `full`).
2. Each **worker** takes a chunk (`bb_get`), RLE-encodes it, or stores it RAW
   if RLE would not be smaller, then stores the result in slot `id % W` of the
   results ring under `results_mutex` and signals `results_cv`.
3. The **writer** (main thread) waits on `results_cv` until the result for
   chunk `next` is ready, writes it, frees it, and posts `window` so the
   producer can read one more chunk.
4. At end of file the producer publishes the chunk count and sends one
   **poison pill** per worker. Each worker exits on its pill.

The file format (§5 of `docs/ARCHITECTURE.md`) is a 4-byte magic `PCC2`, one
record per chunk (method, raw length, payload length, payload), and an end
record holding the chunk count and total size.

## 3. Testing

| Command | What it checks |
|---|---|
| `make test` | Unit tests (RLE, container parsing, bounded buffer, pipeline) and end-to-end round trips of 12 inputs at 1, 2, 4 and 8 threads |
| `make tsan` | All unit tests under ThreadSanitizer |
| `make stress` | The pipeline test 50 times under ThreadSanitizer, with a timeout to catch hangs |
| `make asan` | End-to-end tests under AddressSanitizer and UBSan, including every truncation and 1,260 single-byte corruptions of a `.pcc` file |
| `make valgrind` | Memcheck with full leak checking on every unit test and each CLI mode |
| `make bench` | The benchmark in §5 |

All of these pass. ThreadSanitizer reports no data races in 50 stress runs,
and valgrind reports no errors and no leaks.

## 4. Challenges (STAR)

### 4.1 Keeping shutdown from hanging when something fails

**Situation.** Three kinds of thread wait on each other. The producer blocks
when the buffer is full, workers block when it is empty, and the writer blocks
until the next chunk's result arrives. If a worker simply stopped on an error,
the producer could block forever on a full buffer and the writer forever on a
result that never comes.

**Task.** Every failure (out of memory in a worker, a read error, a full disk)
must end the program with an error code, never a hang, and with no leaked
memory.

**Action.**
- A failing worker still publishes a result for its chunk, marked as an error,
  and keeps taking chunks until it gets a poison pill.
- The writer records the first error and from then on frees results instead of
  writing them, but keeps posting the window.
- The producer checks the error flag before each read and stops early, then
  publishes the final chunk count and sends the pills as usual.
- A test hook (`fail_chunk`) makes a chosen chunk fail. The tests fail the
  first chunk, a middle chunk, the last chunk, and a middle chunk with window 1.
  They also cover a full disk (`/dev/full`) and a read error.

**Result.** All failure tests return the right error code. `make stress` ran
50 times under ThreadSanitizer with no races and no hangs, and valgrind shows
no leaks on the error paths.

### 4.2 Writing chunks in order when threads finish in any order

**Situation.** Workers finish chunks in an unpredictable order, but the file
format needs the records in chunk order.

**Task.** Produce output that is byte-identical to the single-threaded
version for every thread count.

**Action.** Results go into a table indexed by chunk id. The writer waits on a
condition variable (in a `while` loop, to handle spurious wakeups) until the
result for `next` is ready. I kept the Phase 1 loop as `pccomp compress -s` so
the threaded output can always be compared with `cmp`.

**Result.** The tests compare the threaded output with the serial output for
1, 2, 4 and 8 threads, with windows of 1, 2, 2 × threads and 1024. Every
comparison is byte-identical, and every benchmark run is checked with `cmp`
too.

### 4.3 Bounding memory when the writer is slow

**Situation.** If the output device is slow, the producer and workers can run
far ahead of the writer. Every chunk read but not yet written stays in memory.

**Task.** Keep memory bounded no matter how fast the reader and writer are.

**Action.** A counting semaphore `window`, initialised to W, is taken by the
producer for each chunk and given back by the writer after each write. At
most W chunks are ever in flight. Because those W chunk ids are consecutive,
the results table only needs W slots (`id % W`) instead of one per chunk. That
removed the need to know the file size in advance.

**Result.** With output going to a pipe drained at about 50 MiB/s, peak memory
grows with W and stays bounded: 3.8 MiB at W = 1, 8.6 MiB at W = 4,
13.0 MiB at W = 16 and 24.7 MiB at W = 64. With W = 1024, which is effectively
no window for this 200-chunk file, it reaches 49.1 MiB: the whole compressed
file sits in memory. Run time barely changes from W = 4 upward (1.08 s vs
1.06 s), so a small window costs almost nothing.

### 4.4 Random data getting bigger

**Situation.** RLE stores every byte of non-repetitive data as a (count,
value) pair, so random data would double in size.

**Task.** Cap the growth on data that does not compress.

**Action.** Each chunk is stored RAW when RLE would not be smaller. Each
record's method byte says which form it uses.

**Result.** 10 MiB of random bytes compresses to 10,487,221 bytes, which is
exactly 160 chunks × 9 bytes of record header plus 21 bytes of file header and
end record.

### 4.5 A truncated file that decompressed "successfully"

**Situation.** While writing the Phase 4 corruption tests, I cut a `.pcc`
file exactly between two records. Decompression exited 0 and silently produced
a shorter file, because the original format had no way to know more records
were expected.

**Task.** Every truncated file must be rejected with exit code 3.

**Action.** I changed the format first in the design document (§5), then in
the code. The format now ends with an end record holding the chunk count and
the total original size, and the magic went from `PCC1` to `PCC2`. The
decompressor rejects a missing end record, an end record that does not match
the data, and any bytes after it. Error messages now name the record number
and byte offset.

**Result.** The test suite cuts a 3-record file at every one of its 630
possible lengths and gets exit code 3 every time. It also sets each byte to
two different values (1,260 corruptions): every run exits with 0 or 3, and
none crash under AddressSanitizer.

### 4.6 Speedup stopping at about 1.6×

**Situation.** On the 4-vCPU development machine, compression got faster from
1 to 2 threads, then stopped improving. One thread was also slightly slower
than the plain serial loop.

**Task.** Measure where the time goes and explain the limit.

**Action.** I measured with `make bench` (200 MiB input, median of 3 runs),
counted system calls with `strace -f -c`, and compared voluntary context
switches with `getrusage`. I then added a chunk-size sweep to the benchmark.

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

A codec that costs more CPU per byte (for example LZ77 or Huffman coding)
would scale better, because the per-chunk synchronisation cost would be small
next to the compression work.

## 5. Benchmark results

Reproduce with `make bench` (or `make bench SIZE=200 RUNS=3`). The script
generates a deterministic 200 MiB input (`bench/gen_input.c`), checks every
output with `cmp`, and writes `bench/results.md`.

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

The context-switch figures in §4.6 come from a separate measurement on a
50 MiB input:
`strace -f -c ./pccomp compress -t 1 IN OUT` for the `futex` count, and the
voluntary context switches (`ru_nvcsw`) of `pccomp compress -s` vs `-t 1`.

## 6. Limitations and future work

- Decompression is single-threaded. The same pipeline could run in reverse,
  since each record carries its own lengths.
- Each chunk allocates and frees its buffers. A per-worker buffer pool would
  remove that cost.
- The program needs POSIX unnamed semaphores (`sem_init`), so it runs on Linux
  and WSL but not on macOS.

## 7. How to build and run

```
make                  # build ./pccomp
make test             # all tests
pccomp compress -v -t 4 INPUT OUTPUT.pcc
pccomp decompress OUTPUT.pcc RESTORED
cmp INPUT RESTORED
```

## 8. Links

- Source code: `<GitHub repository URL>`
- Demo video: `<video URL>`
