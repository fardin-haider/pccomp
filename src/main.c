/* pccomp entry point. Phase 3: compress runs the threaded pipeline
 * (src/pipeline.c); -s keeps the Phase 1 single-threaded loop as the
 * correctness baseline. Phase 4 adds --version and the remaining polish. */

#include "container.h"
#include "log.h"
#include "pipeline.h"
#include "rle.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { EXIT_USAGE = 1, EXIT_IO = 2, EXIT_CORRUPT = 3, EXIT_INTERNAL = 4 };

#define DEFAULT_CHUNK_KIB 64
#define MIN_CHUNK_KIB     4
#define MAX_CHUNK_KIB     65536
#define MAX_THREADS       64
#define MAX_WINDOW        1024

static void usage(FILE *to)
{
    fprintf(to,
        "usage: pccomp compress   [-t THREADS] [-c CHUNK_KiB] [-w WINDOW] [-s] [-v] INPUT OUTPUT\n"
        "       pccomp decompress [-v] INPUT OUTPUT\n"
        "       pccomp --help\n");
}

static double now_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* Read up to n bytes, retrying short reads. Returns bytes read; check ferror. */
static size_t read_full(FILE *f, unsigned char *buf, size_t n)
{
    size_t got = 0;
    while (got < n) {
        size_t r = fread(buf + got, 1, n - got, f);
        if (r == 0)
            break;
        got += r;
    }
    return got;
}

/* Single-threaded compressor (Phase 1, selected with -s): the correctness
 * baseline that the threaded pipeline's output must match byte for byte. */
static int compress_serial(FILE *in, FILE *out, size_t chunk, size_t *in_bytes,
                       size_t *out_bytes, size_t *nchunks)
{
    unsigned char *buf = malloc(chunk);
    unsigned char *scratch = malloc(RLE_MAX_ENCODED(chunk));
    int rc = 0;

    if (!buf || !scratch) {
        log_error("out of memory");
        rc = EXIT_INTERNAL;
        goto done;
    }
    if (pcc_write_header(out) != 0) {
        rc = EXIT_IO;
        goto done;
    }
    *out_bytes = PCC_MAGIC_LEN;

    for (;;) {
        size_t n = read_full(in, buf, chunk);
        unsigned char method;
        const unsigned char *payload;
        size_t plen;

        if (ferror(in)) {
            log_error("read error: %s", strerror(errno));
            rc = EXIT_IO;
            goto done;
        }
        if (n == 0)
            break;
        pcc_pack_chunk(buf, n, scratch, &method, &payload, &plen);
        if (pcc_write_record(out, method, (uint32_t)n, payload, (uint32_t)plen) != 0) {
            rc = EXIT_IO;
            goto done;
        }
        *in_bytes += n;
        *out_bytes += PCC_RECORD_HDR + plen;
        (*nchunks)++;
        if (n < chunk)
            break;
    }
done:
    free(buf);
    free(scratch);
    return rc;
}

static int do_decompress(FILE *in, FILE *out, size_t *in_bytes,
                         size_t *out_bytes, size_t *nchunks)
{
    unsigned char *dst = NULL;
    size_t dst_cap = 0;
    int rc = pcc_read_header(in);

    if (rc == PCC_ERR_CORRUPT) {
        log_error("not a .pcc file (bad magic)");
        return EXIT_CORRUPT;
    }
    if (rc != PCC_OK)
        return EXIT_IO;
    *in_bytes = PCC_MAGIC_LEN;

    for (;;) {
        PccRecord rec;
        rc = pcc_read_record(in, &rec);
        if (rc == PCC_EOF) {
            rc = 0;
            break;
        }
        if (rc != PCC_OK) {
            if (rc == PCC_ERR_CORRUPT)
                log_error("corrupt record %zu", *nchunks);
            rc = rc == PCC_ERR_CORRUPT ? EXIT_CORRUPT : EXIT_IO;
            break;
        }
        if (rec.raw_len > dst_cap) {
            unsigned char *p = realloc(dst, rec.raw_len);
            if (!p) {
                free(rec.payload);
                log_error("out of memory");
                rc = EXIT_INTERNAL;
                break;
            }
            dst = p;
            dst_cap = rec.raw_len;
        }
        if (pcc_unpack_record(&rec, dst) != PCC_OK) {
            free(rec.payload);
            log_error("corrupt record %zu", *nchunks);
            rc = EXIT_CORRUPT;
            break;
        }
        free(rec.payload);
        if (fwrite(dst, 1, rec.raw_len, out) != rec.raw_len) {
            rc = EXIT_IO;
            break;
        }
        *in_bytes += PCC_RECORD_HDR + rec.payload_len;
        *out_bytes += rec.raw_len;
        (*nchunks)++;
    }
    free(dst);
    return rc;
}

/* Parse a decimal option value in lo..hi. Returns -1 when invalid. */
static long parse_range(const char *s, long lo, long hi)
{
    char *end;
    long v;
    errno = 0;
    v = strtol(s, &end, 10);
    if (errno || end == s || *end || v < lo || v > hi)
        return -1;
    return v;
}

static int default_threads(void)
{
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n < 1)
        return 1;
    return n > MAX_THREADS ? MAX_THREADS : (int)n;
}

