# WaveStore design

WaveStore is a single-file, append-only storage engine for integer physiological waveforms. This document fixes the on-disk format, the in-memory structures and the cost model before any code is written. Every number below is derived from the MIT-BIH Arrhythmia Database, the first target dataset.

## 1. Workload

| Property | MIT-BIH Arrhythmia | Consequence |
|---|---|---|
| Records | 48, two channels each | 96 series in the full database |
| Sampling rate | 360 Hz | One minute = 21,600 samples per series |
| Length | 650,000 samples per series (about 30 min) | 62.4 million samples in total |
| Sample type | 11-bit ADC integers (stored by PhysioNet in format 212, 1.5 bytes per sample) | Lossless integer storage; `int32_t` in memory |
| Neighbouring samples | In record 100, channel MLII, the mean absolute first difference is 3.9 ADC units and 99.2 % of differences satisfy \|d\| < 64 | Delta encoding plus a variable-length integer needs about 1 byte per sample |

Access pattern: data arrive in time order per series (as from a monitor), are never updated, and are read by time range (a clinician scrolling a strip) or summarised by window (min, max and mean per second or per minute).

Design consequences: append-only storage, data clustered by (series, time), an index on time, and per-block summaries so that coarse aggregates do not need to decode samples.

## 2. Vocabulary

- **Series**: one channel of one record, for example `100/MLII`. Identified by a dense integer id.
- **Sample index**: position of a sample in its series (0, 1, 2, ...). Time in seconds is `index / fs`.
- **Block**: a run of consecutive samples of one series stored, compressed, in one data page.
- **Page**: the unit of I/O, 8,192 bytes.

## 3. File layout

The database is one file made of 8 KiB pages, addressed by a 32-bit page id. Page 0 is the meta page; every other page is a data page, a B+ tree leaf or a B+ tree internal node. Pages are only appended; nothing is freed (deletion is out of scope).

Why 8 KiB: it is a multiple of the 4 KiB OS page and typical SSD sector, it is the default page size of PostgreSQL, and at about 1 byte per sample it holds roughly 8,000 samples (22 s of one channel), so a one-minute strip touches 3 or 4 data pages.

All integers are little-endian and are serialised field by field with `memcpy`, never by casting a `struct` onto the buffer, so the format does not depend on compiler padding.

### 3.1 Meta page (page 0)

| Offset | Size | Field |
|---:|---:|---|
| 0 | 8 | Magic `WAVESTOR` |
| 8 | 4 | Format version (1) |
| 12 | 4 | Page size (8192) |
| 16 | 4 | Number of pages in the file |
| 20 | 4 | Root page id of the B+ tree (0 = empty tree) |
| 24 | 4 | Height of the B+ tree (0 = empty, 1 = root is a leaf) |
| 28 | 4 | Number of series |
| 32 | 32 | Reserved |
| 64 | 40 × n | Series catalog |

Catalog entry (40 bytes): name (24 bytes, NUL-padded), sampling rate (`double`, 8 bytes), number of samples stored in blocks (`uint64`, 8 bytes). The catalog therefore holds at most (8192 − 64) / 40 = 203 series; WaveStore caps it at 200. That is enough for MIT-BIH (96 series) and is a documented limitation.

### 3.2 Data page

| Offset | Size | Field |
|---:|---:|---|
| 0 | 1 | Page type (1 = data) |
| 1 | 3 | Reserved |
| 4 | 4 | Series id |
| 8 | 8 | Index of the first sample |
| 16 | 4 | Number of samples |
| 20 | 4 | Payload length in bytes |
| 24 | 4 | CRC-32 of the payload |
| 28 | 20 | Reserved |
| 48 | ≤ 8,144 | Payload |

The summary (min, max, sum) is not stored here but in the index leaf (section 5), so that aggregates can skip the data page entirely.

## 4. Encoding

A block of samples x₀, x₁, ..., xₙ₋₁ is encoded as:

