# Data

No data file is committed to this repository. `.gitignore` blocks everything in this folder except this README.

## MIT-BIH Arrhythmia Database

- Source: PhysioNet, <https://physionet.org/content/mitdb/1.0.0/>
- 48 half-hour two-channel ambulatory ECG recordings, 360 Hz, 11-bit resolution.
- Licence: Open Data Commons Attribution License v1.0 (ODC-By 1.0), as stated on the PhysioNet page. Check the page before redistributing anything derived from it.
- Download: `python scripts/download_mitdb.py` (writes `data/mitdb/`).

Required citations when using the data:

- Moody GB, Mark RG. The impact of the MIT-BIH Arrhythmia Database. *IEEE Engineering in Medicine and Biology* 20(3):45–50 (2001).
- Goldberger AL, Amaral LAN, Glass L, et al. PhysioBank, PhysioToolkit, and PhysioNet: components of a new research resource for complex physiologic signals. *Circulation* 101(23):e215–e220 (2000).

### Offline copy of record 100

Where PhysioNet cannot be reached, record 100 of the same database is also distributed in the `sample-data/` folder of the official WFDB Python package repository (<https://github.com/MIT-LCP/wfdb-python>). Copy `100.hea` and `100.dat` into `data/mitdb/` to run the real-data test and the benchmarks on it.

## Synthetic scale-up data

`scripts/make_synthetic.py` builds larger data sets, deterministically from a seed, by concatenating random 10-second segments of a real record with a small constant offset per segment. It is used only to measure performance at larger sizes.
