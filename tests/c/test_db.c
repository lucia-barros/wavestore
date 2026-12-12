/*
 * test_db.c - end-to-end tests of the public API against an in-memory oracle.
 */
#define _POSIX_C_SOURCE 200809L

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

#include "unity.h"

#include "page.h"
#include "test_util.h"
#include "wavestore/wavestore.h"

static char path[64];

void setUp(void) {
    snprintf(path, sizeof path, "test_db_%ld.wsdb", (long)getpid());
}

void tearDown(void) {
    remove(path);
}

/* ECG-like integer signal: slow drift plus small steps around a baseline. */
static int32_t *make_signal(size_t n, uint64_t seed) {
    int32_t *x = malloc((n ? n : 1) * sizeof *x);
    TEST_ASSERT_NOT_NULL(x);
    test_rng r;
    rng_seed(&r, seed);
    int64_t v = 1024;
    for (size_t i = 0; i < n; i++) {
        v += rng_range(&r, -6, 6);
        if (i % 997 == 0) {
            v += rng_range(&r, -300, 300); /* an occasional large jump */
        }
        x[i] = (int32_t)v;
    }
    return x;
}

static void naive_window_agg(const int32_t *x, uint64_t start, uint64_t end, uint64_t window,
                             ws_agg_t *out, size_t *nwin) {
    *nwin = 0;
    for (uint64_t w0 = start; w0 < end; w0 += window) {
        uint64_t w1 = w0 + window < end ? w0 + window : end;
        ws_agg_t a = {0, INT32_MAX, INT32_MIN, 0};
        for (uint64_t i = w0; i < w1; i++) {
            a.count++;
            a.min = x[i] < a.min ? x[i] : a.min;
            a.max = x[i] > a.max ? x[i] : a.max;
            a.sum += x[i];
        }
        out[(*nwin)++] = a;
    }
}

static void assert_range(ws_db *db, uint32_t id, const int32_t *x, uint64_t n, uint64_t start,
                         uint64_t end) {
    uint64_t lo = start < n ? start : n;
    uint64_t hi = end < n ? end : n;
    size_t expect = hi > lo ? (size_t)(hi - lo) : 0;
    int32_t *buf = malloc((expect ? expect : 1) * sizeof *buf);
    size_t got;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_read(db, id, start, end, buf, expect, &got));
    TEST_ASSERT_EQUAL_size_t(expect, got);
    if (expect > 0) {
        TEST_ASSERT_EQUAL_MEMORY(x + lo, buf, expect * sizeof *buf);
    }
    free(buf);
}

static void assert_windows(ws_db *db, uint32_t id, const int32_t *x, uint64_t n, uint64_t start,
                           uint64_t end, uint64_t window) {
    uint64_t lo = start, hi = end < n ? end : n;
    size_t cap = hi > lo ? (size_t)((hi - lo + window - 1) / window) : 0;
    ws_agg_t *want = malloc((cap ? cap : 1) * sizeof *want);
    ws_agg_t *got = malloc((cap ? cap : 1) * sizeof *got);
    size_t nwant = 0, ngot;
    if (hi > lo) {
        naive_window_agg(x, lo, hi, window, want, &nwant);
    }
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_window_agg(db, id, start, end, window, got, cap, &ngot));
    TEST_ASSERT_EQUAL_size_t(nwant, ngot);
    for (size_t w = 0; w < nwant; w++) {
        TEST_ASSERT_EQUAL_UINT64(want[w].count, got[w].count);
        TEST_ASSERT_EQUAL_INT32(want[w].min, got[w].min);
        TEST_ASSERT_EQUAL_INT32(want[w].max, got[w].max);
        TEST_ASSERT_EQUAL_INT64(want[w].sum, got[w].sum);
    }
    free(want);
    free(got);
}

/* ---------- tests ---------- */

