/*
 * db.c - the database: meta page, series catalog, appends and queries.
 *
 * This file ties the lower layers together:
 *   codec.c   encodes blocks of samples
 *   page.c    formats data pages
 *   pager.c   reads and writes pages of the file
 *   bufpool.c caches pages
 *   bptree.c  indexes blocks by (series, first sample index)
 */
#include "wavestore/wavestore.h"

#include <stdlib.h>
#include <string.h>

#include "bptree.h"
#include "bufpool.h"
#include "codec.h"
#include "page.h"
#include "pager.h"

/* ---------- meta page layout (docs/design.md, section 3.1) ---------- */

static const char WS_MAGIC[8] = {'W', 'A', 'V', 'E', 'S', 'T', 'O', 'R'};
#define WS_FORMAT_VERSION 1u
#define META_MAGIC 0
#define META_VERSION 8
#define META_PAGE_SIZE 12
#define META_PAGE_COUNT 16
#define META_ROOT 20
#define META_HEIGHT 24
#define META_NSERIES 28
#define META_CATALOG 64
#define CATALOG_ENTRY 40
#define CATALOG_NAME 24

/* Samples kept in memory per series before they are written as blocks.
 * A full page holds at most WS_DP_PAYLOAD_CAP samples (each takes >= 1 byte),
 * so a tail of that size always fills at least one page. */
#define TAIL_TRIGGER WS_DP_PAYLOAD_CAP
#define TAIL_CAP (2 * WS_DP_PAYLOAD_CAP)

typedef struct ws_series {
    char name[WS_MAX_NAME_LEN + 1];
    double fs;
    uint64_t stored; /* samples written in blocks: blocks cover [0, stored) */
    int32_t *tail;   /* samples [stored, stored + tail_n), not yet in a block */
    size_t tail_n;
} ws_series;

struct ws_db {
    ws_pager pager;
    ws_bufpool bp;
    ws_bptree tree;
    uint32_t nseries;
    ws_status write_error; /* sticky: first I/O or corruption error while writing */
    ws_series series[WS_MAX_SERIES];
    int32_t scratch[WS_DP_PAYLOAD_CAP]; /* decode buffer for one block */
    uint8_t payload[WS_DP_PAYLOAD_CAP]; /* encode buffer for one block */
};

/* ---------- meta page ---------- */

static void put_double(uint8_t *p, double v) {
    uint64_t bits;
    memcpy(&bits, &v, sizeof bits); /* IEEE-754 bit pattern, stored little-endian */
    ws_put_u64(p, bits);
}

static double get_double(const uint8_t *p) {
    uint64_t bits = ws_get_u64(p);
    double v;
    memcpy(&v, &bits, sizeof v);
    return v;
}

static ws_status write_meta(ws_db *db) {
    uint8_t *page;
    ws_status st = ws_bp_fetch(&db->bp, 0, &page);
    if (st != WS_OK) {
        return st;
    }
    memset(page, 0, WS_PAGE_SIZE);
    memcpy(page + META_MAGIC, WS_MAGIC, sizeof WS_MAGIC);
    ws_put_u32(page + META_VERSION, WS_FORMAT_VERSION);
    ws_put_u32(page + META_PAGE_SIZE, WS_PAGE_SIZE);
    ws_put_u32(page + META_PAGE_COUNT, db->pager.page_count);
    ws_put_u32(page + META_ROOT, db->tree.root);
    ws_put_u32(page + META_HEIGHT, db->tree.height);
    ws_put_u32(page + META_NSERIES, db->nseries);
    for (uint32_t i = 0; i < db->nseries; i++) {
        uint8_t *e = page + META_CATALOG + (size_t)i * CATALOG_ENTRY;
        memcpy(e, db->series[i].name, CATALOG_NAME); /* name buffer is NUL-padded */
        put_double(e + CATALOG_NAME, db->series[i].fs);
        ws_put_u64(e + CATALOG_NAME + 8, db->series[i].stored);
    }
    return ws_bp_unpin(&db->bp, 0, 1);
}

