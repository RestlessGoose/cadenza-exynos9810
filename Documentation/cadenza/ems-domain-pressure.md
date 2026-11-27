# EMS Stage 3C domain pressure and active-balance initiation

> Historical stage record. For current activation, build and device
> instructions, see [native EMS](ems-native.md).


Stage 3C records why the existing generic fair balancer wants to request
optional active work, whether it queued the work, and what the stopper
did. It changes neither policy nor execution. It extends the same
default-off feature as the [Stage 3B destination assessment](ems-balance-assessment.md).
The starting revision is `ed56524ad0de`.

## Current policy and state lifecycle

The shipped crownlte scheduler uses `kernel/sched/core.c` and `fair.c`.
The alternative `CONFIG_SCHED_HMP` objects in `kernel/sched/Makefile`
are a separate path. `EXYNOS_HMP` is the enabled-by-default eHMP
scheduler feature in the shipped configuration. `EMS_ACTIVE` can
replace the ordinary energy-aware wakeup branch only.

| State or decision | Producer, lifetime and consumers |
| --- | --- |
| PELT and capacity | `fair.c:__update_load_avg()` weights CFS PELT by CPU and frequency scales. Crownlte uses the freqvar variant. `rt.c:update_rt_rq_load_avg()` tracks class demand separately with architecture/frequency scaling. `sched.h:__cpu_util()` uses CFS+RT capped by `capacity_orig_of()`. This is a demand estimate, not a runnable count. |
| Original, effective and current capacity | `drivers/cpufreq/cpufreq.c:scale_freq_capacity()` publishes current/policy maximum separately from policy maximum/hardware maximum. `arch/arm64/kernel/topology.c:scale_cpu_capacity()` scales original architecture capacity by the latter. `fair.c:update_cpu_capacity()` caches original and a 125% margin, updates root maximum/eHMP thresholds, and scales effective capacity for RT/DL via `scale_rt_capacity()`. `capacity_curr_of()` additionally applies the current clock ratio to original. Initiation uses cached effective capacity, not current clock or a fresh EMS OPP lookup. |
| Per-CPU pressure | `ehmp.c:cpu_overutilized()` is the strong definition when eHMP is compiled. The crownlte top ratio is disabled, so it uses `effective * orig < cpu_util * margin` like the weak fair definition. A configured top ratio instead uses the per-CPU orig-capacity threshold. This is evaluated on demand. The eHMP bottom threshold is separately derived from original capacity (35% on crownlte); `ehmp.c:init_lbt()` loads DT ratios and `ehmp_update_overutilized()` updates their capacity thresholds; the existing sysfs overrides also update them. |
| Misfit | `fair.c:task_fits_max()` compares boosted task demand against capacity/margin and the root-domain maximum, with exceptions for already-near-maximum CPUs. Fair class callbacks/ticks update or clear the runqueue misfit indication. `update_sg_lb_stats()` records it as a group misfit when the CPU also tests overutilized. The Boolean task marker can age before a scan and is independent of the winning active trigger. SchedTune can affect misfit and downmigration preference while raw CPU utilization remains unboosted. |
| Group capacity and pressure | `fair.c:update_group_capacity()` sets the refresh deadline, recomputes a leaf CPU or aggregates child capacity and extrema. `update_sd_lb_stats()` refreshes the local group each ordinary pass, or in new-idle when due. `update_sg_lb_stats()` intersects the sched-group mask with the balance mask for runtime load, CFS runnable counts, idle availability and capped utilization. It uses cached group capacity and weighted/source/target load. `group_has_capacity()` and `group_is_overloaded()` compare runnable count versus group weight and utilization versus capacity using `imbalance_pct`. The idle overload case with excess tasks can pass on runnable count alone. Group state is recomputed for the scan; affinity skew can persist separately in `sgc->imbalance`. |
| Root state | `core.c:init_rootdomain()` zero-initializes the object. Fair enqueue (excluding initially new tasks) and `task_tick_fair()` can set `rd->overutilized`. `update_sd_lb_stats()` ORs sampled per-CPU pressure and independently derives `overload` from runqueues with more than one runnable task. A scan without a parent with multiple groups can set or clear both root flags. A lower scan can raise only the overutilized flag. There is no immediate clear on idle, dequeue, or a CPUFreq limit change; a later scan reconciles it. Root topology is replaced through `core.c:rq_attach_root()`, with RCU-sched retirement. |
| Which domains run | `fair.c:trigger_load_balance()` schedules the tick/NOHZ work; `rebalance_domains()` walks RCU-protected `SD_LOAD_BALANCE` domains using balance intervals, serialization and inherited continuation. `idle_balance()` searches `SD_BALANCE_NEWIDLE` domains subject to idle-cost budget after dropping the local rq lock and updating blocked averages. `load_balance()` starts its consideration mask from `cpu_active_mask`; `should_we_balance()` permits new-idle callers, otherwise selects an idle group balance CPU or designated representative. The nohz kick checks pressure, misfit, reduced capacity and asymmetry. |
| Busiest group | `update_sd_pick_busiest()` classifies and ranks group candidates using overload, misfit, average load, imbalance and asymmetry. Misfit can be downgraded if local capacity/rank cannot help. `find_busiest_group()` runs the eHMP gate on the first CPU of the selected group. Across the eHMP `sd_ea` group boundary it requires energy-aware root overutilization. Within the group it accepts that or representative bottom pressure. Without the eHMP feature the Android EAS gate skips when energy-aware and the destination root is underutilized. This gate runs before asym packing, forced misfit/new-idle cases and weighted-load tests. |
| Busiest runqueue and passive pull | `find_busiest_queue()` searches the selected group intersected with the active/retry mask, ranks weighted load over effective capacity, and can skip one runnable task with excessive weighted load unless reduced capacity or group misfit warrants it. `detach_tasks()` uses affinity, CFS throttling, CFS task state, cache heuristics, SchedTune prefer-perf and Ontime restrictions, weighted imbalance and migration budget. Pinned CPUs can be removed or an alternate local destination tried. Failure can lead to optional active balance. |
| Consumers beyond fair balancing | `ehmp.c:exynos_select_cpu()` checks root pressure before ordinary energy selection, including active EMS. The non-eHMP fair energy wakeup and nohz logic likewise consume root or per-CPU pressure. Switching the root-state producer would affect wakeup placement. `drivers/soc/samsung/exynos-hotplug_governor.c:exynos_hpgov_update_cpu_capacity()` refreshes the active M3 capacity view under RCU, including on CPU hotplug and policy changes. Its cap and core-count policy remain external; ACME/DM, QoS and thermal restrictions determine actual OPP availability. |

