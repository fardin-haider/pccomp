/* Unit tests for src/bounded_buffer.c (Phase 2). Run under `make tsan` too. */
#include "bounded_buffer.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

#define CHECK(cond) do { \
    if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } \
} while (0)

typedef struct Job {
    BoundedBuffer *bb;
    Chunk         *items;    /* items[first .. first+count) */
    long           first, count;
    long           got;      /* consumer: items received (excluding pills) */
    long           last_id;  /* consumer: last id seen, for FIFO check */
    int            in_order; /* consumer: 1 while ids arrived in order */
    unsigned char *seen;     /* shared: seen[id] counts receipts (one writer per id) */
} Job;

static void *producer(void *arg)
{
    Job *j = arg;
    for (long i = 0; i < j->count; i++)
        bb_put(j->bb, &j->items[j->first + i]);
    return NULL;
}

static void *consumer(void *arg)
{
    Job *j = arg;
    for (;;) {
        Chunk *c = bb_get(j->bb);
        if (c->id == CHUNK_POISON)
            break;
        if (c->id != j->last_id + 1)
            j->in_order = 0;
        j->last_id = c->id;
        /* Each id is handed to exactly one consumer, so this increment has a
         * single writer; tsan would flag it if the buffer ever duplicated. */
        j->seen[c->id]++;
        j->got++;
    }
    return NULL;
}

/* np producers and nc consumers push `total` items through a buffer of
 * `cap` slots. Checks every item arrives exactly once, and in FIFO order
 * when there is a single producer and a single consumer. */
static void run(const char *name, size_t cap, int np, int nc, long total)
{
    BoundedBuffer bb;
    Chunk *items = calloc((size_t)total, sizeof *items);
    Chunk *pills = calloc((size_t)nc, sizeof *pills);
    unsigned char *seen = calloc((size_t)total, 1);
    pthread_t pt[16], ct[16];
    Job pj[16], cj[16];
    long sum = 0, per = total / np;
    int ok = 1;

    CHECK(bb_init(&bb, cap) == 0);
    for (long i = 0; i < total; i++)
        items[i].id = i;
    for (int i = 0; i < nc; i++)
        pills[i].id = CHUNK_POISON;

    for (int i = 0; i < nc; i++) {
        cj[i] = (Job){ .bb = &bb, .last_id = -1, .in_order = 1, .seen = seen };
        pthread_create(&ct[i], NULL, consumer, &cj[i]);
    }
    for (int i = 0; i < np; i++) {
        pj[i] = (Job){ .bb = &bb, .items = items, .first = i * per,
                       .count = i == np - 1 ? total - i * per : per };
        pthread_create(&pt[i], NULL, producer, &pj[i]);
    }
    for (int i = 0; i < np; i++)
        pthread_join(pt[i], NULL);
    for (int i = 0; i < nc; i++)        /* one pill per consumer */
        bb_put(&bb, &pills[i]);
    for (int i = 0; i < nc; i++) {
        pthread_join(ct[i], NULL);
        sum += cj[i].got;
    }

    for (long i = 0; i < total; i++)
        if (seen[i] != 1)
            ok = 0;
    CHECK(sum == total);
    CHECK(ok);
    if (np == 1 && nc == 1)
        CHECK(cj[0].in_order && cj[0].last_id == total - 1);
    printf("  ok  %-34s cap=%-3zu P=%d C=%d items=%ld\n", name, cap, np, nc, total);

    bb_destroy(&bb);
    free(items);
    free(pills);
    free(seen);
}

int main(void)
{
    BoundedBuffer bb;
    Chunk a = { .id = 1 }, b = { .id = 2 };

    /* Single-threaded basics. */
    CHECK(bb_init(&bb, 0) == -1);
    CHECK(bb_init(&bb, 2) == 0);
    bb_put(&bb, &a);
    bb_put(&bb, &b);
    CHECK(bb_get(&bb) == &a);
    CHECK(bb_get(&bb) == &b);
    bb_put(&bb, &b);                      /* wraps around the ring */
    CHECK(bb_get(&bb) == &b);
    bb_destroy(&bb);
    printf("  ok  single-thread put/get and wrap-around\n");

    run("1 producer, 1 consumer, FIFO", 8, 1, 1, 10000);
    run("capacity 1", 1, 1, 1, 10000);
    run("capacity 1, many threads", 1, 4, 4, 10000);
    run("many producers and consumers", 4, 4, 8, 100000);
    run("more consumers than slots", 2, 2, 16, 50000);

    if (failures) {
        printf("test_bounded_buffer: %d FAILED\n", failures);
        return 1;
    }
    printf("test_bounded_buffer: all passed\n");
    return 0;
}
