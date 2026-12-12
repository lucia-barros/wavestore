/*
 * test_storage.c - tests for the page format, the pager and the buffer pool.
 */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "unity.h"

#include "bufpool.h"
#include "codec.h"
#include "page.h"
#include "pager.h"
#include "test_util.h"

static char path[64];

void setUp(void) {
    snprintf(path, sizeof path, "test_storage_%ld.wsdb", (long)getpid());
}

void tearDown(void) {
    remove(path);
}

/* Fills a page with a pattern derived from (id, version) so contents are checkable. */
static void fill_page(uint8_t *buf, ws_page_id id, uint32_t version) {
    for (size_t i = 0; i < WS_PAGE_SIZE; i += 8) {
        ws_put_u32(buf + i, id);
        ws_put_u32(buf + i + 4, version);
    }
}

static void assert_page(const uint8_t *buf, ws_page_id id, uint32_t version) {
    uint8_t expect[WS_PAGE_SIZE];
    fill_page(expect, id, version);
    TEST_ASSERT_EQUAL_MEMORY(expect, buf, WS_PAGE_SIZE);
}

/* ---------- byte order and checksum ---------- */

static void test_little_endian_helpers(void) {
    uint8_t b[8];
    ws_put_u32(b, 0x11223344u);
    TEST_ASSERT_EQUAL_HEX8(0x44, b[0]);
    TEST_ASSERT_EQUAL_HEX8(0x11, b[3]);
    TEST_ASSERT_EQUAL_HEX32(0x11223344u, ws_get_u32(b));
    ws_put_u64(b, 0x0102030405060708ULL);
    TEST_ASSERT_EQUAL_HEX8(0x08, b[0]);
    TEST_ASSERT_EQUAL_HEX64(0x0102030405060708ULL, ws_get_u64(b));
    int32_t s32[] = {0, 1, -1, INT32_MIN, INT32_MAX};
    for (size_t i = 0; i < 5; i++) {
        ws_put_i32(b, s32[i]);
        TEST_ASSERT_EQUAL_INT32(s32[i], ws_get_i32(b));
    }
    int64_t s64[] = {0, -1, INT64_MIN, INT64_MAX};
    for (size_t i = 0; i < 4; i++) {
        ws_put_i64(b, s64[i]);
        TEST_ASSERT_EQUAL_INT64(s64[i], ws_get_i64(b));
    }
}

static void test_crc32_known_value(void) {
    const uint8_t check[] = "123456789";
    TEST_ASSERT_EQUAL_HEX32(0xCBF43926u, ws_crc32(check, 9));
    TEST_ASSERT_EQUAL_HEX32(0x00000000u, ws_crc32(check, 0));
}

/* ---------- data page ---------- */

static void test_data_page_round_trip_and_corruption(void) {
    int32_t x[100];
    for (int i = 0; i < 100; i++) {
        x[i] = 1000 + (i % 7) - 3;
    }
    uint8_t payload[WS_DP_PAYLOAD_CAP];
    size_t len;
    TEST_ASSERT_EQUAL_size_t(100, ws_codec_encode(x, 100, payload, sizeof payload, &len));
    uint8_t page[WS_PAGE_SIZE];
    ws_data_page_write(page, 7, 123456789012ULL, 100, payload, (uint32_t)len);

    ws_data_header h;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_data_page_read(page, &h));
    TEST_ASSERT_EQUAL_UINT32(7, h.series);
    TEST_ASSERT_EQUAL_UINT64(123456789012ULL, h.start);
    TEST_ASSERT_EQUAL_UINT32(100, h.count);
    int32_t back[100];
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_codec_decode(h.payload, h.payload_len, h.count, back));
    TEST_ASSERT_EQUAL_MEMORY(x, back, sizeof x);

    page[WS_DP_PAYLOAD + 10] ^= 0x01; /* one flipped bit */
    TEST_ASSERT_EQUAL_INT(WS_ERR_CORRUPT, ws_data_page_read(page, &h));
    page[WS_DP_PAYLOAD + 10] ^= 0x01;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_data_page_read(page, &h));

    page[WS_DP_TYPE] = WS_PAGE_LEAF;
    TEST_ASSERT_EQUAL_INT(WS_ERR_CORRUPT, ws_data_page_read(page, &h));
    page[WS_DP_TYPE] = WS_PAGE_DATA;

    ws_put_u32(page + WS_DP_PAYLOAD_LEN, WS_DP_PAYLOAD_CAP + 1);
    TEST_ASSERT_EQUAL_INT(WS_ERR_CORRUPT, ws_data_page_read(page, &h));
}

/* ---------- pager ---------- */

