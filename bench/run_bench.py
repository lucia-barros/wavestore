"""Benchmarks WaveStore against SQLite, DuckDB and Parquet.

Writes results/bench.json. Render tables and plots with bench/render_results.py,
or run everything with bench/reproduce.sh.

Data sets
  real-mitdb   every MIT-BIH record found in data/mitdb (offline: record 100 only)
  synth-24     24 synthetic series x 650,000 samples (15.6 M samples)
  synth-96     96 synthetic series x 650,000 samples (62.4 M samples, the size of
               the full MIT-BIH database), built by scripts/make_synthetic.py

Measurements
  storage      file size per sample
  load         time to create and fill each store (one run)
  latency      per-query wall time from Python, warm cache, 5 repetitions of the
               same seeded query list after one warm-up pass; median and IQR
  correctness  in the first repetition every system's answer is compared with
               WaveStore's; any mismatch aborts the run
  cold I/O     WaveStore page reads with an empty buffer pool vs the cost model
               of docs/design.md, section 9
"""

from __future__ import annotations

import argparse
import json
import os
import platform
import shutil
import sqlite3
import subprocess
import sys
import time
from pathlib import Path

import duckdb
import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "python"))
sys.path.insert(0, str(ROOT / "scripts"))

import wavestore  # noqa: E402
from make_synthetic import make_series  # noqa: E402
from wfdb_io import list_records, read_record  # noqa: E402

FS = 360
PAGE_PAYLOAD = 8144
POOL_FRAMES = 4096  # 32 MiB buffer pool; SQLite gets the same page-cache budget

QUERIES = {
    # name: (kind, length in samples or None for whole series, window)
    "read 10 s": ("read", 10 * FS, None),
    "read 1 min": ("read", 60 * FS, None),
    "read 10 min": ("read", 600 * FS, None),
    "1 s windows over 10 min": ("window", 600 * FS, FS),
    "1 min windows over a record": ("window", None, 60 * FS),
    "whole-record summary": ("summary", None, None),
}


# ---------------------------------------------------------------- data sets

def load_datasets(quick: bool) -> list[tuple[str, list[str], list[np.ndarray]]]:
    data_dir = Path(os.environ.get("WS_MITDB_DIR", ROOT / "data" / "mitdb"))
    records = list_records(data_dir) if data_dir.is_dir() else []
    if not records:
        raise SystemExit(f"no WFDB records in {data_dir}; see data/README.md")
    names, arrays, source = [], [], None
    for r in records:
        _, channels, x = read_record(data_dir, r)
        source = x if source is None else source
        for c, ch in enumerate(channels):
            names.append(f"{r}/{ch}")
            arrays.append(np.ascontiguousarray(x[:, c]))
    sets = [(f"real-mitdb ({len(records)} record{'s' * (len(records) > 1)})", names, arrays)]
    sizes = [2, 4] if quick else [24, 96]
    length = 65_000 if quick else 650_000
    for n in sizes:
        series = make_series(source, n, length, seed=n)
        sets.append((f"synth-{n}", [f"syn{i:03d}" for i in range(n)], series))
    return sets


# ---------------------------------------------------------------- systems

class WaveStoreSys:
    name = "WaveStore"

    def __init__(self, path: Path):
        self.path = path

    def load(self, names, arrays):
        with wavestore.Database(self.path, create=True, pool_frames=POOL_FRAMES) as db:
            for n, x in zip(names, arrays):
                db.append(db.create_series(n, FS), x)

    def open(self):
        self.db = wavestore.Database(self.path, pool_frames=POOL_FRAMES)

    def close(self):
        self.db.close()

    def size(self):
        return self.path.stat().st_size

    def read(self, s, a, b):
        return self.db.read(s, a, b)

    def window(self, s, a, b, w):
        r = self.db.window_agg(s, a, b, w)
        return np.stack([r["count"].astype(np.int64), r["min"], r["max"], r["sum"]], axis=1)

    def summary(self, s):
        r = self.db.series_summary(s)
        return np.array([[r["count"], r["min"], r["max"], r["sum"]]], dtype=np.int64)


