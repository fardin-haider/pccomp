#ifndef PCCOMP_CONTAINER_H
#define PCCOMP_CONTAINER_H

/* .pcc container format, see docs/ARCHITECTURE.md §5. */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define PCC_MAGIC        "PCC1"
#define PCC_MAGIC_LEN    4
#define PCC_RECORD_HDR   9          /* method(1) + raw_len(4) + payload_len(4) */
#define PCC_METHOD_RAW   0
#define PCC_METHOD_RLE   1
/* Largest chunk the CLI allows (-c 65536 KiB). Records claiming more are corrupt. */
#define PCC_MAX_RAW_LEN  ((uint32_t)65536 * 1024)

/* Return codes for the read side. */
enum { PCC_OK = 0, PCC_EOF = 1, PCC_ERR_IO = -1, PCC_ERR_CORRUPT = -2 };

typedef struct PccRecord {
    unsigned char  method;
    uint32_t       raw_len;
    uint32_t       payload_len;
    unsigned char *payload;        /* malloc'd by pcc_read_record, caller frees */
} PccRecord;

/* Write the 4-byte magic. Returns 0 or PCC_ERR_IO.
 * Locking: caller must be the only thread writing to f. */
int pcc_write_header(FILE *f);

/* Write one record (header + payload). Returns 0 or PCC_ERR_IO.
 * Locking: caller must be the only thread writing to f. */
int pcc_write_record(FILE *f, unsigned char method, uint32_t raw_len,
                     const unsigned char *payload, uint32_t payload_len);

/* Compress one chunk: RLE into scratch (RLE_MAX_ENCODED(n) bytes), falling
 * back to RAW when RLE is not smaller. Sets *method, *payload (points into
 * scratch or src) and *payload_len.
 * Locking: pure function, safe from any thread with its own scratch buffer. */
void pcc_pack_chunk(const unsigned char *src, size_t n, unsigned char *scratch,
                    unsigned char *method, const unsigned char **payload,
                    size_t *payload_len);

/* Read and check the magic. Returns PCC_OK, PCC_ERR_IO or PCC_ERR_CORRUPT.
 * Locking: caller must be the only thread reading f. */
int pcc_read_header(FILE *f);

/* Read the next record and validate its header fields. Returns PCC_OK,
 * PCC_EOF (clean end of file), PCC_ERR_IO or PCC_ERR_CORRUPT.
 * Locking: caller must be the only thread reading f. */
int pcc_read_record(FILE *f, PccRecord *rec);

/* Expand a record's payload into dst (rec->raw_len bytes). Returns PCC_OK or
 * PCC_ERR_CORRUPT if the payload does not decode to exactly raw_len bytes.
 * Locking: pure function, safe from any thread. */
int pcc_unpack_record(const PccRecord *rec, unsigned char *dst);

#endif
