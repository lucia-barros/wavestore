/*
 * wavestore.h - public API of WaveStore, a single-file storage engine for
 * integer physiological waveforms.
 *
 * Conventions
 * - Every function returns WS_OK (0) or a negative ws_status.
 * - Results are written through out-parameters into memory owned by the
 *   caller. WaveStore never returns pointers to its own memory.
 * - Sample positions are 0-based indices within a series. Ranges are
 *   half-open, [start, end), and are clipped to the samples stored.
 * - A ws_db handle must not be used from two threads at the same time.
 * - Error state: once ws_append, ws_flush or ws_drop_cache has returned
 *   WS_ERR_IO or WS_ERR_CORRUPT, a write may have stopped half-way and there
 *   is no log to undo it. From then on every call that writes
 *   (ws_create_series, ws_append, ws_flush, ws_drop_cache) returns that same
 *   error, and ws_close frees the handle without rewriting the meta page.
 *   Reads still run but may return WS_ERR_CORRUPT. Other errors leave the
 *   database unchanged and do not set the error state.
 */
#ifndef WAVESTORE_WAVESTORE_H
#define WAVESTORE_WAVESTORE_H

#include <stddef.h>
#include <stdint.h>

#include "wavestore/status.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WS_MAX_SERIES 200    /* catalog capacity of the meta page */
#define WS_MAX_NAME_LEN 23   /* series names are at most 23 bytes */
#define WS_MIN_POOL_FRAMES 4 /* smallest buffer pool accepted by ws_open */

typedef struct ws_db ws_db;

typedef struct ws_series_info_t {
    char name[WS_MAX_NAME_LEN + 1];
    double fs;          /* sampling rate in Hz, as given at creation */
    uint64_t n_samples; /* samples appended so far (flushed or not) */
} ws_series_info_t;

/* Aggregate of a set of samples. For count == 0, min/max/sum are 0. */
typedef struct ws_agg_t {
    uint64_t count;
    int32_t min;
    int32_t max;
    int64_t sum; /* exact; the mean is sum / count */
} ws_agg_t;

typedef struct ws_io_stats_t {
    uint64_t page_reads;   /* pages read from the file */
    uint64_t page_writes;  /* pages written to the file */
    uint64_t cache_hits;   /* page requests served by the buffer pool */
    uint64_t cache_misses; /* page requests that needed a file read */
} ws_io_stats_t;

/*
 * Opens a database file.
 *   create != 0: creates a new, empty database (an existing file is
 *                overwritten).
 *   create == 0: opens an existing database; WS_ERR_FORMAT if the file is
 *                not a WaveStore database of this version.
 * pool_frames is the buffer-pool size in 8 KiB pages (>= WS_MIN_POOL_FRAMES).
 * On success *out receives a handle that must be released with ws_close.
 */
ws_status ws_open(const char *path, int create, size_t pool_frames, ws_db **out);

/* Flushes (see ws_flush), closes the file and frees the handle, even when the
 * flush fails; the flush status is returned. In the error state (see above)
 * nothing is flushed and the sticky error is returned. db may be NULL. */
ws_status ws_close(ws_db *db);

/*
 * Makes every appended sample durable: writes the in-memory tail of each
 * series as a final (possibly short) block, writes back dirty pages, rewrites
 * the meta page and calls fsync.
 */
ws_status ws_flush(ws_db *db);

/*
 * Creates an empty series. name: 1..WS_MAX_NAME_LEN bytes; fs > 0.
 * Errors: WS_ERR_EXISTS (name taken), WS_ERR_LIMIT (WS_MAX_SERIES reached).
 */
ws_status ws_create_series(ws_db *db, const char *name, double fs, uint32_t *id);

/* Looks a series up by name. WS_ERR_NOT_FOUND if absent. */
ws_status ws_find_series(const ws_db *db, const char *name, uint32_t *id);

/* Number of series in the catalog. */
ws_status ws_series_count(const ws_db *db, uint32_t *count);

ws_status ws_series_info(const ws_db *db, uint32_t id, ws_series_info_t *info);

/*
 * Appends n samples to the end of series id. Samples are buffered in memory
 * and written in full blocks as soon as enough have accumulated; they are
 * visible to queries immediately and durable after ws_flush.
 */
ws_status ws_append(ws_db *db, uint32_t id, const int32_t *samples, size_t n);

/*
 * Copies the samples of [start, end) into out. *n_out receives the number of
 * samples in the clipped range. If cap < *n_out, nothing is copied and
 * WS_ERR_BUFFER is returned (so a caller can retry with a larger buffer).
 */
ws_status ws_read(ws_db *db, uint32_t id, uint64_t start, uint64_t end, int32_t *out, size_t cap,
                  size_t *n_out);

/*
 * Splits the clipped range [start, end) into consecutive windows of `window`
 * samples (the last one may be shorter) and stores one aggregate per window
 * in out. *n_out receives the number of windows. WS_ERR_BUFFER if cap is too
 * small. A block lying entirely inside one window is aggregated from its
 * index summary without reading its data page.
 */
ws_status ws_window_agg(ws_db *db, uint32_t id, uint64_t start, uint64_t end, uint64_t window,
                        ws_agg_t *out, size_t cap, size_t *n_out);

/* Aggregate of a whole series, computed from index summaries only. */
ws_status ws_series_summary(ws_db *db, uint32_t id, ws_agg_t *out);

/* I/O counters since open or since the last ws_reset_io_stats. */
ws_status ws_get_io_stats(const ws_db *db, ws_io_stats_t *out);
ws_status ws_reset_io_stats(ws_db *db);

/* Writes back and evicts every cached page, so that the next accesses read
 * from the file. Used to measure cold-cache I/O. */
ws_status ws_drop_cache(ws_db *db);

#ifdef __cplusplus
}
#endif

#endif /* WAVESTORE_WAVESTORE_H */