static void test_open_create_and_catalog(void) {
    ws_db *db;
    TEST_ASSERT_EQUAL_INT(WS_ERR_ARG, ws_open(path, 1, 2, &db)); /* pool too small */
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_open(path, 1, 16, &db));
    uint32_t a, b, found, count;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_create_series(db, "100/MLII", 360.0, &a));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_create_series(db, "100/V5", 360.0, &b));
    TEST_ASSERT_EQUAL_INT(WS_ERR_EXISTS, ws_create_series(db, "100/V5", 360.0, &found));
    TEST_ASSERT_EQUAL_INT(WS_ERR_ARG, ws_create_series(db, "", 360.0, &found));
    TEST_ASSERT_EQUAL_INT(WS_ERR_ARG, ws_create_series(db, "x", 0.0, &found));
    TEST_ASSERT_EQUAL_INT(WS_ERR_ARG,
                          ws_create_series(db, "a-name-that-is-far-too-long", 1.0, &found));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_find_series(db, "100/V5", &found));
    TEST_ASSERT_EQUAL_UINT32(b, found);
    TEST_ASSERT_EQUAL_INT(WS_ERR_NOT_FOUND, ws_find_series(db, "nope", &found));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_close(db));

    TEST_ASSERT_EQUAL_INT(WS_OK, ws_open(path, 0, 16, &db));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_series_count(db, &count));
    TEST_ASSERT_EQUAL_UINT32(2, count);
    ws_series_info_t info;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_series_info(db, a, &info));
    TEST_ASSERT_EQUAL_STRING("100/MLII", info.name);
    TEST_ASSERT_TRUE(info.fs == 360.0); /* exact: stored as its IEEE-754 bit pattern */
    TEST_ASSERT_EQUAL_UINT64(0, info.n_samples);
    TEST_ASSERT_EQUAL_INT(WS_ERR_NOT_FOUND, ws_series_info(db, 2, &info));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_close(db));
}

static void test_rejects_foreign_files(void) {
    FILE *f = fopen(path, "wb");
    TEST_ASSERT_NOT_NULL(f);
    static uint8_t zeros[WS_PAGE_SIZE];
    fwrite(zeros, 1, sizeof zeros, f);
    fclose(f);
    ws_db *db;
    TEST_ASSERT_EQUAL_INT(WS_ERR_FORMAT, ws_open(path, 0, 16, &db));
    TEST_ASSERT_NULL(db);
}

static void test_series_limit(void) {
    ws_db *db;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_open(path, 1, 16, &db));
    char name[16];
    uint32_t id;
    for (int i = 0; i < WS_MAX_SERIES; i++) {
        snprintf(name, sizeof name, "s%d", i);
        TEST_ASSERT_EQUAL_INT(WS_OK, ws_create_series(db, name, 1.0, &id));
    }
    TEST_ASSERT_EQUAL_INT(WS_ERR_LIMIT, ws_create_series(db, "one-too-many", 1.0, &id));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_close(db));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_open(path, 0, 16, &db));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_find_series(db, "s199", &id));
    TEST_ASSERT_EQUAL_UINT32(199, id);
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_close(db));
}

/*
 * Appends in irregular chunks with flushes and a reopen in between, so the
 * series ends up with full blocks, short blocks and an unflushed tail.
 */
static void test_append_read_and_aggregate_against_oracle(void) {
    const size_t n = 100000;
    int32_t *x = make_signal(n, 77);
    ws_db *db;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_open(path, 1, 8, &db));
    uint32_t id, other;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_create_series(db, "ecg", 360.0, &id));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_create_series(db, "other", 360.0, &other));
    int32_t *y = make_signal(30000, 5);
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_append(db, other, y, 30000));
    test_rng r;
    rng_seed(&r, 3);
    size_t pos = 0;
    while (pos < n) {
        size_t chunk = (size_t)rng_range(&r, 1, 20000);
        chunk = chunk < n - pos ? chunk : n - pos;
        TEST_ASSERT_EQUAL_INT(WS_OK, ws_append(db, id, x + pos, chunk));
        pos += chunk;
        if (rng_range(&r, 0, 4) == 0) {
            TEST_ASSERT_EQUAL_INT(WS_OK, ws_flush(db));
        }
        if (pos > n / 2 && pos - chunk <= n / 2) { /* reopen once, half way */
            TEST_ASSERT_EQUAL_INT(WS_OK, ws_close(db));
            TEST_ASSERT_EQUAL_INT(WS_OK, ws_open(path, 0, 8, &db));
        }
    }
    ws_series_info_t info;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_series_info(db, id, &info));
    TEST_ASSERT_EQUAL_UINT64(n, info.n_samples);

    assert_range(db, id, x, n, 0, n);
    assert_range(db, other, y, 30000, 0, 30000);
    assert_range(db, id, x, n, 0, 0);
    assert_range(db, id, x, n, n, n + 10);
    assert_range(db, id, x, n, n - 1, UINT64_MAX);
    for (int q = 0; q < 2000; q++) {
        uint64_t a = (uint64_t)rng_range(&r, 0, (int64_t)n + 50);
        uint64_t b = a + (uint64_t)rng_range(&r, 0, 30000);
        assert_range(db, id, x, n, a, b);
        uint64_t windows[] = {1, 7, 360, 8000, 21600, 100000};
        assert_windows(db, id, x, n, a, b, windows[rng_range(&r, 0, 5)]);
    }
    assert_windows(db, id, x, n, 0, n, 21600);

    ws_agg_t sum, want;
    size_t one;
    naive_window_agg(x, 0, n, n, &want, &one);
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_series_summary(db, id, &sum));
    TEST_ASSERT_EQUAL_UINT64(want.count, sum.count);
    TEST_ASSERT_EQUAL_INT32(want.min, sum.min);
    TEST_ASSERT_EQUAL_INT32(want.max, sum.max);
    TEST_ASSERT_EQUAL_INT64(want.sum, sum.sum);

    TEST_ASSERT_EQUAL_INT(WS_OK, ws_close(db));
    free(x);
    free(y);
}