1. x₀ itself, then the differences dᵢ = xᵢ − xᵢ₋₁ (computed in 64-bit, so no overflow for any `int32_t` input).
2. Each value mapped with **zigzag**: z(v) = 2v for v ≥ 0 and −2v − 1 for v < 0, so that small negative numbers become small positive numbers (−1 → 1, 1 → 2, −2 → 3).
3. Each zigzag value written as an unsigned **LEB128 varint**: 7 payload bits per byte, high bit set when more bytes follow.

Without zigzag, −1 in two's complement is a huge unsigned number and would take 10 bytes; with zigzag it takes 1 byte. A difference d costs 1 byte when −64 ≤ d ≤ 63 and 2 bytes when −8192 ≤ d ≤ 8191, which covers every difference in record 100.

Expected size: about 1.0 byte per sample, against 2 bytes for raw `int16`, 1.5 bytes for PhysioNet's format 212 and 4 bytes for `int32`. The encoder fills a block greedily until the next sample would not fit in the 8,144-byte payload, so blocks hold a variable number of samples (about 8,000 for ECG).

The encoding is lossless and bit-exact; this is tested on every sample of every record used.

## 5. B+ tree index

One B+ tree indexes every block of every series.

- **Key**: (series id: `uint32`, first sample index: `uint64`), compared lexicographically. 12 bytes.
- **Leaf entry** (40 bytes): key (12), data page id (4), sample count (4), min (4), max (4), sum (`int64`, 8), reserved (4). Leaf header: 16 bytes (type, entry count, next-leaf page id). Capacity: (8192 − 16) / 40 = 204 entries.
- **Internal entry**: separator key (12) and child page id (4). An internal node with n keys has n + 1 children. Header: 16 bytes. Capacity: (8192 − 16) / 16 = 511 keys.
- **Separator rule**: the separator between two children is the first key of the right child. Descending for a key k, take the rightmost child whose separator is ≤ k.
- **Search** (`seek_le`): returns the last entry whose key is ≤ the search key. Because blocks of a series are contiguous and non-overlapping, the block that contains sample t of series s is `seek_le((s, t))`, provided that entry belongs to series s.
- **Insert**: descend to the leaf, insert in order; if the node is full, split it in half, push the first key of the new right node into the parent, and split upwards if needed. A root split adds a level.
- **Leaf chain**: each leaf points to the next, so a range scan descends once and then walks right.

Size for the full MIT-BIH database: 62.4 M samples / 8,000 ≈ 7,800 blocks ≈ 39 leaves at 204 entries (more at 50–100 % occupancy), one internal root. Height 2. Even a database 100 times larger keeps height 3.

**Why the summaries live in the leaves.** Reading the summary of a block from the index costs 40 bytes instead of an 8 KiB data page. A one-minute-per-window summary of a 30-minute record reads the two-level path and a leaf, plus only the data pages of blocks that straddle a window boundary. This is the zone-map idea used by column stores, placed in the index.

Known trade-off: data arrive in time order, and a half-and-half split leaves the left node 50 % full forever. Leaves for an append-only workload therefore end up about half full. A right-biased split would fill them; it is listed as future work.

## 6. Buffer pool

- A fixed number of 8 KiB frames, chosen when the database is opened.
- Page table: open-addressing hash map from page id to frame.
- Each frame has a pin count, a dirty flag and a reference bit.
- **Clock replacement**: a hand sweeps the frames; a pinned frame is skipped; a frame with the reference bit set gets a second chance (bit cleared, hand advances); the first unpinned frame with a clear bit is the victim. If it is dirty it is written back first. If every frame is pinned, the request fails with `WS_ERR_POOL_FULL` instead of evicting a page that someone is using.
- Counters: page reads and writes to the file, cache hits and misses. They make the cost model testable.

Clock instead of exact LRU: same second-chance behaviour as LRU in practice, constant work per access (no list reordering on every hit), and the algorithm used by PostgreSQL's buffer manager.

