"""Differential test: WaveStore and DuckDB must return identical answers.

The same synthetic data set is loaded into WaveStore and into a DuckDB table
samples(series, idx, value). Then 10,000 random queries (range reads and
window aggregates, including empty ranges, ranges past the end, single
samples, block-sized windows and the unflushed tail) are answered by both
systems and compared exactly.
"""

from __future__ import annotations

import duckdb
import numpy as np
import pytest

import wavestore

N_QUERIES = 10_000
WINDOWS = [1, 2, 7, 360, 1000, 8144, 21600, 100_000, 10**9]


def make_dataset(seed: int = 1234) -> dict[str, np.ndarray]:
    """Series chosen to hit edge cases of the block layout."""
    rng = np.random.default_rng(seed)

    def ecg_like(n: int) -> np.ndarray:
        steps = rng.integers(-6, 7, size=n)
        jumps = np.where(rng.random(n) < 0.002, rng.integers(-400, 401, size=n), 0)
        return (1024 + np.cumsum(steps + jumps)).astype(np.int32)

    return {
        "empty": np.zeros(0, dtype=np.int32),
        "single": np.array([-7], dtype=np.int32),
        "constant": np.full(30_000, 1024, dtype=np.int32),
        "ecg_a": ecg_like(250_000),
        "ecg_b": ecg_like(61_234),
        # Large jumps: 2-5 bytes per sample, so blocks hold far fewer samples.
        "wild": rng.integers(-(2**31), 2**31 - 1, size=40_000, dtype=np.int64).astype(np.int32),
        "extremes": np.tile(np.array([2**31 - 1, -(2**31)], dtype=np.int32), 5_000),
    }


@pytest.fixture(scope="module")
def loaded(tmp_path_factory):
    path = tmp_path_factory.mktemp("diff") / "diff.wsdb"
    data = make_dataset()
    rng = np.random.default_rng(99)
    db = wavestore.Database(path, create=True, pool_frames=16)  # small pool: evictions happen
    ids = {name: db.create_series(name, 360.0) for name in data}
    # Append in irregular chunks with flushes so series mix full and short
    # blocks; the very last chunk of each series stays unflushed (tail).
    for name, x in data.items():
        pos = 0
        while pos < x.size:
            chunk = int(rng.integers(1, 30_000))
            db.append(ids[name], x[pos : pos + chunk])
            pos += chunk
            if pos < x.size and rng.random() < 0.3:
                db.flush()
    con = duckdb.connect()
    con.execute("CREATE TABLE samples(series INTEGER, idx BIGINT, value INTEGER)")
    for name, x in data.items():
        df = {"series": np.full(x.size, ids[name], dtype=np.int32), "idx": np.arange(x.size, dtype=np.int64), "value": x}
        con.register("chunk", df)
        con.execute("INSERT INTO samples SELECT * FROM chunk")
        con.unregister("chunk")
    yield db, con, data, ids
    db.close()
    con.close()


def duck_read(con, sid: int, start: int, end: int) -> np.ndarray:
    res = con.execute(
        "SELECT value FROM samples WHERE series = ? AND idx >= ? AND idx < ? ORDER BY idx", [sid, start, end]
    ).fetchnumpy()
    return res["value"].astype(np.int32)


def duck_windows(con, sid: int, start: int, end: int, window: int) -> np.ndarray:
    res = con.execute(
        """SELECT (idx - ?) // ? AS w, count(*) AS c, min(value) AS mn, max(value) AS mx, sum(value) AS s
           FROM samples WHERE series = ? AND idx >= ? AND idx < ?
           GROUP BY w ORDER BY w""",
        [start, window, sid, start, end],
    ).fetchnumpy()
    out = np.zeros(len(res["w"]), dtype=wavestore.AGG_DTYPE)
    out["count"], out["min"], out["max"] = res["c"], res["mn"], res["mx"]
    out["sum"] = np.asarray(res["s"], dtype=np.int64)
    return out


