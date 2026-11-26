#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Reconstruct Exynos9810 freqbench v1 results without editing the capture."""

import argparse
import csv
import io
import json
import math
from pathlib import Path
import re
import statistics
import sys


def quantile(samples, fraction):
    ordered = sorted(samples)
    index = fraction * (len(ordered) - 1)
    left = int(index)
    return ordered[left] + (ordered[math.ceil(index)] - ordered[left]) * (index - left)


def describe(samples):
    if not samples or not all(map(math.isfinite, samples)):
        raise ValueError("missing or nonfinite power samples")
    low, high = (quantile(samples, q) for q in (0.25, 0.75))
    iqr = high - low
    half = len(samples) // 2
    return {
        "n": len(samples), "mean_mw": statistics.mean(samples),
        "median_mw": statistics.median(samples),
        "sd_mw": statistics.stdev(samples) if half else None,
        "min_mw": min(samples), "max_mw": max(samples),
        "p10_mw": quantile(samples, 0.10), "p90_mw": quantile(samples, 0.90),
        "second_minus_first_half_mw": (
            statistics.mean(samples[-half:]) - statistics.mean(samples[:half])
            if half else None
        ),
        "tukey_outliers": sum(x < low - 1.5 * iqr or x > high + 1.5 * iqr for x in samples),
    }


def check(expected, recorded, key):
    if not math.isclose(expected, recorded, rel_tol=1e-9, abs_tol=1e-9):
        raise ValueError(f"{key}: expected {expected}, recorded {recorded}")


def read_capture(directory):
    data = json.loads((directory / "results.json").read_text())
    if data["version"] != 1:
        raise ValueError("expected freqbench v1 JSON")
    # The Exynos9810 harness subtracts the median; the JSON summary records
    # the arithmetic mean of the same housekeeping samples.
    baseline = data["housekeeping"]["power_samples"]
    housekeeping = describe(baseline)
    check(housekeeping["mean_mw"], data["housekeeping"]["power_mean"], "housekeeping")
    offset = housekeeping["median_mw"]

    with (directory / "results.csv").open(newline="") as stream:
        records = {
            (int(row["CPU"]), int(row["Frequency (kHz)"])): row
            for row in csv.DictReader(stream)
        }

    rows = []
    for cpu in sorted(map(int, data["cpus"])):
        for freq, trial in sorted(
            data["cpus"][str(cpu)]["freqs"].items(), key=lambda item: int(item[0])
        ):
            freq = int(freq)
            key = cpu, freq
            active, idle = trial["active"], trial["idle"]
            score, seconds = active["coremark_score"], active["elapsed_sec"]
            adjusted = statistics.mean(active["power_samples"])
            check(adjusted, active["power_mean"], key)
            check(idle["power_mean"], statistics.mean(idle["power_samples"]), key)
            record = records.pop(key)
            for value, column in (
                (adjusted, "Power (mW)"), (score, "CoreMarks (iter/s)"),
                (seconds, "Time (s)"), (adjusted * seconds / 1000, "Energy (J)"),
                (score / (freq / 1000), "CoreMarks/MHz"),
                (active["ulpmark_cm_score"], "ULPMark-CM (iter/mJ)"),
            ):
                check(value, float(record[column]), key)

            check(300_000, active["ulpmark_cm_score"] * adjusted * seconds, key)

            load = describe([sample + offset for sample in active["power_samples"]])
            quiet = describe(idle["power_samples"])
            incremental = load["mean_mw"] - quiet["mean_mw"]
            rows.append({
                "cpu": cpu, "khz": freq, "coremark_per_s": score,
                "elapsed_s": seconds, "reported_adjusted_mw": adjusted,
                **{f"active_{name}": value for name, value in load.items()},
                **{f"idle_{name}": value for name, value in quiet.items()},
                "incremental_mw": incremental,
                "incremental_p10_minus_idle_p90_mw": load["p10_mw"] - quiet["p90_mw"],
                "incremental_p90_minus_idle_p10_mw": load["p90_mw"] - quiet["p10_mw"],
                "whole_device_iter_per_mj": 300_000 / (load["mean_mw"] * seconds),
                "whole_device_active_j": load["mean_mw"] * seconds / 1000,
            })
    if records or not rows:
        raise ValueError("CSV and JSON frequency rows differ")
    return data, housekeeping, rows


def monotone_fit(values):
    """Equal-OPP-weight least squares with adjacent violators pooled."""
    blocks = []
    for value in values:
        blocks.append((value, 1))
        while len(blocks) > 1:
            left, right = blocks[-2:]
            if left[0] / left[1] <= right[0] / right[1]:
                break
            blocks[-2:] = [(left[0] + right[0], left[1] + right[1])]
    return [total / count for total, count in blocks for _ in range(count)]


