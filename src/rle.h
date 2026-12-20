#ifndef PRESSLINE_RLE_H
#define PRESSLINE_RLE_H

#include <stddef.h>

/* Worst-case encoded size for n input bytes: every byte is its own run. */
#define RLE_MAX_ENCODED(n) (2 * (n))

/* Encode src[0..n) as (count, value) pairs into dst, which must hold
 * RLE_MAX_ENCODED(n) bytes. Returns the encoded length.
 * Locking: pure function, no shared state, safe from any thread. */
size_t rle_encode(const unsigned char *src, size_t n, unsigned char *dst);

/* Decode src[0..n) into dst, which holds dst_cap bytes. On success stores the
 * decoded length in *out_len and returns 0. Returns -1 if n is odd, a count is
 * zero, or the output would exceed dst_cap.
 * Locking: pure function, no shared state, safe from any thread. */
int rle_decode(const unsigned char *src, size_t n,
               unsigned char *dst, size_t dst_cap, size_t *out_len);

#endif