class SQLiteSys:
    name = "SQLite"

    def __init__(self, path: Path):
        self.path = path

    def _connect(self):
        con = sqlite3.connect(self.path)
        # Same in-memory page budget as WaveStore's buffer pool (negative = KiB).
        con.execute(f"PRAGMA cache_size = -{POOL_FRAMES * 8}")
        return con

    def load(self, names, arrays):
        con = self._connect()
        # No journal and no fsync during the load: WaveStore has no log either.
        con.execute("PRAGMA journal_mode = OFF")
        con.execute("PRAGMA synchronous = OFF")
        con.execute("CREATE TABLE samples(series INTEGER, idx INTEGER, value INTEGER, "
                    "PRIMARY KEY(series, idx)) WITHOUT ROWID")
        for sid, x in enumerate(arrays):
            con.executemany("INSERT INTO samples VALUES (?, ?, ?)",
                            zip([sid] * x.size, range(x.size), x.tolist()))
        con.commit()
        con.close()

    def open(self):
        self.con = self._connect()

    def close(self):
        self.con.close()

    def size(self):
        return self.path.stat().st_size

    def read(self, s, a, b):
        return self.con.execute("SELECT value FROM samples WHERE series = ? AND idx >= ? AND idx < ? "
                                "ORDER BY idx", (s, a, b)).fetchall()

    def window(self, s, a, b, w):
        return self.con.execute("SELECT count(*), min(value), max(value), sum(value) FROM "
                                "(SELECT (idx - ?) / ? AS w, value FROM samples "
                                " WHERE series = ? AND idx >= ? AND idx < ?) GROUP BY w ORDER BY w",
                                (a, w, s, a, b)).fetchall()

    def summary(self, s):
        return self.con.execute("SELECT count(*), min(value), max(value), sum(value) FROM samples "
                                "WHERE series = ?", (s,)).fetchall()

    @staticmethod
    def as_array(kind, res):
        return np.array([r[0] for r in res], dtype=np.int32) if kind == "read" else np.array(res, dtype=np.int64)


class DuckDBSys:
    name = "DuckDB"

    def __init__(self, path: Path):
        self.path = path

    def load(self, names, arrays):
        con = duckdb.connect(str(self.path))
        con.execute("CREATE TABLE samples(series INTEGER, idx BIGINT, value INTEGER)")
        for sid, x in enumerate(arrays):  # inserted in (series, idx) order: good zone maps
            chunk = pa.table({"series": np.full(x.size, sid, dtype=np.int32),
                              "idx": np.arange(x.size, dtype=np.int64), "value": x})
            con.register("chunk", chunk)
            con.execute("INSERT INTO samples SELECT * FROM chunk")
            con.unregister("chunk")
        con.execute("CHECKPOINT")
        con.close()

    def open(self):
        self.con = duckdb.connect(str(self.path), read_only=True)

    def close(self):
        self.con.close()

    def size(self):
        return self.path.stat().st_size

    def read(self, s, a, b):
        return self.con.execute("SELECT value FROM samples WHERE series = ? AND idx >= ? AND idx < ? "
                                "ORDER BY idx", [s, a, b]).fetchnumpy()["value"]

    def window(self, s, a, b, w):
        return self.con.execute("SELECT count(*), min(value), max(value), sum(value) FROM "
                                "(SELECT (idx - ?) // ? AS w, value FROM samples "
                                " WHERE series = ? AND idx >= ? AND idx < ?) GROUP BY w ORDER BY w",
                                [a, w, s, a, b]).fetchall()

    def summary(self, s):
        return self.con.execute("SELECT count(*), min(value), max(value), sum(value) FROM samples "
                                "WHERE series = ?", [s]).fetchall()

    @staticmethod
    def as_array(kind, res):
        return np.asarray(res, dtype=np.int32) if kind == "read" else np.array(res, dtype=np.int64)


def parquet_values_only_size(path: Path, arrays) -> int:
    """Parquet with one value column per series and no idx/series columns: the
    fairest columnar comparison, since WaveStore stores positions implicitly."""
    table = pa.table({f"s{i}": pa.array(x) for i, x in enumerate(arrays)}) if len({x.size for x in arrays}) == 1 \
        else pa.table({"value": np.concatenate(arrays)})
    pq.write_table(table, path, compression="zstd")
    return path.stat().st_size


def parquet_size(path: Path, arrays) -> int:
    table = pa.table({
        "series": np.concatenate([np.full(x.size, i, dtype=np.int32) for i, x in enumerate(arrays)]),
        "idx": np.concatenate([np.arange(x.size, dtype=np.int64) for x in arrays]),
        "value": np.concatenate(arrays),
    })
    pq.write_table(table, path, compression="zstd")
    return path.stat().st_size


