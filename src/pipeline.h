#ifndef PRESSLINE_PIPELINE_H
#define PRESSLINE_PIPELINE_H

/* Threaded compression pipeline (docs/ARCHITECTURE.md §3, Phase 3):
 *   producer thread -> bounded buffer -> N worker threads -> results ring
 *   -> ordered writer (the calling thread).
 * Output is byte-identical to the single-threaded baseline for any N. */

#include "bounded_buffer.h"

#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <time.h>

/* Return codes of pipeline_compress. READ/WRITE errors also set Pipeline.sys_errno. */
enum { PIPE_OK = 0, PIPE_ERR_READ = 1, PIPE_ERR_WRITE = 2, PIPE_ERR_NOMEM = 3,
       PIPE_ERR_THREAD = 4 };

typedef struct Result {
    int            ready;   /* 0/1, guarded by results_mutex */
    int            error;   /* 0 ok, else a PIPE_ERR_* code   */
    unsigned char  method;  /* PCC_METHOD_RAW or PCC_METHOD_RLE */
    size_t         raw_len; /* original chunk length          */
    size_t         out_len; /* payload length                 */
    unsigned char *payload; /* malloc'd, freed by the writer  */
} Result;

typedef struct Pipeline {
    /* Set by the caller before pipeline_compress. */
    FILE          *in;
    FILE          *out;
    size_t         chunk_size;
    int            nworkers;        /* 1..64 */
    size_t         window_size;     /* W >= 1: max chunks read but not yet written */
    long           fail_chunk;      /* tests only: this chunk id fails; -1 = never */
    int            events;          /* emit pipeline events to stderr */

    /* Filled in by pipeline_compress (valid after it returns). */
    size_t         in_bytes, out_bytes, total_chunks;
    size_t        *per_worker;      /* chunks handled by each worker, nworkers long */

    /* Internal state. */
    BoundedBuffer  bb;              /* capacity = nworkers slots */
    sem_t          window;          /* initial W; producer waits, writer posts */
    Result        *results;         /* ring of W slots, chunk id -> id % W */
    pthread_mutex_t results_mutex;  /* guards results[], error, eof, total_chunks */
    pthread_cond_t  results_cv;     /* signalled when a result is ready or at EOF */
    int            error;           /* first PIPE_ERR_* seen, 0 = none */
    int            sys_errno;       /* errno that went with the first error */
    int            eof;             /* producer finished: total_chunks is final */
    int            started_workers;
    size_t         window_inflight; /* guarded by results_mutex */
    struct timespec events_start;
} Pipeline;

/* Run the whole compression: write the header and one record per chunk of
 * p->in to p->out, in order. Starts the producer and p->nworkers workers and
 * acts as the ordered writer in the calling thread; joins every thread
 * before returning. Returns PIPE_OK or the first PIPE_ERR_* code. The caller
 * frees p->per_worker.
 * Locking: call from one thread; p must not be shared with other callers. */
int pipeline_compress(Pipeline *p);

#endif
