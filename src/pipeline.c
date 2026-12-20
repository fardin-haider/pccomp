/* Threaded compression pipeline. See pipeline.h and docs/ARCHITECTURE.md §3.
 *
 * Why it cannot deadlock (§3.4):
 *  1. Workers never stop calling bb_get until they receive a poison pill, even
 *     after an error, so the producer's bb_put always finishes.
 *  2. Every chunk id the producer emits gets exactly one result (an error
 *     result if the worker failed), so the writer never waits for a result
 *     that will not come. When the producer stops it publishes the final
 *     chunk count, so the writer also knows when nothing more will come.
 *  3. The producer takes one `window` unit per chunk and the writer gives one
 *     back per chunk written, so at most W chunks are in flight. Those W ids
 *     are consecutive, so they map to distinct slots of the W-slot results
 *     ring, and the writer's next chunk is always among them.
 *  4. On EOF (or after an error) the producer sends one poison pill per
 *     worker, and every worker exits after its pill. */

#include "pipeline.h"
#include "container.h"
#include "rle.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* The pill is never written to, so all workers can share one read-only copy. */
static Chunk poison_pill = { CHUNK_POISON, 0, NULL };

typedef struct WorkerArg {
    Pipeline *p;
    int       index;
} WorkerArg;

static void sem_wait_retry(sem_t *s)
{
    while (sem_wait(s) != 0 && errno == EINTR)
        ;
}

/* Record the first error and its errno (0 if none applies).
 * Locking: takes results_mutex. */
static void set_error(Pipeline *p, int err, int sys_errno)
{
    pthread_mutex_lock(&p->results_mutex);
    if (!p->error) {
        p->error = err;
        p->sys_errno = sys_errno;
    }
    pthread_mutex_unlock(&p->results_mutex);
}