/* Run the threaded pipeline and map its result to an exit code. */
static int compress_threaded(FILE *in, FILE *out, size_t chunk, int threads,
                             size_t window, size_t *in_bytes, size_t *out_bytes,
                             size_t *nchunks)
{
    Pipeline p = { 0 };
    int rc;

    p.in = in;
    p.out = out;
    p.chunk_size = chunk;
    p.nworkers = threads;
    p.window_size = window;
    p.fail_chunk = -1;
    rc = pipeline_compress(&p);
    *in_bytes = p.in_bytes;
    *out_bytes = p.out_bytes;
    *nchunks = p.total_chunks;

    if (rc == PIPE_OK && p.per_worker) {
        char line[MAX_THREADS * 24] = "";
        size_t len = 0;
        for (int i = 0; i < threads && len < sizeof line; i++)
            len += (size_t)snprintf(line + len, sizeof line - len,
                                    "%sworker %d: %zu chunks",
                                    i ? "   " : "", i, p.per_worker[i]);
        log_verbose("%s", line);
    }
    free(p.per_worker);

    switch (rc) {
    case PIPE_OK:        return 0;
    case PIPE_ERR_IO:    return EXIT_IO;     /* main prints "I/O error" */
    case PIPE_ERR_NOMEM: log_error("out of memory"); return EXIT_INTERNAL;
    default:             log_error("could not start threads"); return EXIT_INTERNAL;
    }
}

int main(int argc, char **argv)
{
    size_t chunk_kib = DEFAULT_CHUNK_KIB, window = 0;
    int compress, opt, rc, threads = 0, serial = 0;
    size_t in_bytes = 0, out_bytes = 0, nchunks = 0;
    FILE *in, *out;
    double t0;

    if (argc >= 2 && (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0)) {
        usage(stdout);
        return 0;
    }
    if (argc < 2) {
        usage(stderr);
        return EXIT_USAGE;
    }
    if (strcmp(argv[1], "compress") == 0)
        compress = 1;
    else if (strcmp(argv[1], "decompress") == 0)
        compress = 0;
    else {
        usage(stderr);
        return EXIT_USAGE;
    }

    /* Parse options after the subcommand. */
    argc--;
    argv++;
    while ((opt = getopt(argc, argv, compress ? "t:c:w:sv" : "v")) != -1) {
        long v;
        switch (opt) {
        case 'c':
            if ((v = parse_range(optarg, MIN_CHUNK_KIB, MAX_CHUNK_KIB)) < 0) {
                log_error("-c must be %d..%d KiB", MIN_CHUNK_KIB, MAX_CHUNK_KIB);
                return EXIT_USAGE;
            }
            chunk_kib = (size_t)v;
            break;
        case 't':
            if ((v = parse_range(optarg, 1, MAX_THREADS)) < 0) {
                log_error("-t must be 1..%d", MAX_THREADS);
                return EXIT_USAGE;
            }
            threads = (int)v;
            break;
        case 'w':
            if ((v = parse_range(optarg, 1, MAX_WINDOW)) < 0) {
                log_error("-w must be 1..%d", MAX_WINDOW);
                return EXIT_USAGE;
            }
            window = (size_t)v;
            break;
        case 's':
            serial = 1;
            break;
        case 'v':
            log_set_verbose(1);
            break;
        default:
            usage(stderr);
            return EXIT_USAGE;
        }
    }
    if (argc - optind != 2) {
        usage(stderr);
        return EXIT_USAGE;
    }
    if (threads == 0)
        threads = default_threads();
    if (window == 0)
        window = 2 * (size_t)threads;

    in = fopen(argv[optind], "rb");
    if (!in) {
        log_error("cannot open %s: %s", argv[optind], strerror(errno));
        return EXIT_IO;
    }
    out = fopen(argv[optind + 1], "wb");
    if (!out) {
        log_error("cannot create %s: %s", argv[optind + 1], strerror(errno));
        fclose(in);
        return EXIT_IO;
    }

    t0 = now_sec();
    if (compress && serial)
        rc = compress_serial(in, out, chunk_kib * 1024, &in_bytes, &out_bytes, &nchunks);
    else if (compress)
        rc = compress_threaded(in, out, chunk_kib * 1024, threads, window,
                               &in_bytes, &out_bytes, &nchunks);
    else
        rc = do_decompress(in, out, &in_bytes, &out_bytes, &nchunks);
    fclose(in);
    if (fclose(out) != 0 && rc == 0)
        rc = EXIT_IO;

    if (rc != 0) {
        if (rc == EXIT_IO)
            log_error("I/O error");
        remove(argv[optind + 1]);   /* do not leave a half-written output */
        return rc;
    }

    log_verbose("%zu bytes -> %zu bytes (ratio %.3f), %zu chunks",
                in_bytes, out_bytes,
                in_bytes ? (double)out_bytes / (double)in_bytes : 0.0, nchunks);
    if (compress && serial)
        log_verbose("threads=1 (serial baseline) chunk=%zuKiB", chunk_kib);
    else if (compress)
        log_verbose("threads=%d chunk=%zuKiB window=%zu", threads, chunk_kib, window);
    log_verbose("elapsed %.3f s", now_sec() - t0);
    return 0;
}
