# Progress log

## Status

| Phase | State | Exit criterion |
|---|---|---|
| 0. Design | Done | `docs/design.md` justifies page size, block size, encoding, index and cost model with MIT-BIH numbers |
| 1. Scaffold + codec | Done | 14 codec tests pass with gcc and clang under ASan/UBSan and under Valgrind |
| 2. Pages + buffer pool | Done | 11 storage tests (CRC, pager, Clock, pinning, write-back, 200,000-operation stress test against a shadow copy) pass with gcc and clang under ASan/UBSan and under Valgrind |
| 3. B+ tree | Done | 8 tree tests pass under ASan/UBSan (gcc, clang) and Valgrind. Invariant checker runs after every insert for 3,000-key trees with 3-6 entry nodes (random, append and descending orders, several seeds, and a 2-frame pool); for 10^5-key trees with full-size nodes it runs every 997 inserts and at the end. 20,000 random seek_le/seek_ge queries per tree match a sorted-array oracle |
| 4. Queries + binding | Done | 7 C API tests (oracle, reopen, cost-model I/O bounds, on-disk corruption) pass under ASan/UBSan and Valgrind. Python: 10,000 random queries give identical answers to DuckDB; Hypothesis codec properties; record 100 of MIT-BIH round-trips bit-exactly |
| 5. Benchmarks + README | Done | `bench/reproduce.sh` regenerates every number in README.md and docs/results.md; answers of SQLite and DuckDB are cross-checked against WaveStore during the run; six walkthrough documents written |

## How to run the checks

```sh
# C tests with sanitizers
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DWS_SANITIZE=ON && cmake --build build-asan -j && ctest --test-dir build-asan --output-on-failure
# Shared library + Python tests
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j && python -m pytest -q
```

## Known issues and open points

- **CI is green on GitHub.** First run on `main` (2026-12-12, repository `lucia-barros/wavestore`): format, gcc + ASan/UBSan, clang + ASan/UBSan, Valgrind and the Python tests all pass.
- **Per-phase Git history not preserved.** The code reached this repository as a source archive without its `.git` directory, so the original phase branches and commits are not in the log. The first commit imports the finished tree unchanged; later commits are fixes made on top. This file remains the record of how each phase was built and verified.
- **Real-data benchmarks use one record.** PhysioNet was not reachable from the build machine, so the published run uses MIT-BIH record 100 (from the wfdb-python sample data) plus seeded synthetic scale-up. Run the manual workflow `Benchmark on full MIT-BIH` (or `python scripts/download_mitdb.py && bench/reproduce.sh`) to regenerate the results on all 48 records, and commit the output.
- **Invariant checking cadence for 10^5-key trees.** The checker runs after every insert for 3,000-key trees with small nodes, and every 997 inserts plus at the end for 10^5-key trees with full-size nodes (after every insert would take hours). This deviates from the literal phase-3 exit criterion in CLAUDE.md.
- **Cost model and index leaves.** Measured cold page reads exceed the model (index height + data pages) by at most one page, when a range crosses a leaf boundary; the model in the benchmark does not count leaf crossings.

## Fixes after the import (2026-12-12)

- CI: the clang job now installs clang's sanitizer runtime (`libclang-rt-<N>-dev`) before linking with `-fsanitize=address`; without it the link fails on images that ship clang alone.
- Python binding: `read()` and `window_agg()` raise `ValueError` on negative indices instead of passing them to C as huge `uint64_t` values and returning an empty result (test: `test_negative_indices_are_rejected`).
- README: the Development note no longer says the step-by-step history is in the Git log.

## Next steps

1. Run the manual workflow `Benchmark on full MIT-BIH` (Actions tab) and commit the regenerated results.
2. Lucía reviews the code; then add "reviewed by Lucía" to the Development note in README.md.
3. Possible extensions, in order of value: right-biased leaf splits for append-only data, cold-cache latency measurements, a write-ahead log.
