#include "bptree.h"

#include <stdlib.h>

/* ---------- keys ---------- */

int ws_key_cmp(ws_key a, ws_key b) {
    if (a.series != b.series) {
        return a.series < b.series ? -1 : 1;
    }
    if (a.start != b.start) {
        return a.start < b.start ? -1 : 1;
    }
    return 0;
}

/* ---------- node accessors (byte-level, see the layout in bptree.h) ---------- */

static uint8_t node_type(const uint8_t *page) {
    return page[0];
}

static uint32_t node_n(const uint8_t *page) {
    return ws_get_u16(page + 2);
}

static void node_set_n(uint8_t *page, uint32_t n) {
    ws_put_u16(page + 2, (uint16_t)n);
}

/* Leaf: bytes 4..7 hold the next leaf. Internal: bytes 4..7 hold child 0. */
static ws_page_id node_link(const uint8_t *page) {
    return ws_get_u32(page + 4);
}

static void node_set_link(uint8_t *page, ws_page_id id) {
    ws_put_u32(page + 4, id);
}

static void node_init(uint8_t *page, uint8_t type) {
    memset(page, 0, WS_PAGE_SIZE);
    page[0] = type;
}

static uint8_t *leaf_slot(uint8_t *page, uint32_t i) {
    return page + WS_BPT_HEADER + (size_t)i * WS_BPT_LEAF_ENTRY;
}

static const uint8_t *leaf_slot_c(const uint8_t *page, uint32_t i) {
    return page + WS_BPT_HEADER + (size_t)i * WS_BPT_LEAF_ENTRY;
}

static ws_key leaf_key(const uint8_t *page, uint32_t i) {
    const uint8_t *s = leaf_slot_c(page, i);
    ws_key k = {ws_get_u32(s), ws_get_u64(s + 4)};
    return k;
}

static void leaf_get(const uint8_t *page, uint32_t i, ws_leaf_entry *e) {
    const uint8_t *s = leaf_slot_c(page, i);
    e->key.series = ws_get_u32(s);
    e->key.start = ws_get_u64(s + 4);
    e->page = ws_get_u32(s + 12);
    e->count = ws_get_u32(s + 16);
    e->min = ws_get_i32(s + 20);
    e->max = ws_get_i32(s + 24);
    e->sum = ws_get_i64(s + 28);
}

static void leaf_put(uint8_t *page, uint32_t i, const ws_leaf_entry *e) {
    uint8_t *s = leaf_slot(page, i);
    ws_put_u32(s, e->key.series);
    ws_put_u64(s + 4, e->key.start);
    ws_put_u32(s + 12, e->page);
    ws_put_u32(s + 16, e->count);
    ws_put_i32(s + 20, e->min);
    ws_put_i32(s + 24, e->max);
    ws_put_i64(s + 28, e->sum);
    ws_put_u32(s + 36, 0);
}

static const uint8_t *internal_slot_c(const uint8_t *page, uint32_t i) {
    return page + WS_BPT_HEADER + (size_t)i * WS_BPT_INTERNAL_ENTRY;
}

static ws_key internal_key(const uint8_t *page, uint32_t i) {
    const uint8_t *s = internal_slot_c(page, i);
    ws_key k = {ws_get_u32(s), ws_get_u64(s + 4)};
    return k;
}

/* Child i of an internal node, 0 <= i <= n. */
static ws_page_id internal_child(const uint8_t *page, uint32_t i) {
    return i == 0 ? node_link(page) : ws_get_u32(internal_slot_c(page, i - 1) + 12);
}

/* Writes key i together with child i + 1 (the child to the right of the key). */
static void internal_put(uint8_t *page, uint32_t i, ws_key k, ws_page_id right_child) {
    uint8_t *s = page + WS_BPT_HEADER + (size_t)i * WS_BPT_INTERNAL_ENTRY;
    ws_put_u32(s, k.series);
    ws_put_u64(s + 4, k.start);
    ws_put_u32(s + 12, right_child);
}

/* ---------- searches inside one node ---------- */

