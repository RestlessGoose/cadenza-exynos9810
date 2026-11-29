#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Reconstruct and validate the Exynos9810 offline USS/SSE calibration."""
import argparse
import csv
from collections import defaultdict
from fractions import Fraction
import hashlib
import json
import math
from pathlib import Path
import statistics
import sys

A55 = (455000, 598000, 715000, 832000, 949000, 1053000, 1248000, 1456000,
       1690000, 1794000)
M3 = (650000, 741000, 858000, 962000, 1066000, 1170000, 1261000, 1469000,
      1586000, 1690000, 1794000, 1924000, 2002000, 2106000, 2314000,
      2496000, 2652000, 2704000)
ANCHORS = (455000, 715000, 1248000, 1794000)
ARCHES = {"aarch64": "USS", "aarch32": "SSE"}
PHASES = ("idle_before", "active", "idle_after")
Q = 1024
REFERENCE = M3[-1]
MIPS_REFERENCE = 10000  # Dimensionless integer scale for the donor equation.


def require(condition, message):
    if not condition:
        raise ValueError(message)


def close(actual, expected, label):
    require(math.isclose(actual, expected, rel_tol=1e-9, abs_tol=1e-8),
            f"{label}: {actual} != {expected}")


def time_weighted_power(phase, freq, cpu, active):
    samples = phase["samples"]
    start, end = phase["start_monotonic_ns"], phase["end_monotonic_ns"]
    times = [sample["monotonic_ns"] for sample in samples]
    online = [0, 1, 4] if cpu == 1 else [0, 4]
    require(samples and start <= times[0] and times[-1] <= end and end > start
            and all(a < b for a, b in zip(times, times[1:])), "Bad sample times")
    require(phase["residency_validation"] == "verified" and not phase["issues"]
            and not phase["affinity_errors"], "Invalid phase")
    delta = phase["residency_delta"]
    require(delta[str(freq)] > 0 and all(value == 0 for key, value in delta.items()
                                       if int(key) != freq), "Residency outside requested OPP")
    power = []
    saw_worker = False
    for sample in samples:
        require(sample["frequency"] == ["cpuinfo_cur_freq", freq]
                and sample["online"] == online, "Unexpected clock readback or online mask")
        charging = sample["charging"]
        require(charging["state"] == "discharging"
                and all(value == 0 for value in charging["external"].values())
                and sample["current_raw"] < 0 < sample["voltage_raw"],
                "Invalid discharging sample")
        for worker in sample.get("worker_affinity", {}).values():
            require(active and worker == {"affinity": [cpu], "last_cpu": cpu},
                    "Worker affinity mismatch")
        if sample.get("live_workers"):
            require(active and sample["live_workers"] == [cpu]
                    and sample["worker_affinity"], "Wrong live worker")
            saw_worker = True
        value = -sample["current_raw"] * sample["voltage_raw"] / 1e9
        close(value, sample["power_mw"], "Raw fuel-gauge conversion")
        power.append(value)
    require(not active or saw_worker, "No live worker sample")
    integral = power[0] * (times[0] - start) + power[-1] * (end - times[-1])
    integral += sum((p0 + p1) * (t1 - t0) / 2
                    for p0, p1, t0, t1 in zip(power, power[1:], times, times[1:]))
    close(integral / (end - start), phase["power_mean"], "Phase power")
    return integral / (end - start), statistics.mean(times)


