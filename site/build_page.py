#!/usr/bin/env python3
"""Build the interactive report page (site/compare.html) from experiment
results in ../results.

Inputs (produced by bin/cluster-sim, see README "Reproducing the report"):
  results/snapshot.json                    day-1 mixed stress snapshot
  results/event.json + results/util.*.csv  day-1 mixed FIFO replay
  results/event_preempt.json               day-1 mixed preemptive replay
  results/snapshot_prod_clone.json         29d prod-only, whale-free, clone inflation
  results/snapshot_prod_scale_nowhale.json same workload, scale inflation

The template (compare_template.html) is self-contained HTML/JS with a
__DATA__ placeholder; this script inlines the results and writes compare.html.
The template is deliberately ASCII-only (HTML entities / \\u escapes) so the
page renders correctly regardless of the serving charset.
"""
import csv
import json
import os

HERE = os.path.dirname(os.path.abspath(__file__))
RES = os.path.join(HERE, "..", "results")

POLICIES = ["first_fit", "random",
            "best_fit", "norm2", "cheby",
            "dot", "cosine", "tetris", "align_fill",
            "worst_fit", "epvm", "convex_spread",
            "balance", "min_strand", "imbalance_wt", "slot_loss",
            "alpha_evolve", "ae_tight", "ae_shape", "ae_pow",
            "evo_search"]  # family order; must match the template's FAMILIES


def load(name):
    with open(os.path.join(RES, name)) as f:
        return {r["policy"]: r for r in json.load(f)}


def main():
    data = {
        "policies": POLICIES,
        "snapshot": load("snapshot.json"),
        "event": load("event.json"),
        "preempt": load("event_preempt.json"),
        "prodc": load("snapshot_prod_clone.json"),
        "prods": load("snapshot_prod_scale_nowhale.json"),
    }
    for key in ("snapshot", "event", "preempt", "prodc", "prods"):
        missing = [p for p in POLICIES if p not in data[key]]
        assert not missing, f"{key}: missing policies {missing}"

    # Utilization time series: first 48 h (day-1 arrivals + drain-out start),
    # downsampled to <= 800 points per policy.
    series = {}
    for p in POLICIES:
        with open(os.path.join(RES, f"util.{p}.csv")) as f:
            rows = [r for r in csv.DictReader(f)
                    if float(r["time_s"]) <= 48 * 3600]
        step = max(1, (len(rows) + 799) // 800)
        rows = rows[::step]
        series[p] = {
            "t": [round(float(r["time_s"]) / 3600, 3) for r in rows],
            "cpu": [round(float(r["util_cpu"]) * 100, 2) for r in rows],
            "mem": [round(float(r["util_mem"]) * 100, 2) for r in rows],
            "pend": [int(r["pending"]) for r in rows],
        }
    data["series"] = series

    with open(os.path.join(HERE, "compare_template.html")) as f:
        template = f.read()
    assert template.count("__DATA__") == 1
    page = template.replace("__DATA__", json.dumps(data, separators=(",", ":")))
    out = os.path.join(HERE, "compare.html")
    with open(out, "w") as f:
        f.write(page)
    print(f"wrote {out} ({len(page) // 1024} KB)")


if __name__ == "__main__":
    main()
