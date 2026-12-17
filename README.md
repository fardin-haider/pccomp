# pccomp

A parallel file compressor in C with POSIX threads, built for CSE323
(Operating Systems), Option 1.

`pccomp` splits a file into chunks and compresses them on several threads at
once with run-length encoding (RLE). The output is byte-identical no matter how
many threads you use, and decompression restores the exact original file.
The compression itself is deliberately simple. The project is about the OS
concepts: threads, a bounded buffer guarded by semaphores and a mutex, a
condition variable for ordered output, a sliding window that bounds memory,
and clean shutdown with poison pills.

- How it works, in depth: [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)
- Technical report (STAR format, benchmark results): [docs/report.md](docs/report.md)
- Demo video script: [docs/DEMO.md](docs/DEMO.md)

## How it works (short version)

```
input --> producer --(bounded buffer)--> N workers --(results table)--> writer --> output
             ^                                                            |
             +------------------- window semaphore (W) -------------------+
```

1. The **producer thread** reads the input in 64 KiB chunks and puts each one
   into a **bounded buffer** (semaphores `empty` and `full`, plus a mutex).
2. **Worker threads** take chunks out, compress them, and store each result in
   a table under a mutex, then signal a **condition variable**.
3. The **main thread** waits on that condition variable for the *next* chunk in
   order and writes it, so the output order never depends on which thread
   finished first.
4. A **window semaphore** stops the producer from reading more than W chunks
   ahead of the writer, which keeps memory bounded.
5. At the end of the file the producer sends one **poison pill** per worker,
   and each worker exits when it gets one. If anything fails, the threads keep
   draining instead of blocking, so the program never hangs.

| File | What it does |
|---|---|
| `src/main.c` | Command-line options, error messages, verbose stats |
| `src/pipeline.c` | Producer, workers, ordered writer, shutdown |
| `src/bounded_buffer.c` | The semaphore + mutex producer-consumer buffer |
| `src/container.c` | The `.pcc` file format: header, records, end record, validation |
| `src/rle.c` | Run-length encode and decode |
| `src/log.c` | Messages to stderr |
| `tests/` | Unit tests and end-to-end tests (`integration.sh`) |
| `bench/` | Benchmark script, input generator, latest results |
| `demo/demo.sh` | Guided demo for the video |
| `ui/` | Optional local Flask web interface |

## Setup on Windows (WSL)

`pccomp` needs Linux (POSIX threads and unnamed semaphores). On Windows, use
WSL. It does not run natively on Windows or on macOS.

1. **Install WSL with Ubuntu** (once). Open PowerShell as Administrator and run:

       wsl --install -d Ubuntu

   Restart if asked, then open **Ubuntu** from the Start menu and create a
   user name and password.

2. **Install the build tools and Python virtual-environment support**:

       sudo apt update
       sudo apt install -y build-essential unzip valgrind python3 python3-venv

3. **Copy the project into your Linux home folder** and unzip it there. Your
   Windows Downloads folder is visible from Ubuntu under `/mnt/c/Users/<you>/Downloads`:

       cp /mnt/c/Users/<you>/Downloads/pccomp.zip ~
       cd ~
       unzip pccomp.zip
       cd pccomp

   Work inside `~/pccomp`, not under `/mnt/c/...`: it is much faster and
   avoids permission problems.

## Build, test, demo

    make                    # build ./pccomp (warnings are errors)
    make test               # all unit tests + end-to-end tests (about 15 s)
    sh demo/demo.sh         # guided demo, pauses before each step

You should see `test_...: all passed` for each test and `integration: all
passed` at the end.

More checks, all optional:

    make tsan               # unit tests under ThreadSanitizer (data races)
    make stress             # pipeline test 50 times under ThreadSanitizer (a few minutes)
    make asan               # end-to-end tests under AddressSanitizer + UBSan
    make valgrind           # memory-error and leak check (needs valgrind)
    make bench              # benchmark -> bench/results.md (200 MiB, 3 runs per mode)
    make clean              # remove build output

## Local web UI

The optional Flask UI runs the existing `./pccomp` executable and listens only
on `127.0.0.1`. From the project directory in WSL, install its Python
dependency in a virtual environment and start the UI:

    python3 -m venv .venv
    . .venv/bin/activate
    python -m pip install -r ui/requirements.txt
    ./ui/run.sh

`ui/run.sh` builds `pccomp` if needed, starts the server, and opens the page in
the Windows browser when run from WSL. The page supports compression and
decompression, displays size/ratio/time/peak-memory statistics, and benchmarks
serial against 1, 2, 4 and 8 worker threads. For compression, the pipeline
view streams `--events` from pccomp and lets you adjust the replay speed.

Run the Python UI tests after installing Flask with:

    python -m unittest ui.test_app

## Using pccomp

    ./pccomp compress   [-t THREADS] [-c CHUNK_KiB] [-w WINDOW] [-s] [-v] [--events] INPUT OUTPUT
    ./pccomp decompress [-v] INPUT OUTPUT
    ./pccomp --help | --version

| Option | Default | Meaning |
|---|---|---|
| `-t` | number of CPUs | Worker threads (1-64) |
| `-c` | 64 | Chunk size in KiB (4-65536) |
| `-w` | 2 × threads | Window: max chunks in memory at once (1-1024) |
| `-s` | off | Single-threaded loop with no pipeline, for comparison |
| `-v` | off | Print sizes, ratio, chunks per worker, time and peak memory |
| `--events` | off | Stream threaded pipeline progress events to stderr; cannot be combined with `-s` |

Exit codes: 0 ok, 1 usage error, 2 I/O error, 3 corrupt input, 4 internal error.

Example:

    $ ./pccomp compress -v -t 4 input.bin input.pcc
    pccomp: 209715200 bytes -> 41427857 bytes (ratio 0.198), 3200 chunks
    pccomp: threads=4 chunk=64KiB window=8
    pccomp: worker 0: 809 chunks   worker 1: 784 chunks   worker 2: 797 chunks   worker 3: 810 chunks
    pccomp: elapsed 0.224 s
    pccomp: peak memory 2.6 MiB
    $ ./pccomp decompress input.pcc restored.bin
    $ cmp input.bin restored.bin && echo identical
    identical

RLE only shrinks data with repeated bytes. Plain text and random data do not
get smaller: each chunk that would grow is stored as-is (9 bytes of overhead
per 64 KiB chunk). The demo and benchmark use generated data with runs in it.

## Troubleshooting

- **`FATAL: ThreadSanitizer: unexpected memory mapping`** when running
  `make tsan`, `make stress` or demo step 8. Newer kernels use more address
  randomisation than ThreadSanitizer supports. Fix it for this session with
  `sudo sysctl vm.mmap_rnd_bits=28`, then run the command again.
- **`/bin/sh^M: bad interpreter` or `$'\r': command not found`**: a file got
  Windows line endings (CRLF). Unzip inside WSL as shown above rather than
  with Windows Explorer, or run `sudo apt install dos2unix && dos2unix
  tests/*.sh bench/*.sh demo/*.sh Makefile`.
- **`make: gcc: No such file or directory`**: run step 2 of the setup
  (`sudo apt install -y build-essential`).
- **`make valgrind` fails with `valgrind: not found`**: `sudo apt install -y valgrind`.

## Before submitting

- Re-run `make bench` on your own machine and copy `bench/results.md` into
  §5 of `docs/report.md`. Update the numbers quoted in §4 of the report.
- Fill in the GitHub and video links in §8 of the report.
- Check that the GitHub repository opens in a private browser window.
