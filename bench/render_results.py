"""Renders results/bench.json into plots, docs/results.md and the README results block.

Every number shown in docs/results.md and between the RESULTS markers of
README.md comes from this script; nothing is typed by hand.
"""

from __future__ import annotations

import json
import re
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
RESULTS = ROOT / "results"
SYSTEMS = ["WaveStore", "SQLite", "DuckDB"]
# Categorical slots 1-4 of the reference palette, in fixed order (validated
# for colour-vision deficiency; labels are always printed next to the marks).
COLORS = {"WaveStore": "#257de0", "SQLite": "#f47230", "DuckDB": "#00b894", "Parquet": "#f2a600"}
STORE_COLORS = {
    "WaveStore": COLORS["WaveStore"], "SQLite": COLORS["SQLite"], "DuckDB": COLORS["DuckDB"],
    "Parquet (zstd)": COLORS["Parquet"], "Parquet (zstd), values only": COLORS["Parquet"],
    "raw int16": "#9c9c9c", "PhysioNet format 212": "#9c9c9c",
}
TEXT, GRID = "#1f1f1f", "#e4e4e4"


def fmt_ms(x: float) -> str:
    if x < 0.1:
        return f"{x * 1000:.0f} µs"
    if x < 10:
        return f"{x:.2f} ms"
    return f"{x:.0f} ms"


def slug(name: str) -> str:
    return re.sub(r"[^a-z0-9]+", "-", name.lower()).strip("-")


def style(ax):
    ax.spines[["top", "right"]].set_visible(False)
    ax.spines[["left", "bottom"]].set_color(GRID)
    ax.tick_params(colors=TEXT, labelsize=9)
    ax.grid(axis="x", color=GRID, linewidth=0.8)
    ax.set_axisbelow(True)


# ---------------------------------------------------------------- plots

def plot_latency(ds: dict, path: Path) -> None:
    queries = list(ds["latency"]["WaveStore"])
    fig, ax = plt.subplots(figsize=(9, 0.9 * len(queries) + 1.6), dpi=150)
    height = 0.26
    y = np.arange(len(queries))
    for k, s in enumerate(SYSTEMS):
        lat = ds["latency"][s]
        med = np.array([lat[q]["median_ms"] for q in queries])
        lo = med - np.array([lat[q]["p25_ms"] for q in queries])
        hi = np.array([lat[q]["p75_ms"] for q in queries]) - med
        pos = y + (k - 1) * height
        ax.barh(pos, med, height=height - 0.03, color=COLORS[s], label=s, edgecolor="white", linewidth=1)
        ax.errorbar(med, pos, xerr=[lo, hi], fmt="none", ecolor=TEXT, elinewidth=0.8, capsize=2)
        for p, m in zip(pos, med):
            ax.text(m * 1.25, p, fmt_ms(m), va="center", fontsize=7.5, color=TEXT)
    ax.set_xscale("log")
    ax.set_yticks(y, queries)
    ax.invert_yaxis()
    ax.set_xlabel("median latency per query (ms, log scale); whiskers = interquartile range", color=TEXT, fontsize=9)
    ax.set_title(f"Query latency, warm cache - {ds['name']}", color=TEXT, fontsize=11, loc="left")
    style(ax)
    ax.set_xlim(right=ax.get_xlim()[1] * 4)
    ax.legend(frameon=False, fontsize=9, loc="lower right")
    fig.tight_layout()
    fig.savefig(path)
    plt.close(fig)


def plot_storage(datasets: list[dict], path: Path) -> None:
    fig, axes = plt.subplots(1, len(datasets), figsize=(4.2 * len(datasets), 3.6), dpi=150, sharex=True)
    axes = np.atleast_1d(axes)
    for ax, ds in zip(axes, datasets):
        items = sorted(ds["storage_bytes"].items(), key=lambda kv: kv[1])
        names = [k for k, _ in items]
        bps = [v / ds["samples"] for _, v in items]
        ax.barh(names, bps, color=[STORE_COLORS[n] for n in names], height=0.7, edgecolor="white")
        for i, v in enumerate(bps):
            ax.text(v + 0.1, i, f"{v:.2f}", va="center", fontsize=8, color=TEXT)
        ax.set_title(ds["name"], color=TEXT, fontsize=10, loc="left")
        ax.invert_yaxis()
        style(ax)
    axes[0].set_xlabel("bytes per sample (lower is better)", color=TEXT, fontsize=9)
    fig.suptitle("Storage size", color=TEXT, fontsize=11, x=0.01, ha="left")
    fig.tight_layout()
    fig.savefig(path)
    plt.close(fig)


