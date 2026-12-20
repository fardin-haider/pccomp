#ifndef PRESSLINE_BOUNDED_BUFFER_H
#define PRESSLINE_BOUNDED_BUFFER_H

/* Producer-consumer bounded buffer (docs/ARCHITECTURE.md §3.3, §4).
 * Classic textbook solution: `empty` counts free slots, `full` counts filled
 * slots, and `mutex` guards the slot array and the in/out indices. */

#include <pthread.h>
#include <semaphore.h>
#include <stddef.h>

#define CHUNK_POISON (-1L)          /* Chunk.id of a poison pill */

typedef struct Chunk {
    long           id;     /* sequence number, CHUNK_POISON = poison pill */
    size_t         len;    /* valid bytes in data */
    unsigned char *data;   /* raw input bytes (malloc'd), NULL for a pill */
} Chunk;

typedef struct BoundedBuffer {
    Chunk         **slots;
    size_t          capacity, in, out, count;
    sem_t           empty, full;
    pthread_mutex_t mutex;
} BoundedBuffer;

/* Set up an empty buffer with `capacity` slots (>= 1). Returns 0, or -1 on
 * failure (nothing left to destroy).
 * Locking: not thread-safe; call before any thread uses the buffer. */
int bb_init(BoundedBuffer *bb, size_t capacity);

/* Insert c at the tail. Blocks on `empty` while the buffer is full, then
 * takes `mutex` to update the slot array, then posts `full`.
 * Locking: safe from any number of producer threads. */
void bb_put(BoundedBuffer *bb, Chunk *c);

/* Remove and return the head. Blocks on `full` while the buffer is empty,
 * then takes `mutex`, then posts `empty`.
 * Locking: safe from any number of consumer threads. */
Chunk *bb_get(BoundedBuffer *bb);

/* Return the current number of queued chunks. */
size_t bb_count(BoundedBuffer *bb);

/* Free the slot array and destroy the semaphores and mutex. Chunks still in
 * the buffer are not freed.
 * Locking: not thread-safe; call after every thread using it has been joined. */
void bb_destroy(BoundedBuffer *bb);

#endif