static void test_buffer_too_small_and_bad_args(void) {
    int32_t *x = make_signal(1000, 1);
    ws_db *db;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_open(path, 1, 8, &db));
    uint32_t id;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_create_series(db, "s", 1.0, &id));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_append(db, id, x, 1000));
    int32_t small[10];
    size_t n;
    TEST_ASSERT_EQUAL_INT(WS_ERR_BUFFER, ws_read(db, id, 0, 100, small, 10, &n));
    TEST_ASSERT_EQUAL_size_t(100, n);
    ws_agg_t aggs[2];
    TEST_ASSERT_EQUAL_INT(WS_ERR_BUFFER, ws_window_agg(db, id, 0, 1000, 100, aggs, 2, &n));
    TEST_ASSERT_EQUAL_size_t(10, n);
    TEST_ASSERT_EQUAL_INT(WS_ERR_ARG, ws_window_agg(db, id, 0, 1000, 0, aggs, 2, &n));
    TEST_ASSERT_EQUAL_INT(WS_ERR_NOT_FOUND, ws_read(db, 9, 0, 1, small, 10, &n));
    TEST_ASSERT_EQUAL_INT(WS_ERR_NOT_FOUND, ws_append(db, 9, x, 1));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_close(db));
    free(x);
}

/* Cold-cache page reads follow the cost model of docs/design.md, section 9. */
static void test_cold_cache_io_matches_cost_model(void) {
    const size_t n = 650000; /* one MIT-BIH channel */
    int32_t *x = make_signal(n, 9);
    ws_db *db;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_open(path, 1, 64, &db));
    uint32_t id;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_create_series(db, "ecg", 360.0, &id));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_append(db, id, x, n));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_flush(db));

    /* Whole-series summary: index pages only, no data page. */
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_drop_cache(db));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_reset_io_stats(db));
    ws_agg_t s;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_series_summary(db, id, &s));
    ws_io_stats_t io;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_get_io_stats(db, &io));
    TEST_ASSERT_TRUE(io.page_reads <= 3); /* root + one leaf (+1 if the blocks span two) */

    /* A one-minute read touches the path plus 3 or 4 data pages. */
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_drop_cache(db));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_reset_io_stats(db));
    static int32_t buf[21600];
    size_t got;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_read(db, id, 300000, 321600, buf, 21600, &got));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_get_io_stats(db, &io));
    TEST_ASSERT_TRUE(io.page_reads >= 3 && io.page_reads <= 2 + 5);

    /* One-minute windows over the whole series use summaries for most blocks. */
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_drop_cache(db));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_reset_io_stats(db));
    ws_agg_t w[31];
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_window_agg(db, id, 0, n, 21600, w, 31, &got));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_get_io_stats(db, &io));
    /* 31 windows -> at most 31 straddling blocks plus the index path. */
    TEST_ASSERT_TRUE(io.page_reads <= 31 + 3);
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_close(db));
    free(x);
}

