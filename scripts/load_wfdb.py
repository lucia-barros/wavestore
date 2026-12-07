"""Loads WFDB records into a WaveStore database, one series per channel.

Usage:
    python scripts/load_wfdb.py data/mitdb mitdb.wsdb [--records 100 101]

Series are named "<record>/<channel>", e.g. "100/MLII".
"""

from __future__ import annotations

import argparse
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "python"))
sys.path.insert(0, str(Path(__file__).resolve().parent))

import wavestore  # noqa: E402
from wfdb_io import list_records, read_record  # noqa: E402


def load(src: str | Path, dest: str | Path, records: list[str] | None = None) -> int:
    """Creates `dest` and loads the records. Returns the number of samples loaded."""
    names = records or list_records(src)
    if not names:
        raise SystemExit(f"no WFDB records found in {src}")
    total = 0
    with wavestore.Database(dest, create=True) as db:
        for name in names:
            fs, channels, x = read_record(src, name)
            for c, channel in enumerate(channels):
                sid = db.create_series(f"{name}/{channel}"[:23], fs)
                db.append(sid, x[:, c])
                total += x.shape[0]
    return total


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("src", help="directory with .hea/.dat files")
    parser.add_argument("dest", help="database file to create")
    parser.add_argument("--records", nargs="*")
    args = parser.parse_args()
    t0 = time.perf_counter()
    n = load(args.src, args.dest, args.records)
    dt = time.perf_counter() - t0
    size = Path(args.dest).stat().st_size
    print(f"loaded {n} samples in {dt:.2f} s; file size {size} bytes ({size / n:.3f} bytes/sample)")


if __name__ == "__main__":
    main()
