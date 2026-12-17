/* Unit tests for src/container.c (Phase 5): header and record parsing,
 * the end record, and every rejection rule in docs/ARCHITECTURE.md §5. */
#include "container.h"
#include "rle.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

#define CHECK(cond) do { \
    if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } \
} while (0)

#define OK(name) printf("  ok  %s\n", name)

/* A temporary file holding n bytes, positioned at the start. */
static FILE *file_with(const void *data, size_t n)
{
    FILE *f = tmpfile();
    if (n)
        fwrite(data, 1, n, f);
    rewind(f);
    return f;
}

/* Build "method raw_len payload_len payload" (little-endian) into buf. */
static size_t record(unsigned char *buf, unsigned method, uint32_t raw_len,
                     uint32_t payload_len, const void *payload, size_t n)
{
    buf[0] = (unsigned char)method;
    for (int b = 0; b < 4; b++) {
        buf[1 + b] = (unsigned char)(raw_len >> (8 * b));
        buf[5 + b] = (unsigned char)(payload_len >> (8 * b));
    }
    if (n)
        memcpy(buf + PCC_RECORD_HDR, payload, n);
    return PCC_RECORD_HDR + n;
}

/* Read one record from bytes; returns the rc and frees any payload. */
static int read_one(const unsigned char *bytes, size_t n, PccRecord *rec)
{
    FILE *f = file_with(bytes, n);
    int rc = pcc_read_record(f, rec);
    fclose(f);
    return rc;
}

/* Expect pcc_read_record to reject bytes as corrupt, with a reason. */
static void expect_corrupt(const char *name, const unsigned char *bytes, size_t n)
{
    PccRecord rec;
    int rc = read_one(bytes, n, &rec);
    CHECK(rc == PCC_ERR_CORRUPT);
    CHECK(rc != PCC_ERR_CORRUPT || rec.why != NULL);
    CHECK(rec.payload == NULL);
    if (rc == PCC_ERR_CORRUPT && rec.why)
        printf("  ok  rejects %-30s (%s)\n", name, rec.why);
    free(rec.payload);
}

/* Expect the record to parse but fail to unpack (bad RLE content). */
static void expect_bad_rle(const char *name, uint32_t raw_len, const unsigned char *pairs,
                           size_t n)
{
    unsigned char buf[64], dst[64];
    PccRecord rec;
    size_t len = record(buf, PCC_METHOD_RLE, raw_len, (uint32_t)n, pairs, n);
    int rc = read_one(buf, len, &rec);
    CHECK(rc == PCC_OK);
    if (rc == PCC_OK) {
        CHECK(pcc_unpack_record(&rec, dst) == PCC_ERR_CORRUPT);
        printf("  ok  rejects %-30s (decode check)\n", name);
    }
    free(rec.payload);
}

static void test_header(void)
{
    const char *why = NULL;
    FILE *f;

    f = file_with(PCC_MAGIC, PCC_MAGIC_LEN);
    CHECK(pcc_read_header(f, &why) == PCC_OK);
    fclose(f);

    f = file_with("PCC1", 4);
    CHECK(pcc_read_header(f, &why) == PCC_ERR_CORRUPT && why);
    fclose(f);
    f = file_with("NOPE", 4);
    CHECK(pcc_read_header(f, &why) == PCC_ERR_CORRUPT && why);
    fclose(f);
    f = file_with("PC", 2);
    CHECK(pcc_read_header(f, &why) == PCC_ERR_CORRUPT && why);
    fclose(f);
    f = file_with("", 0);
    CHECK(pcc_read_header(f, &why) == PCC_ERR_CORRUPT && why);
    fclose(f);
    OK("header: good magic, v1 magic, bad magic, short file, empty file");
}