def fit_rows(rows):
    # Mark unsupported measurements before fitting. Keep their OPPs in the
    # output, so a consumer cannot mistake a missing fit for a missing OPP.
    peak = max(row["coremark_per_s"] for row in rows)
    for cpu in sorted({row["cpu"] for row in rows}):
        group = [row for row in rows if row["cpu"] == cpu]
        positives = [row["incremental_mw"] for row in group if row["incremental_mw"] > 0]
        fitted = iter(monotone_fit(positives))
        for row in group:
            row["coremark_capacity_floor"] = int(1024 * row["coremark_per_s"] / peak)
            row["incremental_status"] = (
                "nonpositive" if row["incremental_mw"] <= 0 else
                "overlaps_zero" if row["incremental_p10_minus_idle_p90_mw"] <= 0 else
                "positive_sample_envelope"
            )
            row["fitted_aggregate_mw"] = (
                next(fitted) if row["incremental_mw"] > 0 else None
            )


def log_checks(directory, rows):
    run = (directory / "run.log").read_text()
    log = (directory / "kernel.log").read_text()
    if "Benchmark finished!" not in run:
        raise ValueError("missing benchmark completion in run.log")
    cpu = None
    seen = []
    for line in run.splitlines():
        header = re.match(r"^===== CPU (\d+)", line)
        sample = re.match(r"^\s*(\d+):\s+(\d+)\s+", line)
        if header:
            cpu = int(header[1])
        if sample:
            seen.append((cpu, int(sample[1]) * 1000, int(sample[2])))
    expected = [(r["cpu"], r["khz"], round(r["coremark_per_s"])) for r in rows]
    if seen != expected:
        raise ValueError("run.log and JSON frequency or score rows differ")

    cpu_stats = {1: "0", 4: "4"}
    print("CPUFreq cumulative residency and transitions", file=sys.stderr)
    for bench_cpu, policy in cpu_stats.items():
        stats = directory / "cpufreq_stats" / policy
        times = dict(tuple(map(int, line.split())) for line in
                     (stats / "time_in_state").read_text().splitlines())
        freqs = {r["khz"] for r in rows if r["cpu"] == bench_cpu}
        if not freqs or not freqs <= {khz for khz, count in times.items() if count > 0}:
            raise ValueError(f"missing nonzero CPUFreq residency for CPU {bench_cpu}")
        transitions = int((stats / "total_trans").read_text())
        print(f"  CPU{bench_cpu}, policy{policy}: {len(freqs)} measured steps, "
              f"{transitions} transitions", file=sys.stderr)

    counts = {}
    for status, cable in re.findall(r"Status\(([^)]*)\).*?Cable\(([^,)]*)", log):
        counts[status, cable] = counts.get((status, cable), 0) + 1
    print(f"Battery status/cable counts: {counts}", file=sys.stderr)
    battery = re.findall(r"Vnow\((\d+)mV\).*?Inow\((-?\d+)mA\).*?SOC\((\d+)%\),"
                         r"Tbat\((\d+)\),Tusb\((\d+)\),Tchg\((\d+)\),Twpc\((\d+)\)", log)
    for field, values in zip(("mV", "mA", "SOC %", "Tbat dC", "Tusb dC", "Tchg dC", "Twpc dC"),
                             zip(*(tuple(map(int, sample)) for sample in battery))):
        print(f"  {field}: {min(values)} to {max(values)}", file=sys.stderr)
    temps = re.findall(r"\[\s*([\d.]+)\] thermal (\w+): .*?current_temperature=(\d+)", log)
    print(f"Kernel thermal readings (boot seconds, zone, mC): {temps}", file=sys.stderr)


def dts_cells(source, node, property_name):
    match = re.search(rf"\b{re.escape(node)}\s*\{{([^{{}}]*)\}}", source)
    if not match:
        raise ValueError(f"missing {node} in DTS")
    cells = re.search(rf"\b{re.escape(property_name)}\s*=\s*<([^>]+)>", match[1])
    if not cells:
        raise ValueError(f"missing {property_name} in {node}")
    return [int(cell, 0) for cell in cells[1].split()]


def power_at(rows, capacity):
    if not rows[0][0] <= capacity <= rows[-1][0]:
        raise ValueError(f"legacy OPP capacity {capacity} is outside DTS rows")
    for idx, (upper, cost) in enumerate(rows):
        if capacity == upper:
            return cost
        if capacity < upper and idx:
            lower, low_cost = rows[idx - 1]
            width = upper - lower
            return (low_cost * (upper - capacity) + cost * (capacity - lower)
                    + width - 1) // width
    raise ValueError(f"legacy OPP capacity {capacity} was not mapped")


