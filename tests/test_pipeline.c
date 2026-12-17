/* Tests for src/pipeline.c (Phase 3). Run under `make tsan` too.
 *  - threaded output is byte-identical to the single-threaded baseline for
 *    1, 2, 4, 8 threads and several window sizes;
 *  - a failing worker, a write error and a read error all return an error
 *    code instead of hanging, with no leaks or races. */
#include "container.h"
#include "pipeline.h"
#include "rle.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

#define CHECK(cond) do { \
    if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } \
} while (0)

/* Serial baseline, in memory: header, one record per chunk, end record. */
static unsigned char *baseline(const unsigned char *src, size_t n, size_t chunk,
                               size_t *out_len)
{
    size_t nchunks = (n + chunk - 1) / chunk;
    unsigned char *out = malloc(PCC_MAGIC_LEN + nchunks * PCC_RECORD_HDR + n + PCC_END_LEN);
    unsigned char *scratch = malloc(RLE_MAX_ENCODED(chunk));
    size_t o = PCC_MAGIC_LEN;

    memcpy(out, PCC_MAGIC, PCC_MAGIC_LEN);
    for (size_t off = 0; off < n; off += chunk) {
        size_t len = n - off < chunk ? n - off : chunk, plen;
        unsigned char method;
        const unsigned char *payload;
        pcc_pack_chunk(src + off, len, scratch, &method, &payload, &plen);
        out[o] = method;
        for (int b = 0; b < 4; b++) {
            out[o + 1 + b] = (unsigned char)(len >> (8 * b));
            out[o + 5 + b] = (unsigned char)(plen >> (8 * b));
        }
        memcpy(out + o + PCC_RECORD_HDR, payload, plen);
        o += PCC_RECORD_HDR + plen;
    }
    out[o] = PCC_METHOD_END;
    for (int b = 0; b < 4; b++) {
        out[o + 1 + b] = (unsigned char)(nchunks >> (8 * b));
        out[o + 5 + b] = (unsigned char)(PCC_END_PAYLOAD >> (8 * b));
    }
    for (int b = 0; b < 8; b++)
        out[o + PCC_RECORD_HDR + b] = (unsigned char)((unsigned long long)n >> (8 * b));
    o += PCC_END_LEN;
    free(scratch);
    *out_len = o;
    return out;
}

static FILE *file_with(const unsigned char *data, size_t n)
{
    FILE *f = tmpfile();
    if (n)
        fwrite(data, 1, n, f);
    rewind(f);
    return f;
}

/* Run the pipeline; returns its rc and the output bytes in *out and *out_len. */
static int run(const unsigned char *src, size_t n, size_t chunk, int threads,
               size_t window, long fail_chunk, unsigned char **out, size_t *out_len,
               Pipeline *pp)
{
    Pipeline p = { 0 };
    FILE *in = file_with(src, n), *of = tmpfile();
    long len;
    int rc;

    p.in = in;
    p.out = of;
    p.chunk_size = chunk;
    p.nworkers = threads;
    p.window_size = window;
    p.fail_chunk = fail_chunk;
    rc = pipeline_compress(&p);

    fflush(of);
    len = ftell(of);
    rewind(of);
    *out = malloc((size_t)len + 1);
    *out_len = fread(*out, 1, (size_t)len, of);
    fclose(in);
    fclose(of);
    if (pp)
        *pp = p;
    else
        free(p.per_worker);
    return rc;
}

