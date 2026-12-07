/*
 * test_codec.c - unit and property tests for zigzag, varint and block coding.
 */
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "unity.h"

#include "codec.h"
#include "test_util.h"

#define PAYLOAD_CAP 8144 /* data-page payload size, docs/design.md section 3.2 */

void setUp(void) {}
void tearDown(void) {}

/* ---------- zigzag ---------- */

static void test_zigzag_known_values(void) {
    TEST_ASSERT_EQUAL_UINT64(0, ws_zigzag_encode(0));
    TEST_ASSERT_EQUAL_UINT64(1, ws_zigzag_encode(-1));
    TEST_ASSERT_EQUAL_UINT64(2, ws_zigzag_encode(1));
    TEST_ASSERT_EQUAL_UINT64(3, ws_zigzag_encode(-2));
    TEST_ASSERT_EQUAL_UINT64(4, ws_zigzag_encode(2));
    TEST_ASSERT_EQUAL_UINT64(UINT64_MAX - 1, ws_zigzag_encode(INT64_MAX));
    TEST_ASSERT_EQUAL_UINT64(UINT64_MAX, ws_zigzag_encode(INT64_MIN));
}

static void test_zigzag_round_trip_random(void) {
    test_rng r;
    rng_seed(&r, 1);
    int64_t edge[] = {0, 1, -1, 63, -64, 64, -65, INT32_MAX, INT32_MIN, INT64_MAX, INT64_MIN};
    for (size_t i = 0; i < sizeof edge / sizeof edge[0]; i++) {
        TEST_ASSERT_EQUAL_INT64(edge[i], ws_zigzag_decode(ws_zigzag_encode(edge[i])));
    }
    for (int i = 0; i < 100000; i++) {
        int64_t v = (int64_t)rng_next(&r);
        TEST_ASSERT_EQUAL_INT64(v, ws_zigzag_decode(ws_zigzag_encode(v)));
    }
}

/* ---------- varint ---------- */

static void test_varint_sizes_at_boundaries(void) {
    TEST_ASSERT_EQUAL_size_t(1, ws_varint_size(0));
    TEST_ASSERT_EQUAL_size_t(1, ws_varint_size(127));
    TEST_ASSERT_EQUAL_size_t(2, ws_varint_size(128));
    TEST_ASSERT_EQUAL_size_t(2, ws_varint_size(16383));
    TEST_ASSERT_EQUAL_size_t(3, ws_varint_size(16384));
    TEST_ASSERT_EQUAL_size_t(10, ws_varint_size(UINT64_MAX));
}

static void test_varint_round_trip(void) {
    uint64_t values[] = {0, 1, 127, 128, 300, 16383, 16384, UINT32_MAX, UINT64_MAX - 1, UINT64_MAX};
    for (size_t i = 0; i < sizeof values / sizeof values[0]; i++) {
        uint8_t buf[WS_VARINT_MAX_BYTES];
        size_t n = ws_varint_write(values[i], buf);
        TEST_ASSERT_EQUAL_size_t(ws_varint_size(values[i]), n);
        uint64_t back = 0;
        size_t used = 0;
        TEST_ASSERT_EQUAL_INT(WS_OK, ws_varint_read(buf, n, &back, &used));
        TEST_ASSERT_EQUAL_UINT64(values[i], back);
        TEST_ASSERT_EQUAL_size_t(n, used);
    }
}

static void test_varint_known_encoding(void) {
    /* 300 = 0b1_0010_1100 -> 0xAC 0x02 (the example from the protobuf docs). */
    uint8_t buf[WS_VARINT_MAX_BYTES];
    TEST_ASSERT_EQUAL_size_t(2, ws_varint_write(300, buf));
    TEST_ASSERT_EQUAL_HEX8(0xAC, buf[0]);
    TEST_ASSERT_EQUAL_HEX8(0x02, buf[1]);
}