def legacy_groups(source, rows):
    groups, idles = [], []
    for cpu, suffix in ((1, "core1"), (4, "core0")):
        samples = [r for r in rows if r["cpu"] == cpu]
        if not samples:
            raise ValueError(f"missing CPU{cpu} benchmark OPPs")
        tables, idle = [], []
        for prefix in ("core", "cluster"):
            node = f"{prefix}-{suffix}"
            cells = dts_cells(source, node, "busy-cost-data")
            tables.append(list(zip(cells[::2], cells[1::2])))
            idle.append(dts_cells(source, node, "idle-cost-data"))
        reference = samples[-1]["khz"]
        group = []
        for sample in samples:
            freq = sample["khz"]
            cap = tables[0][-1][0] * freq // reference
            group.append((freq, cap, tuple(power_at(table, cap) for table in tables)))
        groups.append(group)
        idles.append(idle)
    return groups, idles


def split_group(group, measured, cpu, shared_percent):
    output = []
    for freq, cap, _ in group:
        value = measured[cpu, freq]
        costs = None
        if value is not None:
            aggregate = round(value * 1000)  # mW to integer µW before Q10 weighting
            shared = aggregate * shared_percent // 100
            costs = aggregate - shared, shared
        output.append((freq, cap, costs))
    return output


def group_energy(opps, idle, loads):
    if not loads:
        return 0, None
    peak = max(loads)
    freq, cap, costs = next((opp for opp in opps if opp[1] >= peak), opps[-1])
    if costs is None:
        return (None if peak else 0), freq
    busy = sum(min(util, cap) for util in loads) * 1024 // cap
    shared_busy = min(busy, 1024)
    busy_cores = sum(util > 0 for util in loads)
    core_idle, cluster_idle = idle
    core = (busy * costs[0] + (busy_cores * 1024 - busy) * core_idle[0]
            + (len(loads) - busy_cores) * 1024 * core_idle[-1])
    shared = (shared_busy * costs[1]
              + (1024 - shared_busy) * cluster_idle[0 if busy_cores else -1])
    return core + shared, freq


