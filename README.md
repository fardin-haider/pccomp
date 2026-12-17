# pccomp

Parallel chunked run-length file compressor (CSE323, Option 1).
Design and phase plan: [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

Status: Phase 0 (setup). Nothing to run yet.

## Build and test

    make          # builds ./pccomp with -Wall -Wextra -Werror -pedantic
    make test     # unit tests + end-to-end round trips
    make tsan     # unit tests under ThreadSanitizer
    make clean

## Usage

    pccomp compress   [-c CHUNK_KiB] [-v] INPUT OUTPUT
    pccomp decompress [-v] INPUT OUTPUT

Exit codes: 0 ok, 1 usage, 2 I/O error, 3 corrupt input, 4 internal error.
