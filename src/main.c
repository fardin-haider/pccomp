/* pressline entry point: option parsing, dispatch, error messages and stats.
 * compress runs the threaded pipeline (src/pipeline.c); -s keeps the Phase 1
 * single-threaded loop as the correctness baseline. decompress is serial. */

#include "container.h"
#include "log.h"
#include "pipeline.h"
#include "rle.h"

#include <errno.h>
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define PRESSLINE_VERSION "1.0.0"

enum { EXIT_USAGE = 1, EXIT_IO = 2, EXIT_CORRUPT = 3, EXIT_INTERNAL = 4 };

#define DEFAULT_CHUNK_KIB 64
#define MIN_CHUNK_KIB     4
#define MAX_CHUNK_KIB     65536
#define MAX_THREADS       64
#define MAX_WINDOW        1024
#define WORKERS_PER_LINE  4

typedef struct Job {
    const char *in_path, *out_path;
    FILE       *in, *out;
    size_t      chunk;                  /* bytes */
    int         threads;
    size_t      window;
    int         events;
    size_t      in_bytes, out_bytes, nchunks;
    size_t     *per_worker;             /* threaded compress only */
} Job;

static void usage(FILE *to)
{
    fprintf(to,
        "usage: pressline compress   [-t THREADS] [-c CHUNK_KiB] [-w WINDOW] [-s] [-v] [--events] INPUT OUTPUT\n"
        "       pressline decompress [-v] INPUT OUTPUT\n"
        "       pressline --help | --version\n"
        "\n"
        "options:\n"
        "  -t THREADS    worker threads, 1-%d (default: online CPUs)\n"
        "  -c CHUNK_KiB  chunk size in KiB, %d-%d (default: %d)\n"
        "  -w WINDOW     max chunks in flight, 1-%d (default: 2 x threads)\n"
        "  -s            single-threaded baseline, no pipeline (for comparison)\n"
        "  -v            print sizes, ratio, per-worker chunk counts and time to stderr\n"
        "  --events      report threaded pipeline progress events to stderr\n"
        "\n"
        "exit codes: 0 ok, 1 usage error, 2 I/O error, 3 corrupt input, 4 internal error\n",
        MAX_THREADS, MIN_CHUNK_KIB, MAX_CHUNK_KIB, DEFAULT_CHUNK_KIB, MAX_WINDOW);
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

static int read_error(const Job *j, int err)
{
    log_error("cannot read %s: %s", j->in_path, strerror(err ? err : EIO));
    return EXIT_IO;
}

static int write_error(const Job *j, int err)
{
    log_error("cannot write %s: %s", j->out_path, strerror(err ? err : EIO));
    return EXIT_IO;
}

/* Single-threaded compressor (Phase 1, selected with -s): the correctness
 * baseline that the threaded pipeline's output must match byte for byte. */
static int compress_serial(Job *j)
{
    unsigned char *buf = malloc(j->chunk);
    unsigned char *scratch = malloc(RLE_MAX_ENCODED(j->chunk));
    int rc = 0;

    if (!buf || !scratch) {
        log_error("out of memory");
        rc = EXIT_INTERNAL;
        goto done;
    }
    errno = 0;
    if (pcc_write_header(j->out) != 0) {
        rc = write_error(j, errno);
        goto done;
    }
    j->out_bytes = PCC_MAGIC_LEN;

    for (;;) {
        unsigned char method;
        const unsigned char *payload;
        size_t n, plen;

        errno = 0;
        n = read_full(j->in, buf, j->chunk);
        if (ferror(j->in)) {
            rc = read_error(j, errno);
            goto done;
        }
        if (n == 0)
            break;
        pcc_pack_chunk(buf, n, scratch, &method, &payload, &plen);
        errno = 0;
        if (pcc_write_record(j->out, method, (uint32_t)n, payload, (uint32_t)plen) != 0) {
            rc = write_error(j, errno);
            goto done;
        }
        j->in_bytes += n;
        j->out_bytes += PCC_RECORD_HDR + plen;
        j->nchunks++;
        if (n < j->chunk)
            break;
    }
    errno = 0;
    if (pcc_write_end(j->out, (uint32_t)j->nchunks, j->in_bytes) != 0) {
        rc = write_error(j, errno);
        goto done;
    }
    j->out_bytes += PCC_END_LEN;
done:
    free(buf);
    free(scratch);
    return rc;
}

/* Run the threaded pipeline and turn its result into an exit code. */
static int compress_threaded(Job *j)
{
    Pipeline p = { 0 };
    int rc;

    p.in = j->in;
    p.out = j->out;
    p.chunk_size = j->chunk;
    p.nworkers = j->threads;
    p.window_size = j->window;
    p.fail_chunk = -1;                  /* test hook off */
    p.events = j->events;
    rc = pipeline_compress(&p);
    j->in_bytes = p.in_bytes;
    j->out_bytes = p.out_bytes;
    j->nchunks = p.total_chunks;
    j->per_worker = p.per_worker;       /* main frees it */

    switch (rc) {
    case PIPE_OK:        return 0;
    case PIPE_ERR_READ:  return read_error(j, p.sys_errno);
    case PIPE_ERR_WRITE: return write_error(j, p.sys_errno);
    case PIPE_ERR_NOMEM: log_error("out of memory"); return EXIT_INTERNAL;
    default:             log_error("could not start %d threads", j->threads);
                         return EXIT_INTERNAL;
    }
}

static int corrupt(const Job *j, const char *why)
{
    log_error("%s: corrupt input at record %zu (byte offset %zu): %s",
              j->in_path, j->nchunks, j->in_bytes, why);
    return EXIT_CORRUPT;
}

static int do_decompress(Job *j)
{
    unsigned char *dst = NULL;
    size_t dst_cap = 0;
    const char *why = NULL;
    int rc;

    errno = 0;
    rc = pcc_read_header(j->in, &why);
    if (rc == PCC_ERR_CORRUPT)
        return corrupt(j, why);
    if (rc != PCC_OK)
        return read_error(j, errno);
    j->in_bytes = PCC_MAGIC_LEN;

    for (;;) {
        PccRecord rec;
        errno = 0;
        rc = pcc_read_record(j->in, &rec);
        if (rc == PCC_END) {
            if (rec.raw_len != j->nchunks || rec.end_total != j->out_bytes)
                rc = corrupt(j, "end record does not match the data (chunk count or size)");
            else
                rc = 0;
            j->in_bytes += PCC_END_LEN;
            break;
        }
        if (rc == PCC_EOF) {
            rc = corrupt(j, "missing end record (file is truncated)");
            break;
        }
        if (rc == PCC_ERR_IO) {
            rc = read_error(j, errno);
            break;
        }
        if (rc == PCC_ERR_CORRUPT) {
            rc = corrupt(j, rec.why);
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
            rc = corrupt(j, "RLE payload does not decode to exactly raw_len bytes");
            break;
        }
        free(rec.payload);
        errno = 0;
        if (fwrite(dst, 1, rec.raw_len, j->out) != rec.raw_len) {
            rc = write_error(j, errno);
            break;
        }
        j->in_bytes += PCC_RECORD_HDR + rec.payload_len;
        j->out_bytes += rec.raw_len;
        j->nchunks++;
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

/* Verbose report in the format of docs/ARCHITECTURE.md §6. */
static void report(const Job *j, int compress, int serial, double elapsed)
{
    log_verbose("%zu bytes -> %zu bytes (ratio %.3f), %zu chunks",
                j->in_bytes, j->out_bytes,
                j->in_bytes ? (double)j->out_bytes / (double)j->in_bytes : 0.0,
                j->nchunks);
    if (compress && serial)
        log_verbose("threads=1 (serial baseline, no pipeline) chunk=%zuKiB",
                    j->chunk / 1024);
    else if (compress)
        log_verbose("threads=%d chunk=%zuKiB window=%zu",
                    j->threads, j->chunk / 1024, j->window);
    if (j->per_worker) {
        for (int i = 0; i < j->threads; i += WORKERS_PER_LINE) {
            char line[256];
            size_t len = 0;
            for (int k = i; k < j->threads && k < i + WORKERS_PER_LINE; k++)
                len += (size_t)snprintf(line + len, sizeof line - len,
                                        "%sworker %d: %zu chunks",
                                        k > i ? "   " : "", k, j->per_worker[k]);
            log_verbose("%s", line);
        }
    }
    log_verbose("elapsed %.3f s", elapsed);
    {
        struct rusage ru;                /* ru_maxrss is in KiB on Linux */
        if (getrusage(RUSAGE_SELF, &ru) == 0)
            log_verbose("peak memory %.1f MiB", (double)ru.ru_maxrss / 1024.0);
    }
}

int main(int argc, char **argv)
{
    Job j = { 0 };
    size_t chunk_kib = DEFAULT_CHUNK_KIB;
    int compress, opt, rc, serial = 0, events = 0, out_is_regular = 0;
    struct stat in_st, out_st;
    double t0, elapsed;
    static const struct option compress_options[] = {
        { "events", no_argument, NULL, 1000 },
        { NULL, 0, NULL, 0 }
    };

    if (argc >= 2 && (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0)) {
        usage(stdout);
        return 0;
    }
    if (argc >= 2 && (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-V") == 0)) {
        printf("pressline %s (.pcc format %s)\n", PRESSLINE_VERSION, PCC_MAGIC);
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
        log_error("unknown command '%s' (try --help)", argv[1]);
        return EXIT_USAGE;
    }

    /* Parse options after the subcommand. */
    argc--;
    argv++;
    while ((opt = getopt_long(argc, argv, compress ? "t:c:w:svh" : "vh",
                              compress ? compress_options : NULL, NULL)) != -1) {
        long v;
        switch (opt) {
        case 'c':
            if ((v = parse_range(optarg, MIN_CHUNK_KIB, MAX_CHUNK_KIB)) < 0) {
                log_error("-c must be a number from %d to %d (KiB)", MIN_CHUNK_KIB, MAX_CHUNK_KIB);
                return EXIT_USAGE;
            }
            chunk_kib = (size_t)v;
            break;
        case 't':
            if ((v = parse_range(optarg, 1, MAX_THREADS)) < 0) {
                log_error("-t must be a number from 1 to %d", MAX_THREADS);
                return EXIT_USAGE;
            }
            j.threads = (int)v;
            break;
        case 'w':
            if ((v = parse_range(optarg, 1, MAX_WINDOW)) < 0) {
                log_error("-w must be a number from 1 to %d", MAX_WINDOW);
                return EXIT_USAGE;
            }
            j.window = (size_t)v;
            break;
        case 's':
            serial = 1;
            break;
        case 'v':
            log_set_verbose(1);
            break;
        case 1000:
            events = 1;
            break;
        case 'h':
            usage(stdout);
            return 0;
        default:                        /* getopt already printed the problem */
            usage(stderr);
            return EXIT_USAGE;
        }
    }
    if (argc - optind != 2) {
        log_error("expected INPUT and OUTPUT, got %d file name(s)", argc - optind);
        usage(stderr);
        return EXIT_USAGE;
    }
    if (events && serial) {
        log_error("--events requires the threaded pipeline (do not use with -s)");
        return EXIT_USAGE;
    }
    j.in_path = argv[optind];
    j.out_path = argv[optind + 1];
    j.events = events;
    j.chunk = chunk_kib * 1024;
    if (j.threads == 0)
        j.threads = default_threads();
    if (j.window == 0)
        j.window = 2 * (size_t)j.threads;

    /* Checks before anything is created or truncated. */
    if (stat(j.in_path, &in_st) != 0) {
        log_error("cannot open %s: %s", j.in_path, strerror(errno));
        return EXIT_IO;
    }
    if (S_ISDIR(in_st.st_mode)) {
        log_error("cannot open %s: it is a directory", j.in_path);
        return EXIT_IO;
    }
    if (stat(j.out_path, &out_st) == 0 &&
        out_st.st_dev == in_st.st_dev && out_st.st_ino == in_st.st_ino) {
        log_error("input and output are the same file (%s)", j.out_path);
        return EXIT_USAGE;
    }

    j.in = fopen(j.in_path, "rb");
    if (!j.in) {
        log_error("cannot open %s: %s", j.in_path, strerror(errno));
        return EXIT_IO;
    }
    j.out = fopen(j.out_path, "wb");
    if (!j.out) {
        log_error("cannot create %s: %s", j.out_path, strerror(errno));
        fclose(j.in);
        return EXIT_IO;
    }
    /* Only a regular file is removed on failure, never a device like /dev/null. */
    out_is_regular = fstat(fileno(j.out), &out_st) == 0 && S_ISREG(out_st.st_mode);

    t0 = now_sec();
    if (compress && serial)
        rc = compress_serial(&j);
    else if (compress)
        rc = compress_threaded(&j);
    else
        rc = do_decompress(&j);
    fclose(j.in);
    errno = 0;
    if (fclose(j.out) != 0 && rc == 0)
        rc = write_error(&j, errno);
    elapsed = now_sec() - t0;

    if (rc != 0) {
        if (out_is_regular)
            remove(j.out_path);         /* do not leave a half-written output */
        free(j.per_worker);
        return rc;
    }
    report(&j, compress, serial, elapsed);
    free(j.per_worker);
    return 0;
}
