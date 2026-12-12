/*
 * bufpool.h - a fixed-size page cache with Clock (second-chance) replacement.
 *
 * Usage pattern for every page access:
 *
 *     uint8_t *data;
 *     ws_bp_fetch(bp, id, &data);   // pins the page in a frame
 *     ... read or modify data[0 .. WS_PAGE_SIZE) ...
 *     ws_bp_unpin(bp, id, modified); // the frame may now be evicted
 *
 * A pinned frame is never evicted, so `data` stays valid until the matching
 * unpin. A page that is pinned twice must be unpinned twice. Dirty frames are
 * written back when they are evicted or when ws_bp_flush_all is called.
 */
#ifndef WAVESTORE_BUFPOOL_H
#define WAVESTORE_BUFPOOL_H

#include <stddef.h>
#include <stdint.h>

#include "pager.h"

typedef struct ws_frame {
    ws_page_id page; /* page held by this frame (meaningful only if valid) */
    uint32_t pin;    /* number of outstanding fetches */
    uint8_t valid;   /* 1 if the frame holds a page */
    uint8_t dirty;   /* 1 if the frame differs from the file */
    uint8_t ref;     /* Clock reference bit: set on every access */
    uint8_t checked; /* set by the caller once the page's checksum was verified */
} ws_frame;

typedef struct ws_bufpool {
    ws_pager *pager;
    size_t nframes;
    uint8_t *data; /* nframes * WS_PAGE_SIZE bytes */
    ws_frame *frames;
    int32_t *table;    /* open-addressing page-id -> frame map, -1 = empty */
    size_t table_mask; /* table size - 1 (size is a power of two >= 2 * nframes) */
    size_t hand;       /* Clock hand */
    size_t pinned;     /* frames with pin > 0 */
    uint64_t hits;
    uint64_t misses;
} ws_bufpool;

/* Allocates nframes frames (nframes >= 1). The pager must outlive the pool. */
ws_status ws_bp_init(ws_bufpool *bp, ws_pager *pager, size_t nframes);

/* Frees memory. Does NOT write dirty pages: call ws_bp_flush_all first. */
void ws_bp_destroy(ws_bufpool *bp);

/*
 * Pins page `id` and returns a pointer to its bytes. On a miss the page is
 * read from the file into a frame chosen by Clock (writing back the victim
 * first if it is dirty). Returns WS_ERR_POOL_FULL if every frame is pinned.
 */
ws_status ws_bp_fetch(ws_bufpool *bp, ws_page_id id, uint8_t **data);

/*
 * Allocates a new page at the end of the file, pins it in a frame filled with
 * zeros and marks it dirty. No read is issued.
 */
ws_status ws_bp_new_page(ws_bufpool *bp, ws_page_id *id, uint8_t **data);

/* Releases one pin. `dirty` != 0 records that the caller modified the page.
 * Returns WS_ERR_ARG if the page is not resident or not pinned. */
ws_status ws_bp_unpin(ws_bufpool *bp, ws_page_id id, int dirty);

/*
 * Per-frame "checked" flag, so that a page's checksum is verified once when it
 * is read from the file instead of on every cache hit. The flag is cleared
 * whenever the page is (re)loaded from the file and set for a page created by
 * ws_bp_new_page, whose bytes never came from the file. The page must be
 * pinned by the caller.
 */
int ws_bp_is_checked(const ws_bufpool *bp, ws_page_id id);
void ws_bp_set_checked(ws_bufpool *bp, ws_page_id id);

/* Number of frames that are not pinned and could therefore be reused. */
size_t ws_bp_unpinned_frames(const ws_bufpool *bp);

/* Writes every dirty frame back to the file (frames stay cached). */
ws_status ws_bp_flush_all(ws_bufpool *bp);

/* Flushes, then empties the pool so that the next access to any page is a
 * miss. Returns WS_ERR_POOL_FULL if some page is still pinned. */
ws_status ws_bp_drop_all(ws_bufpool *bp);

#endif /* WAVESTORE_BUFPOOL_H */