# ---------------------------------------------------------------- queries

def make_queries(arrays, n_queries: int, seed: int):
    rng = np.random.default_rng(seed)
    plan = {}
    for qname, (kind, length, window) in QUERIES.items():
        qs = []
        for _ in range(n_queries):
            s = int(rng.integers(len(arrays)))
            n = arrays[s].size
            if length is None or length >= n:
                a, b = 0, n
            else:
                a = int(rng.integers(0, n - length))
                b = a + length
            qs.append((s, a, b, window))
        plan[qname] = (kind, qs)
    return plan


def run(system, kind, q):
    s, a, b, w = q
    if kind == "read":
        return system.read(s, a, b)
    if kind == "window":
        return system.window(s, a, b, w)
    return system.summary(s)


def time_queries(system, plan, reps: int, reference):
    """Returns {query: [latencies in ms]} and checks answers against `reference`."""
    lat = {}
    for qname, (kind, qs) in plan.items():
        for q in qs:  # warm-up pass, discarded
            run(system, kind, q)
        samples = []
        for rep in range(reps):
            for i, q in enumerate(qs):
                t0 = time.perf_counter_ns()
                res = run(system, kind, q)
                samples.append((time.perf_counter_ns() - t0) / 1e6)
                if rep == 0:
                    got = res if system.name == "WaveStore" else system.as_array(kind, res)
                    if system.name == "WaveStore":
                        reference[(qname, i)] = got
                    elif not np.array_equal(np.asarray(got), np.asarray(reference[(qname, i)])):
                        raise SystemExit(f"{system.name} disagrees with WaveStore on {qname} #{i}")
        lat[qname] = samples
    return lat


# ---------------------------------------------------------------- cold I/O vs model

def block_bounds(x: np.ndarray) -> np.ndarray:
    """Block start indices, reproduced with the same greedy encoder WaveStore uses."""
    starts, pos = [], 0
    while pos < x.size:
        starts.append(pos)
        k, _ = wavestore.codec_encode(x[pos:pos + PAGE_PAYLOAD], cap=PAGE_PAYLOAD)
        pos += k
    return np.array(starts + [x.size], dtype=np.int64)


def model_pages(bounds, height, kind, a, b, w):
    """Cost model: h index pages + the data pages that must be decoded."""
    b0, b1 = bounds[:-1], bounds[1:]
    overlap = (b0 < b) & (b1 > a)
    if kind == "summary":
        return height
    if kind == "read":
        return height + int(overlap.sum())
    inside = (b0 >= a) & (b1 <= b)
    one_window = (b0 - a) // w == (b1 - 1 - a) // w
    return height + int((overlap & ~(inside & one_window)).sum())


def cold_io(ws: WaveStoreSys, arrays, plan, n_cold: int):
    meta = ws.path.read_bytes()[:32]
    height = int.from_bytes(meta[24:28], "little")
    bounds = {}
    out = {}
    ws.open()
    try:
        for qname, (kind, qs) in plan.items():
            measured, model = [], []
            for q in qs[:n_cold]:
                s, a, b, w = q
                if s not in bounds:
                    bounds[s] = block_bounds(arrays[s])
                ws.db.drop_cache()
                ws.db.reset_io_stats()
                run(ws, kind, q)
                measured.append(ws.db.io_stats()["page_reads"])
                model.append(model_pages(bounds[s], height, kind, a, b, w))
            m, p = np.array(measured), np.array(model)
            out[qname] = {"measured_mean": float(m.mean()), "model_mean": float(p.mean()),
                          "extra_min": int((m - p).min()), "extra_max": int((m - p).max()), "n": len(m)}
    finally:
        ws.close()
    return out, height


# ---------------------------------------------------------------- environment

