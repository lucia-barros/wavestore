#include "bufpool.h"

#include <stdlib.h>

/* ---------- page-id -> frame hash table ----------
 *
 * Linear probing with backward-shift deletion: when an entry is removed, later
 * entries of the same probe run are moved back so that no "tombstones" are
 * needed and lookups stay short.
 */

static size_t slot_of(const ws_bufpool *bp, ws_page_id id) {
    /* Fibonacci hashing: multiply by 2^64 / golden ratio, keep the high bits. */
    return (size_t)(((uint64_t)id * 0x9E3779B97F4A7C15ULL) >> 32) & bp->table_mask;
}

static int32_t table_find(const ws_bufpool *bp, ws_page_id id) {
    size_t i = slot_of(bp, id);
    while (bp->table[i] >= 0) {
        if (bp->frames[bp->table[i]].page == id) {
            return bp->table[i];
        }
        i = (i + 1) & bp->table_mask;
    }
    return -1;
}

static void table_insert(ws_bufpool *bp, ws_page_id id, int32_t frame) {
    size_t i = slot_of(bp, id);
    while (bp->table[i] >= 0) {
        i = (i + 1) & bp->table_mask;
    }
    bp->table[i] = frame;
}

static void table_remove(ws_bufpool *bp, ws_page_id id) {
    size_t i = slot_of(bp, id);
    while (bp->frames[bp->table[i]].page != id) {
        i = (i + 1) & bp->table_mask;
    }
    bp->table[i] = -1;
    size_t j = i;
    for (;;) {
        j = (j + 1) & bp->table_mask;
        if (bp->table[j] < 0) {
            return;
        }
        size_t home = slot_of(bp, bp->frames[bp->table[j]].page);
        /* The entry at j may move back to the hole at i only if its home slot
         * is not cyclically inside (i, j]; otherwise lookups would miss it. */
        int home_in_between = (i <= j) ? (home > i && home <= j) : (home > i || home <= j);
        if (!home_in_between) {
            bp->table[i] = bp->table[j];
            bp->table[j] = -1;
            i = j;
        }
    }
}

/* ---------- lifecycle ---------- */

ws_status ws_bp_init(ws_bufpool *bp, ws_pager *pager, size_t nframes) {
    if (bp == NULL || pager == NULL || nframes == 0 || nframes > (size_t)INT32_MAX / 2) {
        return WS_ERR_ARG;
    }
    size_t table_size = 1;
    while (table_size < 2 * nframes) {
        table_size <<= 1; /* load factor <= 0.5 keeps probe runs short */
    }
    bp->pager = pager;
    bp->nframes = nframes;
    bp->data = malloc(nframes * WS_PAGE_SIZE);
    bp->frames = calloc(nframes, sizeof *bp->frames);
    bp->table = malloc(table_size * sizeof *bp->table);
    if (bp->data == NULL || bp->frames == NULL || bp->table == NULL) {
        ws_bp_destroy(bp);
        return WS_ERR_NOMEM;
    }
    for (size_t i = 0; i < table_size; i++) {
        bp->table[i] = -1;
    }
    bp->table_mask = table_size - 1;
    bp->hand = 0;
    bp->pinned = 0;
    bp->hits = 0;
    bp->misses = 0;
    return WS_OK;
}

void ws_bp_destroy(ws_bufpool *bp) {
    free(bp->data);
    free(bp->frames);
    free(bp->table);
    bp->data = NULL;
    bp->frames = NULL;
    bp->table = NULL;
}

static uint8_t *frame_data(ws_bufpool *bp, size_t f) {
    return bp->data + f * WS_PAGE_SIZE;
}

/* ---------- Clock replacement ---------- */

/*
 * Picks a frame for a new page: an empty frame if there is one, otherwise the
 * first unpinned frame whose reference bit is clear. Frames with the bit set
 * get a second chance: the bit is cleared and the hand moves on. Two full
 * sweeps are enough: the first clears every bit, the second must find a
 * victim unless every frame is pinned.
 */
static ws_status choose_victim(ws_bufpool *bp, size_t *out) {
    for (size_t step = 0; step < 2 * bp->nframes; step++) {
        size_t f = bp->hand;
        bp->hand = (bp->hand + 1) % bp->nframes;
        ws_frame *fr = &bp->frames[f];
        if (!fr->valid) {
            *out = f;
            return WS_OK;
        }
        if (fr->pin > 0) {
            continue;
        }
        if (fr->ref) {
            fr->ref = 0;
            continue;
        }
        if (fr->dirty) {
            ws_status st = ws_pager_write(bp->pager, fr->page, frame_data(bp, f));
            if (st != WS_OK) {
                return st;
            }
            fr->dirty = 0;
        }
        table_remove(bp, fr->page);
        fr->valid = 0;
        *out = f;
        return WS_OK;
    }
    return WS_ERR_POOL_FULL;
}

