# pccomp

Parallel chunked run-length file compressor (CSE323, Option 1).
Design and phase plan: [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

Status: Phase 3 (threaded pipeline: producer, N workers, ordered writer).

## Build and test

    make          # builds ./pccomp with -Wall -Wextra -Werror -pedantic
    make test     # unit tests + end-to-end round trips
    make tsan     # unit tests under ThreadSanitizer
    make stress   # pipeline test 50 times under ThreadSanitizer
    make clean

## Usage

    pccomp compress   [-t THREADS] [-c CHUNK_KiB] [-w WINDOW] [-s] [-v] INPUT OUTPUT
    pccomp decompress [-v] INPUT OUTPUT

-t defaults to the number of CPUs, -w to 2 x threads. -s runs the
single-threaded baseline (no pipeline) for comparison.

Exit codes: 0 ok, 1 usage, 2 I/O error, 3 corrupt input, 4 internal error.
