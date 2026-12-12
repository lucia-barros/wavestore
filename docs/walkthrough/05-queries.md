# 5. The database layer and queries

**Files:** `include/wavestore/wavestore.h`, `src/db.c`. **Tests:** `tests/c/test_db.c`, `tests/python/test_differential.py`.

## What it does

`db.c` connects everything: the series catalog in the meta page, appends, flushes and the three queries.

### Appends and the tail

`ws_append` copies samples into an in-memory **tail** per series. As soon as the tail holds enough samples to fill a page (8,144, since each sample takes at least one byte), the codec packs as many as fit into a new data page, the block is inserted into the B+ tree with its summary, and the rest of the tail waits. `ws_flush` writes the remaining samples as a last, shorter block, writes back dirty pages, rewrites the meta page and calls `fsync`.

Queries see both the blocks on disk and the tail in memory, so an answer never depends on when a flush happened. The differential test deliberately leaves an unflushed tail on every series.

### Range read: `ws_read(series, start, end)`

1. Find the block that contains `start` (`seek_le`).
2. Decode it, copy the part that falls in the range, move to the next leaf entry, repeat until `end`.
3. Copy whatever is left from the tail.

Blocks that lie completely inside the range are decoded straight into the caller's buffer, without an intermediate copy.

### Window aggregates: `ws_window_agg(series, start, end, window)`

The range is cut into windows of `window` samples and each gets count, min, max and sum. A block that lies entirely inside one window does not need its samples: its summary is already in the leaf. Only blocks that cross a window boundary or a range end are read and decoded.

**Example**: one-minute windows (21,600 samples) over a 30-minute record stored in blocks of about 8,000 samples. Each window boundary cuts at most one block, so about 31 blocks are decoded instead of 82.

Decoded samples are aggregated one window segment at a time: min, max and sum of the samples a window takes from a block are computed in local variables and merged into the window's result once. The inner loop then touches no memory except the samples, and the compiler can vectorise it.

### Whole-series summary

Walks the leaf entries of one series and adds up their summaries: no data page is read at all.

## Key invariants

- The blocks of a series are contiguous: block *k+1* starts where block *k* ends. A gap is reported as `WS_ERR_CORRUPT`.
- The leaf entry and the data page describe the same block (series, start, count); a mismatch is corruption.
- The sum of block counts equals the number of samples recorded in the catalog.
- **Error state.** An I/O or corruption error while writing can stop a write half-way (a data page written but not indexed, a split done at one level but not the next). Without a log this cannot be undone, so the handle stops writing: every later write returns the same error, and closing does not rewrite the meta page over a tree that may be inconsistent. Errors detected before anything changes (unknown series, full pool, limits) do not set this state.

## Cost model (docs/design.md, section 9)

With a cold cache and an index of height h:

- range read: h + (number of blocks overlapped) page reads;
- window aggregate: h + (number of blocks that cross a window boundary or a range end);
- whole-series summary: h (plus one per extra leaf).

The benchmark computes the exact block boundaries with the same greedy encoder and compares this prediction with the page reads counted by the pager (`docs/results.md`).

## How it is tested

- `test_db.c` appends a series in random chunks with flushes and a reopen in between, then compares 2,000 random reads and window aggregates with a naive in-memory computation; it also checks error codes, the 200-series limit, page-read bounds from the cost model, and a corrupted byte on disk (detected on the first read and again once the page is cached). A real write failure, produced with `RLIMIT_FSIZE` so that `pwrite` fails as on a full disk, must put the handle in the error state and leave the file openable as it was at the last flush.
- `test_differential.py` loads seven series built to hit edge cases (empty, a single sample, constant, ECG-like, random 32-bit values, alternating extremes) into WaveStore and DuckDB and compares 10,000 random queries exactly, then reopens the file with the smallest legal buffer pool and checks again.
