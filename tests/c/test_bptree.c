/*
 * test_bptree.c - B+ tree tests: invariants after inserts, searches against a
 * sorted-array oracle, persistence through the buffer pool, and corruption
 * detection.
 */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "unity.h"

#include "bptree.h"
#include "test_util.h"

static char path[64];

void setUp(void) {
    snprintf(path, sizeof path, "test_bptree_%ld.wsdb", (long)getpid());
}

void tearDown(void) {
    remove(path);
}

/* The entry payload is a function of the key, so every lookup is checkable. */
static ws_leaf_entry entry_for(ws_key k) {
    ws_leaf_entry e;
    e.key = k;
    e.page = (ws_page_id)(k.start * 7u + k.series + 1u);
    e.count = (uint32_t)(1 + k.start % 100);
    e.min = -(int32_t)(k.start % 1000);
    e.max = e.min + 5;
    e.sum = (int64_t)k.start * 3 - 11;
    return e;
}

static void assert_entry(ws_key k, const ws_leaf_entry *e) {
    ws_leaf_entry want = entry_for(k);
    TEST_ASSERT_EQUAL_UINT32(want.key.series, e->key.series);
    TEST_ASSERT_EQUAL_UINT64(want.key.start, e->key.start);
    TEST_ASSERT_EQUAL_UINT32(want.page, e->page);
    TEST_ASSERT_EQUAL_UINT32(want.count, e->count);
    TEST_ASSERT_EQUAL_INT32(want.min, e->min);
    TEST_ASSERT_EQUAL_INT32(want.max, e->max);
    TEST_ASSERT_EQUAL_INT64(want.sum, e->sum);
}

static int cmp_keys(const void *a, const void *b) {
    return ws_key_cmp(*(const ws_key *)a, *(const ws_key *)b);
}

enum key_order { ORDER_RANDOM, ORDER_APPEND, ORDER_DESCENDING };

/*
 * Builds n distinct keys. ORDER_APPEND mimics the real workload: 16 series
 * receiving blocks in time order, interleaved.
 */
static ws_key *make_keys(size_t n, enum key_order order, uint64_t seed) {
    ws_key *k = malloc(n * sizeof *k);
    TEST_ASSERT_NOT_NULL(k);
    for (size_t i = 0; i < n; i++) {
        k[i].series = (uint32_t)(i % 16);
        k[i].start = (uint64_t)(i / 16) * 8000u;
    }
    if (order == ORDER_RANDOM) {
        test_rng r;
        rng_seed(&r, seed);
        for (size_t i = n - 1; i > 0; i--) { /* Fisher-Yates shuffle */
            size_t j = (size_t)rng_range(&r, 0, (int64_t)i);
            ws_key tmp = k[i];
            k[i] = k[j];
            k[j] = tmp;
        }
    } else if (order == ORDER_DESCENDING) {
        qsort(k, n, sizeof *k, cmp_keys);
        for (size_t i = 0; i < n / 2; i++) {
            ws_key tmp = k[i];
            k[i] = k[n - 1 - i];
            k[n - 1 - i] = tmp;
        }
    }
    return k;
}

typedef struct fixture {
    ws_pager pager;
    ws_bufpool bp;
    ws_bptree tree;
} fixture;

static void open_fixture(fixture *f, size_t frames, uint32_t leaf_cap, uint32_t internal_cap) {
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_pager_open(&f->pager, path, 1));
    ws_page_id meta;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_pager_alloc(&f->pager, &meta)); /* page 0 is reserved */
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_init(&f->bp, &f->pager, frames));
    TEST_ASSERT_EQUAL_INT(WS_OK,
                          ws_bpt_init(&f->tree, &f->bp, WS_NO_PAGE, 0, leaf_cap, internal_cap));
}

static void close_fixture(fixture *f) {
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_flush_all(&f->bp));
    ws_bp_destroy(&f->bp);
    ws_pager_close(&f->pager);
}

/*
 * Inserts the keys and runs the full invariant checker after every insert
 * (check_every == 1) or every check_every inserts, and always at the end.
 */
static void insert_all(fixture *f, const ws_key *k, size_t n, size_t check_every) {
    for (size_t i = 0; i < n; i++) {
        ws_leaf_entry e = entry_for(k[i]);
        TEST_ASSERT_EQUAL_INT(WS_OK, ws_bpt_insert(&f->tree, &e));
        if ((i + 1) % check_every == 0 || i + 1 == n) {
            uint64_t count;
            TEST_ASSERT_EQUAL_INT(WS_OK, ws_bpt_check(&f->tree, &count));
            TEST_ASSERT_EQUAL_UINT64(i + 1, count);
        }
    }
}

