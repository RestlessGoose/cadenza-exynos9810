# EMS stage 2A shadow placement

## Boundary and provenance

Samsung N975F OSRC Linux 4.14.113 dispatches wakeups in
`kernel/sched/ems/core.c:exynos_wakeup_balance()`. It synchronizes the
waking task's load for non-fork wakes and checks service CPUs first.
The energy stage follows ontime, prefer-perf, task band, global boosting,
the optional efficiency path, and prefer-idle. Its fallback is proper-CPU
selection.
In `kernel/sched/ems/energy.c`, `select_energy_cpu()` gates the stage on
energy awareness, domain overutilization, and nonzero task utilization,
then honors a synchronous wake hint. `find_min_util_cpu()` picks the lowest
predicted utilization that is strictly below the CPU capacity in each
cluster. `select_eco_cpu()` excludes the previous CPU from those picks and
compares the best cluster candidate with previous placement. It requires
energy savings greater than one sixty-fourth of the previous estimate.
`calculate_energy()` selects a shared frequency state from peak utilization
and scales active costs by utilization, with separate USS and SSE demand.

Cadenza retains the N770F eHMP dispatcher in `kernel/sched/ehmp.c`. Shadow
evaluation requires both `EMS_SHADOW` and a listener for `ems:ems_shadow`.
It observes only fair `SD_BALANCE_WAKE` calls that reached the eHMP energy
branch and whose energy candidate survived ontime. Fork, exec, synchronous
wakes, schedtune boost, prefer-idle, earlier boost selections, missing
energy domains, overutilized root domains, and ontime overrides bypass the
sample. The generic single-affinity-CPU fast path also bypasses the fair
selector. A multi-CPU affinity mask narrowed to one eligible CPU can still
be sampled. Fair balancing and Fluid RT use their existing paths.

The selector compares one minimum-predicted-utilization alternative per
group with a separately eligible previous CPU. It ranks those candidates
by modeled energy and breaks ties in favor of the previous CPU, then by
CPU number. The donor's percentage threshold and Samsung 4.14 load
tracking and power tables are omitted. This is a comparison of a small
set of donor-style candidates. With nonmonotonic costs or varying idle
states, a different CPU in the same group could have a lower estimate.
The trace wrapper returns void. The dispatcher returns its existing CPU
through the existing scheduler core validation path.

## Load snapshot and capacity

The wakeup caller holds `p->pi_lock`, with preemption disabled and IRQs
off. The eHMP dispatcher holds RCU across the shadow call. The task's
effective affinity includes cpuset restrictions. A candidate must also
be online and active, in the eHMP energy domain and the previous CPU's
root domain, and outside throttled CFS hierarchies. Group membership
comes from the immutable Stage 1 model. Offline members contribute no
demand. An offline leader does not hide active siblings.

The estimator reads unboosted fair task PELT and snapshots root CFS and
RT utilization. It subtracts the waking task only from CFS on
`task_cpu(p)`, with saturation at zero, when PELT has a timestamp and
that CPU participates in the sample. The PELT accounting CPU can differ
from the previous wake hint. A throttled source hierarchy makes root
accounting ambiguous and causes a decline. Hypothetical placement adds
the task once at the candidate, including same-CPU placement. The
estimator leaves PELT clocks unchanged and uses no schedtune energy
payoffs. It declines when configured WALT utilization is active.

The final verified CPUFreq policy limits are cached as one aligned
min/max pair in kHz. A notifier updates it after CPUFreq's policy
adjustment and verification, including thermal cooling. ACME applies
domain PM QoS limits separately. The estimator intersects both ranges.
The raw model ceiling is its highest capacity row. To bound the allowed
rows, map the frequency limits proportionally against the policy's
hardware reference maximum, as ARM64 scheduler capacity scaling does,
rounding the lower bound up and the upper bound down. The legacy table
has no row-to-OPP metadata. A missing policy, conflicting bounds, or a
range with no modeled row causes a decline. This maps scheduler capacity
units and approximates reachable rows. It cannot reproduce exact ACME OPP
rounding, static-governor policy, or downstream DVFS Manager effects.

The fit test uses the smaller modeled range and the live policy/QoS
ceiling for combined CFS and RT demand. It also requires enough fair
headroom. For that check, multiply the sampled rq ratio
`cpu_capacity / cpu_capacity_orig` by the new ceiling and subtract
existing CFS load. The rq ratio already reserves RT and DL capacity,
so RT is counted only in the combined demand check and power estimate.
DL reservation affects fitness through the rq ratio, with no separate
DL power model. The reported current capacity uses the raw policy
ceiling times the current-frequency ratio and serves as context only.
PELT is already frequency and capacity invariant in the scheduler's
units, so the estimator does not scale PELT again.