/* ---------- public operations ---------- */

ws_status ws_bp_fetch(ws_bufpool *bp, ws_page_id id, uint8_t **data) {
    int32_t hit = table_find(bp, id);
    if (hit >= 0) {
        ws_frame *fr = &bp->frames[hit];
        if (fr->pin++ == 0) {
            bp->pinned++;
        }
        fr->ref = 1;
        bp->hits++;
        *data = frame_data(bp, (size_t)hit);
        return WS_OK;
    }
    size_t f;
    ws_status st = choose_victim(bp, &f);
    if (st != WS_OK) {
        return st;
    }
    st = ws_pager_read(bp->pager, id, frame_data(bp, f));
    if (st != WS_OK) {
        return st; /* the frame stays empty */
    }
    ws_frame *fr = &bp->frames[f];
    fr->page = id;
    fr->pin = 1;
    fr->valid = 1;
    fr->dirty = 0;
    fr->ref = 1;
    fr->checked = 0; /* bytes just came from the file */
    table_insert(bp, id, (int32_t)f);
    bp->pinned++;
    bp->misses++;
    *data = frame_data(bp, f);
    return WS_OK;
}

ws_status ws_bp_new_page(ws_bufpool *bp, ws_page_id *id, uint8_t **data) {
    size_t f;
    ws_status st = choose_victim(bp, &f);
    if (st != WS_OK) {
        return st;
    }
    ws_page_id new_id;
    st = ws_pager_alloc(bp->pager, &new_id);
    if (st != WS_OK) {
        return st;
    }
    memset(frame_data(bp, f), 0, WS_PAGE_SIZE);
    ws_frame *fr = &bp->frames[f];
    fr->page = new_id;
    fr->pin = 1;
    fr->valid = 1;
    fr->dirty = 1; /* must reach the file even if the caller writes nothing */
    fr->ref = 1;
    fr->checked = 1; /* created in memory, nothing to verify */
    table_insert(bp, new_id, (int32_t)f);
    bp->pinned++;
    *id = new_id;
    *data = frame_data(bp, f);
    return WS_OK;
}

ws_status ws_bp_unpin(ws_bufpool *bp, ws_page_id id, int dirty) {
    int32_t f = table_find(bp, id);
    if (f < 0 || bp->frames[f].pin == 0) {
        return WS_ERR_ARG;
    }
    if (--bp->frames[f].pin == 0) {
        bp->pinned--;
    }
    if (dirty) {
        bp->frames[f].dirty = 1;
    }
    return WS_OK;
}

int ws_bp_is_checked(const ws_bufpool *bp, ws_page_id id) {
    int32_t f = table_find(bp, id);
    return f >= 0 && bp->frames[f].checked;
}

void ws_bp_set_checked(ws_bufpool *bp, ws_page_id id) {
    int32_t f = table_find(bp, id);
    if (f >= 0) {
        bp->frames[f].checked = 1;
    }
}

size_t ws_bp_unpinned_frames(const ws_bufpool *bp) {
    return bp->nframes - bp->pinned;
}

ws_status ws_bp_flush_all(ws_bufpool *bp) {
    for (size_t f = 0; f < bp->nframes; f++) {
        ws_frame *fr = &bp->frames[f];
        if (fr->valid && fr->dirty) {
            ws_status st = ws_pager_write(bp->pager, fr->page, frame_data(bp, f));
            if (st != WS_OK) {
                return st;
            }
            fr->dirty = 0;
        }
    }
    return WS_OK;
}

ws_status ws_bp_drop_all(ws_bufpool *bp) {
    for (size_t f = 0; f < bp->nframes; f++) {
        if (bp->frames[f].valid && bp->frames[f].pin > 0) {
            return WS_ERR_POOL_FULL;
        }
    }
    ws_status st = ws_bp_flush_all(bp);
    if (st != WS_OK) {
        return st;
    }
    for (size_t f = 0; f < bp->nframes; f++) {
        bp->frames[f].valid = 0;
        bp->frames[f].ref = 0;
    }
    for (size_t i = 0; i <= bp->table_mask; i++) {
        bp->table[i] = -1;
    }
    bp->hand = 0;
    return WS_OK;
}
