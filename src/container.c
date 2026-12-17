#include "container.h"
#include "rle.h"

#include <stdlib.h>
#include <string.h>

static void put_u32le(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v & 0xff);
    p[1] = (unsigned char)((v >> 8) & 0xff);
    p[2] = (unsigned char)((v >> 16) & 0xff);
    p[3] = (unsigned char)((v >> 24) & 0xff);
}

static uint32_t get_u32le(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int pcc_write_header(FILE *f)
{
    return fwrite(PCC_MAGIC, 1, PCC_MAGIC_LEN, f) == PCC_MAGIC_LEN ? 0 : PCC_ERR_IO;
}

int pcc_write_record(FILE *f, unsigned char method, uint32_t raw_len,
                     const unsigned char *payload, uint32_t payload_len)
{
    unsigned char hdr[PCC_RECORD_HDR];
    hdr[0] = method;
    put_u32le(hdr + 1, raw_len);
    put_u32le(hdr + 5, payload_len);
    if (fwrite(hdr, 1, sizeof hdr, f) != sizeof hdr)
        return PCC_ERR_IO;
    if (payload_len > 0 && fwrite(payload, 1, payload_len, f) != payload_len)
        return PCC_ERR_IO;
    return 0;
}

int pcc_write_end(FILE *f, uint32_t chunk_count, uint64_t total_bytes)
{
    unsigned char total[PCC_END_PAYLOAD];
    put_u32le(total, (uint32_t)(total_bytes & 0xffffffffu));
    put_u32le(total + 4, (uint32_t)(total_bytes >> 32));
    return pcc_write_record(f, PCC_METHOD_END, chunk_count, total, PCC_END_PAYLOAD);
}

void pcc_pack_chunk(const unsigned char *src, size_t n, unsigned char *scratch,
                    unsigned char *method, const unsigned char **payload,
                    size_t *payload_len)
{
    size_t enc = rle_encode(src, n, scratch);
    if (enc < n) {
        *method = PCC_METHOD_RLE;
        *payload = scratch;
        *payload_len = enc;
    } else {
        *method = PCC_METHOD_RAW;
        *payload = src;
        *payload_len = n;
    }
}

int pcc_read_header(FILE *f, const char **why)
{
    unsigned char m[PCC_MAGIC_LEN];
    size_t got = fread(m, 1, sizeof m, f);
    if (got != sizeof m) {
        *why = "file is shorter than the 4-byte header";
        return ferror(f) ? PCC_ERR_IO : PCC_ERR_CORRUPT;
    }
    *why = "not a .pcc file (bad magic)";
    return memcmp(m, PCC_MAGIC, PCC_MAGIC_LEN) == 0 ? PCC_OK : PCC_ERR_CORRUPT;
}

/* Set rec->why and return PCC_ERR_CORRUPT. */
static int corrupt(PccRecord *rec, const char *why)
{
    rec->why = why;
    return PCC_ERR_CORRUPT;
}

int pcc_read_record(FILE *f, PccRecord *rec)
{
    unsigned char hdr[PCC_RECORD_HDR];
    size_t got = fread(hdr, 1, sizeof hdr, f);

    rec->payload = NULL;
    rec->why = NULL;
    if (got == 0 && feof(f))
        return PCC_EOF;
    if (got != sizeof hdr)
        return ferror(f) ? PCC_ERR_IO : corrupt(rec, "truncated record header");

    rec->method = hdr[0];
    rec->raw_len = get_u32le(hdr + 1);
    rec->payload_len = get_u32le(hdr + 5);

    if (rec->method == PCC_METHOD_END) {
        unsigned char t[PCC_END_PAYLOAD];
        if (rec->payload_len != PCC_END_PAYLOAD)
            return corrupt(rec, "end record with the wrong payload_len");
        got = fread(t, 1, sizeof t, f);
        if (got != sizeof t)
            return ferror(f) ? PCC_ERR_IO : corrupt(rec, "truncated end record");
        rec->end_total = (uint64_t)get_u32le(t) | ((uint64_t)get_u32le(t + 4) << 32);
        if (fgetc(f) != EOF)
            return corrupt(rec, "extra bytes after the end record");
        return ferror(f) ? PCC_ERR_IO : PCC_END;
    }
    if (rec->raw_len == 0 || rec->raw_len > PCC_MAX_RAW_LEN)
        return corrupt(rec, "raw_len is 0 or larger than the biggest chunk");
    switch (rec->method) {
    case PCC_METHOD_RAW:
        if (rec->payload_len != rec->raw_len)
            return corrupt(rec, "RAW record whose payload_len differs from raw_len");
        break;
    case PCC_METHOD_RLE:
        /* Odd length or longer than worst case cannot be valid RLE. */
        if (rec->payload_len == 0 || rec->payload_len % 2 != 0 ||
            rec->payload_len > RLE_MAX_ENCODED((uint64_t)rec->raw_len))
            return corrupt(rec, "RLE payload_len is empty, odd or too large");
        break;
    default:
        return corrupt(rec, "unknown method byte");
    }

    rec->payload = malloc(rec->payload_len);
    if (!rec->payload)
        return PCC_ERR_IO;
    got = fread(rec->payload, 1, rec->payload_len, f);
    if (got != rec->payload_len) {
        int rc = ferror(f) ? PCC_ERR_IO
                           : corrupt(rec, "payload runs past the end of the file");
        free(rec->payload);
        rec->payload = NULL;
        return rc;
    }
    return PCC_OK;
}

int pcc_unpack_record(const PccRecord *rec, unsigned char *dst)
{
    size_t out = 0;
    if (rec->method == PCC_METHOD_RAW) {
        memcpy(dst, rec->payload, rec->raw_len);
        return PCC_OK;
    }
    if (rle_decode(rec->payload, rec->payload_len, dst, rec->raw_len, &out) != 0)
        return PCC_ERR_CORRUPT;
    return out == rec->raw_len ? PCC_OK : PCC_ERR_CORRUPT;
}