static ws_status read_meta(ws_db *db) {
    if (db->pager.page_count == 0) {
        return WS_ERR_FORMAT;
    }
    uint8_t *page;
    ws_status st = ws_bp_fetch(&db->bp, 0, &page);
    if (st != WS_OK) {
        return st;
    }
    st = WS_OK;
    uint32_t root = ws_get_u32(page + META_ROOT);
    uint32_t height = ws_get_u32(page + META_HEIGHT);
    if (memcmp(page + META_MAGIC, WS_MAGIC, sizeof WS_MAGIC) != 0 ||
        ws_get_u32(page + META_VERSION) != WS_FORMAT_VERSION ||
        ws_get_u32(page + META_PAGE_SIZE) != WS_PAGE_SIZE) {
        st = WS_ERR_FORMAT;
    } else if (ws_get_u32(page + META_NSERIES) > WS_MAX_SERIES ||
               ws_get_u32(page + META_PAGE_COUNT) > db->pager.page_count ||
               root >= db->pager.page_count ||
               ws_bpt_init(&db->tree, &db->bp, root, height, WS_BPT_LEAF_MAX,
                           WS_BPT_INTERNAL_MAX) != WS_OK) {
        st = WS_ERR_CORRUPT;
    } else {
        db->nseries = ws_get_u32(page + META_NSERIES);
        for (uint32_t i = 0; i < db->nseries; i++) {
            const uint8_t *e = page + META_CATALOG + (size_t)i * CATALOG_ENTRY;
            ws_series *s = &db->series[i];
            memcpy(s->name, e, CATALOG_NAME);
            s->name[WS_MAX_NAME_LEN] = '\0';
            s->fs = get_double(e + CATALOG_NAME);
            s->stored = ws_get_u64(e + CATALOG_NAME + 8);
        }
    }
    ws_bp_unpin(&db->bp, 0, 0);
    return st;
}

/* ---------- open / close ---------- */

static void free_db(ws_db *db) {
    for (uint32_t i = 0; i < WS_MAX_SERIES; i++) {
        free(db->series[i].tail);
    }
    ws_bp_destroy(&db->bp);
    if (db->pager.fd >= 0) {
        ws_pager_close(&db->pager);
    }
    free(db);
}

ws_status ws_open(const char *path, int create, size_t pool_frames, ws_db **out) {
    if (path == NULL || out == NULL || pool_frames < WS_MIN_POOL_FRAMES) {
        return WS_ERR_ARG;
    }
    *out = NULL;
    ws_db *db = calloc(1, sizeof *db);
    if (db == NULL) {
        return WS_ERR_NOMEM;
    }
    db->pager.fd = -1;
    ws_status st = ws_pager_open(&db->pager, path, create);
    if (st == WS_OK) {
        st = ws_bp_init(&db->bp, &db->pager, pool_frames);
    }
    if (st == WS_OK && create) {
        ws_page_id meta;
        st = ws_pager_alloc(&db->pager, &meta); /* page 0 */
        if (st == WS_OK) {
            st = ws_bpt_init(&db->tree, &db->bp, WS_NO_PAGE, 0, WS_BPT_LEAF_MAX,
                             WS_BPT_INTERNAL_MAX);
        }
        if (st == WS_OK) {
            st = write_meta(db);
        }
        if (st == WS_OK) {
            st = ws_bp_flush_all(&db->bp);
        }
    } else if (st == WS_OK) {
        st = read_meta(db);
    }
    /* Tails are allocated only for series that exist (64 KiB each). */
    for (uint32_t i = 0; st == WS_OK && i < db->nseries; i++) {
        db->series[i].tail = malloc(TAIL_CAP * sizeof(int32_t));
        if (db->series[i].tail == NULL) {
            st = WS_ERR_NOMEM;
        }
    }
    if (st != WS_OK) {
        free_db(db);
        return st;
    }
    *out = db;
    return WS_OK;
}

ws_status ws_close(ws_db *db) {
    if (db == NULL) {
        return WS_OK;
    }
    ws_status st = ws_flush(db);
    free_db(db);
    return st;
}

/* ---------- catalog ---------- */

static ws_series *get_series(ws_db *db, uint32_t id) {
    return (db != NULL && id < db->nseries) ? &db->series[id] : NULL;
}

ws_status ws_create_series(ws_db *db, const char *name, double fs, uint32_t *id) {
    if (db == NULL || name == NULL || id == NULL || !(fs > 0.0)) {
        return WS_ERR_ARG;
    }
    size_t len = strlen(name);
    if (len == 0 || len > WS_MAX_NAME_LEN) {
        return WS_ERR_ARG;
    }
    if (db->write_error != WS_OK) {
        return db->write_error;
    }
    uint32_t existing;
    if (ws_find_series(db, name, &existing) == WS_OK) {
        return WS_ERR_EXISTS;
    }
    if (db->nseries == WS_MAX_SERIES) {
        return WS_ERR_LIMIT;
    }
    ws_series *s = &db->series[db->nseries];
    s->tail = malloc(TAIL_CAP * sizeof(int32_t));
    if (s->tail == NULL) {
        return WS_ERR_NOMEM;
    }
    memset(s->name, 0, sizeof s->name);
    memcpy(s->name, name, len);
    s->fs = fs;
    s->stored = 0;
    s->tail_n = 0;
    *id = db->nseries++;
    return WS_OK;
}