static void test_round_trip(void)
{
    unsigned char raw[300], dst[300];
    unsigned char rle[] = { 255, 'a', 45, 'b' };      /* 300 bytes */
    PccRecord rec;
    FILE *f = tmpfile();

    for (int i = 0; i < 300; i++)
        raw[i] = (unsigned char)(i * 7);
    CHECK(pcc_write_header(f) == 0);
    CHECK(pcc_write_record(f, PCC_METHOD_RAW, 300, raw, 300) == 0);
    CHECK(pcc_write_record(f, PCC_METHOD_RLE, 300, rle, sizeof rle) == 0);
    /* total_bytes above 4 GiB checks the high 32 bits of the uint64. */
    CHECK(pcc_write_end(f, 2, ((uint64_t)1 << 33) + 600) == 0);
    rewind(f);

    {
        const char *why;
        CHECK(pcc_read_header(f, &why) == PCC_OK);
    }
    CHECK(pcc_read_record(f, &rec) == PCC_OK);
    CHECK(rec.method == PCC_METHOD_RAW && rec.raw_len == 300 && rec.payload_len == 300);
    CHECK(pcc_unpack_record(&rec, dst) == PCC_OK && memcmp(dst, raw, 300) == 0);
    free(rec.payload);

    CHECK(pcc_read_record(f, &rec) == PCC_OK);
    CHECK(rec.method == PCC_METHOD_RLE && rec.raw_len == 300 && rec.payload_len == 4);
    CHECK(pcc_unpack_record(&rec, dst) == PCC_OK);
    CHECK(dst[0] == 'a' && dst[254] == 'a' && dst[255] == 'b' && dst[299] == 'b');
    free(rec.payload);

    CHECK(pcc_read_record(f, &rec) == PCC_END);
    CHECK(rec.raw_len == 2 && rec.end_total == ((uint64_t)1 << 33) + 600);
    CHECK(rec.payload == NULL);
    fclose(f);
    OK("write/read round trip: RAW, RLE, end record (64-bit total)");

    CHECK(read_one(NULL, 0, &rec) == PCC_EOF);
    OK("empty stream after the header reads as PCC_EOF");
}

static void test_rejections(void)
{
    unsigned char buf[64], end[8] = { 0 }, pay[8] = {'a','b','c','d','e','f','g','h'};
    size_t n;

    n = record(buf, PCC_METHOD_RAW, 8, 8, pay, 8);
    expect_corrupt("truncated header (5 bytes)", buf, 5);
    expect_corrupt("truncated RAW payload", buf, n - 3);

    n = record(buf, PCC_METHOD_RAW, 8, 9, pay, 8);
    expect_corrupt("RAW payload_len != raw_len", buf, n);
    n = record(buf, PCC_METHOD_RAW, 0, 0, NULL, 0);
    expect_corrupt("raw_len 0", buf, n);
    n = record(buf, PCC_METHOD_RAW, PCC_MAX_RAW_LEN + 1, 8, pay, 8);
    expect_corrupt("raw_len above the max chunk", buf, n);

    n = record(buf, PCC_METHOD_RLE, 2, 6, "\1a\1b\1c", 6);
    expect_corrupt("RLE payload_len too large", buf, n);
    n = record(buf, PCC_METHOD_RLE, 4, 3, "\4ax", 3);
    expect_corrupt("RLE odd payload_len", buf, n);
    n = record(buf, PCC_METHOD_RLE, 4, 0, NULL, 0);
    expect_corrupt("RLE empty payload", buf, n);
    /* payload_len huge but plausible for raw_len: data simply is not there. */
    n = record(buf, PCC_METHOD_RLE, 1000000, 2000000, "\4a", 2);
    expect_corrupt("payload_len past end of file", buf, n);

    n = record(buf, 7, 1, 1, "a", 1);
    expect_corrupt("unknown method 7", buf, n);
    n = record(buf, 2, 1, 1, "a", 1);
    expect_corrupt("unknown method 2", buf, n);

    n = record(buf, PCC_METHOD_END, 0, 4, end, 4);
    expect_corrupt("end record payload_len 4", buf, n);
    n = record(buf, PCC_METHOD_END, 0, 8, end, 8);
    expect_corrupt("truncated end record", buf, n - 1);
    buf[n] = 'x';
    expect_corrupt("bytes after end record", buf, n + 1);

    expect_bad_rle("zero RLE count", 4, (const unsigned char *)"\0a\4a", 4);
    expect_bad_rle("RLE decodes too short", 4, (const unsigned char *)"\3a", 2);
    expect_bad_rle("RLE decodes too long", 4, (const unsigned char *)"\3a\2b", 4);
}

static void test_write_errors(void)
{
    FILE *f = fopen("/dev/full", "wb");
    unsigned char pay[16] = { 0 };
    if (!f) {
        printf("  --  /dev/full missing, write-error test skipped\n");
        return;
    }
    setvbuf(f, NULL, _IONBF, 0);
    CHECK(pcc_write_header(f) == PCC_ERR_IO);
    CHECK(pcc_write_record(f, PCC_METHOD_RAW, 16, pay, 16) == PCC_ERR_IO);
    CHECK(pcc_write_end(f, 1, 16) == PCC_ERR_IO);
    fclose(f);
    OK("write errors (/dev/full) return PCC_ERR_IO");
}

int main(void)
{
    test_header();
    test_round_trip();
    test_rejections();
    test_write_errors();
    if (failures) {
        printf("test_container: %d FAILED\n", failures);
        return 1;
    }
    printf("test_container: all passed\n");
    return 0;
}
