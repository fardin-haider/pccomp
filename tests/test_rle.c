/* Unit tests for src/rle.c and the RAW fallback in src/container.c. */
#include "container.h"
#include "rle.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

#define CHECK(cond) do { \
    if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } \
} while (0)

static void roundtrip(const char *name, const unsigned char *src, size_t n)
{
    unsigned char *enc = malloc(RLE_MAX_ENCODED(n) + 1);
    unsigned char *dec = malloc(n + 1);
    size_t elen = rle_encode(src, n, enc), dlen = 0;

    CHECK(elen <= RLE_MAX_ENCODED(n));
    CHECK(elen % 2 == 0);
    CHECK(rle_decode(enc, elen, dec, n, &dlen) == 0);
    CHECK(dlen == n);
    CHECK(n == 0 || memcmp(src, dec, n) == 0);
    printf("  ok  %-26s %7zu -> %7zu bytes\n", name, n, elen);
    free(enc);
    free(dec);
}

int main(void)
{
    enum { BIG = 1 << 20 };
    unsigned char *buf = calloc(BIG, 1), enc[16], dec[16];
    size_t elen, dlen;

    /* Edge cases. */
    roundtrip("empty", buf, 0);
    buf[0] = 'x';
    roundtrip("one byte", buf, 1);

    memset(buf, 'a', 255);
    elen = rle_encode(buf, 255, enc);
    CHECK(elen == 2 && enc[0] == 255 && enc[1] == 'a');
    roundtrip("run of 255", buf, 255);

    memset(buf, 'a', 256);
    elen = rle_encode(buf, 256, enc);
    CHECK(elen == 4 && enc[0] == 255 && enc[2] == 1 && enc[3] == 'a');
    roundtrip("run of 256", buf, 256);

    for (int i = 0; i < 256; i++)
        buf[i] = (unsigned char)i;
    elen = rle_encode(buf, 256, buf + 256);
    CHECK(elen == 512);                              /* worst case 2n */
    roundtrip("all 256 byte values", buf, 256);

    memset(buf, 0, BIG);
    roundtrip("1 MiB zeros", buf, BIG);

    srand(323);
    for (size_t i = 0; i < BIG; i++)
        buf[i] = (unsigned char)rand();
    roundtrip("1 MiB pseudo-random", buf, BIG);

    for (size_t i = 0; i < BIG; i++)
        buf[i] = (unsigned char)((i / 7) % 3);       /* short runs */
    roundtrip("1 MiB short runs", buf, BIG);

    /* Decoder rejects malformed input. */
    enc[0] = 3; enc[1] = 'a'; enc[2] = 2;
    CHECK(rle_decode(enc, 3, dec, sizeof dec, &dlen) == -1);   /* odd length */
    enc[0] = 0; enc[1] = 'a';
    CHECK(rle_decode(enc, 2, dec, sizeof dec, &dlen) == -1);   /* zero count */
    enc[0] = 10; enc[1] = 'a';
    CHECK(rle_decode(enc, 2, dec, 9, &dlen) == -1);            /* too long */
    CHECK(rle_decode(enc, 2, dec, 10, &dlen) == 0 && dlen == 10);
    printf("  ok  decoder rejects odd length, zero count, overflow\n");

    /* RAW fallback: RLE is used only when it is strictly smaller. */
    {
        unsigned char method, scratch[RLE_MAX_ENCODED(256)];
        const unsigned char *payload;
        size_t plen;

        for (int i = 0; i < 256; i++)
            buf[i] = (unsigned char)i;
        pcc_pack_chunk(buf, 256, scratch, &method, &payload, &plen);
        CHECK(method == PCC_METHOD_RAW && plen == 256 && payload == buf);

        memset(buf, 7, 256);
        pcc_pack_chunk(buf, 256, scratch, &method, &payload, &plen);
        CHECK(method == PCC_METHOD_RLE && plen == 4);

        buf[0] = 1; buf[1] = 1;                      /* RLE size == raw size */
        pcc_pack_chunk(buf, 2, scratch, &method, &payload, &plen);
        CHECK(method == PCC_METHOD_RAW && plen == 2);
        printf("  ok  RAW fallback when RLE is not smaller\n");
    }

    free(buf);
    if (failures) {
        printf("test_rle: %d FAILED\n", failures);
        return 1;
    }
    printf("test_rle: all passed\n");
    return 0;
}