## 7. Appends and the tail buffer

Each series keeps an in-memory tail of samples not yet written in a block. `ws_append` adds to the tail; whenever the tail holds more samples than fit in one page, a full block is encoded, written to a new data page and inserted in the index. `ws_flush` writes the remaining partial tail as a (shorter) block, writes back dirty pages and rewrites the meta page. Queries see both the blocks and the unflushed tail, so results never depend on when a flush happened.

Durability: data are durable after `ws_flush` or `ws_close`. There is no write-ahead log; a crash between flushes loses the tail and may leave a partially written file. This is out of scope and documented. An I/O error while writing has the same consequence in a running process, so after one the handle refuses further writes and does not rewrite the meta page (error state, `wavestore.h`).

## 8. Queries

All ranges are half-open, [start, end), in sample indices, clipped to the series length.

- `ws_read`: copies samples in a range into a caller buffer.
- `ws_window_agg`: splits [start, end) into windows of w samples (the last may be shorter) and returns count, min, max and sum per window. A block that lies entirely inside one window contributes its leaf summary without reading its data page; other blocks are decoded.
- `ws_series_summary`: count, min, max and sum of a whole series from the leaf summaries only.

## 9. Cost model

Let h be the tree height, b the number of samples per block (about 8,000) and L the number of samples requested. With a cold cache:

- Range read of L samples: h page reads to reach the first leaf, plus extra leaves if the range spans leaf boundaries (rare: one leaf covers 204 blocks, about 1.6 million samples at full occupancy), plus the data pages of every block overlapped. The number of blocks overlapped is between ⌈L / b⌉ and ⌈L / b⌉ + 1.
  Prediction: reads ≈ h + ⌈L / b⌉ + 1.
- Window aggregate with window w ≥ b over L samples: h + leaves, plus the data pages of blocks that straddle a window boundary or the range ends, at most ⌈L / w⌉ + 1 of them.
- Whole-series summary: h + the leaves of that series; no data pages.

The benchmark measures page reads with the buffer-pool counters and compares them with these predictions (`bench/` and `docs/results.md`).

## 10. Public C API

Declared in `include/wavestore/wavestore.h`. Every function returns a `ws_status` (`WS_OK` or a negative error code) and writes results through out-parameters. The caller owns every buffer it passes in; WaveStore never returns pointers to its internal memory.

```c
ws_status ws_open(const char *path, int create, size_t pool_frames, ws_db **out);
ws_status ws_close(ws_db *db);
ws_status ws_flush(ws_db *db);
ws_status ws_create_series(ws_db *db, const char *name, double fs, uint32_t *id);
ws_status ws_find_series(const ws_db *db, const char *name, uint32_t *id);
ws_status ws_series_info(const ws_db *db, uint32_t id, ws_series_info_t *info);
ws_status ws_append(ws_db *db, uint32_t id, const int32_t *samples, size_t n);
ws_status ws_read(ws_db *db, uint32_t id, uint64_t start, uint64_t end,
                  int32_t *out, size_t cap, size_t *n_out);
ws_status ws_window_agg(ws_db *db, uint32_t id, uint64_t start, uint64_t end,
                        uint64_t window, ws_agg_t *out, size_t cap, size_t *n_out);
ws_status ws_series_summary(ws_db *db, uint32_t id, ws_agg_t *out);
ws_status ws_get_io_stats(const ws_db *db, ws_io_stats_t *out);
ws_status ws_reset_io_stats(ws_db *db);
ws_status ws_drop_cache(ws_db *db);
```

`ws_drop_cache` writes back and empties the buffer pool, so that benchmarks can measure cold-cache I/O.

## 11. Out of scope

SQL, concurrent access, a write-ahead log and crash recovery, deletion and updates, multiple files, floating-point samples, and Windows-native file I/O (WaveStore uses POSIX `pread`/`pwrite`; on Windows it runs under WSL2). Each of these is a real feature of production systems and is listed as future work rather than half-implemented.
