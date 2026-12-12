/*
 * page.h - page size, page types, on-disk byte order and data-page layout.
 *
 * Every on-disk integer is little-endian and is read and written byte by byte
 * with the helpers below. Never cast a struct onto a page buffer: struct
 * padding and host byte order would then leak into the file format.
 */
#ifndef WAVESTORE_PAGE_H
#define WAVESTORE_PAGE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "wavestore/status.h"

/* The single place where the page size is defined (docs/design.md, section 3). */
#define WS_PAGE_SIZE 8192u

typedef uint32_t ws_page_id;

/* Page 0 is always the meta page, so 0 can never be a valid child or data page. */
#define WS_NO_PAGE 0u

/* Value of the first byte of a page, except the meta page, which starts with its magic. */
enum ws_page_type { WS_PAGE_DATA = 1, WS_PAGE_LEAF = 2, WS_PAGE_INTERNAL = 3 };

/* ---------- little-endian helpers ---------- */

static inline void ws_put_u16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static inline uint16_t ws_get_u16(const uint8_t *p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}

static inline void ws_put_u32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

static inline uint32_t ws_get_u32(const uint8_t *p) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        v |= (uint32_t)p[i] << (8 * i);
    }
    return v;
}

static inline void ws_put_u64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

static inline uint64_t ws_get_u64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) {
        v |= (uint64_t)p[i] << (8 * i);
    }
    return v;
}

/* Signed values are stored as their two's-complement bit pattern. */
static inline void ws_put_i32(uint8_t *p, int32_t v) {
    ws_put_u32(p, (uint32_t)v);
}

static inline int32_t ws_get_i32(const uint8_t *p) {
    uint32_t u = ws_get_u32(p);
    /* Defined conversion back to signed: no implementation-defined cast. */
    return u <= (uint32_t)INT32_MAX ? (int32_t)u : -(int32_t)(~u) - 1;
}

static inline void ws_put_i64(uint8_t *p, int64_t v) {
    ws_put_u64(p, (uint64_t)v);
}

static inline int64_t ws_get_i64(const uint8_t *p) {
    uint64_t u = ws_get_u64(p);
    return u <= (uint64_t)INT64_MAX ? (int64_t)u : -(int64_t)(~u) - 1;
}

/* ---------- checksum ---------- */

/* CRC-32 (IEEE). ws_crc32("123456789", 9) == 0xCBF43926. */
uint32_t ws_crc32(const uint8_t *data, size_t len);

/* ---------- data page (docs/design.md, section 3.2) ---------- */

#define WS_DP_TYPE 0
#define WS_DP_SERIES 4
#define WS_DP_START 8
#define WS_DP_COUNT 16
#define WS_DP_PAYLOAD_LEN 20
#define WS_DP_CRC 24
#define WS_DP_PAYLOAD 48
#define WS_DP_PAYLOAD_CAP (WS_PAGE_SIZE - WS_DP_PAYLOAD) /* 8144 bytes */

typedef struct ws_data_header {
    uint32_t series;
    uint64_t start;         /* index of the first sample of the block */
    uint32_t count;         /* number of samples in the block */
    uint32_t payload_len;   /* encoded bytes */
    const uint8_t *payload; /* points into the page buffer */
} ws_data_header;

/*
 * Formats `page` (WS_PAGE_SIZE bytes) as a data page holding an encoded
 * payload of payload_len <= WS_DP_PAYLOAD_CAP bytes, and stamps its CRC.
 */
void ws_data_page_write(uint8_t *page, uint32_t series, uint64_t start, uint32_t count,
                        const uint8_t *payload, uint32_t payload_len);

/*
 * Parses and validates a data page: page type, length limits and CRC.
 * On success fills *hdr, whose payload pointer aliases `page`.
 * Returns WS_ERR_CORRUPT if any check fails.
 */
ws_status ws_data_page_read(const uint8_t *page, ws_data_header *hdr);

/*
 * Like ws_data_page_read but without the CRC, for a page whose CRC was
 * already verified when it was read from the file (see ws_bp_is_checked).
 * Type and lengths are still checked, so a bad header is never trusted.
 */
ws_status ws_data_page_parse(const uint8_t *page, ws_data_header *hdr);

#endif /* WAVESTORE_PAGE_H */