/* Number of leaf keys <= k (binary search). */
static uint32_t leaf_upper_bound(const uint8_t *page, ws_key k) {
    uint32_t lo = 0, hi = node_n(page);
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (ws_key_cmp(leaf_key(page, mid), k) <= 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

/* Number of internal keys <= k = index of the child to descend into. */
static uint32_t internal_child_index(const uint8_t *page, ws_key k) {
    uint32_t lo = 0, hi = node_n(page);
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (ws_key_cmp(internal_key(page, mid), k) <= 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

/* ---------- init ---------- */

ws_status ws_bpt_init(ws_bptree *t, ws_bufpool *bp, ws_page_id root, uint32_t height,
                      uint32_t leaf_cap, uint32_t internal_cap) {
    if (t == NULL || bp == NULL || leaf_cap < 3 || leaf_cap > WS_BPT_LEAF_MAX || internal_cap < 3 ||
        internal_cap > WS_BPT_INTERNAL_MAX || height > WS_BPT_MAX_HEIGHT ||
        (root == WS_NO_PAGE) != (height == 0)) {
        return WS_ERR_ARG;
    }
    t->bp = bp;
    t->root = root;
    t->height = height;
    t->leaf_cap = leaf_cap;
    t->internal_cap = internal_cap;
    return WS_OK;
}

/* ---------- insert ---------- */

/* Fetches a page and checks that it is a node of the expected type. */
static ws_status fetch_node(ws_bptree *t, ws_page_id id, uint8_t type, uint8_t **page) {
    ws_status st = ws_bp_fetch(t->bp, id, page);
    if (st != WS_OK) {
        return st;
    }
    if (node_type(*page) != type) {
        ws_bp_unpin(t->bp, id, 0);
        return WS_ERR_CORRUPT;
    }
    return WS_OK;
}

/*
 * Inserts e into a full leaf by splitting it. The left half keeps
 * ceil((cap + 1) / 2) entries, the new right leaf gets the rest and is linked
 * after the left one. Reports the separator (first key of the right leaf)
 * and the right leaf's page id for insertion into the parent.
 */
static ws_status split_leaf(ws_bptree *t, ws_page_id left_id, uint8_t *left, uint32_t pos,
                            const ws_leaf_entry *e, ws_key *sep, ws_page_id *right_id) {
    ws_leaf_entry tmp[WS_BPT_LEAF_MAX + 1];
    uint32_t n = node_n(left);
    for (uint32_t i = 0, j = 0; i <= n; i++) {
        if (i == pos) {
            tmp[i] = *e;
        } else {
            leaf_get(left, j++, &tmp[i]);
        }
    }
    uint32_t total = n + 1;
    uint32_t left_n = (total + 1) / 2;
    uint8_t *right;
    ws_status st = ws_bp_new_page(t->bp, right_id, &right);
    if (st != WS_OK) {
        return st;
    }
    node_init(right, WS_PAGE_LEAF);
    for (uint32_t i = left_n; i < total; i++) {
        leaf_put(right, i - left_n, &tmp[i]);
    }
    node_set_n(right, total - left_n);
    node_set_link(right, node_link(left)); /* right inherits the old next leaf */

    for (uint32_t i = 0; i < left_n; i++) {
        leaf_put(left, i, &tmp[i]);
    }
    memset(leaf_slot(left, left_n), 0, (size_t)(n - left_n) * WS_BPT_LEAF_ENTRY);
    node_set_n(left, left_n);
    node_set_link(left, *right_id);

    *sep = tmp[left_n].key;
    ws_bp_unpin(t->bp, *right_id, 1);
    (void)left_id;
    return WS_OK;
}

/*
 * Inserts (sep, right_child) into internal node `id` right after child
 * `child_idx`. If the node is full it is split: the middle key moves up and
 * *up_sep / *up_right describe the new right node (*split is set to 1).
 */
static ws_status insert_internal(ws_bptree *t, ws_page_id id, uint32_t child_idx, ws_key sep,
                                 ws_page_id right_child, int *split, ws_key *up_sep,
                                 ws_page_id *up_right) {
    uint8_t *page;
    ws_status st = fetch_node(t, id, WS_PAGE_INTERNAL, &page);
    if (st != WS_OK) {
        return st;
    }
    uint32_t n = node_n(page);
    if (n < t->internal_cap) {
        uint8_t *at = page + WS_BPT_HEADER + (size_t)child_idx * WS_BPT_INTERNAL_ENTRY;
        memmove(at + WS_BPT_INTERNAL_ENTRY, at, (size_t)(n - child_idx) * WS_BPT_INTERNAL_ENTRY);
        internal_put(page, child_idx, sep, right_child);
        node_set_n(page, n + 1);
        *split = 0;
        return ws_bp_unpin(t->bp, id, 1);
    }

    /* Full: gather n + 1 keys and n + 2 children in order, then split. */
    ws_key keys[WS_BPT_INTERNAL_MAX + 1];
    ws_page_id kids[WS_BPT_INTERNAL_MAX + 2];
    for (uint32_t i = 0, j = 0; i <= n; i++) {
        keys[i] = (i == child_idx) ? sep : internal_key(page, j++);
    }
    for (uint32_t i = 0, j = 0; i <= n + 1; i++) {
        kids[i] = (i == child_idx + 1) ? right_child : internal_child(page, j++);
    }
    uint32_t total = n + 1;
    uint32_t m = total / 2; /* keys[m] moves up to the parent */

    uint8_t *right;
    st = ws_bp_new_page(t->bp, up_right, &right);
    if (st != WS_OK) {
        ws_bp_unpin(t->bp, id, 0);
        return st;
    }
    node_init(right, WS_PAGE_INTERNAL);
    node_set_link(right, kids[m + 1]);
    for (uint32_t i = m + 1; i < total; i++) {
        internal_put(right, i - m - 1, keys[i], kids[i + 1]);
    }
    node_set_n(right, total - m - 1);
    ws_bp_unpin(t->bp, *up_right, 1);

    node_init(page, WS_PAGE_INTERNAL);
    node_set_link(page, kids[0]);
    for (uint32_t i = 0; i < m; i++) {
        internal_put(page, i, keys[i], kids[i + 1]);
    }
    node_set_n(page, m);
    *up_sep = keys[m];
    *split = 1;
    return ws_bp_unpin(t->bp, id, 1);
}

static ws_status new_root(ws_bptree *t, ws_key sep, ws_page_id right) {
    if (t->height >= WS_BPT_MAX_HEIGHT) {
        return WS_ERR_LIMIT;
    }
    ws_page_id id;
    uint8_t *page;
    ws_status st = ws_bp_new_page(t->bp, &id, &page);
    if (st != WS_OK) {
        return st;
    }
    node_init(page, WS_PAGE_INTERNAL);
    node_set_link(page, t->root);
    internal_put(page, 0, sep, right);
    node_set_n(page, 1);
    t->root = id;
    t->height++;
    return ws_bp_unpin(t->bp, id, 1);
}

ws_status ws_bpt_insert(ws_bptree *t, const ws_leaf_entry *e) {
    if (t == NULL || e == NULL) {
        return WS_ERR_ARG;
    }
    /* Every level of a split needs two frames at once; see bptree.h. */
    if (ws_bp_unpinned_frames(t->bp) < 2) {
        return WS_ERR_POOL_FULL;
    }
    ws_status st;
    uint8_t *page;
    if (t->root == WS_NO_PAGE) {
        ws_page_id id;
        st = ws_bp_new_page(t->bp, &id, &page);
        if (st != WS_OK) {
            return st;
        }
        node_init(page, WS_PAGE_LEAF);
        leaf_put(page, 0, e);
        node_set_n(page, 1);
        t->root = id;
        t->height = 1;
        return ws_bp_unpin(t->bp, id, 1);
    }

    /* Descend, remembering the path. No pin is held across levels. */
    ws_page_id path[WS_BPT_MAX_HEIGHT];
    uint32_t child_idx[WS_BPT_MAX_HEIGHT];
    ws_page_id id = t->root;
    for (uint32_t level = 0; level + 1 < t->height; level++) {
        st = fetch_node(t, id, WS_PAGE_INTERNAL, &page);
        if (st != WS_OK) {
            return st;
        }
        path[level] = id;
        child_idx[level] = internal_child_index(page, e->key);
        ws_page_id next = internal_child(page, child_idx[level]);
        ws_bp_unpin(t->bp, id, 0);
        id = next;
    }

    st = fetch_node(t, id, WS_PAGE_LEAF, &page);
    if (st != WS_OK) {
        return st;
    }
    uint32_t n = node_n(page);
    uint32_t pos = leaf_upper_bound(page, e->key);
    if (pos > 0 && ws_key_cmp(leaf_key(page, pos - 1), e->key) == 0) {
        ws_bp_unpin(t->bp, id, 0);
        return WS_ERR_EXISTS;
    }
    if (n < t->leaf_cap) {
        uint8_t *at = leaf_slot(page, pos);
        memmove(at + WS_BPT_LEAF_ENTRY, at, (size_t)(n - pos) * WS_BPT_LEAF_ENTRY);
        leaf_put(page, pos, e);
        node_set_n(page, n + 1);
        return ws_bp_unpin(t->bp, id, 1);
    }

    ws_key sep;
    ws_page_id right;
    st = split_leaf(t, id, page, pos, e, &sep, &right);
    ws_bp_unpin(t->bp, id, st == WS_OK);
    if (st != WS_OK) {
        return st;
    }

    /* Push the separator up until some ancestor has room. */
    for (uint32_t level = t->height - 1; level-- > 0;) {
        int split;
        ws_key up_sep;
        ws_page_id up_right;
        st = insert_internal(t, path[level], child_idx[level], sep, right, &split, &up_sep,
                             &up_right);
        if (st != WS_OK || !split) {
            return st;
        }
        sep = up_sep;
        right = up_right;
    }
    return new_root(t, sep, right); /* the old root itself was split */
}

/* ---------- search and cursors ---------- */

ws_status ws_bpt_seek_le(ws_bptree *t, ws_key key, ws_bpt_cursor *c) {
    c->tree = t;
    c->valid = 0;
    if (t->root == WS_NO_PAGE) {
        return WS_OK;
    }
    ws_page_id id = t->root;
    int leftmost = 1; /* did we always take child 0? */
    uint8_t *page;
    ws_status st;
    for (uint32_t level = 0; level + 1 < t->height; level++) {
        st = fetch_node(t, id, WS_PAGE_INTERNAL, &page);
        if (st != WS_OK) {
            return st;
        }
        uint32_t ci = internal_child_index(page, key);
        leftmost &= ci == 0;
        ws_page_id next = internal_child(page, ci);
        ws_bp_unpin(t->bp, id, 0);
        id = next;
    }
    st = fetch_node(t, id, WS_PAGE_LEAF, &page);
    if (st != WS_OK) {
        return st;
    }
    uint32_t pos = leaf_upper_bound(page, key);
    ws_bp_unpin(t->bp, id, 0);
    if (pos == 0) {
        /* Every non-leftmost leaf starts with its separator, which is <= key,
         * so only the leftmost leaf can lack an entry <= key. */
        return leftmost ? WS_OK : WS_ERR_CORRUPT;
    }
    c->leaf = id;
    c->index = pos - 1;
    c->valid = 1;
    return WS_OK;
}

ws_status ws_bpt_seek_ge(ws_bptree *t, ws_key key, ws_bpt_cursor *c) {
    ws_status st = ws_bpt_seek_le(t, key, c);
    if (st != WS_OK || t->root == WS_NO_PAGE) {
        return st;
    }
    if (c->valid) {
        ws_leaf_entry e;
        st = ws_bpt_cursor_get(c, &e);
        if (st != WS_OK || ws_key_cmp(e.key, key) == 0) {
            return st;
        }
        return ws_bpt_cursor_next(c);
    }
    /* key is below every key: start at the first entry of the leftmost leaf. */
    ws_page_id id = t->root;
    uint8_t *page;
    for (uint32_t level = 0; level + 1 < t->height; level++) {
        st = fetch_node(t, id, WS_PAGE_INTERNAL, &page);
        if (st != WS_OK) {
            return st;
        }
        ws_page_id next = internal_child(page, 0);
        ws_bp_unpin(t->bp, id, 0);
        id = next;
    }
    c->leaf = id;
    c->index = 0;
    c->valid = 1;
    return WS_OK;
}

ws_status ws_bpt_cursor_get(const ws_bpt_cursor *c, ws_leaf_entry *e) {
    if (!c->valid) {
        return WS_ERR_ARG;
    }
    uint8_t *page;
    ws_status st = fetch_node(c->tree, c->leaf, WS_PAGE_LEAF, &page);
    if (st != WS_OK) {
        return st;
    }
    if (c->index >= node_n(page)) {
        ws_bp_unpin(c->tree->bp, c->leaf, 0);
        return WS_ERR_CORRUPT;
    }
    leaf_get(page, c->index, e);
    return ws_bp_unpin(c->tree->bp, c->leaf, 0);
}

ws_status ws_bpt_cursor_next(ws_bpt_cursor *c) {
    if (!c->valid) {
        return WS_ERR_ARG;
    }
    uint8_t *page;
    ws_status st = fetch_node(c->tree, c->leaf, WS_PAGE_LEAF, &page);
    if (st != WS_OK) {
        return st;
    }
    uint32_t n = node_n(page);
    ws_page_id next = node_link(page);
    ws_bp_unpin(c->tree->bp, c->leaf, 0);
    if (c->index + 1 < n) {
        c->index++;
    } else if (next == WS_NO_PAGE) {
        c->valid = 0;
    } else {
        c->leaf = next;
        c->index = 0;
    }
    return WS_OK;
}

/* ---------- invariant checker ---------- */

typedef struct check_ctx {
    ws_bptree *t;
    uint64_t entries;
    int seen_leaf;
    ws_page_id expected_next; /* the leaf the chain must reach next */
} check_ctx;

/* Bounds: keys must satisfy lo <= k (if has_lo) and k < hi (if has_hi). */
typedef struct bounds {
    int has_lo, has_hi;
    ws_key lo, hi;
} bounds;

static int in_bounds(ws_key k, const bounds *b) {
    return (!b->has_lo || ws_key_cmp(b->lo, k) <= 0) && (!b->has_hi || ws_key_cmp(k, b->hi) < 0);
}

static ws_status check_leaf(check_ctx *ctx, ws_page_id id, int is_root, const bounds *b) {
    uint8_t *page;
    ws_status st = fetch_node(ctx->t, id, WS_PAGE_LEAF, &page);
    if (st != WS_OK) {
        return st;
    }
    uint32_t n = node_n(page);
    uint32_t min_n = is_root ? 1 : (ctx->t->leaf_cap + 1) / 2;
    int ok = n >= min_n && n <= ctx->t->leaf_cap;
    for (uint32_t i = 0; ok && i < n; i++) {
        ws_leaf_entry e;
        leaf_get(page, i, &e);
        ok = in_bounds(e.key, b) && e.count > 0 && e.min <= e.max;
        if (ok && i > 0) {
            ok = ws_key_cmp(leaf_key(page, i - 1), e.key) < 0;
        }
    }
    if (ok && ctx->seen_leaf) {
        ok = ctx->expected_next == id; /* chain order == in-order traversal */
    }
    ctx->seen_leaf = 1;
    ctx->expected_next = node_link(page);
    ctx->entries += n;
    ws_bp_unpin(ctx->t->bp, id, 0);
    return ok ? WS_OK : WS_ERR_CORRUPT;
}

static ws_status check_node(check_ctx *ctx, ws_page_id id, uint32_t depth, const bounds *b) {
    int is_root = depth == 1;
    if (depth == ctx->t->height) {
        return check_leaf(ctx, id, is_root, b);
    }
    uint8_t *page;
    ws_status st = fetch_node(ctx->t, id, WS_PAGE_INTERNAL, &page);
    if (st != WS_OK) {
        return st;
    }
    uint32_t n = node_n(page);
    uint32_t min_n = is_root ? 1 : ctx->t->internal_cap / 2;
    if (n < min_n || n > ctx->t->internal_cap) {
        ws_bp_unpin(ctx->t->bp, id, 0);
        return WS_ERR_CORRUPT;
    }
    /* Copy keys and children so no pin is held while recursing: the check
     * then works even with a buffer pool smaller than the tree height. */
    ws_key *keys = malloc(n * sizeof *keys);
    ws_page_id *kids = malloc((n + 1) * sizeof *kids);
    if (keys == NULL || kids == NULL) {
        free(keys);
        free(kids);
        ws_bp_unpin(ctx->t->bp, id, 0);
        return WS_ERR_NOMEM;
    }
    for (uint32_t i = 0; i < n; i++) {
        keys[i] = internal_key(page, i);
    }
    for (uint32_t i = 0; i <= n; i++) {
        kids[i] = internal_child(page, i);
    }
    ws_bp_unpin(ctx->t->bp, id, 0);

    st = WS_OK;
    for (uint32_t i = 0; st == WS_OK && i < n; i++) {
        if (!in_bounds(keys[i], b) || (i > 0 && ws_key_cmp(keys[i - 1], keys[i]) >= 0)) {
            st = WS_ERR_CORRUPT;
        }
    }
    for (uint32_t i = 0; st == WS_OK && i <= n; i++) {
        bounds cb = *b;
        if (i > 0) {
            cb.has_lo = 1;
            cb.lo = keys[i - 1];
        }
        if (i < n) {
            cb.has_hi = 1;
            cb.hi = keys[i];
        }
        st = kids[i] == WS_NO_PAGE ? WS_ERR_CORRUPT : check_node(ctx, kids[i], depth + 1, &cb);
    }
    free(keys);
    free(kids);
    return st;
}

ws_status ws_bpt_check(ws_bptree *t, uint64_t *n_entries) {
    *n_entries = 0;
    if (t->root == WS_NO_PAGE) {
        return t->height == 0 ? WS_OK : WS_ERR_CORRUPT;
    }
    check_ctx ctx = {t, 0, 0, WS_NO_PAGE};
    bounds all = {0, 0, {0, 0}, {0, 0}};
    ws_status st = check_node(&ctx, t->root, 1, &all);
    if (st == WS_OK && ctx.expected_next != WS_NO_PAGE) {
        st = WS_ERR_CORRUPT; /* the last leaf must end the chain */
    }
    *n_entries = ctx.entries;
    return st;
}