def load_campaign(directory, corrected):
    raw = (directory / "results.json").read_bytes()
    capture = json.loads(raw)
    print(f"{directory}: results.json sha256={hashlib.sha256(raw).hexdigest()}", file=sys.stderr)
    trials = capture["trials"]
    with (directory / "trials.jsonl").open() as journal:
        require([json.loads(line) for line in journal] == trials, "Journal differs from result")
    with (directory / "results.csv").open(newline="") as stream:
        csv_trials = list(csv.DictReader(stream))
    require(capture["complete"] and not capture["skipped"] and len(csv_trials) == len(trials),
            "Incomplete campaign")
    meta = capture["meta"]
    require(meta["boot_source"] == "ramdisk" and meta["worker_counts"] == [1]
            and meta["repetitions"] == 3 and meta["current_factor"] == 1,
            "Unexpected campaign metadata")
    log = (directory / "run.log").read_text()
    require("AMOLED powerdown verified" in log
            and "AMOLED supplies still disabled at campaign end" in log, "Unverified panel state")
    if corrected:
        require(capture["mode"] == "a55-validation" and meta["sicd_enabled"] == 0
                and meta["cpd_enabled"] == 1 and "SICD disabled for characterization" in log
                and f"Restored SICD to {meta['sicd_original']}" in log, "Unverified SICD or CPD")
    matrix = {"policy0": (1, ANCHORS if corrected else A55)}
    if not corrected:
        matrix["policy4"] = (4, M3)
    pending = {(policy, freq, arch, rep) for policy, (_, freqs) in matrix.items()
               for freq in freqs for arch in ARCHES for rep in range(1, 4)}
    grouped = defaultdict(list)
    for trial, csv_trial in zip(trials, csv_trials):
        policy, freq, arch, rep = (trial[k] for k in
                                   ("policy", "frequency_khz", "architecture", "repetition"))
        key = policy, freq, arch, rep
        require(key in pending, f"Unexpected or repeated trial {key}")
        pending.remove(key)
        require((csv_trial["policy"], int(csv_trial["frequency_khz"]),
                 csv_trial["architecture"], int(csv_trial["repetition"])) == key,
                "CSV trial identity differs")
        cpu = matrix[policy][0]
        require(trial["valid"] and trial["residency_verified"] and not trial["issues"]
                and trial["workers"] == 1 and trial["worker_cpus"] == [cpu]
                and trial["iterations"] == meta["iterations_per_worker"], f"Invalid trial {key}")
        worker, = trial["worker_results"]
        require(worker["returncode"] == 0 and worker["cpu"] == cpu
                and worker["iterations"] == trial["iterations"]
                and "Correct operation validated." in worker["output"], f"CoreMark failed {key}")
        (pre, before), (active, middle), (post, after) = (
            time_weighted_power(trial[phase], freq, cpu, phase == "active") for phase in PHASES)
        require(before < middle < after, "Unordered phases")
        idle = pre + (post - pre) * (middle - before) / (after - before)
        delta = active - idle
        close(idle, trial["paired_idle_power_mw"], "Paired idle")
        close(delta, trial["incremental_power_mw"], "Incremental power")
        close(delta, float(csv_trial["incremental_power_mw"]), "CSV incremental power")
        score = trial["iterations"] * 1e9 / trial["active"]["elapsed_ns"]
        close(score, trial["iterations_per_sec"], "Harness throughput")
        close(score, float(csv_trial["iterations_per_sec"]), "CSV throughput")
        close(delta / score, trial["incremental_mj_per_iteration"], "Energy per work")
        grouped[policy, freq, arch].append({
            "score": score, "active": active, "idle": idle, "delta": delta,
            "drift": post - pre, "cpu_score": worker["score"],
            "cpu_temp": trial["active_thermal_zone_median_raw"][
                "thermal_zone1:LITTLE" if cpu == 1 else "thermal_zone0:BIG"],
            "mif": next(iter(trial["active_mif_freq_median_raw"].values())),
        })
    require(not pending, f"Missing trials: {sorted(pending)}")
    return grouped, meta["coremark_build"]


def median(trials, field):
    return statistics.median(trial[field] for trial in trials)


def power_estimate(table, policy, freq, arch):
    """Return source, bounds and point estimate. Bounds are descriptive."""
    if (policy, freq, arch) in table:
        trials = table[policy, freq, arch]
        values = [trial["delta"] for trial in trials]
        return "measured", min(values), statistics.median(values), max(values), freq, freq
    require(policy == "policy0" and ANCHORS[0] < freq < ANCHORS[-1], "No extrapolation")
    lo = max(f for f in ANCHORS if f < freq)
    hi = min(f for f in ANCHORS if f > freq)
    left, right = table[policy, lo, arch], table[policy, hi, arch]
    weight = Fraction(freq - lo, hi - lo)
    power = median(left, "delta") + weight * (median(right, "delta") - median(left, "delta"))
    # Allow the full observed adjacent anchor range; no statistical coverage claim.
    bound = [trial["delta"] for trial in left + right]
    return "interpolated", min(bound), float(power), max(bound), lo, hi


