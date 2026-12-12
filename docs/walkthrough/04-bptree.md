# 4. B+ tree index

**Files:** `src/bptree.h`, `src/bptree.c`. **Tests:** `tests/c/test_bptree.c`.

## What it does

The index answers one question fast: *which data page holds sample t of series s?*

Each block of samples gets one entry, keyed by **(series id, index of the block's first sample)**. Keys are ordered first by series, then by position. To find the block that contains sample t of series s, look for the **last key ≤ (s, t)** (`ws_bpt_seek_le`).

A B+ tree stores those entries in pages:

- **Leaves** hold up to 204 entries, sorted, each with the data page id and a summary of the block (count, min, max, sum). Leaves are linked left to right, so a range scan finds the first leaf and then walks right.
- **Internal nodes** hold up to 511 separator keys and 512 child pointers. Child *i* holds keys between separator *i−1* (inclusive) and separator *i* (exclusive).

With 204 entries per leaf, the full MIT-BIH database (about 7,800 blocks) fits in a tree of height 2: one root and a few dozen leaves.

## Worked example (leaves of capacity 4)

Inserting keys 10, 20, 30, 40 fills one leaf. Inserting 25:

1. The leaf is full, so it **splits**: the five keys 10, 20, 25, 30, 40 are divided into [10, 20, 25] (left) and [30, 40] (new right leaf).
2. The first key of the right leaf, 30, is pushed into the parent as a separator.
3. There is no parent yet, so a new root is created with one separator, 30, and two children. The height grows from 1 to 2.

A search for 27 starts at the root: 27 < 30, so go left; the last key ≤ 27 in the left leaf is 25.

## Key invariants (checked by `ws_bpt_check`)

1. Keys strictly increase inside every node.
2. Every key lies within the range set by the separators of its parent.
3. Every leaf is at the same depth (the tree is balanced).
4. Every node except the root is at least half full.
5. The leaf chain visits the leaves in key order and ends after the last leaf.

## Complexity

Search and insert read one page per level: O(log_F n) page accesses, with fan-out F ≈ 200–500. Inserts split at most one node per level.

## Failing safely

An insert walks down without holding pins, then splits from the leaf upwards. At each level it pins at most two pages (the node being split and its new sibling) and releases both before moving up. So it first checks that at least two buffer-pool frames are free and otherwise returns `WS_ERR_POOL_FULL` with the tree untouched. Without that check, a caller that had pinned the target leaf could see the leaf split succeed and the parent's split fail, leaving a leaf that its parent does not know about; `test_full_pool_leaves_tree_unchanged` reproduces exactly that and fails if the check is removed.

An I/O error in the middle of a split can still leave the tree inconsistent, because there is no write-ahead log. The database layer then stops writing (see the next walkthrough).

## How it is tested

- With tiny nodes (3 to 6 entries) the tree grows many levels with few keys; the checker runs after **every** insert in trees of 3,000 keys, inserted in random, time-ordered (append) and descending order, with several seeds, and also with a buffer pool of only 2 frames.
- With full-size nodes, trees of 100,000 keys are checked every 997 inserts and at the end (checking after every insert would take hours).
- For every tree, a full scan must equal the sorted list of keys, and 20,000 random `seek_le`/`seek_ge` queries must match a binary search on that list.
- Corrupting a leaf on purpose (swapping two keys, breaking the chain) must be detected.
- With the target leaf pinned and one frame left, 200 inserts must each fail with `WS_ERR_POOL_FULL` and leave a tree that passes the checker, then succeed once the pins are released.