/* Full scan from the smallest key must return exactly the sorted oracle. */
static void assert_scan_matches(fixture *f, const ws_key *sorted, size_t n) {
    ws_bpt_cursor c;
    ws_key zero = {0, 0};
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bpt_seek_ge(&f->tree, zero, &c));
    for (size_t i = 0; i < n; i++) {
        TEST_ASSERT_TRUE(c.valid);
        ws_leaf_entry e;
        TEST_ASSERT_EQUAL_INT(WS_OK, ws_bpt_cursor_get(&c, &e));
        TEST_ASSERT_EQUAL_INT(0, ws_key_cmp(sorted[i], e.key));
        assert_entry(sorted[i], &e);
        TEST_ASSERT_EQUAL_INT(WS_OK, ws_bpt_cursor_next(&c));
    }
    TEST_ASSERT_FALSE(c.valid);
}

/* Random seek_le / seek_ge queries compared with binary search on the oracle. */
static void assert_seeks_match(fixture *f, const ws_key *sorted, size_t n, uint64_t seed) {
    test_rng r;
    rng_seed(&r, seed);
    uint64_t max_start = sorted[n - 1].start + 16000u;
    for (int q = 0; q < 20000; q++) {
        ws_key key = {(uint32_t)rng_range(&r, 0, 17),
                      (uint64_t)rng_range(&r, 0, (int64_t)max_start)};
        if (q % 3 == 0) {
            key = sorted[rng_range(&r, 0, (int64_t)n - 1)]; /* exact hits too */
        }
        /* Oracle: number of keys <= key. */
        size_t lo = 0, hi = n;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            if (ws_key_cmp(sorted[mid], key) <= 0) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        ws_bpt_cursor c;
        ws_leaf_entry e;
        TEST_ASSERT_EQUAL_INT(WS_OK, ws_bpt_seek_le(&f->tree, key, &c));
        if (lo == 0) {
            TEST_ASSERT_FALSE(c.valid);
        } else {
            TEST_ASSERT_TRUE(c.valid);
            TEST_ASSERT_EQUAL_INT(WS_OK, ws_bpt_cursor_get(&c, &e));
            TEST_ASSERT_EQUAL_INT(0, ws_key_cmp(sorted[lo - 1], e.key));
        }
        size_t ge = (lo > 0 && ws_key_cmp(sorted[lo - 1], key) == 0) ? lo - 1 : lo;
        TEST_ASSERT_EQUAL_INT(WS_OK, ws_bpt_seek_ge(&f->tree, key, &c));
        if (ge == n) {
            TEST_ASSERT_FALSE(c.valid);
        } else {
            TEST_ASSERT_TRUE(c.valid);
            TEST_ASSERT_EQUAL_INT(WS_OK, ws_bpt_cursor_get(&c, &e));
            TEST_ASSERT_EQUAL_INT(0, ws_key_cmp(sorted[ge], e.key));
        }
    }
}

static void run_case(size_t n, enum key_order order, uint64_t seed, uint32_t leaf_cap,
                     uint32_t internal_cap, size_t frames, size_t check_every) {
    fixture f;
    open_fixture(&f, frames, leaf_cap, internal_cap);
    ws_key *k = make_keys(n, order, seed);
    insert_all(&f, k, n, check_every);
    qsort(k, n, sizeof *k, cmp_keys);
    assert_scan_matches(&f, k, n);
    assert_seeks_match(&f, k, n, seed + 1);
    close_fixture(&f);
    free(k);
}

/* ---------- tests ---------- */

static void test_empty_tree(void) {
    fixture f;
    open_fixture(&f, 4, 4, 4);
    uint64_t count;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bpt_check(&f.tree, &count));
    TEST_ASSERT_EQUAL_UINT64(0, count);
    ws_bpt_cursor c;
    ws_key k = {1, 2};
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bpt_seek_le(&f.tree, k, &c));
    TEST_ASSERT_FALSE(c.valid);
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bpt_seek_ge(&f.tree, k, &c));
    TEST_ASSERT_FALSE(c.valid);
    close_fixture(&f);
}

