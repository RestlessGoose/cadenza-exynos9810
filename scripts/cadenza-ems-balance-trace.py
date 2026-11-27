#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Summarize Cadenza's fair active-balance ftrace captures without editing them."""

import argparse
from collections import Counter
from decimal import Decimal
import json
from pathlib import Path
import re


HEADER = re.compile(r"entries-in-buffer/entries-written:\s*(\d+)/(\d+)")
EVENT = re.compile(r"\[(\d+)\]\s+\S+\s+(\d+\.\d+):\s+(\w+):\s*(.*)")
MIGRATE = re.compile(r"comm=(.*?)\s+pid=(\d+)\s+prio=\S+\s+orig_cpu=(\d+)\s+dest_cpu=(\d+)")


def classify(row):
    task, cfs, rt, ceiling, fair = (
        int(row[field]) for field in ("task_util", "dst_cfs", "dst_rt", "ceiling", "fair_capacity")
    )
    fair_full = cfs + task >= fair
    ceiling_full = cfs + rt + task >= ceiling
    if not fair:
        return "no_capacity", "unavailable", fair_full, ceiling_full
    if not task:
        return "unknown_util", "unavailable", fair_full, ceiling_full
    if task > ceiling:
        assessment = "task_above_ceiling"
    elif task >= fair:
        assessment = "task_no_fair_spare"
    elif fair_full or ceiling_full:
        assessment = "idle_history" if row["dst_idle"] == "1" else "busy_coverage"
    else:
        assessment = "covered"
    reason = "no_fit" if fair_full or ceiling_full else "fits"
    return reason, assessment, fair_full, ceiling_full


def check_details(row):
    if "assessment" not in row:  # Stage 3A capture
        return True
    if row["reason"] not in ("fits", "no_fit", "unknown_util", "no_capacity"):
        return row["assessment"] == row["relief"] == "unavailable"

    orig, effective, ceiling, fair, task = (int(row[key]) for key in
        ("dst_orig", "dst_effective", "ceiling", "fair_capacity", "task_util"))
    expected_fair = ceiling * min(orig, effective) // orig if orig else 0
    relative = "unavailable"
    src_fair = int(row["src_fair_capacity"])
    if src_fair:
        possible = (int(row["src_cfs_running"]) > 1 and int(row["src_cfs"]) >= src_fair
                    and fair > src_fair and task < fair)
        relative = "possible" if possible else "not_seen"
    return expected_fair == fair and row["relief"] == relative


