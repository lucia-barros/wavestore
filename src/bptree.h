/*
 * bptree.h - B+ tree over block descriptors, stored in buffer-pool pages.
 *
 * Key: (series id, index of the block's first sample), compared
 * lexicographically. Each leaf entry describes one data block: where it is
 * (data page id) and a summary of its samples (count, min, max, sum), so that
 * aggregates can often skip the data page. See docs/design.md, section 5.
 *
 * Node layouts (all integers little-endian):
 *
 *   leaf:     [0] type=2  [2..3] n  [4..7] next-leaf page id  [16 + 40*i] entries
 *             entry: series u32 | start u64 | page u32 | count u32 |
 *                    min i32 | max i32 | sum i64 | reserved u32
 *   internal: [0] type=3  [2..3] n  [4..7] child 0            [16 + 16*i] entries
 *             entry: series u32 | start u64 | child i+1 u32
 *
 * An internal node with n keys has n + 1 children. Child i holds the keys k
 * with key[i-1] <= k < key[i]. The tree never deletes, so the first key of a
 * node created by a split stays equal to the separator stored in its parent.
 */
#ifndef WAVESTORE_BPTREE_H
#define WAVESTORE_BPTREE_H

#include <stdint.h>

#include "bufpool.h"

#define WS_BPT_HEADER 16
#define WS_BPT_LEAF_ENTRY 40
#define WS_BPT_INTERNAL_ENTRY 16
#define WS_BPT_LEAF_MAX ((WS_PAGE_SIZE - WS_BPT_HEADER) / WS_BPT_LEAF_ENTRY)         /* 204 */
#define WS_BPT_INTERNAL_MAX ((WS_PAGE_SIZE - WS_BPT_HEADER) / WS_BPT_INTERNAL_ENTRY) /* 511 */
#define WS_BPT_MAX_HEIGHT 48

typedef struct ws_key {
    uint32_t series;
    uint64_t start;
} ws_key;

typedef struct ws_leaf_entry {
    ws_key key;
    ws_page_id page; /* data page holding the block */
    uint32_t count;  /* samples in the block */
    int32_t min;
    int32_t max;
    int64_t sum;
} ws_leaf_entry;

typedef struct ws_bptree {
    ws_bufpool *bp;
    ws_page_id root;       /* WS_NO_PAGE when the tree is empty */
    uint32_t height;       /* 0 = empty, 1 = the root is a leaf */
    uint32_t leaf_cap;     /* entries per leaf, 3..WS_BPT_LEAF_MAX */
    uint32_t internal_cap; /* keys per internal node, 3..WS_BPT_INTERNAL_MAX */
} ws_bptree;

/* Position of one entry in a leaf, used to scan forwards. */
typedef struct ws_bpt_cursor {
    ws_bptree *tree;
    ws_page_id leaf;
    uint32_t index;
    int valid; /* 0 once the cursor has moved past the last entry */
} ws_bpt_cursor;

/* -1, 0 or 1 as a < b, a == b or a > b. */
int ws_key_cmp(ws_key a, ws_key b);

/*
 * Attaches a tree handle to an existing root (or WS_NO_PAGE / 0 for a new
 * tree). Capacities smaller than the page allows are useful in tests, because
 * they force many splits with few keys. Returns WS_ERR_ARG on bad capacities.
 */
ws_status ws_bpt_init(ws_bptree *t, ws_bufpool *bp, ws_page_id root, uint32_t height,
                      uint32_t leaf_cap, uint32_t internal_cap);

/*
 * Inserts an entry. Returns WS_ERR_EXISTS if the key is already present.
 *
 * An insert holds at most two pins at a time (the node being split and its
 * new sibling) and releases both before moving up a level. It therefore
 * checks first that at least two frames are unpinned and otherwise returns
 * WS_ERR_POOL_FULL with the tree unchanged; past that check a full pool cannot
 * interrupt a split half-way. An I/O error from the pager can still stop an
 * insert after a lower level was split, leaving the tree inconsistent: there
 * is no write-ahead log (docs/design.md, out of scope).
 */
ws_status ws_bpt_insert(ws_bptree *t, const ws_leaf_entry *e);

/*
 * Positions *c at the last entry whose key is <= key. If there is no such
 * entry (empty tree or key smaller than every key), c->valid is 0.
 */
ws_status ws_bpt_seek_le(ws_bptree *t, ws_key key, ws_bpt_cursor *c);

/* Positions *c at the first entry whose key is >= key (c->valid = 0 if none). */
ws_status ws_bpt_seek_ge(ws_bptree *t, ws_key key, ws_bpt_cursor *c);

/* Reads the entry under a valid cursor. */
ws_status ws_bpt_cursor_get(const ws_bpt_cursor *c, ws_leaf_entry *e);

/* Moves to the next entry, following the leaf chain; clears c->valid at the end. */
ws_status ws_bpt_cursor_next(ws_bpt_cursor *c);

/*
 * Verifies every structural invariant and stores the number of entries in
 * *n_entries: keys strictly increasing inside each node and inside the bounds
 * set by the parent, every leaf at depth `height`, minimum occupancy of
 * non-root nodes, and a leaf chain that visits the leaves in key order and
 * ends with WS_NO_PAGE. Returns WS_ERR_CORRUPT at the first violation.
 */
ws_status ws_bpt_check(ws_bptree *t, uint64_t *n_entries);

#endif /* WAVESTORE_BPTREE_H */