def donor_score(loads, row):
    """Donor's unsaturated fixed-point active term, in Q10 * microwatts."""
    uss, sse = loads
    return ((uss * Q // row["capacity_uss_fit"]) * row["power_uss_candidate_uw"]
            + (sse * Q // row["capacity_sse_fit"]) * row["power_sse_candidate_uw"])


def calibrate(full, corrected):
    power = {key: trials for key, trials in full.items() if key[0] == "policy4"}
    power.update(corrected)
    scores = {key: median(trials, "score") for key, trials in full.items()}
    # Same binaries and CPU topology; retain a single campaign for the entire curve.
    anchor_change = max(abs(median(trials, "score") / scores[key] - 1)
                        for key, trials in corrected.items())
    require(anchor_change < 0.01, "Large cross-capture throughput change at corrected anchors")
    reference_key = "policy4", REFERENCE, "aarch64"
    ref = scores[reference_key]
    require(ref == max(scores.values()), "Chosen reference is no longer fastest")
    mips = {}
    for policy, freqs in (("policy0", A55), ("policy4", M3)):
        for arch in ARCHES:
            slope = sum(f * scores[policy, f, arch] for f in freqs) / sum(f * f for f in freqs)
            mips[policy, arch] = round(MIPS_REFERENCE * slope * REFERENCE / ref)
    mips["policy4", "aarch64"] = MIPS_REFERENCE
    require(max(mips.values()) == MIPS_REFERENCE, "Invalid donor reference coefficient")

    rows = []
    for policy, freqs in (("policy0", A55), ("policy4", M3)):
        for freq in freqs:
            row = {"cluster": "A55" if policy == "policy0" else "M3", "frequency_khz": freq}
            for arch, label in ARCHES.items():
                suffix = label.lower()
                key = policy, freq, arch
                performance = full[key]
                measured = power.get(key, [])
                score = scores[key]
                source, low, estimate, high, lo, hi = power_estimate(power, *key)
                cap = freq * mips[policy, arch] * Q // (REFERENCE * MIPS_REFERENCE)
                row.update({f"{name}_{suffix}": value for name, value in {
                    "performance_trials": len(performance),
                    "coremark_per_s": score,
                    "coremark_per_s_min": min(t["score"] for t in performance),
                    "coremark_per_s_max": max(t["score"] for t in performance),
                    "capacity_empirical": round(Q * score / ref),
                    "fit_error_pct": 100 * (freq * mips[policy, arch] * ref
                                            / (REFERENCE * MIPS_REFERENCE * score) - 1),
                    "mips_index": mips[policy, arch],
                    "power_source": source,
                    "power_trials": len(measured),
                    "power_anchor_low_khz": lo,
                    "power_anchor_high_khz": hi,
                    "whole_device_active_mw": median(measured, "active") if measured else None,
                    "paired_idle_mw": median(measured, "idle") if measured else None,
                    "idle_drift_mw_max_abs": max(abs(t["drift"]) for t in measured) if measured else None,
                    "cpu_temp_millic_median": median(measured, "cpu_temp") if measured else None,
                    "mif_reported_median": median(measured, "mif") if measured else None,
                    "increment_mw": estimate,
                    "increment_low_mw": low,
                    "increment_high_mw": high,
                    "full_capture_increment_mw": median(performance, "delta"),
                    "increment_uj_per_iteration": estimate * 1000 / score,
                }.items()})
                row[f"capacity_{suffix}_fit"] = cap
                row[f"power_{suffix}_candidate_uw"] = round(estimate * 1000)
                row[f"power_{suffix}_donor_weight_mw"] = round(estimate)
            rows.append(row)
    print(f"Reference={ref:.6f} iter/s; max A55 anchor throughput change={100*anchor_change:.4f}%",
          file=sys.stderr)
    return rows


def validate(rows):
    require(len(rows) == len(A55) + len(M3), "Wrong number of OPPs")
    require(rows[-1]["capacity_uss_fit"] == Q, "Wrong reference capacity")
    for cluster in ("A55", "M3"):
        group = [row for row in rows if row["cluster"] == cluster]
        require(tuple(row["frequency_khz"] for row in group) == (A55 if cluster == "A55" else M3),
                "Changed OPP coverage")
        for cls in ("uss", "sse"):
            caps = [row[f"capacity_{cls}_fit"] for row in group]
            powers = [row[f"power_{cls}_candidate_uw"] for row in group]
            require(0 < caps[0] < caps[-1] <= Q and all(a < b for a, b in zip(caps, caps[1:])),
                    "Invalid capacities")
            require(powers[0] > 0 and all(a <= b for a, b in zip(powers, powers[1:])),
                    "Invalid power curve")
            empirical = [row[f"capacity_empirical_{cls}"] for row in group]
            require(all(a < b for a, b in zip(empirical, empirical[1:])),
                    "Invalid measured capacity ordering")
        for row in group:
            u, s = row["capacity_uss_fit"], row["capacity_sse_fit"]
            w, w_s = row["power_uss_candidate_uw"], row["power_sse_candidate_uw"]
            require(donor_score((0, 0), row) == 0
                    and donor_score((u, 0), row) == Q * w
                    and donor_score((0, s), row) == Q * w_s,
                    "Donor active-score units")
            # A half-busy contribution of each class shares one CPU. Each Q10
            # conversion truncates both its input capacity and the division.
            hu, hs = u // 2, s // 2
            ratio = u * Q // s
            util_uss = hu + (ratio * hs >> 10)
            normalized = hu * Q // u + hs * Q // s
            require(0 <= u - util_uss <= 3 and Q - 2 - Q // u - Q // s <= normalized <= Q,
                    "Mixed-class accounting mismatch")
            require(donor_score((hu, hs), row) <= Q * max(w, w_s), "Mixed cost exceeds full load")
            # Fixed reference under a policy cap: exactly one reduction.
            for cls in ("uss", "sse"):
                cap, peak = row[f"capacity_{cls}_fit"], group[-1][f"capacity_{cls}_fit"]
                freq_ratio = row["frequency_khz"] * Q // group[-1]["frequency_khz"]
                require(0 <= cap - (peak * freq_ratio >> 10) <= 2,
                        "Linear accounting mismatch")
                require(row[f"increment_low_mw_{cls}"] <= row[f"increment_mw_{cls}"]
                        <= row[f"increment_high_mw_{cls}"], "Invalid power envelope")
            require(8 * Q * max(w, w_s) < 2**63, "64-bit score overflow")
            donor_weight = max(row[f"power_{cls}_donor_weight_mw"] for cls in ("uss", "sse"))
            require(8 * Q * donor_weight < 2**32 - 1, "32-bit bounded-duty score overflow")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--full", type=Path, required=True, help="Complete dual-architecture capture")
    parser.add_argument("--a55", type=Path, required=True, help="SICD-disabled A55 capture")
    args = parser.parse_args()
    try:
        full, build_full = load_campaign(args.full, corrected=False)
        corrected, build_corrected = load_campaign(args.a55, corrected=True)
        require(build_full == build_corrected, "CoreMark build identities differ")
        rows = calibrate(full, corrected)
        validate(rows)
    except (OSError, KeyError, TypeError, ValueError) as error:
        parser.exit(1, f"Calibration failed: {error}\n")
    writer = csv.DictWriter(sys.stdout, fieldnames=rows[0], lineterminator="\n")
    writer.writeheader()
    writer.writerows({k: f"{v:.6f}" if isinstance(v, float) else v for k, v in row.items()}
                     for row in rows)
    print("Validated 28 shared OPPs, 56 class/OPP rows and 192 trials", file=sys.stderr)


if __name__ == "__main__":
    main()