/* Locking: takes results_mutex. */
static int has_error(Pipeline *p)
{
    int e;
    pthread_mutex_lock(&p->results_mutex);
    e = p->error;
    pthread_mutex_unlock(&p->results_mutex);
    return e;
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

static void emit_event(Pipeline *p, const char *event, long chunk, int worker,
                       size_t bytes)
{
    struct timespec now;
    size_t window_used;
    double elapsed;

    if (!p->events)
        return;
    clock_gettime(CLOCK_MONOTONIC, &now);
    elapsed = (double)(now.tv_sec - p->events_start.tv_sec) * 1000.0 +
              (double)(now.tv_nsec - p->events_start.tv_nsec) / 1e6;
    pthread_mutex_lock(&p->results_mutex);
    window_used = p->window_inflight;
    pthread_mutex_unlock(&p->results_mutex);
    fprintf(stderr,
            "PRESSLINE_EVENT {\"event\":\"%s\",\"time_ms\":%.3f,"
            "\"chunk\":%ld,\"worker\":%d,\"bytes\":%zu,"
            "\"buffer_used\":%zu,\"window_used\":%zu}\n",
            event, elapsed, chunk, worker, bytes, bb_count(&p->bb), window_used);
    fflush(stderr);
}

/* ---- producer ---------------------------------------------------------- */

static void *producer_main(void *arg)
{
    Pipeline *p = arg;
    long id = 0;

    for (;;) {
        Chunk *c;
        size_t n;
        long chunk_id;

        sem_wait_retry(&p->window);       /* at most W chunks in flight */
        if (has_error(p))                 /* stop reading; writer is draining */
            break;
        c = malloc(sizeof *c);
        if (c)
            c->data = malloc(p->chunk_size);
        if (!c || !c->data) {
            free(c);
            set_error(p, PIPE_ERR_NOMEM, 0);
            break;
        }
        errno = 0;
        n = read_full(p->in, c->data, p->chunk_size);
        if (ferror(p->in) || n == 0) {
            if (ferror(p->in))
                set_error(p, PIPE_ERR_READ, errno);   /* errno is per-thread */
            free(c->data);
            free(c);
            break;
        }
        c->id = id++;
        chunk_id = c->id;
        c->len = n;
        p->in_bytes += n;                 /* producer-only until joined */
        pthread_mutex_lock(&p->results_mutex);
        p->window_inflight++;
        pthread_mutex_unlock(&p->results_mutex);
        bb_put(&p->bb, c);
        emit_event(p, "chunk_read", chunk_id, -1, n);
        if (n < p->chunk_size)            /* short read means EOF */
            break;
    }

    /* Publish the final count so the writer knows when to stop. */
    pthread_mutex_lock(&p->results_mutex);
    p->total_chunks = (size_t)id;
    p->eof = 1;
    pthread_cond_signal(&p->results_cv);
    pthread_mutex_unlock(&p->results_mutex);

    for (int i = 0; i < p->started_workers; i++)
        bb_put(&p->bb, &poison_pill);
    return NULL;
}

/* ---- workers ----------------------------------------------------------- */

/* Publish a result for chunk id and wake the writer.
 * Locking: takes results_mutex. */
static void store_result(Pipeline *p, long id, const Result *r)
{
    pthread_mutex_lock(&p->results_mutex);
    p->results[(size_t)id % p->window_size] = *r;
    p->results[(size_t)id % p->window_size].ready = 1;
    /* Only the writer waits on results_cv, so signal is enough. */
    pthread_cond_signal(&p->results_cv);
    pthread_mutex_unlock(&p->results_mutex);
}

static void *worker_main(void *arg)
{
    WorkerArg *wa = arg;
    Pipeline *p = wa->p;

    emit_event(p, "worker_started", -1, wa->index, 0);
    for (;;) {
        Chunk *c = bb_get(&p->bb);
        Result r = { 0 };
        unsigned char *scratch;

        if (c->id == CHUNK_POISON)
            break;

        r.raw_len = c->len;
        scratch = c->id == p->fail_chunk ? NULL : malloc(RLE_MAX_ENCODED(c->len));
        if (!scratch) {
            /* Still publish a result so the writer is not left waiting. */
            r.error = PIPE_ERR_NOMEM;
            free(c->data);
        } else {
            const unsigned char *payload;
            pcc_pack_chunk(c->data, c->len, scratch, &r.method, &payload, &r.out_len);
            if (payload == scratch) {     /* RLE: keep the encoded buffer */
                r.payload = scratch;
                free(c->data);
            } else {                      /* RAW: hand the input buffer over */
                r.payload = c->data;
                free(scratch);
            }
        }
        p->per_worker[wa->index]++;       /* only this worker writes its slot */
        emit_event(p, "worker_finished", c->id, wa->index, c->len);
        store_result(p, c->id, &r);
        free(c);
    }
    return NULL;
}

/* ---- ordered writer (calling thread) ----------------------------------- */

static void run_writer(Pipeline *p)
{
    size_t next = 0;

    for (;;) {
        Result *slot = &p->results[next % p->window_size];
        Result r;
        int draining, written = 0;

        pthread_mutex_lock(&p->results_mutex);
        while (!slot->ready && !(p->eof && next == p->total_chunks))
            pthread_cond_wait(&p->results_cv, &p->results_mutex);
        if (!slot->ready) {               /* EOF and every chunk written */
            pthread_mutex_unlock(&p->results_mutex);
            break;
        }
        r = *slot;
        memset(slot, 0, sizeof *slot);
        if (r.error && !p->error)
            p->error = r.error;
        draining = p->error != 0;
        pthread_mutex_unlock(&p->results_mutex);

        /* File I/O happens outside the critical section. After an error we
         * keep collecting results (and freeing them) so nothing blocks. */
        if (!draining) {
            errno = 0;
            if (pcc_write_record(p->out, r.method, (uint32_t)r.raw_len,
                                 r.payload, (uint32_t)r.out_len) != 0)
                set_error(p, PIPE_ERR_WRITE, errno);
            else {
                p->out_bytes += PCC_RECORD_HDR + r.out_len;
                written = 1;
            }
        }
        free(r.payload);
        next++;
        pthread_mutex_lock(&p->results_mutex);
        p->window_inflight--;
        pthread_mutex_unlock(&p->results_mutex);
        sem_post(&p->window);             /* let the producer read one more */
        if (written)
            emit_event(p, "chunk_written", (long)(next - 1), -1, r.raw_len);
    }
}

/* ---- setup and teardown ------------------------------------------------ */

int pipeline_compress(Pipeline *p)
{
    pthread_t producer, *workers = NULL;
    WorkerArg *args = NULL;
    int rc = PIPE_ERR_NOMEM, have_bb = 0, have_window = 0, have_sync = 0;

    p->in_bytes = p->out_bytes = p->total_chunks = 0;
    p->error = p->eof = p->started_workers = p->sys_errno = 0;
    p->results = NULL;
    p->per_worker = NULL;
    p->window_inflight = 0;
    if (p->events)
        clock_gettime(CLOCK_MONOTONIC, &p->events_start);

    errno = 0;
    if (pcc_write_header(p->out) != 0) {
        p->sys_errno = errno;
        return PIPE_ERR_WRITE;
    }
    p->out_bytes = PCC_MAGIC_LEN;

    workers = calloc((size_t)p->nworkers, sizeof *workers);
    args = calloc((size_t)p->nworkers, sizeof *args);
    p->results = calloc(p->window_size, sizeof *p->results);
    p->per_worker = calloc((size_t)p->nworkers, sizeof *p->per_worker);
    if (!workers || !args || !p->results || !p->per_worker)
        goto out;
    if (bb_init(&p->bb, (size_t)p->nworkers) != 0)
        goto out;
    have_bb = 1;
    if (sem_init(&p->window, 0, (unsigned)p->window_size) != 0)
        goto out;
    have_window = 1;
    if (pthread_mutex_init(&p->results_mutex, NULL) != 0)
        goto out;
    if (pthread_cond_init(&p->results_cv, NULL) != 0) {
        pthread_mutex_destroy(&p->results_mutex);
        goto out;
    }
    have_sync = 1;

    for (int i = 0; i < p->nworkers; i++) {
        args[i] = (WorkerArg){ p, i };
        if (pthread_create(&workers[i], NULL, worker_main, &args[i]) != 0)
            break;
        p->started_workers++;
    }
    if (p->started_workers < p->nworkers ||
        pthread_create(&producer, NULL, producer_main, p) != 0) {
        /* Could not start every thread: stop the workers that did start. */
        for (int i = 0; i < p->started_workers; i++)
            bb_put(&p->bb, &poison_pill);
        for (int i = 0; i < p->started_workers; i++)
            pthread_join(workers[i], NULL);
        rc = PIPE_ERR_THREAD;
        goto out;
    }

    run_writer(p);

    pthread_join(producer, NULL);
    for (int i = 0; i < p->started_workers; i++)
        pthread_join(workers[i], NULL);
    rc = p->error;

    /* All threads are joined, so the end record needs no locking. A chunk
     * count above UINT32_MAX would need a 16 TiB input at the 4 KiB minimum. */
    if (rc == PIPE_OK) {
        errno = 0;
        if (pcc_write_end(p->out, (uint32_t)p->total_chunks, p->in_bytes) != 0) {
            p->sys_errno = errno;
            rc = PIPE_ERR_WRITE;
        } else {
            p->out_bytes += PCC_END_LEN;
        }
    }

out:
    if (have_sync) {
        pthread_cond_destroy(&p->results_cv);
        pthread_mutex_destroy(&p->results_mutex);
    }
    if (have_window)
        sem_destroy(&p->window);
    if (have_bb)
        bb_destroy(&p->bb);
    if (p->results) {                     /* only non-empty after an early exit */
        for (size_t i = 0; i < p->window_size; i++)
            free(p->results[i].payload);
        free(p->results);
        p->results = NULL;
    }
    free(workers);
    free(args);
    return rc;
}