static void test_rejects_bad_capacities(void) {
    fixture f;
    open_fixture(&f, 4, 4, 4);
    ws_bptree t;
    TEST_ASSERT_EQUAL_INT(WS_ERR_ARG, ws_bpt_init(&t, &f.bp, WS_NO_PAGE, 0, 2, 4));
    TEST_ASSERT_EQUAL_INT(WS_ERR_ARG,
                          ws_bpt_init(&t, &f.bp, WS_NO_PAGE, 0, 4, WS_BPT_INTERNAL_MAX + 1));
    TEST_ASSERT_EQUAL_INT(WS_ERR_ARG, ws_bpt_init(&t, &f.bp, 5, 0, 4, 4));
    close_fixture(&f);
}

static void test_duplicate_key_is_rejected(void) {
    fixture f;
    open_fixture(&f, 8, 3, 3);
    ws_key *k = make_keys(200, ORDER_RANDOM, 3);
    insert_all(&f, k, 200, 1);
    ws_leaf_entry e = entry_for(k[17]);
    TEST_ASSERT_EQUAL_INT(WS_ERR_EXISTS, ws_bpt_insert(&f.tree, &e));
    uint64_t count;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bpt_check(&f.tree, &count));
    TEST_ASSERT_EQUAL_UINT64(200, count);
    close_fixture(&f);
    free(k);
}

/* Small capacities force deep trees; the checker runs after every insert. */
static void test_small_nodes_every_insert_checked(void) {
    uint64_t seeds[] = {11, 22, 33};
    for (size_t s = 0; s < 3; s++) {
        run_case(3000, ORDER_RANDOM, seeds[s], 3, 3, 8, 1);
        run_case(3000, ORDER_RANDOM, seeds[s], 4, 5, 8, 1);
    }
    run_case(3000, ORDER_APPEND, 0, 3, 3, 8, 1);
    run_case(3000, ORDER_DESCENDING, 0, 5, 4, 8, 1);
}

/* Two frames: every operation evicts, so pin and write-back bugs would show. */
static void test_tiny_buffer_pool(void) {
    run_case(2000, ORDER_RANDOM, 5, 4, 4, 2, 1);
}

/* Full-size nodes, 10^5 keys, several seeds. */
static void test_full_size_nodes_100k(void) {
    uint64_t seeds[] = {101, 202, 303};
    for (size_t s = 0; s < 3; s++) {
        run_case(100000, ORDER_RANDOM, seeds[s], WS_BPT_LEAF_MAX, WS_BPT_INTERNAL_MAX, 64, 997);
    }
    run_case(100000, ORDER_APPEND, 0, WS_BPT_LEAF_MAX, WS_BPT_INTERNAL_MAX, 64, 997);
}

static void test_tree_survives_reopen(void) {
    fixture f;
    open_fixture(&f, 8, 6, 6);
    ws_key *k = make_keys(5000, ORDER_RANDOM, 9);
    insert_all(&f, k, 5000, 500);
    ws_page_id root = f.tree.root;
    uint32_t height = f.tree.height;
    close_fixture(&f);

    TEST_ASSERT_EQUAL_INT(WS_OK, ws_pager_open(&f.pager, path, 0));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_init(&f.bp, &f.pager, 8));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bpt_init(&f.tree, &f.bp, root, height, 6, 6));
    uint64_t count;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bpt_check(&f.tree, &count));
    TEST_ASSERT_EQUAL_UINT64(5000, count);
    qsort(k, 5000, sizeof *k, cmp_keys);
    assert_scan_matches(&f, k, 5000);
    ws_bp_destroy(&f.bp);
    ws_pager_close(&f.pager);
    free(k);
}

