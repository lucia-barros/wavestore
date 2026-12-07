# 1. Codec: delta + zigzag + varint

**Files:** `src/codec.h`, `src/codec.c`. **Tests:** `tests/c/test_codec.c`, `tests/python/test_codec_properties.py`.

## What it does

It turns a run of `int32_t` samples into bytes and back, losslessly. ECG samples change slowly, so instead of the values themselves the codec stores the first value and then the difference between each sample and the previous one. Differences are small numbers, and small numbers are written with few bytes.

Three steps per value:

1. **Delta**: d = x[i] − x[i−1], computed in 64-bit arithmetic so that even INT32_MAX − INT32_MIN does not overflow.
2. **Zigzag**: maps signed to unsigned so that numbers close to zero stay small: 0→0, −1→1, 1→2, −2→3, 2→4. Without it, −1 would be 2^64 − 1 as an unsigned number.
3. **Varint (LEB128)**: 7 bits of value per byte; the top bit says "another byte follows".

## Worked example

Samples `1024, 1025, 1023`:

| Value | Delta | Zigzag | Bytes |
|---|---:|---:|---|
| 1024 | 1024 | 2048 | `0x80 0x10` (2048 = 16 × 128 + 0) |
| 1025 | +1 | 2 | `0x02` |
| 1023 | −2 | 3 | `0x03` |

Four bytes for three samples, against 12 as `int32` or 6 as `int16`. The test `test_known_payload` checks exactly these bytes.

A difference costs one byte when it lies in [−64, 63]. In MIT-BIH record 100 that covers 99.2 % of differences, which is why WaveStore needs about one byte per sample.

## Key invariants

- **Round trip**: decode(encode(x)) == x for every `int32_t` sequence.
- **Greedy and bounded**: `ws_codec_encode` never writes past the capacity and stops at the first sample that would not fit. A data page therefore always holds the longest possible prefix.
- **Canonical**: every value has exactly one valid byte sequence. The decoder rejects truncated input, over-long varints (such as `0x80 0x00` for zero), trailing bytes and values outside `int32_t`.

## Complexity

O(n) time for n samples, O(1) extra memory. Decoding must be sequential (each value depends on the previous one), so reading one sample from the middle of a block means decoding the block up to it. This is why blocks are limited to one page.

## How it is tested

- Unit tests at the boundaries of zigzag and varint (0, 127, 128, 16383, 16384, `UINT64_MAX`).
- Seeded random walks with steps from ECG-like to 2^20, uniform random `int32_t` values and alternating `INT32_MIN`/`INT32_MAX`.
- Hypothesis (Python) generates arbitrary sequences and checks the round trip, the one-byte cost of small differences, the maximality of the greedy prefix, and that random garbage is either rejected or re-encodes to exactly the same bytes.
- `tests/python/test_real_data.py` checks that every sample of MIT-BIH record 100 comes back bit-exactly.
