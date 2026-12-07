"""Seeded synthetic scale-up data built from real ECG segments.

Purpose: benchmark WaveStore at sizes larger than the real data available
offline, with realistic compressibility. Each synthetic series is a
concatenation of randomly chosen segments of a real source record, so sample
values and sample-to-sample differences have the statistics of real ECG. A
constant offset per segment removes exact repetition. This is NOT a model of
physiology and is never used to draw clinical conclusions.

Usage as a module:  make_series(source, n_series, length, seed) -> list[np.ndarray]
"""

from __future__ import annotations

import numpy as np

SEGMENT = 3600  # 10 s at 360 Hz


def make_series(source: np.ndarray, n_series: int, length: int, seed: int) -> list[np.ndarray]:
    """Returns n_series int32 arrays of `length` samples, deterministic for a given seed.

    source: int32 array of shape [n_samples, n_channels] (a real record).
    """
    rng = np.random.default_rng(seed)
    n_src, n_ch = source.shape
    out = []
    for _ in range(n_series):
        channel = int(rng.integers(n_ch))
        pieces = []
        filled = 0
        while filled < length:
            start = int(rng.integers(0, n_src - SEGMENT))
            offset = int(rng.integers(-20, 21))
            piece = source[start : start + SEGMENT, channel].astype(np.int64) + offset
            pieces.append(piece)
            filled += SEGMENT
        out.append(np.concatenate(pieces)[:length].astype(np.int32))
    return out
