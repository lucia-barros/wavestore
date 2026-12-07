"""Helpers to read WFDB records (PhysioNet format) as integer ADC samples.

WaveStore stores the digital samples exactly as recorded (wfdb's `d_signal`),
not the physical values in mV, so that storage is lossless and bit-exact.
"""

from __future__ import annotations

from pathlib import Path

import warnings

import numpy as np
import wfdb


def list_records(directory: str | Path) -> list[str]:
    """Record names (e.g. '100') of every .hea file that has a .dat file next to it."""
    d = Path(directory)
    return sorted(h.stem for h in d.glob("*.hea") if (d / f"{h.stem}.dat").exists())


def read_record(directory: str | Path, name: str) -> tuple[float, list[str], np.ndarray]:
    """Returns (sampling rate, channel names, int32 array of shape [n_samples, n_channels])."""
    # rdrecord is deprecated in wfdb 6 (in favour of read_record, which has a
    # different signature) but still works and also exists in wfdb 4 and 5.
    with warnings.catch_warnings():
        warnings.simplefilter("ignore", DeprecationWarning)
        rec = wfdb.rdrecord(str(Path(directory) / name), physical=False)
    return float(rec.fs), list(rec.sig_name), np.ascontiguousarray(rec.d_signal, dtype=np.int32)
