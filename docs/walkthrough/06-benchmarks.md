# 6. Benchmarks

**Files:** `bench/run_bench.py`, `bench/render_results.py`, `bench/reproduce.sh`. **Output:** `results/bench.json`, `results/*.png`, `docs/results.md`.

## What is measured

| Question | Measurement |
|---|---|
| How compact is it? | File size per sample, against SQLite, DuckDB, Parquet (with and without the position column), raw `int16` and PhysioNet's format 212 |
| How fast are typical queries? | Latency of six query types with a warm cache: reads of 10 s, 1 min and 10 min; 1-second windows over 10 min; 1-minute windows over a whole record; whole-record summary |
| Does the cost model hold? | Page reads with an empty buffer pool, compared with the prediction of docs/design.md |

## Method, and why

- **Same queries for every system**: a seeded random list of (series, start) pairs per query type.
- **Warm-up, then 5 repetitions**: the first pass loads caches and is discarded; the reported number is the median over all timed queries, with the interquartile range (25th to 75th percentile) to show spread. The median is used because a few slow outliers (OS scheduling, garbage collection) would distort a mean.
- **Answers are checked**: in the first repetition, every SQLite and DuckDB result is compared with WaveStore's. A benchmark that is fast but wrong would abort.
- **Same memory budget**: SQLite's page cache is set to the size of WaveStore's buffer pool.
- **Measured from Python for everyone**: this includes driver overhead for all three systems. It favours WaveStore slightly for small queries (ctypes is thin) and is stated in the results.

## Data

- Real: the MIT-BIH records available in `data/mitdb`. The published run uses all 48 records (96 series, 62.4 million samples); it was produced by the manual GitHub Actions workflow `Benchmark on full MIT-BIH`, which runs `scripts/download_mitdb.py` and then `bench/reproduce.sh`, and pushes the regenerated files to a `bench-results-<run id>` branch for review.
- Synthetic: 24 and 96 series of 650,000 samples made from random 10-second segments of the first real record, 100 (`scripts/make_synthetic.py`, fixed seeds). 96 series × 650,000 samples is the size of the full MIT-BIH database.

## How to read the results honestly

- WaveStore is specialised: it answers four kinds of question about integer time series. SQLite and DuckDB are general SQL engines with transactions, concurrency, arbitrary queries and, in DuckDB's case, parallel execution. Being faster on its own narrow workload is expected; the interesting parts are by how much, why, and where it is not better. It need not always be faster: `bench/render_results.py` checks every query on every data set and docs/results.md lists each case where another engine had a lower median. An earlier run, before the decoding and window-aggregation code was tuned, had DuckDB ahead on both window query types; in the current published run WaveStore leads on every query, and the generated text says how close the nearest competitor was.
- The synthetic data reuse real ECG segments. They reproduce the compressibility of ECG, not its clinical content.
- All numbers come from one machine (recorded in docs/results.md). Other hardware will give other absolute numbers.
