"""Bit-exact storage of real MIT-BIH records.

Runs on every WFDB record found in $WS_MITDB_DIR (default: data/mitdb).
Download the full database with `python scripts/download_mitdb.py`.
The test is skipped when no record is available, e.g. in CI.
"""

from __future__ import annotations

import os
import sys
from pathlib import Path

import numpy as np
import pytest

import wavestore

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts"))
from wfdb_io import list_records, read_record  # noqa: E402

DATA = Path(os.environ.get("WS_MITDB_DIR", ROOT / "data" / "mitdb"))
RECORDS = list_records(DATA) if DATA.is_dir() else []


@pytest.mark.skipif(not RECORDS, reason=f"no WFDB records in {DATA}")
def test_every_record_round_trips_bit_exactly(tmp_path):
    path = tmp_path / "real.wsdb"
    originals = {}
    with wavestore.Database(path, create=True) as db:
        for name in RECORDS:
            fs, channels, x = read_record(DATA, name)
            for c, channel in enumerate(channels):
                key = f"{name}/{channel}"[:23]
                db.create_series(key, fs)
                db.append(db.find_series(key), x[:, c])
                originals[key] = x[:, c].copy()
    with wavestore.Database(path) as db:
        for key, x in originals.items():
            sid = db.find_series(key)
            assert np.array_equal(db.read(sid, 0, x.size), x), key
            s = db.series_summary(sid)
            assert (int(s["count"]), int(s["min"]), int(s["max"]), int(s["sum"])) == (
                x.size, int(x.min()), int(x.max()), int(x.astype(np.int64).sum())), key
    n_samples = sum(x.size for x in originals.values())
    assert path.stat().st_size / n_samples < 1.5  # better than PhysioNet's own 1.5-byte format
