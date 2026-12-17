#include "rle.h"

size_t rle_encode(const unsigned char *src, size_t n, unsigned char *dst)
{
    size_t i = 0, o = 0;
    while (i < n) {
        unsigned char v = src[i];
        size_t run = 1;
        while (i + run < n && src[i + run] == v && run < 255)
            run++;
        dst[o++] = (unsigned char)run;
        dst[o++] = v;
        i += run;
    }
    return o;
}

int rle_decode(const unsigned char *src, size_t n,
               unsigned char *dst, size_t dst_cap, size_t *out_len)
{
    size_t o = 0;
    if (n % 2 != 0)
        return -1;
    for (size_t i = 0; i < n; i += 2) {
        size_t count = src[i];
        unsigned char v = src[i + 1];
        if (count == 0 || count > dst_cap - o)
            return -1;
        for (size_t k = 0; k < count; k++)
            dst[o++] = v;
    }
    *out_len = o;
    return 0;
}