static void test_detects_corrupted_data_page(void) {
    int32_t *x = make_signal(20000, 2);
    ws_db *db;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_open(path, 1, 8, &db));
    uint32_t id;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_create_series(db, "s", 1.0, &id));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_append(db, id, x, 20000));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_close(db));

    /* Flip one payload byte of the first data page (page 1) on disk. */
    FILE *f = fopen(path, "r+b");
    TEST_ASSERT_NOT_NULL(f);
    long off = (long)WS_PAGE_SIZE + WS_DP_PAYLOAD + 100;
    fseek(f, off, SEEK_SET);
    int c = fgetc(f);
    fseek(f, off, SEEK_SET);
    fputc(c ^ 0x10, f);
    fclose(f);

    TEST_ASSERT_EQUAL_INT(WS_OK, ws_open(path, 0, 8, &db));
    int32_t *buf = malloc(20000 * sizeof *buf);
    size_t got;
    TEST_ASSERT_EQUAL_INT(WS_ERR_CORRUPT, ws_read(db, id, 0, 20000, buf, 20000, &got));
    /* The bad page is now cached; a failed CRC must not mark it as checked. */
    TEST_ASSERT_EQUAL_INT(WS_ERR_CORRUPT, ws_read(db, id, 0, 20000, buf, 20000, &got));
    ws_agg_t w[1]; /* a window that cuts the first block must decode it */
    TEST_ASSERT_EQUAL_INT(WS_ERR_CORRUPT, ws_window_agg(db, id, 0, 100, 1000, w, 1, &got));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_close(db));
    free(buf);
    free(x);
}

/*
 * A write that fails half-way puts the handle in a sticky error state. The
 * failure is real: RLIMIT_FSIZE makes pwrite fail with EFBIG once the file
 * would grow past three pages, as a full disk would.
 */
static void test_write_error_is_sticky(void) {
    const size_t n = 200000; /* about 25 data pages */
    int32_t *x = make_signal(n, 3);
    ws_db *db;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_open(path, 1, WS_MIN_POOL_FRAMES, &db));
    uint32_t id;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_create_series(db, "s", 360.0, &id));

    struct rlimit old, lim;
    TEST_ASSERT_EQUAL_INT(0, getrlimit(RLIMIT_FSIZE, &old));
    lim = old;
    lim.rlim_cur = 3 * WS_PAGE_SIZE;
    void (*old_handler)(int) = signal(SIGXFSZ, SIG_IGN); /* EFBIG instead of a signal */
    TEST_ASSERT_EQUAL_INT(0, setrlimit(RLIMIT_FSIZE, &lim));
    ws_status first = ws_append(db, id, x, n);
    TEST_ASSERT_EQUAL_INT(0, setrlimit(RLIMIT_FSIZE, &old));
    signal(SIGXFSZ, old_handler);

    TEST_ASSERT_EQUAL_INT(WS_ERR_IO, first);
    /* Every later write reports the same error, even with the limit gone. */
    TEST_ASSERT_EQUAL_INT(WS_ERR_IO, ws_append(db, id, x, 10));
    TEST_ASSERT_EQUAL_INT(WS_ERR_IO, ws_flush(db));
    TEST_ASSERT_EQUAL_INT(WS_ERR_IO, ws_drop_cache(db));
    uint32_t other;
    TEST_ASSERT_EQUAL_INT(WS_ERR_IO, ws_create_series(db, "t", 360.0, &other));
    /* Reads still run; the catalog is intact. */
    uint32_t count;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_series_count(db, &count));
    TEST_ASSERT_EQUAL_UINT32(1, count);
    TEST_ASSERT_EQUAL_INT(WS_ERR_IO, ws_close(db));

    /* The meta page was not rewritten: the file still opens as the empty
     * database that was created. */
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_open(path, 0, WS_MIN_POOL_FRAMES, &db));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_series_count(db, &count));
    TEST_ASSERT_EQUAL_UINT32(0, count);
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_close(db));
    free(x);
}

/* Errors detected before anything changes are not sticky. */
static void test_argument_errors_are_not_sticky(void) {
    int32_t *x = make_signal(1000, 4);
    ws_db *db;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_open(path, 1, 8, &db));
    uint32_t id;
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_create_series(db, "s", 360.0, &id));
    TEST_ASSERT_EQUAL_INT(WS_ERR_EXISTS, ws_create_series(db, "s", 360.0, &id));
    TEST_ASSERT_EQUAL_INT(WS_ERR_NOT_FOUND, ws_append(db, 7, x, 10));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_append(db, id, x, 1000));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_flush(db));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_close(db));
    free(x);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_open_create_and_catalog);
    RUN_TEST(test_rejects_foreign_files);
    RUN_TEST(test_series_limit);
    RUN_TEST(test_append_read_and_aggregate_against_oracle);
    RUN_TEST(test_buffer_too_small_and_bad_args);
    RUN_TEST(test_cold_cache_io_matches_cost_model);
    RUN_TEST(test_detects_corrupted_data_page);
    RUN_TEST(test_write_error_is_sticky);
    RUN_TEST(test_argument_errors_are_not_sticky);
    return UNITY_END();
}