The state serves different purposes. Capped PELT utilization, weighted
runnable load, runqueue counts, and group/effective capacity have
separate scales and update times. Root pressure can remain elevated
until an upper scan. A pinned retry's scan uses a reduced mask, while
the cached group weight/capacity and first-CPU representative come
from the sched group. An offline or excluded representative, old
capacity after a cap change, or a change in root pressure after a
wakeup can create disagreement between those views. These are
source-backed limitations. The retained captures contain no pressure
lifecycle, group-gate or initiation observations with which to measure
their impact. They do not establish an unnecessary cross-group move or
a broken accounting scale.

## What actually initiates optional work

When `load_balance()` moves no load, it increments balance failures on
non-new-idle passes if the selected source group has more than one CFS
task. A positive `need_active_balance()` result is the first matching
condition in the following order.

| Reason | Existing condition |
| --- | --- |
| `asym_packing` | Generic newly idle balance with `SD_ASYM_PACKING` and a higher-numbered source. This precedes eHMP. |
| `idle_reduced_capacity` | Idle or newly idle context, one source CFS runnable task, effective source capacity materially reduced relative to original, and greater effective destination capacity by the domain ratio. Both paths have this case. |
| `ehmp_top_pressure` | eHMP, idle context, one source CFS task, no parent with multiple groups, higher effective destination capacity, and source CPU overutilization. |
| `ehmp_top_boost` | Same eHMP branch, reached if the source overutilization test did not pass and global boost supplies the positive result. |
| `upward_pressure` | One source CFS runnable task, higher effective destination capacity, source overutilized and destination underutilized. eHMP also applies the domain capacity ratio if there is a parent with multiple groups. |
| `failed_passive` | Retry escape after failures exceed `cache_nice_tries + 2`. It can apply with several runnable tasks or at the same capacity. |

A misfit group can cause the pass to reach this boundary, but Cadenza
has no independent `group_misfit_task` arm in this initiation predicate.
Transient capacity pressure and failure/retry can overlap. The trace
reports the winning branch, not all simultaneously true predicates.