static void test_pager_persists_pages(void) {
    ws_pager p;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_pager_open(&p, path, 1));
    TEST_ASSERT_EQUAL_UINT32(0, p.page_count);
    uint8_t buf[WS_PAGE_SIZE];
    for (uint32_t i = 0; i < 3; i++) {
        ws_page_id id;
        TEST_ASSERT_EQUAL_INT(WS_OK, ws_pager_alloc(&p, &id));
        TEST_ASSERT_EQUAL_UINT32(i, id);
    }
    /* Write pages out of order; page 1 is left unwritten until the end. */
    fill_page(buf, 2, 1);
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_pager_write(&p, 2, buf));
    fill_page(buf, 0, 1);
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_pager_write(&p, 0, buf));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_pager_read(&p, 1, buf)); /* hole reads as zeros */
    for (size_t i = 0; i < WS_PAGE_SIZE; i++) {
        TEST_ASSERT_EQUAL_HEX8(0, buf[i]);
    }
    TEST_ASSERT_EQUAL_INT(WS_ERR_ARG, ws_pager_read(&p, 3, buf));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_pager_sync(&p));
    TEST_ASSERT_EQUAL_UINT64(2, p.writes);
    TEST_ASSERT_EQUAL_UINT64(1, p.reads);
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_pager_close(&p));

    TEST_ASSERT_EQUAL_INT(WS_OK, ws_pager_open(&p, path, 0));
    TEST_ASSERT_EQUAL_UINT32(3, p.page_count);
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_pager_read(&p, 2, buf));
    assert_page(buf, 2, 1);
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_pager_read(&p, 0, buf));
    assert_page(buf, 0, 1);
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_pager_close(&p));
}

static void test_pager_rejects_partial_page_file(void) {
    FILE *f = fopen(path, "wb");
    TEST_ASSERT_NOT_NULL(f);
    fputs("not a whole page", f);
    fclose(f);
    ws_pager p;
    TEST_ASSERT_EQUAL_INT(WS_ERR_FORMAT, ws_pager_open(&p, path, 0));
    TEST_ASSERT_EQUAL_INT(WS_ERR_IO, ws_pager_open(&p, "/nonexistent-dir/x.wsdb", 0));
}

/* ---------- buffer pool ---------- */

/* Creates a file with n pages, page i filled with pattern (i, 0). */
static void make_file(ws_pager *p, uint32_t n) {
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_pager_open(p, path, 1));
    uint8_t buf[WS_PAGE_SIZE];
    for (uint32_t i = 0; i < n; i++) {
        ws_page_id id;
        TEST_ASSERT_EQUAL_INT(WS_OK, ws_pager_alloc(p, &id));
        fill_page(buf, id, 0);
        TEST_ASSERT_EQUAL_INT(WS_OK, ws_pager_write(p, id, buf));
    }
    p->reads = p->writes = 0;
}

static void fetch_unpin(ws_bufpool *bp, ws_page_id id) {
    uint8_t *d;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_fetch(bp, id, &d));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_unpin(bp, id, 0));
}

static int resident(const ws_bufpool *bp, ws_page_id id) {
    for (size_t f = 0; f < bp->nframes; f++) {
        if (bp->frames[f].valid && bp->frames[f].page == id) {
            return 1;
        }
    }
    return 0;
}

static void test_bufpool_hits_and_misses(void) {
    ws_pager p;
    make_file(&p, 10);
    ws_bufpool bp;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_init(&bp, &p, 4));
    uint8_t *d;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_fetch(&bp, 3, &d));
    assert_page(d, 3, 0);
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_unpin(&bp, 3, 0));
    fetch_unpin(&bp, 3);
    TEST_ASSERT_EQUAL_UINT64(1, bp.misses);
    TEST_ASSERT_EQUAL_UINT64(1, bp.hits);
    TEST_ASSERT_EQUAL_UINT64(1, p.reads);
    TEST_ASSERT_EQUAL_INT(WS_ERR_ARG, ws_bp_unpin(&bp, 3, 0)); /* not pinned any more */
    TEST_ASSERT_EQUAL_INT(WS_ERR_ARG, ws_bp_unpin(&bp, 9, 0)); /* not resident */
    ws_bp_destroy(&bp);
    ws_pager_close(&p);
}

static void test_bufpool_clock_gives_second_chance(void) {
    ws_pager p;
    make_file(&p, 10);
    ws_bufpool bp;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_init(&bp, &p, 3));
    fetch_unpin(&bp, 0); /* frames: [0 1 2], all reference bits set, hand at frame 0 */
    fetch_unpin(&bp, 1);
    fetch_unpin(&bp, 2);
    /* Every bit is set, so the first sweep clears them all and page 0 goes. */
    fetch_unpin(&bp, 3); /* frames: [3 1 2], hand at frame 1, bits of 1 and 2 clear */
    TEST_ASSERT_FALSE(resident(&bp, 0));
    fetch_unpin(&bp, 1); /* hit: page 1 gets its reference bit back */
    fetch_unpin(&bp, 4); /* page 1 is spared (second chance), page 2 is evicted */
    TEST_ASSERT_TRUE(resident(&bp, 1));
    TEST_ASSERT_FALSE(resident(&bp, 2));
    TEST_ASSERT_TRUE(resident(&bp, 3));
    TEST_ASSERT_TRUE(resident(&bp, 4));
    ws_bp_destroy(&bp);
    ws_pager_close(&p);
}