def capture(path):
    events, reasons, assessments, directions = (Counter() for _ in range(4))
    no_fit, no_fit_comm, observations_comm = (Counter() for _ in range(3))
    source_hints = Counter()
    initiations, stopper = Counter(), Counter()
    first = last = None
    pending = {}
    matched = unmatched = reason_mismatches = assessment_mismatches = detail_mismatches = 0
    recorded = written = None
    with path.open(encoding="utf-8", errors="replace") as stream:
        for line in stream:
            if line.startswith("#"):
                match = HEADER.search(line)
                if match:
                    recorded, written = map(int, match.groups())
                continue
            match = EVENT.search(line)
            if not match:
                continue
            cpu, timestamp, event, payload = match.groups()
            events[event] += 1
            if first is None:
                first = timestamp
            last = timestamp
            if event == "ems_balance_shadow":
                row = dict(field.split("=", 1) for field in payload.split())
                src, dst = int(row["src"]), int(row["scheduler_dst"])
                reason = row["reason"]
                reasons[reason] += 1
                detail_mismatches += not check_details(row)
                if "relief" in row:
                    source_hints[row["relief"]] += 1
                directions[f"{'A55' if src < 4 else 'M3'}->{'A55' if dst < 4 else 'M3'}"] += 1
                if cpu in pending:
                    unmatched += 1
                pending[cpu] = (row["pid"], str(src), str(dst), reason)
                if reason not in ("fits", "no_fit", "unknown_util", "no_capacity"):
                    assessments[row.get("assessment", "unavailable")] += 1
                    continue
                expected, assessment, fair_full, ceiling_full = classify(row)
                reason_mismatches += expected != reason
                assessment_mismatches += row.get("assessment", assessment) != assessment
                assessments[assessment] += 1
                if reason != "no_fit":
                    continue
                task, cfs, rt, ceiling, fair = (
                    int(row[key]) for key in
                    ("task_util", "dst_cfs", "dst_rt", "ceiling", "fair_capacity")
                )
                no_fit["idle"] += row["dst_idle"] == "1"
                no_fit["idle_cfs_above_ceiling"] += row["dst_idle"] == "1" and cfs > ceiling
                no_fit["task_gt_fair"] += task > fair
                no_fit["task_gt_ceiling"] += task > ceiling
                no_fit["task_eq_fair"] += task == fair
                no_fit["task_plus_cfs_le_fair"] += task + cfs <= fair
                no_fit["task_plus_cfs_eq_fair"] += task + cfs == fair
                no_fit["fair_equality_and_ceiling_full"] += task + cfs == fair and ceiling_full
                no_fit["task_plus_cfs_lt_fair"] += task + cfs < fair
                no_fit["fair_only"] += fair_full and not ceiling_full
                no_fit["ceiling_only"] += ceiling_full and not fair_full
                no_fit["both"] += fair_full and ceiling_full
                no_fit["rt_turns_ceiling_test_into_failure"] += task + cfs < ceiling <= task + cfs + rt
            elif event == "ems_balance_initiate":
                row = dict(field.split("=", 1) for field in payload.split())
                src, target = int(row["src"]), int(row["target"])
                route = f"{'A55' if src < 4 else 'M3'}->{'A55' if target < 4 else 'M3'}"
                initiations[row["reason"], row["outcome"], row["idle"], route] += 1
            elif event == "ems_balance_stop":
                row = dict(field.split("=", 1) for field in payload.split())
                stopper[row["outcome"]] += 1
            elif event == "sched_migrate_task" and cpu in pending:
                match = MIGRATE.fullmatch(payload.strip())
                if not match:
                    raise ValueError("unrecognized sched_migrate_task payload")
                comm, pid, src, dst = match.groups()
                p, s, d, reason = pending.pop(cpu)
                if (pid, src, dst) == (p, s, d):
                    matched += 1
                    observations_comm[comm] += 1
                    if reason == "no_fit":
                        no_fit_comm[comm] += 1
                else:
                    unmatched += 1
    if first is None:
        raise ValueError("no trace records")
    result = {
        "duration_seconds": str(Decimal(last) - Decimal(first)),
        "recorded_header": recorded, "written_header": written,
        "header_overwrites": written - recorded if written is not None else None,
        "parsed": sum(events.values()), "events": dict(events), "reasons": dict(reasons),
        "directions": dict(directions), "matched_migrations": matched,
        "unmatched_observations": unmatched + len(pending),
        "reason_mismatches": reason_mismatches,
        "assessment_mismatches": assessment_mismatches,
        "detail_mismatches": detail_mismatches,
        "no_fit": dict(no_fit), "assessments": dict(assessments),
        "relief": dict(source_hints),
        "initiations": [
            {"reason": reason, "outcome": outcome, "idle": idle,
             "route": route, "count": count}
            for (reason, outcome, idle, route), count in initiations.most_common()
        ],
        "stopper": dict(stopper),
        "top_observation_comms": observations_comm.most_common(10),
        "top_no_fit_comms": no_fit_comm.most_common(10),
    }
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("captures", nargs="+", type=Path)
    args = parser.parse_args()
    try:
        result = {str(path): capture(path) for path in args.captures}
    except (OSError, ValueError, KeyError) as error:
        parser.exit(1, f"{parser.prog}: {error}\n")
    print(json.dumps(result, indent=2))
    return any(r["reason_mismatches"] or r["assessment_mismatches"] or r["detail_mismatches"]
               for r in result.values())


if __name__ == "__main__":
    raise SystemExit(main())