A positive result still has to pass current-task affinity to the
original receiving CPU. Under the source rq lock, `active_balance`
and `push_cpu` reserve work or discover a pending request, including
an Ontime reservation. The request target is `this_cpu`, which can
differ from the `env.dst_cpu` evaluated after a passive affinity retry.
The stopper independently checks source identity, reservation, runnable
count and a spanning balance domain, then runs `detach_one_task()`
with normal eligibility before attachment. Ordinary queued work,
negative eligibility and actual migration are separate outcomes.
Mandatory affinity, cpuset/hotplug evacuation and Ontime's separate
stopper do not pass this initiation hook.

No cause can be assigned retrospectively to the 7,650 Stage 3A/B
observations. For example, an A55-to-M3 route alone proves neither a
misfit trigger nor failed-passive retry. Periodic, nohz and new-idle
scans have different entry points but can reach the same trigger.

## Official donor comparison

References are from the N975F Android 12 OSRC Linux 4.14.113 tree
`SM-N975F_EUR_12_Opensource/Kernel`.

- `kernel/sched/ems/load_balance.c:lb_need_active_balance()` uses
  the same reduced-capacity, top/boost, upward pressure and
  retry structure, with `capacity_orig_of_sse()` for the current
  task's USS/SSE class and `lbt_overutilized(cpu, sd->level)`
  for pressure. `kernel/sched/fair.c:need_active_balance()` dispatches
  to it under `EXYNOS_MS`. The donor generic path also has explicit
  group misfit and overloaded-with-misfit arms. Those and
  `sched_asym_prefer()` use the newer generic fair bookkeeping,
  alongside newer `update_misfit_status()` load and asymmetric
  domain flags. Copying the donor EMS predicate alone would not
  reproduce its generic fallback or preserve Cadenza's accounting.
- The built LBT implementation is in `ems/load_balance.o`
  per `kernel/sched/ems/Makefile`, although a standalone
  `ems/lbt.c` is also present. `alloc_lbt_overutil()` sizes
  per-CPU tables by boot topology depth. `parse_lbt_overutil()`
  reads `/cpus/ems/lbt/overutil-level*` masks and ratios,
  with defaults for missing/inapplicable groups.
  `update_lbt_overutil()` converts capacity and ratios
  to thresholds; `lbt_overutilized()` compares them with
  `ml_cpu_util()`. The LBT configuration and multi-load inputs
  are Samsung policy, not required generic migration primitives.
- Donor `kernel/sched/fair.c:update_overutilized_status()` raises
  `sd->shared->overutilized` for a local domain.
  `update_sd_lb_stats()` sets/clears the scanned domain flag,
  promotes a qualifying misfit to an asymmetric ancestor, and
  promotes aggregate pressure to the immediate parent.
  `find_busiest_group()`, idle and nohz paths consume the
  domain flag. This uses the donor's shared-domain lifetime and
  a coordinated set of consumers, not Cadenza's root-only latch.
- `arch/arm64/boot/dts/exynos/exynos9825.dts` has three EMS
  performance groups (0–3, 4–5, 6–7) and three LBT levels
  with different spans and percentages. Exynos9810's
  validated 0–3 and 4–7 CPUFreq groups, current PELT/SchedTune,
  and hotplug-managed cap are different. No masks, thresholds,
  USS/SSE, or donor topology-state fields are imported here.

## Stage 3C observation and ownership

The smallest useful change is to preserve the winning reason at its
existing decision branch and trace positive admissions only. This takes
the donor's separation between level/pressure context and optional
active-work initiation as an audit boundary. It adds no EMS recommendation,
veto, group gate, or mutable pressure flag. The reason enum uses zero for
the original false result, preserving which expressions are evaluated
and their short-circuit order. A denied or absent busiest group is
outside this listener's scope. To evaluate a future replacement for
the eHMP group gate, first measure that gate separately using the actual
participant mask and compare full versus reduced scans.

Future EMS ownership should be a replacement at one platform decision
boundary at a time. A domain-pressure change requires a single
set/clear owner, clearly defined full versus partial scans and
rebuild behavior, and coordination with wakeup/nohz consumers.
A future optional initiation policy must preserve retry escape and
generic asymmetry rules and leave source reservation, task
eligibility, detachment and attachment with fair. Do not derive an
admission policy from the Stage 3B task/idle history signal.
Electrical core-count limits, policy/QoS and thermal protection
continue to bound CPUFreq/hotplug independently. The data available
today contain neither initiation causes nor counterfactual progress
and cannot justify importing the donor state machine or relaxing its
pressure thresholds.