# ---------------------------------------------------------------- markdown

def env_table(env: dict) -> str:
    rows = [("Date", env["date"]), ("OS", env["os"]), ("CPU", f"{env['cpu']} ({env['logical_cpus']} logical CPUs)"),
            ("Memory", f"{env['memory_gb']} GB"), ("Compiler", env["compiler"]),
            ("Build", f"{env['build_type']} ({env['c_flags']})"), ("Python", env["python"]),
            ("SQLite", env["sqlite"]), ("DuckDB", env["duckdb"]), ("pyarrow", env["pyarrow"]),
            ("WaveStore buffer pool", f"{env['wavestore_pool_mib']:.0f} MiB (SQLite page cache set to the same)")]
    return "| | |\n|---|---|\n" + "\n".join(f"| {k} | {v} |" for k, v in rows)


def storage_table(datasets: list[dict]) -> str:
    stores = list(datasets[0]["storage_bytes"])
    head = "| Store | " + " | ".join(d["name"] for d in datasets) + " |\n"
    head += "|---|" + "---:|" * len(datasets) + "\n"
    rows = []
    for s in stores:
        cells = [f"{d['storage_bytes'][s] / d['samples']:.2f}" for d in datasets]
        rows.append(f"| {s} | " + " | ".join(cells) + " |")
    return head + "\n".join(rows)


def load_table(datasets: list[dict]) -> str:
    head = "| System | " + " | ".join(d["name"] for d in datasets) + " |\n|---|" + "---:|" * len(datasets) + "\n"
    return head + "\n".join(
        f"| {s} | " + " | ".join(f"{d['load_s'][s]:.1f} s" for d in datasets) + " |" for s in SYSTEMS)


def latency_table(ds: dict) -> str:
    queries = list(ds["latency"]["WaveStore"])
    head = "| Query | " + " | ".join(SYSTEMS) + " | DuckDB / WaveStore | SQLite / WaveStore |\n"
    head += "|---|" + "---:|" * (len(SYSTEMS) + 2) + "\n"
    rows = []
    for q in queries:
        cells = []
        for s in SYSTEMS:
            v = ds["latency"][s][q]
            cells.append(f"{fmt_ms(v['median_ms'])} [{fmt_ms(v['p25_ms'])} - {fmt_ms(v['p75_ms'])}]")
        w = ds["latency"]["WaveStore"][q]["median_ms"]
        ratios = [f"{ds['latency'][s][q]['median_ms'] / w:.1f}x" for s in ("DuckDB", "SQLite")]
        rows.append(f"| {q} | " + " | ".join(cells + ratios) + " |")
    return head + "\n".join(rows)


def io_table(ds: dict) -> str:
    head = ("| Query | Measured page reads (mean) | Model: index height + data pages (mean) "
            "| Measured - model (min .. max) |\n|---|---:|---:|---:|\n")
    rows = [f"| {q} | {v['measured_mean']:.1f} | {v['model_mean']:.1f} | {v['extra_min']} .. {v['extra_max']} |"
            for q, v in ds["cold_io"].items()]
    return head + "\n".join(rows)


def floor_10s(datasets: list[dict]) -> str:
    """Range of SQLite and DuckDB medians for the shortest read, across data sets."""
    v = [d["latency"][s]["read 10 s"]["median_ms"] for d in datasets for s in ("SQLite", "DuckDB")]
    return f"{fmt_ms(min(v))} to {fmt_ms(max(v))}"


def slower_than_others(r: dict) -> dict[str, list[tuple[str, str, float]]]:
    """Per query: (data set, system, its median / WaveStore's) wherever another system was faster."""
    found: dict[str, list[tuple[str, str, float]]] = {}
    for ds in r["datasets"]:
        for q, w in ds["latency"]["WaveStore"].items():
            for s in SYSTEMS:
                if s != "WaveStore" and ds["latency"][s][q]["median_ms"] < w["median_ms"]:
                    found.setdefault(q, []).append((ds["name"], s, ds["latency"][s][q]["median_ms"] / w["median_ms"]))
    return found