static void identical(const char *name, const unsigned char *src, size_t n, size_t chunk)
{
    static const int threads[] = { 1, 2, 4, 8 };
    size_t ref_len;
    unsigned char *ref = baseline(src, n, chunk, &ref_len);
    int ok = 1;

    for (size_t t = 0; t < sizeof threads / sizeof *threads; t++) {
        size_t windows[] = { 1, 2, 2 * (size_t)threads[t], 1024 };
        for (size_t w = 0; w < sizeof windows / sizeof *windows; w++) {
            unsigned char *out;
            size_t out_len, sum = 0, chunks = (n + chunk - 1) / chunk;
            Pipeline p;
            int rc = run(src, n, chunk, threads[t], windows[w], -1, &out, &out_len, &p);

            for (int i = 0; i < threads[t]; i++)
                sum += p.per_worker[i];
            if (rc != PIPE_OK || out_len != ref_len || memcmp(out, ref, ref_len) != 0 ||
                p.total_chunks != chunks || p.in_bytes != n ||
                p.out_bytes != ref_len || sum != chunks) {
                fprintf(stderr, "FAIL %s: threads=%d window=%zu rc=%d len=%zu/%zu\n",
                        name, threads[t], windows[w], rc, out_len, ref_len);
                failures++;
                ok = 0;
            }
            free(p.per_worker);
            free(out);
        }
    }
    if (ok)
        printf("  ok  %-26s %8zu bytes: identical for t=1,2,4,8 x 4 windows\n", name, n);
    free(ref);
}

static void expect_error(const char *name, const unsigned char *src, size_t n,
                         int threads, size_t window, long fail_chunk)
{
    unsigned char *out;
    size_t out_len;
    int rc = run(src, n, 4096, threads, window, fail_chunk, &out, &out_len, NULL);
    CHECK(rc == PIPE_ERR_NOMEM);
    if (rc == PIPE_ERR_NOMEM)
        printf("  ok  %-26s returns an error, no hang\n", name);
    free(out);
}

int main(void)
{
    enum { N = 3 * 1024 * 1024 + 123 };
    unsigned char *buf = malloc(N);

    /* Mixed input: zero runs, short runs and pseudo-random parts, so both
     * RLE and RAW records appear. */
    srand(323);
    for (size_t i = 0; i < N; i++) {
        size_t part = (i / 50000) % 3;
        buf[i] = part == 0 ? 0 : part == 1 ? (unsigned char)((i / 7) % 3)
                                           : (unsigned char)rand();
    }

    identical("empty", buf, 0, 4096);
    identical("one byte", buf, 1, 4096);
    identical("chunk - 1", buf, 4095, 4096);
    identical("exactly one chunk", buf, 4096, 4096);
    identical("chunk + 1", buf, 4097, 4096);
    identical("3 MiB mixed, 4 KiB chunks", buf, N, 4096);
    identical("3 MiB mixed, 64 KiB chunks", buf, N, 65536);

    /* Worker failure on the first, a middle and the last chunk. */
    expect_error("worker fails on chunk 0", buf, N, 4, 8, 0);
    expect_error("worker fails mid-file", buf, N, 4, 2, 300);
    expect_error("worker fails, window 1", buf, N, 8, 1, 300);
    expect_error("worker fails on last chunk", buf, N, 2, 4, N / 4096);

    /* Write error: /dev/full fails every write. */
    {
        Pipeline p = { 0 };
        FILE *in = file_with(buf, N), *of = fopen("/dev/full", "wb");
        if (of) {
            setvbuf(of, NULL, _IONBF, 0);
            p.in = in; p.out = of; p.chunk_size = 4096;
            p.nworkers = 4; p.window_size = 8; p.fail_chunk = -1;
            CHECK(pipeline_compress(&p) == PIPE_ERR_WRITE);
            free(p.per_worker);
            fclose(of);
            printf("  ok  write error (/dev/full)  returns PIPE_ERR_WRITE, no hang\n");
        }
        fclose(in);
    }

    /* Read error: fread on a directory fails with EISDIR on Linux. Header
     * goes to a tmpfile. */
    {
        Pipeline p = { 0 };
        FILE *in = fopen("/tmp", "rb"), *of = tmpfile();
        if (in) {
            p.in = in; p.out = of; p.chunk_size = 4096;
            p.nworkers = 4; p.window_size = 8; p.fail_chunk = -1;
            CHECK(pipeline_compress(&p) == PIPE_ERR_READ);
            free(p.per_worker);
            fclose(in);
            printf("  ok  read error (directory)   returns PIPE_ERR_READ, no hang\n");
        }
        fclose(of);
    }

    free(buf);
    if (failures) {
        printf("test_pipeline: %d FAILED\n", failures);
        return 1;
    }
    printf("test_pipeline: all passed\n");
    return 0;
}