ws_status ws_find_series(const ws_db *db, const char *name, uint32_t *id) {
    if (db == NULL || name == NULL || id == NULL) {
        return WS_ERR_ARG;
    }
    for (uint32_t i = 0; i < db->nseries; i++) {
        if (strncmp(db->series[i].name, name, sizeof db->series[i].name) == 0) {
            *id = i;
            return WS_OK;
        }
    }
    return WS_ERR_NOT_FOUND;
}

ws_status ws_series_count(const ws_db *db, uint32_t *count) {
    if (db == NULL || count == NULL) {
        return WS_ERR_ARG;
    }
    *count = db->nseries;
    return WS_OK;
}

ws_status ws_series_info(const ws_db *db, uint32_t id, ws_series_info_t *info) {
    if (db == NULL || info == NULL || id >= db->nseries) {
        return db == NULL || info == NULL ? WS_ERR_ARG : WS_ERR_NOT_FOUND;
    }
    const ws_series *s = &db->series[id];
    memcpy(info->name, s->name, sizeof info->name);
    info->fs = s->fs;
    info->n_samples = s->stored + s->tail_n;
    return WS_OK;
}

/* ---------- writing blocks ---------- */

/*
 * An I/O or corruption error can stop a write half-way: a data page written
 * but not indexed, or a B+ tree split done at one level but not the next.
 * Without a log the handle cannot undo that, so it stops writing: the error
 * becomes sticky, and ws_close does not rewrite the meta page over a file
 * whose tree may be inconsistent. Other errors (WS_ERR_POOL_FULL, WS_ERR_LIMIT,
 * ...) are detected before anything is changed and are not sticky.
 */
static ws_status note_write_error(ws_db *db, ws_status st) {
    if ((st == WS_ERR_IO || st == WS_ERR_CORRUPT) && db->write_error == WS_OK) {
        db->write_error = st;
    }
    return st;
}

/*
 * Encodes as many samples of samples[0..n) as fit in one data page, writes
 * the page, indexes it with its summary, and reports how many were used.
 */
static ws_status write_block(ws_db *db, uint32_t id, const int32_t *samples, size_t n,
                             size_t *used) {
    ws_series *s = &db->series[id];
    size_t len;
    size_t k = ws_codec_encode(samples, n, db->payload, WS_DP_PAYLOAD_CAP, &len);
    if (k == 0) {
        return WS_ERR_ARG; /* cannot happen: one sample takes at most 5 bytes */
    }
    ws_leaf_entry e;
    e.key.series = id;
    e.key.start = s->stored;
    e.count = (uint32_t)k;
    e.min = samples[0];
    e.max = samples[0];
    e.sum = 0;
    for (size_t i = 0; i < k; i++) {
        e.min = samples[i] < e.min ? samples[i] : e.min;
        e.max = samples[i] > e.max ? samples[i] : e.max;
        e.sum += samples[i];
    }
    uint8_t *page;
    ws_status st = ws_bp_new_page(&db->bp, &e.page, &page);
    if (st != WS_OK) {
        return st;
    }
    ws_data_page_write(page, id, e.key.start, e.count, db->payload, (uint32_t)len);
    st = ws_bp_unpin(&db->bp, e.page, 1);
    if (st == WS_OK) {
        st = ws_bpt_insert(&db->tree, &e);
    }
    if (st == WS_OK) {
        s->stored += k;
        *used = k;
    }
    return st;
}

/* Writes blocks from the front of the tail while it holds at least `keep_below`
 * samples, then shifts the remainder to the front. */
static ws_status drain_tail(ws_db *db, uint32_t id, size_t keep_below) {
    ws_series *s = &db->series[id];
    size_t done = 0;
    while (s->tail_n - done >= keep_below && s->tail_n > done) {
        size_t used;
        ws_status st = write_block(db, id, s->tail + done, s->tail_n - done, &used);
        if (st != WS_OK) {
            /* Keep the unwritten samples so that nothing is lost. */
            memmove(s->tail, s->tail + done, (s->tail_n - done) * sizeof(int32_t));
            s->tail_n -= done;
            return st;
        }
        done += used;
    }
    memmove(s->tail, s->tail + done, (s->tail_n - done) * sizeof(int32_t));
    s->tail_n -= done;
    return WS_OK;
}