static void test_checker_detects_corruption(void) {
    fixture f;
    open_fixture(&f, 8, 6, 6);
    ws_key *k = make_keys(1000, ORDER_RANDOM, 4);
    insert_all(&f, k, 1000, 1000);
    ws_bpt_cursor c;
    ws_key zero = {0, 0};
    /* The leftmost leaf: with 1000 keys in 6-entry leaves it is not the last one. */
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bpt_seek_ge(&f.tree, zero, &c));
    uint8_t *page;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_fetch(&f.bp, c.leaf, &page));
    /* Swap the first two entries of a leaf: keys are no longer sorted. */
    uint8_t tmp[WS_BPT_LEAF_ENTRY];
    memcpy(tmp, page + WS_BPT_HEADER, WS_BPT_LEAF_ENTRY);
    memcpy(page + WS_BPT_HEADER, page + WS_BPT_HEADER + WS_BPT_LEAF_ENTRY, WS_BPT_LEAF_ENTRY);
    memcpy(page + WS_BPT_HEADER + WS_BPT_LEAF_ENTRY, tmp, WS_BPT_LEAF_ENTRY);
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_unpin(&f.bp, c.leaf, 1));
    uint64_t count;
    TEST_ASSERT_EQUAL_INT(WS_ERR_CORRUPT, ws_bpt_check(&f.tree, &count));

    /* Breaking the leaf chain is caught as well. */
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_fetch(&f.bp, c.leaf, &page));
    memcpy(tmp, page + WS_BPT_HEADER, WS_BPT_LEAF_ENTRY); /* restore order */
    memcpy(page + WS_BPT_HEADER, page + WS_BPT_HEADER + WS_BPT_LEAF_ENTRY, WS_BPT_LEAF_ENTRY);
    memcpy(page + WS_BPT_HEADER + WS_BPT_LEAF_ENTRY, tmp, WS_BPT_LEAF_ENTRY);
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_unpin(&f.bp, c.leaf, 1));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bpt_check(&f.tree, &count));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_fetch(&f.bp, c.leaf, &page));
    ws_put_u32(page + 4, WS_NO_PAGE);
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_unpin(&f.bp, c.leaf, 1));
    TEST_ASSERT_EQUAL_INT(WS_ERR_CORRUPT, ws_bpt_check(&f.tree, &count));
    close_fixture(&f);
    free(k);
}

/*
 * With fewer than two unpinned frames an insert must fail before it changes
 * anything, even when the caller has pinned the very leaf the key goes to.
 * That pinned leaf is a cache hit, so without the up-front check its split
 * would succeed and the parent's split would then run out of frames, leaving
 * the new leaf without a separator in its parent.
 */
static void pin_until_one_frame_left(fixture *f, ws_page_id first, ws_page_id *pinned, size_t *n) {
    uint8_t *page;
    *n = 0;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_fetch(&f->bp, first, &page));
    pinned[(*n)++] = first;
    for (ws_page_id id = 1; ws_bp_unpinned_frames(&f->bp) > 1; id++) {
        if (id != first) {
            TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_fetch(&f->bp, id, &page));
            pinned[(*n)++] = id;
        }
    }
}

static void test_full_pool_leaves_tree_unchanged(void) {
    enum { FRAMES = 6, N = 300, MORE = 200 };
    fixture f;
    open_fixture(&f, FRAMES, 3, 3);
    ws_key *k = make_keys(N + MORE, ORDER_APPEND, 0);
    insert_all(&f, k, N, N);

    uint64_t count;
    ws_page_id pinned[FRAMES];
    size_t npinned;
    for (size_t i = N; i < N + MORE; i++) {
        /* Pin the leaf that will receive k[i], then other pages, until one
         * frame is left unpinned. */
        ws_bpt_cursor c;
        TEST_ASSERT_EQUAL_INT(WS_OK, ws_bpt_seek_le(&f.tree, k[i], &c));
        TEST_ASSERT_TRUE(c.valid);
        pin_until_one_frame_left(&f, c.leaf, pinned, &npinned);

        ws_leaf_entry e = entry_for(k[i]);
        TEST_ASSERT_EQUAL_INT(WS_ERR_POOL_FULL, ws_bpt_insert(&f.tree, &e));
        TEST_ASSERT_EQUAL_INT(WS_OK, ws_bpt_check(&f.tree, &count));
        TEST_ASSERT_EQUAL_UINT64(i, count);

        /* With the pins released the same insert succeeds, splits included. */
        while (npinned > 0) {
            TEST_ASSERT_EQUAL_INT(WS_OK, ws_bp_unpin(&f.bp, pinned[--npinned], 0));
        }
        TEST_ASSERT_EQUAL_size_t(FRAMES, ws_bp_unpinned_frames(&f.bp));
        TEST_ASSERT_EQUAL_INT(WS_OK, ws_bpt_insert(&f.tree, &e));
        TEST_ASSERT_EQUAL_INT(WS_OK, ws_bpt_check(&f.tree, &count));
        TEST_ASSERT_EQUAL_UINT64(i + 1, count);
    }
    close_fixture(&f);
    free(k);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_empty_tree);
    RUN_TEST(test_rejects_bad_capacities);
    RUN_TEST(test_duplicate_key_is_rejected);
    RUN_TEST(test_small_nodes_every_insert_checked);
    RUN_TEST(test_tiny_buffer_pool);
    RUN_TEST(test_full_size_nodes_100k);
    RUN_TEST(test_tree_survives_reopen);
    RUN_TEST(test_checker_detects_corruption);
    RUN_TEST(test_full_pool_leaves_tree_unchanged);
    return UNITY_END();
}