def slower_sentence(r: dict) -> str:
    """One generated sentence naming every query where WaveStore did not have the lowest median."""
    found = slower_than_others(r)
    if not found:
        return "WaveStore had the lowest median latency for every query type on every data set."
    items = []
    for q, hits in found.items():
        systems = sorted({s for _, s, _ in hits})
        lo, hi = min(x for *_, x in hits), max(x for *_, x in hits)
        span = f"{lo:.2f}" if f"{lo:.2f}" == f"{hi:.2f}" else f"{lo:.2f}-{hi:.2f}"
        items.append(f"{q} ({' and '.join(systems)} faster on {len(hits)} of {len(r['datasets'])} data sets, "
                     f"at {span} times WaveStore's median)")
    return "A general-purpose engine had a lower median than WaveStore for: " + "; ".join(items) + "."


def closest_competitor(r: dict) -> tuple[str, str, str, float]:
    """(data set, query, system, its median / WaveStore's) for the smallest such ratio in the run."""
    best = None
    for ds in r["datasets"]:
        for q, w in ds["latency"]["WaveStore"].items():
            for s in SYSTEMS:
                if s != "WaveStore":
                    ratio = ds["latency"][s][q]["median_ms"] / w["median_ms"]
                    if best is None or ratio < best[3]:
                        best = (ds["name"], q, s, ratio)
    return best


def speed_bullet(r: dict) -> str:
    """The first caveat in results.md; its wording depends on whether any engine beat WaveStore."""
    if slower_than_others(r):
        return (f"- **WaveStore is not the fastest everywhere.** {slower_sentence(r)} Window aggregates whose "
                "windows cut through blocks must decode every such block, one sample at a time on one thread, while "
                "DuckDB scans its columns with vectorised, multi-threaded operators; that is the most likely reason, "
                "but it was not profiled separately.")
    ds, q, s, ratio = closest_competitor(r)
    return (f"- **The speed-ups hold for this workload on this machine, not in general.** {slower_sentence(r)} "
            f"The smallest gap was {s} on \"{q}\" ({ds}), at {ratio:.1f} times WaveStore's median. Window "
            "aggregates whose windows cut through blocks must still decode every such block on one thread, while "
            "DuckDB uses vectorised, multi-threaded operators; on a machine with more cores, or on a workload "
            "WaveStore was not built for, the ranking can change.")


def results_md(r: dict) -> str:
    ds_list = r["datasets"]
    parts = [
        "# Benchmark results",
        "",
        "Generated by `bench/render_results.py` from `results/bench.json` (produced by `bench/run_bench.py`). "
        "Do not edit by hand: run `bench/reproduce.sh`.",
        "",
        "## Environment",
        "",
        env_table(r["environment"]),
        "",
        "## Method",
        "",
        f"- Each query type runs {r['queries_per_type']} seeded random queries (random series and position), "
        f"once as a warm-up and then {r['repetitions']} timed repetitions; tables show the median and, in "
        "brackets, the interquartile range of all timed queries.",
        "- Latency is measured from Python, end to end: WaveStore through ctypes into a NumPy array, SQLite through "
        "`sqlite3` (`fetchall`), DuckDB through its Python API (`fetchnumpy` for reads, `fetchall` for aggregates). "
        "Driver overhead is therefore included for every system.",
        "- In the first timed repetition, every SQLite and DuckDB answer is compared with WaveStore's answer; the run "
        "aborts on any difference.",
        "- SQLite: table `(series, idx, value)` with primary key `(series, idx)`, `WITHOUT ROWID` (rows clustered "
        "like WaveStore's blocks). DuckDB: same columns, rows inserted in `(series, idx)` order so that its zone maps "
        "are effective; DuckDB uses all available threads. Parquet: written with zstd, size only.",
        "- Relational stores keep the sample position as an explicit column; WaveStore stores it implicitly. The "
        "`Parquet (zstd), values only` row removes that difference.",
        "",
        "## Storage (bytes per sample)",
        "",
        storage_table(ds_list),
        "",
        "![Storage](../results/storage.png)",
        "",
        "## Load time (one run, including index construction)",
        "",
        load_table(ds_list),
    ]
    real = ds_list[0]
    pv = real["storage_bytes"]["Parquet (zstd), values only"] / real["storage_bytes"]["WaveStore"]
    parts += [
        "",
        "## Caveats: where WaveStore does not win, and what is not measured",
        "",
        speed_bullet(r),
        f"- **Compression is not better than a general-purpose compressor.** On {real['name']}, a Parquet file "
        f"holding only the value column with zstd is {pv:.2f} times the size of the WaveStore file. WaveStore's "
        "advantage is that each 8 KiB page can be decoded on its own, so a short read decodes one or two pages "
        "instead of a whole column chunk; it is not a better entropy coder.",
        "- **The largest ratios come from precomputed summaries.** WaveStore answers the whole-record summary from "
        "block summaries stored in the index, while SQLite and DuckDB aggregate every row. A summary table maintained "
        "next to the SQL tables would remove most of that gap; it was not built for this comparison.",
        "- **Short queries mostly measure fixed per-query overhead.** SQLite and DuckDB parse and plan SQL and go "
        "through their Python drivers on every call; WaveStore makes one C call. Their "
        f"{floor_10s(ds_list)} median on 10-second reads (3,600 samples) is most likely that overhead rather than "
        "data access; it was not profiled separately.",
        "- **Parallelism is barely exercised.** The machine had "
        f"{r['environment']['logical_cpus']} logical CPUs. DuckDB parallelises scans and aggregates and would gain "
        "on more cores; WaveStore is single-threaded.",
        "- **Not measured at all:** cold-cache latency (only cold page counts are reported), concurrent readers or "
        "writers, durability cost (SQLite was loaded with journaling and fsync off; WaveStore calls fsync when it "
        "closes), and queries WaveStore cannot express, such as filtering samples by value across series or joining "
        "with annotations. For those, a general SQL engine is the right tool.",
    ]
    for ds in ds_list:
        parts += [
            "",
            f"## Latency: {ds['name']} ({ds['series']} series, {ds['samples']:,} samples)",
            "",
            latency_table(ds),
            "",
            f"![Latency {ds['name']}](../results/latency-{slug(ds['name'])}.png)",
            "",
            f"### Cold-cache page reads vs the cost model (B+ tree height {ds['tree_height']})",
            "",
            io_table(ds),
        ]
    return "\n".join(parts) + "\n"