ws_status ws_append(ws_db *db, uint32_t id, const int32_t *samples, size_t n) {
    ws_series *s = get_series(db, id);
    if (s == NULL || (samples == NULL && n > 0)) {
        return s == NULL && db != NULL ? WS_ERR_NOT_FOUND : WS_ERR_ARG;
    }
    if (db->write_error != WS_OK) {
        return db->write_error;
    }
    size_t pos = 0;
    while (pos < n) {
        size_t room = TAIL_CAP - s->tail_n;
        size_t take = n - pos < room ? n - pos : room;
        memcpy(s->tail + s->tail_n, samples + pos, take * sizeof(int32_t));
        s->tail_n += take;
        pos += take;
        /* Only full pages are written here; the short remainder waits. */
        ws_status st = drain_tail(db, id, TAIL_TRIGGER);
        if (st != WS_OK) {
            return note_write_error(db, st);
        }
    }
    return WS_OK;
}

ws_status ws_flush(ws_db *db) {
    if (db == NULL) {
        return WS_ERR_ARG;
    }
    if (db->write_error != WS_OK) {
        return db->write_error;
    }
    for (uint32_t i = 0; i < db->nseries; i++) {
        ws_status st = drain_tail(db, i, 1); /* write everything, short last block included */
        if (st != WS_OK) {
            return note_write_error(db, st);
        }
    }
    ws_status st = write_meta(db);
    if (st == WS_OK) {
        st = ws_bp_flush_all(&db->bp);
    }
    if (st == WS_OK) {
        st = ws_pager_sync(&db->pager);
    }
    return note_write_error(db, st);
}

/* ---------- reading blocks ---------- */

/*
 * Positions a cursor on the block of series `id` that contains sample `start`
 * (start < stored). Returns WS_ERR_CORRUPT if the index disagrees with the
 * catalog.
 */
static ws_status seek_block(ws_db *db, uint32_t id, uint64_t start, ws_bpt_cursor *c,
                            ws_leaf_entry *e) {
    ws_key key = {id, start};
    ws_status st = ws_bpt_seek_le(&db->tree, key, c);
    if (st != WS_OK) {
        return st;
    }
    if (!c->valid) {
        return WS_ERR_CORRUPT;
    }
    st = ws_bpt_cursor_get(c, e);
    if (st == WS_OK && (e->key.series != id || e->key.start + e->count <= start)) {
        st = WS_ERR_CORRUPT;
    }
    return st;
}

/* Reads, validates and decodes the data page of a block into out[0..count). */
static ws_status decode_block(ws_db *db, const ws_leaf_entry *e, int32_t *out) {
    uint8_t *page;
    ws_status st = ws_bp_fetch(&db->bp, e->page, &page);
    if (st != WS_OK) {
        return st;
    }
    /* The CRC is verified once, when the page comes from the file; a page
     * that is still cached was either verified then or written by us. */
    ws_data_header h;
    int checked = ws_bp_is_checked(&db->bp, e->page);
    st = checked ? ws_data_page_parse(page, &h) : ws_data_page_read(page, &h);
    if (st == WS_OK && !checked) {
        ws_bp_set_checked(&db->bp, e->page);
    }
    if (st == WS_OK &&
        (h.series != e->key.series || h.start != e->key.start || h.count != e->count)) {
        st = WS_ERR_CORRUPT; /* the index and the page must describe the same block */
    }
    if (st == WS_OK) {
        st = ws_codec_decode(h.payload, h.payload_len, h.count, out);
    }
    ws_bp_unpin(&db->bp, e->page, 0);
    return st;
}

/* Moves the cursor to the next block of the same series; *more = 0 at the end. */
static ws_status next_block(ws_db *db, uint32_t id, ws_bpt_cursor *c, ws_leaf_entry *e, int *more) {
    ws_status st = ws_bpt_cursor_next(c);
    if (st != WS_OK) {
        return st;
    }
    *more = 0;
    if (!c->valid) {
        return WS_OK;
    }
    st = ws_bpt_cursor_get(c, e);
    if (st == WS_OK) {
        *more = e->key.series == id;
    }
    (void)db;
    return st;
}