### Event contracts

Three events in the `ems_migration` system share the existing
`EMS_BALANCE_SHADOW` feature with independent listeners.

| Event | Meaning |
| --- | --- |
| `ems_balance_initiate` | Existing initiation predicate returned true. `outcome=current_pinned` means the locked current-task affinity check blocked the request. `pending` means an existing reservation. `queued` and `queue_failed` are the actual results of the unchanged `stop_one_cpu_nowait()` call. Queue outcome is reported after that call so a remote stopper can already have executed. |
| `ems_balance_stop` | The generic callback executed. Outcomes are `invalid_request`, `no_runnable` (at most one runnable task), `no_domain`, `no_candidate` (no task passed existing selection), or `detached` (PID recorded). The event runs at the common exit under the existing source lock, before clearing the reservation and before attachment. |
| `ems_balance_shadow` | Unchanged Stage 3B assessment before the selected task detaches. `shadow_dst` is an advisory coverage result. Use `sched:sched_migrate_task` for the actual CPU assignment and a filtered `sched_switch` if execution is relevant. |

The initiation event includes the evaluated CPU, actual target, idle
balance context, domain level, stored busiest-group classification
(0 other, 1 misfit, 2 imbalanced, 3 overloaded), group runnable count
and failure count. The stored classification can be unset/default
on the generic asym-packing shortcut. `src_util` and `dst_util`
are the capped CFS+RT values from `cpu_util()` at emission.
Original/effective capacity, source count/misfit, root pressure,
and active bits are approximate snapshots of the evaluated CPUs,
not an exact replay of the branch operands; they can differ by the
time the observer emits. The reason itself is from the branch
and the queue result is exact. No task PID is attached to an
initiation event because its current-task check and eventual
stopper selection may refer to different tasks. There is no global
request ID. Correlate retained queued/source/target records with
stopper outcomes by pair and capture context, allowing overlap and
either timestamp order across CPUs. A count or route alone does not
prove one-to-one attribution. Stopper PID/source/destination can be
compared on the same CPU to the Stage 3B observation and migration.

The balancing callers already hold their normal domain RCU protection,
and run from softirq or the preemption-disabled new-idle scheduler
context, which also protects the root-domain lifetime. The positive
reason is retained as a scalar. The new initiation pressure reads
occur outside the source rq lock. They retain no pointers. The stopper's
existing lock protects its task and cleanup. Affinity, throttling,
migration, cpuset/hotplug rebuilds and concurrent wakeups can invalidate
the initial expectation as before. The events add no locks, allocations,
model initialization, OPP scans or tick tracing. With listener off
there is no additional pressure sampling. No new active callbacks
or feature defaults are introduced. The pre-existing caller reserves
`active_balance` before queueing and disregards a failed queue for
its retry state; a disabled CPU stopper can return false. The new event
makes that path visible. The previous captures cannot establish it
occurred. Stage 3C preserves that path and all cleanup/counter semantics.

## Combined device verification

Use one development build with EMS, scheduler debugging and tracing.
Keep both wakeup settings from the start of the test so they can be
restored. Use a new tracefs instance. Substitute
`/sys/kernel/debug/tracing` if tracefs is mounted there.

```sh
adb shell 'su -c "cat /sys/kernel/debug/sched_features"'
adb shell -T 'su -c sh' <<'DEVICE'
set -e
cd /sys/kernel/tracing/instances
mkdir ems_stage3c
cd ems_stage3c
echo 0 > tracing_on
echo 1024 > buffer_size_kb
for event in ems_balance_initiate ems_balance_stop ems_balance_shadow; do
    echo 1 > "events/ems_migration/$event/enable"
done
echo NO_EMS_BALANCE_SHADOW > /sys/kernel/debug/sched_features
echo 1 > tracing_on
DEVICE
```

Run a short contention control with the listener enabled. Check there
are no EMS balance events in the instance.

```sh
adb shell 'su -c "grep -c ems_balance_ /sys/kernel/tracing/instances/ems_stage3c/trace"'
```

Then reset just this instance and enable observations. The capture uses optional
stopper events alone for volume control. If verifying actual CPU
assignment for a particular task, enable `sched_migrate_task` with a
PID filter during a short additional run. Substitute the target PID
for 1234 in this example.