def compare(groups, idles, loads, request, prev, minimums, maximums):
    # Each input is a post-subtraction background load. None means offline.
    # Synthetic fixtures assume no RT/DL reservation and permit every online CPU.
    by_group = [[(cpu, util) for cpu, util in enumerate(loads)
                 if cpu // 4 == group and util is not None] for group in range(2)]
    ranges = [[opp for opp in group if low <= opp[0] <= high]
              for group, low, high in zip(groups, minimums, maximums)]
    base_costs, trials = [], {}
    for cpus, opps, idle in zip(by_group, ranges, idles):
        if cpus and not opps:
            raise ValueError("scenario contains no OPP for an online group")
        if not cpus:
            base_costs.append(0)
            continue
        ceiling = opps[-1][1]
        initial = [min(util, ceiling) for _, util in cpus]
        base, _ = group_energy(opps, idle, initial)
        base_costs.append(base)
        fitting = [(util, cpu, idx) for idx, (cpu, util) in enumerate(cpus)
                   if util + request < ceiling]
        other = [item for item in fitting if item[1] != prev]
        candidates = [item for item in fitting if item[1] == prev]
        if other:
            candidates.append(min(other))
        for util, cpu, idx in candidates:
            placed = initial.copy()
            placed[idx] = util + request
            cost, freq = group_energy(opps, idle, placed)
            trials[cpu] = (None if cost is None or base is None else cost - base, freq)

    if any(base is None for base in base_costs) or any(cost is None for cost, _ in trials.values()):
        return "unmeasured", None, None, None, None, trials
    if not trials:
        return "no_fit", None, None, None, None, trials
    base = sum(base_costs)
    best = min(trials, key=lambda cpu: (trials[cpu][0], cpu != prev, cpu))
    best_total = base + trials[best][0]
    prev_total = base + trials[prev][0] if prev in trials else None
    keep = prev_total is not None and best_total >= prev_total - (prev_total >> 6)
    return "ok", best, prev if keep else best, best_total, prev_total, trials


def scenario_rows(rows):
    board = (Path(__file__).resolve().parents[1] / "arch/arm64/boot/dts/exynos"
             / "exynos9810-crownlte_eur_open_26.dts").read_text()
    legacy, idles = legacy_groups(board, rows)
    measured = {(r["cpu"], r["khz"]): r["fitted_aggregate_mw"] for r in rows}
    models = [("legacy_relative", legacy, idles)]
    for fraction in (0, 50, 100):
        split = [split_group(group, measured, cpu, fraction)
                 for cpu, group in zip((1, 4), legacy)]
        models.append((f"fit_{fraction}pct_shared", split, [((0, 0), (0, 0))] * 2))

    default = 1794000, 1794000
    floor = 455000, 650000
    fixtures = [
        ("idle_periodic", (0, 0, 0, 0, 0, 0, 0, 0), 5, 0, floor, default),
        ("idle_periodic_A55_floor_598", (0, 0, 0, 0, 0, 0, 0, 0),
         5, 0, (598000, 650000), default),
        ("M3_already_active", (5, 0, 0, 0, 220, 0, 0, 0), 5, 0, floor, default),
        ("M3_active_A55_floor_598", (5, 0, 0, 0, 220, 0, 0, 0),
         5, 0, (598000, 650000), default),
        ("A55_light_background", (70, 10, 8, 9, 0, 0, 0, 0),
         30, 1, (598000, 650000), default),
        ("A55_saturated", (194, 194, 194, 194, 0, 0, 0, 0), 12, 0, floor, default),
        ("A55_crosses_832_OPP", (91, 94, 94, 94, 0, 0, 0, 0), 1, 0, floor, default),
        ("M3_shared_activation", (80, 80, 80, 80, 0, 0, 0, 0), 36, 0, floor, default),
        ("tiny_wake_hysteresis", (57,) * 4 + (100,) * 4,
         10, 0, (598000, 650000), default),
        ("M3_QoS_pinned", (80, 80, 80, 80, 220, 0, 0, 0),
         36, 0, (455000, 1690000), (1794000, 1690000)),
    ]
    # Board's nominal hotplug ceilings, still subordinate to live policy/QoS.
    # Single uses the observed CAL maximum; the driver uses the quad cap for
    # three online cores. These are calculation bounds, not safety evidence.
    ceiling = [legacy[1][-1][0],
               dts_cells(board, "hotplug_governor", "dual_freq")[0],
               dts_cells(board, "hotplug_governor", "quad_freq")[0],
               dts_cells(board, "hotplug_governor", "quad_freq")[0]]
    for online, cap in enumerate(ceiling, 1):
        loads = (100,) * 4 + (190,) * online + (None,) * (4 - online)
        fixtures.append((f"M3_{online}_online", loads, 80, 0, floor, (1794000, cap)))
        loads = (100,) * 4 + (650,) * online + (None,) * (4 - online)
        fixtures.append((f"M3_{online}_online_ceiling", loads, 100, 4, floor, (1794000, cap)))

    for name, loads, request, prev, minimums, maximums in fixtures:
        for model, groups, idle in models:
            # Empty cells denote unavailable quantities; signed costs and zeros are kept.
            status, best, selected, best_total, prev_total, trials = compare(
                groups, idle, loads, request, prev, minimums, maximums
            )
            yield {
                "scenario": name, "model": model, "status": status,
                "background_cpu0_to_7": " ".join("-" if u is None else str(u) for u in loads),
                "task_util": request, "prev_cpu": prev,
                "a55_min_khz": minimums[0], "m3_min_khz": minimums[1],
                "a55_max_khz": maximums[0], "m3_max_khz": maximums[1],
                "raw_best_cpu": best, "selected_cpu": selected,
                "best_total": best_total, "prev_total": prev_total,
                "margin": prev_total >> 6 if prev_total is not None else None,
                "candidate_cpu_gain_khz": " ".join(
                    f"{cpu}:{gain if gain is not None else '?'}:{freq}"
                    for cpu, (gain, freq) in sorted(trials.items())
                ),
            }


def write_csv(rows):
    stream = io.StringIO()
    writer = csv.DictWriter(stream, rows[0], lineterminator="\n")
    writer.writeheader()
    for row in rows:
        writer.writerow({
            key: f"{value:.6f}" if isinstance(value, float) else value
            for key, value in row.items()
        })
    sys.stdout.write(stream.getvalue())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path, help="directory holding the unchanged freqbench capture")
    parser.add_argument("--scenarios", action="store_true", help="emit offline placement scenarios")
    args = parser.parse_args()
    try:
        data, baseline, rows = read_capture(args.directory)
        print(f"Capture elapsed seconds: {data['total_elapsed_sec']:.3f}, {data['meta']}",
              file=sys.stderr)
        print(f"Housekeeping (restored offset is median_mw): {baseline}", file=sys.stderr)
        log_checks(args.directory, rows)
        fit_rows(rows)
        write_csv(list(scenario_rows(rows)) if args.scenarios else rows)
    except (OSError, ValueError, KeyError) as error:
        parser.exit(1, f"{parser.prog}: {error}\n")


if __name__ == "__main__":
    main()