/* Clips [start, end) to the series length. Returns 0 if the range is empty. */
static int clip_range(const ws_series *s, uint64_t *start, uint64_t *end) {
    uint64_t total = s->stored + s->tail_n;
    if (*end > total) {
        *end = total;
    }
    return *start < *end;
}

ws_status ws_read(ws_db *db, uint32_t id, uint64_t start, uint64_t end, int32_t *out, size_t cap,
                  size_t *n_out) {
    ws_series *s = get_series(db, id);
    if (s == NULL || n_out == NULL) {
        return s == NULL && db != NULL ? WS_ERR_NOT_FOUND : WS_ERR_ARG;
    }
    *n_out = 0;
    if (!clip_range(s, &start, &end)) {
        return WS_OK;
    }
    uint64_t need = end - start;
    if (need > cap || out == NULL) {
        *n_out = (size_t)need;
        return WS_ERR_BUFFER;
    }
    uint64_t pos = start; /* next sample to produce */
    if (pos < s->stored) {
        uint64_t bend = end < s->stored ? end : s->stored;
        ws_bpt_cursor c;
        ws_leaf_entry e;
        ws_status st = seek_block(db, id, pos, &c, &e);
        int more = 1;
        while (st == WS_OK && more && pos < bend) {
            uint64_t b0 = e.key.start, b1 = e.key.start + e.count;
            if (b0 != pos && pos != start) {
                return WS_ERR_CORRUPT; /* blocks of a series must be contiguous */
            }
            uint64_t from = pos, to = bend < b1 ? bend : b1;
            if (from == b0 && to == b1) {
                st = decode_block(db, &e, out + (from - start)); /* whole block: no copy */
            } else {
                st = decode_block(db, &e, db->scratch);
                if (st == WS_OK) {
                    memcpy(out + (from - start), db->scratch + (from - b0),
                           (size_t)(to - from) * sizeof(int32_t));
                }
            }
            pos = to;
            if (st == WS_OK && pos < bend) {
                st = next_block(db, id, &c, &e, &more);
            }
        }
        if (st != WS_OK) {
            return st;
        }
        if (pos < bend) {
            return WS_ERR_CORRUPT; /* the index ended before the catalog said */
        }
    }
    if (pos < end) { /* the remainder lives in the in-memory tail */
        memcpy(out + (pos - start), s->tail + (pos - s->stored),
               (size_t)(end - pos) * sizeof(int32_t));
    }
    *n_out = (size_t)need;
    return WS_OK;
}

/* ---------- aggregates ---------- */

static void agg_reset(ws_agg_t *a) {
    a->count = 0;
    a->min = INT32_MAX;
    a->max = INT32_MIN;
    a->sum = 0;
}

static void agg_add_sample(ws_agg_t *a, int32_t v) {
    a->count++;
    a->min = v < a->min ? v : a->min;
    a->max = v > a->max ? v : a->max;
    a->sum += v;
}

static void agg_add_summary(ws_agg_t *a, const ws_leaf_entry *e) {
    a->count += e->count;
    a->min = e->min < a->min ? e->min : a->min;
    a->max = e->max > a->max ? e->max : a->max;
    a->sum += e->sum;
}

static void agg_finish(ws_agg_t *a) {
    if (a->count == 0) {
        a->min = 0;
        a->max = 0;
    }
}

/*
 * Adds samples x[0..n), whose first sample has index `first`, to the windows.
 * Each window's share of the run is reduced in local variables first and then
 * merged into out[w] once, so the inner loop does not store to memory on every
 * sample and the compiler can vectorise it.
 */
static void add_run(ws_agg_t *out, uint64_t start, uint64_t window, uint64_t first,
                    const int32_t *x, uint64_t n) {
    uint64_t w = (first - start) / window;
    uint64_t left_in_window = window - (first - start) % window;
    uint64_t i = 0;
    while (i < n) {
        uint64_t m = n - i < left_in_window ? n - i : left_in_window;
        int32_t mn = x[i], mx = x[i];
        int64_t sum = 0;
        for (uint64_t j = i; j < i + m; j++) {
            mn = x[j] < mn ? x[j] : mn;
            mx = x[j] > mx ? x[j] : mx;
            sum += x[j];
        }
        ws_agg_t *a = &out[w];
        a->count += m;
        a->min = mn < a->min ? mn : a->min;
        a->max = mx > a->max ? mx : a->max;
        a->sum += sum;
        i += m;
        w++;
        left_in_window = window;
    }
}