def environment() -> dict:
    cpu = "unknown"
    try:
        for line in Path("/proc/cpuinfo").read_text().splitlines():
            if line.startswith("model name"):
                cpu = line.split(":", 1)[1].strip()
                break
    except OSError:
        pass
    mem_gb = None
    try:
        for line in Path("/proc/meminfo").read_text().splitlines():
            if line.startswith("MemTotal"):
                mem_gb = round(int(line.split()[1]) / 1024**2, 1)
    except OSError:
        pass
    cache = {}
    for build in ("build", "build-release", "build-rel"):
        f = ROOT / build / "CMakeCache.txt"
        if f.exists():
            for line in f.read_text().splitlines():
                for key in ("CMAKE_C_COMPILER:", "CMAKE_BUILD_TYPE:", "CMAKE_C_FLAGS_RELEASE:"):
                    if line.startswith(key):
                        cache[key.rstrip(":")] = line.split("=", 1)[1]
            break
    compiler = cache.get("CMAKE_C_COMPILER", "cc")
    try:
        compiler_version = subprocess.run([compiler, "--version"], capture_output=True, text=True).stdout.splitlines()[0]
    except (OSError, IndexError):
        compiler_version = compiler
    return {
        "date": time.strftime("%Y-%m-%d"),
        "os": platform.platform(),
        "cpu": cpu,
        "logical_cpus": os.cpu_count(),
        "memory_gb": mem_gb,
        "compiler": compiler_version,
        "build_type": cache.get("CMAKE_BUILD_TYPE"),
        "c_flags": cache.get("CMAKE_C_FLAGS_RELEASE"),
        "python": platform.python_version(),
        "sqlite": sqlite3.sqlite_version,
        "duckdb": duckdb.__version__,
        "pyarrow": pa.__version__,
        "numpy": np.__version__,
        "wavestore_pool_mib": POOL_FRAMES * 8 / 1024,
    }


# ---------------------------------------------------------------- main

def summarize(samples):
    a = np.array(samples)
    return {"median_ms": float(np.median(a)), "p25_ms": float(np.percentile(a, 25)),
            "p75_ms": float(np.percentile(a, 75)), "n": int(a.size)}


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--quick", action="store_true", help="tiny sizes, for a smoke test")
    ap.add_argument("--out", default=str(ROOT / "results" / "bench.json"))
    ap.add_argument("--work", default=str(ROOT / "bench" / "work"))
    args = ap.parse_args()
    reps, n_queries, n_cold = (2, 5, 5) if args.quick else (5, 30, 30)

    work = Path(args.work)
    work.mkdir(parents=True, exist_ok=True)
    result = {"environment": environment(), "repetitions": reps, "queries_per_type": n_queries,
              "query_types": {k: {"kind": v[0], "length": v[1], "window": v[2]} for k, v in QUERIES.items()},
              "datasets": []}
    for ds_name, names, arrays in load_datasets(args.quick):
        n_samples = int(sum(x.size for x in arrays))
        print(f"== {ds_name}: {len(arrays)} series, {n_samples:,} samples", flush=True)
        systems = [WaveStoreSys(work / "ws.wsdb"), SQLiteSys(work / "s.sqlite"), DuckDBSys(work / "d.duckdb")]
        for f in work.iterdir():
            f.unlink()
        entry = {"name": ds_name, "series": len(arrays), "samples": n_samples, "storage_bytes": {},
                 "load_s": {}, "latency": {}}
        for sysm in systems:
            t0 = time.perf_counter()
            sysm.load(names, arrays)
            entry["load_s"][sysm.name] = time.perf_counter() - t0
            entry["storage_bytes"][sysm.name] = sysm.size()
            print(f"   loaded {sysm.name} in {entry['load_s'][sysm.name]:.1f} s", flush=True)
        entry["storage_bytes"]["Parquet (zstd)"] = parquet_size(work / "p.parquet", arrays)
        entry["storage_bytes"]["Parquet (zstd), values only"] = parquet_values_only_size(work / "pv.parquet", arrays)
        entry["storage_bytes"]["raw int16"] = 2 * n_samples
        entry["storage_bytes"]["PhysioNet format 212"] = (3 * n_samples + 1) // 2

        plan = make_queries(arrays, n_queries, seed=len(arrays))
        reference = {}
        for sysm in systems:  # WaveStore first: it provides the reference answers
            sysm.open()
            try:
                lat = time_queries(sysm, plan, reps, reference)
            finally:
                sysm.close()
            entry["latency"][sysm.name] = {q: summarize(v) for q, v in lat.items()}
            print(f"   timed {sysm.name}", flush=True)
        entry["cold_io"], entry["tree_height"] = cold_io(systems[0], arrays, plan, n_cold)
        result["datasets"].append(entry)
        shutil.rmtree(work)
        work.mkdir()

    out = Path(args.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(result, indent=2))
    print(f"wrote {out}")


if __name__ == "__main__":
    main()