static void test_varint_rejects_truncated_and_overlong(void) {
    uint64_t v;
    size_t used;
    uint8_t truncated[] = {0x80, 0x80};
    TEST_ASSERT_EQUAL_INT(WS_ERR_CORRUPT, ws_varint_read(truncated, sizeof truncated, &v, &used));
    TEST_ASSERT_EQUAL_INT(WS_ERR_CORRUPT, ws_varint_read(truncated, 0, &v, &used));

    uint8_t eleven[11];
    memset(eleven, 0x80, sizeof eleven);
    eleven[10] = 0x00;
    TEST_ASSERT_EQUAL_INT(WS_ERR_CORRUPT, ws_varint_read(eleven, sizeof eleven, &v, &used));

    /* Overlong encodings of 0 and of 1 are rejected: only canonical bytes. */
    uint8_t overlong_zero[] = {0x80, 0x00};
    TEST_ASSERT_EQUAL_INT(WS_ERR_CORRUPT,
                          ws_varint_read(overlong_zero, sizeof overlong_zero, &v, &used));
    uint8_t overlong_one[] = {0x81, 0x80, 0x00};
    TEST_ASSERT_EQUAL_INT(WS_ERR_CORRUPT,
                          ws_varint_read(overlong_one, sizeof overlong_one, &v, &used));

    /* 10 bytes whose last byte carries more than the one remaining bit. */
    uint8_t too_big[10];
    memset(too_big, 0xFF, 9);
    too_big[9] = 0x02;
    TEST_ASSERT_EQUAL_INT(WS_ERR_CORRUPT, ws_varint_read(too_big, sizeof too_big, &v, &used));
}

/* ---------- block codec ---------- */

static void assert_round_trip(const int32_t *x, size_t n) {
    uint8_t *buf = malloc((n + 1) * WS_VARINT_MAX_BYTES);
    int32_t *back = malloc((n + 1) * sizeof *back);
    TEST_ASSERT_NOT_NULL(buf);
    TEST_ASSERT_NOT_NULL(back);
    size_t len = 0;
    size_t cap = (n + 1) * WS_VARINT_MAX_BYTES; /* always large enough */
    TEST_ASSERT_EQUAL_size_t(n, ws_codec_encode(x, n, buf, cap, &len));
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_codec_decode(buf, len, n, back));
    if (n > 0) {
        TEST_ASSERT_EQUAL_MEMORY(x, back, n * sizeof *x);
    }
    free(buf);
    free(back);
}

static void test_codec_empty_and_single(void) {
    int32_t one = -123456;
    assert_round_trip(&one, 0);
    assert_round_trip(&one, 1);
}

static void test_codec_constant_signal_uses_one_byte_per_sample(void) {
    int32_t x[1000];
    for (int i = 0; i < 1000; i++) {
        x[i] = 1024; /* MIT-BIH baseline value */
    }
    uint8_t buf[PAYLOAD_CAP];
    size_t len;
    TEST_ASSERT_EQUAL_size_t(1000, ws_codec_encode(x, 1000, buf, sizeof buf, &len));
    /* 1024 -> zigzag 2048 -> 2 bytes; each zero delta -> 1 byte. */
    TEST_ASSERT_EQUAL_size_t(2 + 999, len);
    assert_round_trip(x, 1000);
}

static void test_codec_extreme_values(void) {
    int32_t x[] = {INT32_MAX, INT32_MIN, INT32_MAX, 0, INT32_MIN, INT32_MIN, -1, 1};
    assert_round_trip(x, sizeof x / sizeof x[0]);
}

static void test_codec_random_walks(void) {
    test_rng r;
    rng_seed(&r, 42);
    static int32_t x[20000];
    for (int trial = 0; trial < 200; trial++) {
        size_t n = (size_t)rng_range(&r, 1, 20000);
        int64_t step = rng_range(&r, 1, 1 << 20); /* from ECG-like to huge jumps */
        int64_t v = rng_range(&r, INT32_MIN, INT32_MAX);
        for (size_t i = 0; i < n; i++) {
            v += rng_range(&r, -step, step);
            if (v > INT32_MAX) {
                v = INT32_MAX;
            }
            if (v < INT32_MIN) {
                v = INT32_MIN;
            }
            x[i] = (int32_t)v;
        }
        assert_round_trip(x, n);
    }
}