ws_status ws_window_agg(ws_db *db, uint32_t id, uint64_t start, uint64_t end, uint64_t window,
                        ws_agg_t *out, size_t cap, size_t *n_out) {
    ws_series *s = get_series(db, id);
    if (s == NULL || n_out == NULL || window == 0) {
        return s == NULL && db != NULL ? WS_ERR_NOT_FOUND : WS_ERR_ARG;
    }
    *n_out = 0;
    if (!clip_range(s, &start, &end)) {
        return WS_OK;
    }
    uint64_t nwin = (end - start + window - 1) / window;
    if (nwin > cap || out == NULL) {
        *n_out = (size_t)nwin;
        return WS_ERR_BUFFER;
    }
    for (uint64_t w = 0; w < nwin; w++) {
        agg_reset(&out[w]);
    }
    uint64_t pos = start;
    if (pos < s->stored) {
        uint64_t bend = end < s->stored ? end : s->stored;
        ws_bpt_cursor c;
        ws_leaf_entry e;
        ws_status st = seek_block(db, id, pos, &c, &e);
        int more = 1;
        while (st == WS_OK && more && pos < bend) {
            uint64_t b0 = e.key.start, b1 = e.key.start + e.count;
            if (b0 != pos && pos != start) {
                return WS_ERR_CORRUPT; /* blocks of a series must be contiguous */
            }
            uint64_t from = pos, to = bend < b1 ? bend : b1;
            int whole_block = from == b0 && to == b1;
            int one_window = (from - start) / window == (to - 1 - start) / window;
            if (whole_block && one_window) {
                /* The summary in the leaf is enough: no data page is read. */
                agg_add_summary(&out[(from - start) / window], &e);
            } else {
                st = decode_block(db, &e, db->scratch);
                if (st == WS_OK) {
                    add_run(out, start, window, from, db->scratch + (from - b0), to - from);
                }
            }
            pos = to;
            if (st == WS_OK && pos < bend) {
                st = next_block(db, id, &c, &e, &more);
            }
        }
        if (st != WS_OK) {
            return st;
        }
        if (pos < bend) {
            return WS_ERR_CORRUPT;
        }
    }
    if (pos < end) {
        add_run(out, start, window, pos, s->tail + (pos - s->stored), end - pos);
    }
    for (uint64_t w = 0; w < nwin; w++) {
        agg_finish(&out[w]);
    }
    *n_out = (size_t)nwin;
    return WS_OK;
}

ws_status ws_series_summary(ws_db *db, uint32_t id, ws_agg_t *out) {
    ws_series *s = get_series(db, id);
    if (s == NULL || out == NULL) {
        return s == NULL && db != NULL ? WS_ERR_NOT_FOUND : WS_ERR_ARG;
    }
    agg_reset(out);
    if (s->stored > 0) {
        ws_bpt_cursor c;
        ws_leaf_entry e;
        ws_status st = seek_block(db, id, 0, &c, &e);
        int more = 1;
        while (st == WS_OK && more) {
            agg_add_summary(out, &e);
            st = next_block(db, id, &c, &e, &more);
        }
        if (st != WS_OK) {
            return st;
        }
        if (out->count != s->stored) {
            return WS_ERR_CORRUPT;
        }
    }
    for (size_t i = 0; i < s->tail_n; i++) {
        agg_add_sample(out, s->tail[i]);
    }
    agg_finish(out);
    return WS_OK;
}

/* ---------- I/O statistics ---------- */

ws_status ws_get_io_stats(const ws_db *db, ws_io_stats_t *out) {
    if (db == NULL || out == NULL) {
        return WS_ERR_ARG;
    }
    out->page_reads = db->pager.reads;
    out->page_writes = db->pager.writes;
    out->cache_hits = db->bp.hits;
    out->cache_misses = db->bp.misses;
    return WS_OK;
}

ws_status ws_reset_io_stats(ws_db *db) {
    if (db == NULL) {
        return WS_ERR_ARG;
    }
    db->pager.reads = 0;
    db->pager.writes = 0;
    db->bp.hits = 0;
    db->bp.misses = 0;
    return WS_OK;
}

ws_status ws_drop_cache(ws_db *db) {
    if (db == NULL) {
        return WS_ERR_ARG;
    }
    if (db->write_error != WS_OK) {
        return db->write_error; /* dropping would write back dirty pages */
    }
    return note_write_error(db, ws_bp_drop_all(&db->bp));
}