static void test_bufpool_never_evicts_pinned_pages(void) {
    ws_pager p;
    make_file(&p, 10);
    ws_bufpool bp;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_init(&bp, &p, 3));
    uint8_t *d0, *d1, *d2, *d3;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_fetch(&bp, 0, &d0));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_fetch(&bp, 1, &d1));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_fetch(&bp, 2, &d2));
    TEST_ASSERT_EQUAL_INT(WS_ERR_POOL_FULL, ws_bp_fetch(&bp, 3, &d3));
    TEST_ASSERT_EQUAL_INT(WS_ERR_POOL_FULL, ws_bp_drop_all(&bp));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_unpin(&bp, 1, 0));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_fetch(&bp, 3, &d3)); /* only page 1 could go */
    TEST_ASSERT_FALSE(resident(&bp, 1));
    assert_page(d0, 0, 0); /* pinned buffers were not overwritten */
    assert_page(d2, 2, 0);
    assert_page(d3, 3, 0);
    /* A page pinned twice needs two unpins. */
    uint8_t *again;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_fetch(&bp, 0, &again));
    TEST_ASSERT_EQUAL_PTR(d0, again);
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_unpin(&bp, 0, 0));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_unpin(&bp, 0, 0));
    TEST_ASSERT_EQUAL_INT(WS_ERR_ARG, ws_bp_unpin(&bp, 0, 0));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_unpin(&bp, 2, 0));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_unpin(&bp, 3, 0));
    ws_bp_destroy(&bp);
    ws_pager_close(&p);
}

static void test_bufpool_writes_back_dirty_victims(void) {
    ws_pager p;
    make_file(&p, 10);
    ws_bufpool bp;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_init(&bp, &p, 2));
    uint8_t *d;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_fetch(&bp, 5, &d));
    fill_page(d, 5, 42);
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_unpin(&bp, 5, 1));
    TEST_ASSERT_EQUAL_UINT64(0, p.writes);
    for (ws_page_id id = 0; id < 4; id++) {
        fetch_unpin(&bp, id); /* forces page 5 out */
    }
    TEST_ASSERT_FALSE(resident(&bp, 5));
    TEST_ASSERT_EQUAL_UINT64(1, p.writes);
    uint8_t raw[WS_PAGE_SIZE];
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_pager_read(&p, 5, raw));
    assert_page(raw, 5, 42);
    ws_bp_destroy(&bp);
    ws_pager_close(&p);
}

static void test_bufpool_new_page_and_drop_all(void) {
    ws_pager p;
    make_file(&p, 2);
    ws_bufpool bp;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_init(&bp, &p, 4));
    ws_page_id id;
    uint8_t *d;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_new_page(&bp, &id, &d));
    TEST_ASSERT_EQUAL_UINT32(2, id);
    TEST_ASSERT_EQUAL_UINT64(0, p.reads); /* a new page is not read from the file */
    fill_page(d, 2, 7);
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_unpin(&bp, id, 1));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_drop_all(&bp));
    TEST_ASSERT_FALSE(resident(&bp, 2));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_fetch(&bp, 2, &d)); /* cold again: a miss */
    assert_page(d, 2, 7);
    TEST_ASSERT_EQUAL_UINT64(1, bp.misses);
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_unpin(&bp, 2, 0));
    ws_bp_destroy(&bp);
    ws_pager_close(&p);
}

