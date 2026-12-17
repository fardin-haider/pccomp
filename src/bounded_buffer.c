#include "bounded_buffer.h"

#include <errno.h>
#include <stdlib.h>

/* sem_wait can return early with EINTR if a signal arrives; just retry. */
static void sem_wait_retry(sem_t *s)
{
    while (sem_wait(s) != 0 && errno == EINTR)
        ;
}

int bb_init(BoundedBuffer *bb, size_t capacity)
{
    if (capacity == 0)
        return -1;
    bb->slots = calloc(capacity, sizeof *bb->slots);
    if (!bb->slots)
        return -1;
    bb->capacity = capacity;
    bb->in = bb->out = 0;
    bb->count = 0;
    if (sem_init(&bb->empty, 0, (unsigned)capacity) != 0)
        goto fail_slots;
    if (sem_init(&bb->full, 0, 0) != 0)
        goto fail_empty;
    if (pthread_mutex_init(&bb->mutex, NULL) != 0)
        goto fail_full;
    return 0;

fail_full:
    sem_destroy(&bb->full);
fail_empty:
    sem_destroy(&bb->empty);
fail_slots:
    free(bb->slots);
    bb->slots = NULL;
    return -1;
}

void bb_put(BoundedBuffer *bb, Chunk *c)
{
    sem_wait_retry(&bb->empty);            /* wait for a free slot */
    pthread_mutex_lock(&bb->mutex);        /* enter critical section */
    bb->slots[bb->in] = c;
    bb->in = (bb->in + 1) % bb->capacity;
    bb->count++;
    pthread_mutex_unlock(&bb->mutex);
    sem_post(&bb->full);                   /* one more filled slot */
}

Chunk *bb_get(BoundedBuffer *bb)
{
    Chunk *c;
    sem_wait_retry(&bb->full);             /* wait for a filled slot */
    pthread_mutex_lock(&bb->mutex);
    c = bb->slots[bb->out];
    bb->slots[bb->out] = NULL;
    bb->out = (bb->out + 1) % bb->capacity;
    bb->count--;
    pthread_mutex_unlock(&bb->mutex);
    sem_post(&bb->empty);                  /* one more free slot */
    return c;
}

size_t bb_count(BoundedBuffer *bb)
{
    size_t count;
    pthread_mutex_lock(&bb->mutex);
    count = bb->count;
    pthread_mutex_unlock(&bb->mutex);
    return count;
}

void bb_destroy(BoundedBuffer *bb)
{
    pthread_mutex_destroy(&bb->mutex);
    sem_destroy(&bb->full);
    sem_destroy(&bb->empty);
    free(bb->slots);
    bb->slots = NULL;
}
