# 3. Buffer pool and Clock replacement

**Files:** `src/bufpool.h`, `src/bufpool.c`. **Tests:** `tests/c/test_storage.c`.

## What it does

The buffer pool keeps a fixed number of pages in memory (**frames**). Every access to a page goes through it:

```c
ws_bp_fetch(bp, id, &data);  /* pin: the page stays in memory */
/* ... use data ... */
ws_bp_unpin(bp, id, dirty);  /* unpin: the frame may be reused */
```

If the page is already in a frame it is a **hit** (no I/O). Otherwise it is a **miss**: a frame is freed and the page is read from the file. Modified (**dirty**) pages are written back only when their frame is reused or when the database is flushed, so many changes to the same page cost one write.

A hash table maps page ids to frames (linear probing; deletions shift later entries back instead of leaving tombstones).

Two small pieces of bookkeeping serve the layers above:

- **Pinned-frame count** (`ws_bp_unpinned_frames`): the B+ tree uses it to refuse an insert up front when fewer than two frames are free, instead of failing half-way through a split.
- **"Checked" flag** (`ws_bp_is_checked`, `ws_bp_set_checked`): cleared whenever a page is loaded from the file, set for pages created in memory. The database layer sets it after verifying a data page's CRC, so the CRC is computed once per load and not on every hit.

## Clock: which frame to reuse

Each frame has a **reference bit**, set on every access. A "clock hand" sweeps the frames:

- pinned frame → skip (someone is using it);
- reference bit set → clear it and move on (second chance);
- reference bit clear → this is the victim (write it back first if dirty).

Pages used recently survive one sweep; pages nobody touched go first. It approximates LRU without reordering a list on every hit, and it is the policy PostgreSQL uses.

## Worked example (3 frames)

1. Fetch pages 0, 1, 2 → frames [0, 1, 2], all bits set, hand at frame 0.
2. Fetch page 3 → the hand clears the bits of 0, 1 and 2, comes back to frame 0 and evicts page 0. Frames [3, 1, 2], hand at frame 1, bits of 1 and 2 clear.
3. Fetch page 1 again → hit; its bit is set again.
4. Fetch page 4 → the hand reaches page 1: bit set, so second chance (bit cleared). Page 2 has a clear bit: evicted.

This exact sequence is `test_bufpool_clock_gives_second_chance`.

## Key invariants

- **A pinned page is never evicted.** If every frame is pinned, `ws_bp_fetch` returns `WS_ERR_POOL_FULL` instead of breaking a page someone is using.
- **No lost writes**: a dirty page is written back before its frame is reused.
- **Pins balance**: every fetch has exactly one unpin; unpinning a page that is not pinned is an error.

## Complexity

A hit is O(1) (hash lookup). A miss costs one page read plus at most two sweeps of the clock, O(number of frames) in the worst case and O(1) on average.

## How it is tested

Hits and misses are counted; pinned frames are proven to survive; the pinned-frame count and the "checked" flag are followed through pins, hits, evictions and reloads; a dirty page is checked on disk after eviction; and a stress test performs 200,000 random reads, writes and long-held pins over 300 pages with 16 frames, comparing every page with a shadow copy in memory and finally with the file.
