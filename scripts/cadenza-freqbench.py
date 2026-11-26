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
    args = parser.parse_args()
    try:
        data, baseline, rows = read_capture(args.directory)
        print(f"Capture elapsed seconds: {data['total_elapsed_sec']:.3f}, {data['meta']}",
              file=sys.stderr)
        print(f"Housekeeping (restored offset is median_mw): {baseline}", file=sys.stderr)
        log_checks(args.directory, rows)
        fit_rows(rows)
        write_csv(rows)
    except (OSError, ValueError, KeyError) as error:
        parser.exit(1, f"{parser.prog}: {error}\n")


if __name__ == "__main__":
    main()