def readme_block(r: dict) -> str:
    big = max(r["datasets"], key=lambda d: d["samples"])
    real = r["datasets"][0]
    lat = big["latency"]
    q_read, q_win, q_sum = "read 1 min", "1 min windows over a record", "whole-record summary"
    sb = real["storage_bytes"]
    lines = [
        f"Results from `{r['environment']['date']}` on {r['environment']['cpu']} "
        f"({r['environment']['logical_cpus']} logical CPUs). Full tables: [docs/results.md](docs/results.md).",
        "",
        f"| {big['name']}, {big['samples']:,} samples | WaveStore | SQLite | DuckDB |",
        "|---|---:|---:|---:|",
    ]
    for q in (q_read, "read 10 min", q_win, q_sum):
        lines.append(f"| {q} (median) | " + " | ".join(fmt_ms(lat[s][q]["median_ms"]) for s in SYSTEMS) + " |")
    lines += [
        "",
        f"Storage on {real['name']}: WaveStore {sb['WaveStore'] / real['samples']:.2f} bytes/sample, "
        f"DuckDB {sb['DuckDB'] / real['samples']:.2f}, SQLite {sb['SQLite'] / real['samples']:.2f}, "
        f"Parquet with zstd {sb['Parquet (zstd)'] / real['samples']:.2f} "
        f"({sb['Parquet (zstd), values only'] / real['samples']:.2f} with the value column only), "
        f"PhysioNet's own format 212 {sb['PhysioNet format 212'] / real['samples']:.2f}.",
    ]
    lines += ["", slower_sentence(r)]
    all_io = [v for d in r["datasets"] for v in d["cold_io"].values()]
    n_io = sum(v["n"] for v in all_io)
    lo, hi = min(v["extra_min"] for v in all_io), max(v["extra_max"] for v in all_io)
    lines += [
        "",
        f"Cold-cache page reads, counted by the pager over {n_io} queries, were between {lo} and {hi} "
        "page(s) above the cost model of `docs/design.md` (index height + data pages decoded); "
        "the extra page is a second index leaf when a range crosses a leaf boundary.",
    ]
    return "\n".join(lines)


def main() -> None:
    r = json.loads((RESULTS / "bench.json").read_text())
    for ds in r["datasets"]:
        plot_latency(ds, RESULTS / f"latency-{slug(ds['name'])}.png")
    plot_storage(r["datasets"], RESULTS / "storage.png")
    (ROOT / "docs" / "results.md").write_text(results_md(r))
    readme = ROOT / "README.md"
    text = readme.read_text()
    start, end = "<!-- RESULTS:START -->", "<!-- RESULTS:END -->"
    if start in text and end in text:
        before, rest = text.split(start, 1)
        _, after = rest.split(end, 1)
        readme.write_text(f"{before}{start}\n{readme_block(r)}\n{end}{after}")
    print("rendered docs/results.md, results/*.png and the README results block")


if __name__ == "__main__":
    main()
