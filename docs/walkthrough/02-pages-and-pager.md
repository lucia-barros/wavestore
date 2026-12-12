# 2. Pages and the pager

**Files:** `src/page.h`, `src/page.c`, `src/pager.h`, `src/pager.c`. **Tests:** `tests/c/test_storage.c`.

## What it does

The database is one file cut into 8 KiB **pages**. Page *i* starts at byte *i* × 8192. The **pager** reads or writes one whole page with one `pread` or `pwrite` call and counts every call; it knows nothing about what the page contains.

Why pages: disks and the operating system move data in blocks of 4 KiB or more, so reading 10 bytes costs about as much as reading a page. Designing everything around pages makes the cost of a query countable: it is the number of page reads.

Page types: page 0 is the **meta page** (magic `WAVESTOR`, format version, root of the index, series catalog); the others are **data pages** (one compressed block of samples), **leaf** pages and **internal** pages of the B+ tree.

## Data page layout

| Bytes | Field |
|---|---|
| 0 | type = 1 |
| 4–7 | series id |
| 8–15 | index of the first sample |
| 16–19 | number of samples |
| 20–23 | payload length |
| 24–27 | CRC-32 of the payload |
| 48–8191 | payload (codec output) |

## Key invariants

- **Byte order is part of the format.** Every integer is written byte by byte in little-endian order with `ws_put_u32` and friends. No `struct` is ever copied onto a page, because compilers add padding and machines differ in byte order.
- **Integrity**: a data page is accepted only if its type is right, its lengths are within limits and its CRC-32 matches. Flipping a single bit makes `ws_data_page_read` return `WS_ERR_CORRUPT`. The CRC is verified once each time the page is read from the file, not on every cache hit: computing it over 8 KiB costs about 17 µs, more than decoding the page, so checking it on every access made warm reads several times slower. The buffer pool remembers per frame whether the check was done (see the next walkthrough); header and length checks still run on every access.
- **Whole pages only**: the file size is always a multiple of 8192; anything else is rejected with `WS_ERR_FORMAT` when opening.

## Worked example

A series with 650,000 samples and about 8,000 samples per block needs about 82 data pages. Sample 300,000 lives in block number about 37, that is in one page somewhere in the file; the index (walkthrough 4) says which.

## Complexity

One system call per page. The counters `reads` and `writes` are what the benchmark compares with the cost model.

## How it is tested

The CRC is checked against the standard value for `"123456789"` (`0xCBF43926`). The pager test writes pages out of order, leaves a hole, closes, reopens and reads everything back. A corrupted payload byte, a wrong page type and an impossible length are all detected.