static void test_codec_uniform_random_values(void) {
    test_rng r;
    rng_seed(&r, 7);
    static int32_t x[5000];
    for (int trial = 0; trial < 50; trial++) {
        for (size_t i = 0; i < 5000; i++) {
            x[i] = (int32_t)rng_range(&r, INT32_MIN, INT32_MAX);
        }
        assert_round_trip(x, 5000);
    }
}

static void test_codec_greedy_fill_is_maximal(void) {
    /* With deltas of exactly +100 every delta takes 2 bytes. */
    static int32_t x[10000];
    for (int i = 0; i < 10000; i++) {
        x[i] = i * 100;
    }
    uint8_t buf[PAYLOAD_CAP];
    size_t len;
    size_t n = ws_codec_encode(x, 10000, buf, sizeof buf, &len);
    TEST_ASSERT_TRUE(len <= sizeof buf);
    /* First value 0 -> 1 byte, then 2 bytes per sample. */
    TEST_ASSERT_EQUAL_size_t(1 + 2 * (n - 1), len);
    /* Maximal: one more sample would not fit. */
    TEST_ASSERT_TRUE(len + 2 > sizeof buf);
    int32_t back[PAYLOAD_CAP];
    TEST_ASSERT_EQUAL_INT(WS_OK, ws_codec_decode(buf, len, n, back));
    TEST_ASSERT_EQUAL_MEMORY(x, back, n * sizeof *x);
}

static void test_codec_never_writes_past_capacity(void) {
    int32_t x[] = {INT32_MIN, INT32_MAX, INT32_MIN};
    uint8_t buf[16];
    memset(buf, 0xEE, sizeof buf);
    size_t len;
    /* INT32_MIN takes 5 bytes, the jump to INT32_MAX takes 5 bytes. */
    size_t n = ws_codec_encode(x, 3, buf, 7, &len);
    TEST_ASSERT_EQUAL_size_t(1, n);
    TEST_ASSERT_EQUAL_size_t(5, len);
    for (size_t i = 7; i < sizeof buf; i++) {
        TEST_ASSERT_EQUAL_HEX8(0xEE, buf[i]);
    }
    TEST_ASSERT_EQUAL_size_t(0, ws_codec_encode(x, 3, buf, 4, &len));
    TEST_ASSERT_EQUAL_size_t(0, len);
}

static void test_codec_detects_corruption(void) {
    int32_t x[] = {10, 11, 12, 13};
    uint8_t buf[64];
    size_t len;
    ws_codec_encode(x, 4, buf, sizeof buf, &len);
    int32_t back[8];
    /* Asking for more samples than were stored. */
    TEST_ASSERT_EQUAL_INT(WS_ERR_CORRUPT, ws_codec_decode(buf, len, 5, back));
    /* Asking for fewer leaves trailing bytes. */
    TEST_ASSERT_EQUAL_INT(WS_ERR_CORRUPT, ws_codec_decode(buf, len, 3, back));
    /* Truncated payload. */
    TEST_ASSERT_EQUAL_INT(WS_ERR_CORRUPT, ws_codec_decode(buf, len - 1, 4, back));
    /* A value that leaves the int32 range. */
    uint8_t out_of_range[WS_VARINT_MAX_BYTES];
    size_t n = ws_varint_write(ws_zigzag_encode((int64_t)INT32_MAX + 1), out_of_range);
    TEST_ASSERT_EQUAL_INT(WS_ERR_CORRUPT, ws_codec_decode(out_of_range, n, 1, back));
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_zigzag_known_values);
    RUN_TEST(test_zigzag_round_trip_random);
    RUN_TEST(test_varint_sizes_at_boundaries);
    RUN_TEST(test_varint_round_trip);
    RUN_TEST(test_varint_known_encoding);
    RUN_TEST(test_varint_rejects_truncated_and_overlong);
    RUN_TEST(test_codec_empty_and_single);
    RUN_TEST(test_codec_constant_signal_uses_one_byte_per_sample);
    RUN_TEST(test_codec_extreme_values);
    RUN_TEST(test_codec_random_walks);
    RUN_TEST(test_codec_uniform_random_values);
    RUN_TEST(test_codec_greedy_fill_is_maximal);
    RUN_TEST(test_codec_never_writes_past_capacity);
    RUN_TEST(test_codec_detects_corruption);
    return UNITY_END();
}