/* The "checked" flag and the pinned-frame count follow the frame's life. */
static void test_bufpool_checked_flag_and_pin_count(void) {
    ws_pager p;
    make_file(&p, 6);
    ws_bufpool bp;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_init(&bp, &p, 2));
    TEST_ASSERT_EQUAL_size_t(2, ws_bp_unpinned_frames(&bp));
    uint8_t *d;
    ws_page_id fresh;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_new_page(&bp, &fresh, &d));
    TEST_ASSERT_TRUE(ws_bp_is_checked(&bp, fresh)); /* created in memory */
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_fetch(&bp, 1, &d));
    TEST_ASSERT_FALSE(ws_bp_is_checked(&bp, 1)); /* came from the file */
    TEST_ASSERT_EQUAL_size_t(0, ws_bp_unpinned_frames(&bp));
    ws_bp_set_checked(&bp, 1);
    TEST_ASSERT_TRUE(ws_bp_is_checked(&bp, 1));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_fetch(&bp, 1, &d)); /* second pin, same frame */
    TEST_ASSERT_EQUAL_size_t(0, ws_bp_unpinned_frames(&bp));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_unpin(&bp, 1, 0));
    TEST_ASSERT_EQUAL_size_t(0, ws_bp_unpinned_frames(&bp));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_unpin(&bp, 1, 0));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_unpin(&bp, fresh, 1));
    TEST_ASSERT_EQUAL_size_t(2, ws_bp_unpinned_frames(&bp));
    TEST_ASSERT_TRUE(ws_bp_is_checked(&bp, 1)); /* a hit keeps the flag */
    fetch_unpin(&bp, 1);
    TEST_ASSERT_TRUE(ws_bp_is_checked(&bp, 1));
    fetch_unpin(&bp, 2); /* evicts one page, then the other */
    fetch_unpin(&bp, 3);
    TEST_ASSERT_FALSE(resident(&bp, 1));
    TEST_ASSERT_FALSE(ws_bp_is_checked(&bp, 1)); /* not resident */
    fetch_unpin(&bp, 1); /* reloaded from the file: must be verified again */
    TEST_ASSERT_FALSE(ws_bp_is_checked(&bp, 1));
    ws_bp_destroy(&bp);
    ws_pager_close(&p);
}

/*
 * Stress test: random reads, writes and long-held pins over 300 pages with
 * 16 frames, checked against an in-memory shadow copy of every page.
 */
static void test_bufpool_stress_against_shadow(void) {
    enum { NPAGES = 300, NFRAMES = 16, MAX_HELD = 12, OPS = 200000 };
    ws_pager p;
    make_file(&p, NPAGES);
    ws_bufpool bp;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_init(&bp, &p, NFRAMES));
    static uint32_t version[NPAGES]; /* shadow: page i holds pattern (i, version[i]) */
    memset(version, 0, sizeof version);
    ws_page_id held[MAX_HELD];
    uint8_t *held_data[MAX_HELD];
    int nheld = 0;
    test_rng r;
    rng_seed(&r, 2024);
    for (int op = 0; op < OPS; op++) {
        int action = (int)rng_range(&r, 0, 9);
        if (action < 2 && nheld > 0) { /* release a long-held pin */
            int k = (int)rng_range(&r, 0, nheld - 1);
            assert_page(held_data[k], held[k], version[held[k]]);
            TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_unpin(&bp, held[k], 0));
            held[k] = held[--nheld];
            held_data[k] = held_data[nheld];
            continue;
        }
        ws_page_id id = (ws_page_id)rng_range(&r, 0, NPAGES - 1);
        uint8_t *d;
        TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_fetch(&bp, id, &d));
        assert_page(d, id, version[id]);
        int write = action >= 7;
        int is_held = 0;
        for (int k = 0; k < nheld; k++) {
            is_held |= held[k] == id;
        }
        if (write && !is_held) { /* never modify a page someone else holds */
            version[id]++;
            fill_page(d, id, version[id]);
        }
        if (action == 2 && nheld < MAX_HELD) {
            held[nheld] = id;
            held_data[nheld++] = d;
            if (write && !is_held) { /* keep the dirty mark: unpin once with dirty=1 */
                TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_fetch(&bp, id, &d));
                TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_unpin(&bp, id, 1));
            }
        } else {
            TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_unpin(&bp, id, write && !is_held));
        }
    }
    while (nheld > 0) {
        nheld--;
        TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_unpin(&bp, held[nheld], 0));
    }
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_flush_all(&bp));
    uint8_t raw[WS_PAGE_SIZE];
    for (ws_page_id id = 0; id < NPAGES; id++) {
        TEST_ASSERT_EQUAL_INT(WS_OK, ws_pager_read(&p, id, raw));
        assert_page(raw, id, version[id]);
    }
    TEST_ASSERT_TRUE(bp.hits > 0 && bp.misses > 0);
    ws_bp_destroy(&bp);
    ws_pager_close(&p);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_little_endian_helpers);
    RUN_TEST(test_crc32_known_value);
    RUN_TEST(test_data_page_round_trip_and_corruption);
    RUN_TEST(test_pager_persists_pages);
    RUN_TEST(test_pager_rejects_partial_page_file);
    RUN_TEST(test_bufpool_hits_and_misses);
    RUN_TEST(test_bufpool_clock_gives_second_chance);
    RUN_TEST(test_bufpool_never_evicts_pinned_pages);
    RUN_TEST(test_bufpool_writes_back_dirty_victims);
    RUN_TEST(test_bufpool_new_page_and_drop_all);
    RUN_TEST(test_bufpool_checked_flag_and_pin_count);
    RUN_TEST(test_bufpool_stress_against_shadow);
    return UNITY_END();
}