Runqueue values are approximate, single-load snapshots with no extra
runqueue locks. The active mask is copied with READ_ONCE and checked
again. The selector checks for policy or QoS changes around a group's
estimate and rechecks the winning CPU's eligibility and fair capacity.
A concurrent update can still change a later read or happen after a
check. Those estimates remain observational. There are no allocations,
CPUFreq references, or sleeping locks in the wakeup path. The work on
the eight-core device is one group-member pass with at most the base,
previous, alternative and eHMP cost estimated per relevant group.

## Relative energy calculation

Use `S = 1024` and pick the first allowed capacity state `C` that fits
the group's peak demand. The forecast clips background demand to the
highest allowed state. For the active CPU set, let `N` be its size,
`A` the number of CPUs with nonzero demand, and `U` the sum of demand.
Then `B = floor(U * S / C)` is combined core busy time and
`G = min(B, S)` is shared-domain busy time. Clipping background demand
and selecting the state ensure `B <= A*S`.

```text
core   = B * active_core[C]
       + (A*S - B) * shallow_idle_core
       + (N - A)*S * deepest_idle_core
shared = G * active_shared[C]
       + (S - G) * (shallow_idle_shared if A > 0 else deepest_idle_shared)
cost   = core + shared
```

The shallow row is idle row 0, and the deepest row is the last idle row.
These are residency proxies. The estimator uses neither a current
cpuidle state as a prediction nor a separate energy model for DRAM, GPU
or other devices. It charges the shared cost once and uses legacy EAS's
pessimistic capped sum for shared busy time. An offline group contributes
zero. Q10 arithmetic rounds combined busy time once per group and uses
64-bit intermediates. DT costs are u32. The maximum weighted total is
bounded by `(NR_CPUS + nr_groups) * 1024 * U32_MAX`, well below S64_MAX
on ARM64. Results are relative cost times 1024.

Each alternative changes one group versus the task-removed baseline.
Comparing those changes with the previous placement's change includes
the source and destination effects without recalculating other groups.
The result is a signed delta. Negative values are valid, including when
an allowed row has a smaller cost. If the previous CPU is inactive, the
reference leaves the task unplaced and `prev_cost_valid=0`.

## Capture on device

The following requires root, debugfs, and tracing. It uses a separate
tracing instance. Confirm that the shipped model reports ready before
starting a capture. Run once to configure events with the shadow feature
still off.

```sh
adb shell 'su -c "sh -s"' <<'DEVICE'
set -e
D=/sys/kernel/debug
mountpoint -q "$D" || mount -t debugfs debugfs "$D"
cat "$D/ems/model"
T=$D/tracing
[ -d "$T/instances" ] || T=/sys/kernel/tracing
I=$T/instances/ems-stage2a
mkdir -p "$I"
echo 0 > "$I/tracing_on"
: > "$I/trace"
echo NO_EMS_SHADOW > "$D/sched_features"
echo 1 > "$I/events/ems/ems_shadow/enable"
echo 1 > "$I/events/sched/sched_wakeup/enable"
echo 1 > "$I/events/sched/sched_migrate_task/enable"
echo 1 > "$I/tracing_on"
DEVICE
```

Repeat a short workload with the feature off to confirm no
`ems_shadow` events appear. For the shadow sample, clear the instance
and enable the feature.

```sh
adb shell 'su -c "sh -s"' <<'DEVICE'
set -e
D=/sys/kernel/debug
T=$D/tracing
[ -d "$T/instances" ] || T=/sys/kernel/tracing
I=$T/instances/ems-stage2a
echo 0 > "$I/tracing_on"
: > "$I/trace"
echo EMS_SHADOW > "$D/sched_features"
echo 1 > "$I/tracing_on"
DEVICE
```

After repeating the workload, disable the feature and collect the trace.

```sh
adb shell 'su -c "sh -s"' > ems-shadow.trace <<'DEVICE'
set -e
D=/sys/kernel/debug
T=$D/tracing
[ -d "$T/instances" ] || T=/sys/kernel/tracing
I=$T/instances/ems-stage2a
echo NO_EMS_SHADOW > "$D/sched_features"
echo 0 > "$I/tracing_on"
cat "$I/trace"
for event in ems/ems_shadow sched/sched_wakeup sched/sched_migrate_task; do
    echo 0 > "$I/events/$event/enable"
done
DEVICE
```

Search `ems-shadow.trace` for `ems_shadow:`. For `reason=selected`,
use `agree` to compare the two candidates and compare signed `delta`
and `ehmp_delta` when `ehmp_cost_valid=1`. For a decline, read the
explicit `reason`. Use the same PID and nearby `sched_migrate_task` and
`sched_wakeup` records to identify eventual placement. `ehmp_candidate`
is the energy-stage result before generic fallback validation.
`sched_waking` precedes selection on this kernel.

Useful comparisons include idle periodic wakeups, UI scroll and app
launch, background CPU load with foreground work, cluster-restricted
workloads, and sustained thermal or QoS limits. Observe normal hotplug
to sample offline groups and leaders. Compare the off and on captures
for distribution and overhead, allowing for normal load variation.
A modeled decrease does not establish physical energy savings.