```sh
adb shell -T 'su -c sh' <<'DEVICE'
set -e
cd /sys/kernel/tracing/instances/ems_stage3c
echo 'pid == 1234' > events/sched/sched_migrate_task/filter
echo 1 > events/sched/sched_migrate_task/enable
DEVICE
```

```sh
adb shell -T 'su -c sh' <<'DEVICE'
set -e
cd /sys/kernel/tracing/instances/ems_stage3c
echo 0 > tracing_on
: > trace
echo EMS_BALANCE_SHADOW > /sys/kernel/debug/sched_features
echo NO_EMS_ACTIVE > /sys/kernel/debug/sched_features
echo 1 > tracing_on
DEVICE

# Run the controlled workload before saving.
adb shell 'su -c "echo 0 > /sys/kernel/tracing/instances/ems_stage3c/tracing_on"'
ehmp_trace=$(mktemp /tmp/ems-stage3c-ehmp.XXXXXX)
adb exec-out 'su -c "cat /sys/kernel/tracing/instances/ems_stage3c/trace"' > "$ehmp_trace"
adb shell 'su -c "cat /sys/kernel/tracing/instances/ems_stage3c/per_cpu/cpu*/stats"'
adb shell -T 'su -c sh' <<'DEVICE'
set -e
cd /sys/kernel/tracing/instances/ems_stage3c
: > trace
echo EMS_ACTIVE > /sys/kernel/debug/sched_features
echo 1 > tracing_on
DEVICE

# Repeat the same workload, task masks, and duration.
adb shell 'su -c "echo 0 > /sys/kernel/tracing/instances/ems_stage3c/tracing_on"'
active_trace=$(mktemp /tmp/ems-stage3c-active.XXXXXX)
adb exec-out 'su -c "cat /sys/kernel/tracing/instances/ems_stage3c/trace"' > "$active_trace"
adb shell 'su -c "cat /sys/kernel/tracing/instances/ems_stage3c/per_cpu/cpu*/stats"'
python3 -B scripts/cadenza-ems-balance-trace.py "$ehmp_trace" "$active_trace"
adb shell 'su -c "echo NO_EMS_BALANCE_SHADOW > /sys/kernel/debug/sched_features;
    echo NO_EMS_ACTIVE > /sys/kernel/debug/sched_features;
    rmdir /sys/kernel/tracing/instances/ems_stage3c"'
```

Restore the original wake feature setting after teardown if it was
initially on. The analyzer reports initiation/queue and stopper
histograms. Without `sched_migrate_task`, unmatched Stage 3B rows are
expected; use its trace fields for classification, or capture migration
records in the focused validation pass. Compare workload-matched runs
with mixed runnable A55 contention, same-group affinity, a saturated
A55 while an eligible M3 is available, capped M3, restricted affinity,
and existing bandwidth-throttled groups. Observe normal hotplug/thermal
operation within the stock envelope. Check partial captures or overruns
before interpreting absent events. Compare reason and outcome by
context, including standby work that returns `no_domain`,
`no_runnable` or `no_candidate`. A `queued` outcome should never be
advertised as an executed task move.

## Validation scope

`python3 -B scripts/cadenza-ems-fixture.py` runs the prior energy,
wakeup and stopper coverage fixtures and exercises the real Cadenza
generic and eHMP initiation predicates with modeled inputs. It checks
reason precedence, domain levels, low/high demand, capacity caps and
reservations, same-group and upward routes, and strict forward-progress
retry. A bounded matrix compares the new admission result to the old
Boolean logic. Existing eligibility and hook-order checks cover
the source lock boundary and guarded queues; host fixtures do not
emulate real cpuset, CFS throttling or hotplug races.

Targeted Clang 23 LLVM and ThinLTO compilation uses temporary generated
configuration overlays and object outputs, leaving saved artifacts
intact. Enabled `fair.o`, `core.o`, `ehmp.o`, `placement.o` and
`migration.o` were checked. The `fair.o`/`core.o` probes also ran with
EMS, tracing, eHMP, and scheduler debugging disabled independently.
Symbol inspection checked for absence of observer references from
disabled `fair.o`. The old Stage 3B traces remain readable and a
synthetic capture covers both new event summaries. Full kernel links
for both profiles and on-device queue/stopper correlation are still
required. No new active balancing behavior has been tested or enabled.