def random_query(rng, n: int) -> tuple[int, int]:
    """Start/end pairs biased towards the edges that break storage engines."""
    kind = rng.integers(6)
    if kind == 0:  # empty or inverted range
        a = int(rng.integers(0, n + 10))
        return a, a - int(rng.integers(0, 3))
    if kind == 1:  # past the end
        a = int(rng.integers(max(n - 100, 0), n + 100))
        return a, a + int(rng.integers(0, 1000))
    if kind == 2:  # single sample
        a = int(rng.integers(0, n + 1))
        return a, a + 1
    if kind == 3:  # whole series
        return 0, n + int(rng.integers(0, 5))
    if kind == 4:  # long range
        a = int(rng.integers(0, n + 1))
        return a, a + int(rng.integers(0, 200_000))
    a = int(rng.integers(0, n + 1))  # short range
    return a, a + int(rng.integers(0, 3000))


def test_10000_random_queries_match_duckdb(loaded):
    db, con, data, ids = loaded
    rng = np.random.default_rng(2026)
    names = list(data)
    checked = {"read": 0, "window": 0, "nonempty": 0}
    for q in range(N_QUERIES):
        name = names[int(rng.integers(len(names)))]
        sid, n = ids[name], data[name].size
        start, end = random_query(rng, n)
        start = max(start, 0)
        end = max(end, 0)
        if q % 2 == 0:
            got = db.read(sid, start, end)
            want = duck_read(con, sid, start, end)
            assert np.array_equal(got, want), (name, start, end)
            checked["read"] += 1
            checked["nonempty"] += got.size > 0
        else:
            window = WINDOWS[int(rng.integers(len(WINDOWS)))]
            got = db.window_agg(sid, start, end, window)
            want = duck_windows(con, sid, start, end, window)
            assert got.size == want.size, (name, start, end, window)
            for field in ("count", "min", "max", "sum"):
                assert np.array_equal(got[field], want[field]), (name, start, end, window, field)
            checked["window"] += 1
            checked["nonempty"] += got.size > 0
    assert checked["read"] + checked["window"] == N_QUERIES
    assert checked["nonempty"] > N_QUERIES // 2  # most queries really return data


def test_series_summary_matches_duckdb(loaded):
    db, con, data, ids = loaded
    for name, sid in ids.items():
        s = db.series_summary(sid)
        row = con.execute(
            "SELECT count(*), coalesce(min(value), 0), coalesce(max(value), 0), coalesce(sum(value), 0) "
            "FROM samples WHERE series = ?",
            [sid],
        ).fetchone()
        assert (int(s["count"]), int(s["min"]), int(s["max"]), int(s["sum"])) == tuple(int(v) for v in row), name


def test_answers_survive_close_and_reopen(loaded, tmp_path):
    _, con, data, _ = loaded
    path = tmp_path / "reopen.wsdb"
    with wavestore.Database(path, create=True, pool_frames=8) as db:
        ids = {name: db.create_series(name, 360.0) for name in data}
        for name, x in data.items():
            db.append(ids[name], x)
    rng = np.random.default_rng(5)
    with wavestore.Database(path, pool_frames=4) as db:  # smallest legal pool
        assert len(db) == len(data)
        for name, x in data.items():
            sid = db.find_series(name)
            assert db.series_info(sid)["n_samples"] == x.size
            assert np.array_equal(db.read(sid, 0, x.size), x)
            for _ in range(50):
                a, b = random_query(rng, x.size)
                a, b = max(a, 0), max(b, 0)
                assert np.array_equal(db.read(sid, a, b), x[min(a, x.size) : min(b, x.size)])


def test_negative_indices_are_rejected(loaded):
    db, _, _, ids = loaded
    sid = ids["ecg_a"]
    with pytest.raises(ValueError):
        db.read(sid, -1, 10)
    with pytest.raises(ValueError):
        db.window_agg(sid, 0, -5, 360)
