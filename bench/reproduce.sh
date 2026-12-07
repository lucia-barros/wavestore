#!/usr/bin/env sh
# Reproduces every number in README.md and docs/results.md.
#
#   1. builds the release library,
#   2. runs the benchmarks (needs WFDB records in data/mitdb; see data/README.md),
#   3. renders results/*.png, docs/results.md and the README results block.
#
# Takes about 20-30 minutes on a 2-core machine, mostly loading SQLite.
set -eu
cd "$(dirname "$0")/.."
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DWS_BUILD_TESTS=OFF
cmake --build build -j
python bench/run_bench.py "$@"
python bench/render_results.py
