# pressline benchmark

- Date: 2026-12-17 11:07 UTC
- Machine: 11th Gen Intel(R) Core(TM) i5-1135G7 @ 2.40GHz, 8 online CPUs, Linux x86_64
- Input: 200 MiB from bench/gen_input.c (deterministic), compressed ratio 0.198
- Chunk 64 KiB, window 2 x threads, median of 3 runs, outputs checked with cmp

| Mode | Median time (s) | Throughput (MiB/s) | Speedup vs 1 thread | Peak memory (MiB) |
|---|---:|---:|---:|---:|
| serial (-s, no threads) | 0.777 | 257 | - | 2.0 |
| 1 thread(s) | 1.097 | 182 | 1.00x | 2.0 |
| 2 thread(s) | 0.546 | 366 | 2.01x | 2.4 |
| 4 thread(s) | 0.426 | 469 | 2.58x | 3.0 |
| 8 thread(s) | 0.434 | 461 | 2.53x | 3.5 |

Chunk size vs time, 4 threads (median of 3 runs; serial baseline at the same chunk size):

| Chunk (KiB) | Chunks | Serial (s) | 4 threads (s) | Speedup vs serial |
|---:|---:|---:|---:|---:|
| 16 | 12800 | 0.585 | 1.542 | 0.38x |
| 64 | 3200 | 0.531 | 0.429 | 1.24x |
| 256 | 800 | 0.562 | 0.212 | 2.65x |
| 1024 | 200 | 0.517 | 0.205 | 2.52x |

Window size vs peak memory with a slow writer (output drained at ~50 MiB/s, 4 threads, 1024 KiB chunks, one run each):

| Window W | Peak memory (MiB) | Time (s) |
|---:|---:|---:|
| 1 | 3.9 | 2.448 |
| 4 | 8.5 | 1.941 |
| 16 | 13.7 | 1.907 |
| 64 | 24.5 | 1.879 |
| 1024 | 47.7 | 1.824 |
