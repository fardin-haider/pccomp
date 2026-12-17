/* Deterministic benchmark input for bench/bench.sh.
 * Usage: gen_input SIZE_MiB > file
 * Same output on every machine (fixed-seed xorshift), so runs are comparable.
 * Content mix, chosen so the RLE encoder has real work to do:
 *   ~60% of segments "bitmap-like": runs of 1-64 from a 16-colour palette
 *   ~25% long runs: 1-8 KiB of one byte (e.g. blank areas, zero padding)
 *   ~15% noise: 2 KiB of random bytes (single-byte runs, the RLE worst case) */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static uint64_t state = 0x323323323ULL;

static uint64_t next(void)
{
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
}

int main(int argc, char **argv)
{
    static unsigned char buf[1 << 16];
    size_t total, done = 0, fill = 0;

    if (argc != 2 || atol(argv[1]) <= 0) {
        fprintf(stderr, "usage: gen_input SIZE_MiB > file\n");
        return 1;
    }
    total = (size_t)atol(argv[1]) * 1024 * 1024;

    while (done < total) {
        unsigned kind = (unsigned)(next() % 100);
        size_t len;
        if (kind < 60) {                        /* bitmap-like: many short runs */
            len = 4096;
            for (size_t i = 0; i < len;) {
                size_t run = 1 + next() % 64;
                unsigned char v = (unsigned char)((next() % 16) * 16);
                for (size_t k = 0; k < run && i < len; k++, i++) {
                    buf[fill++] = v;
                    if (fill == sizeof buf) { fwrite(buf, 1, fill, stdout); fill = 0; }
                }
            }
        } else if (kind < 85) {                 /* long run */
            unsigned char v = (unsigned char)next();
            len = 1024 + next() % 7169;
            for (size_t i = 0; i < len; i++) {
                buf[fill++] = v;
                if (fill == sizeof buf) { fwrite(buf, 1, fill, stdout); fill = 0; }
            }
        } else {                                /* noise */
            len = 2048;
            for (size_t i = 0; i < len; i++) {
                buf[fill++] = (unsigned char)next();
                if (fill == sizeof buf) { fwrite(buf, 1, fill, stdout); fill = 0; }
            }
        }
        done += len;
    }
    fwrite(buf, 1, fill, stdout);
    fflush(stdout);                     /* may overshoot; bench.sh trims with head -c */
    return 0;
}
