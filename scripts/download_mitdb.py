"""Downloads the MIT-BIH Arrhythmia Database (48 records, about 100 MB) from PhysioNet.

Usage:
    python scripts/download_mitdb.py [--dest data/mitdb] [--records 100 101 ...]

Licence and citation: see data/README.md. The files are not committed.
"""

from __future__ import annotations

import argparse
from pathlib import Path

import wfdb


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--dest", default="data/mitdb", help="target directory")
    parser.add_argument("--records", nargs="*", help="subset of record names (default: all 48)")
    args = parser.parse_args()
    dest = Path(args.dest)
    dest.mkdir(parents=True, exist_ok=True)
    # Only signals and headers are needed; annotations are skipped.
    wfdb.dl_database("mitdb", dl_dir=str(dest), records=args.records or "all", annotators=None)
    print(f"downloaded to {dest.resolve()}")


if __name__ == "__main__":
    main()
