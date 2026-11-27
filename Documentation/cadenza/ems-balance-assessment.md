# EMS Stage 3B active-balance assessment

Stage 3B keeps the observer default-off and gated by a trace listener.
It adds context to a destination coverage result and leaves the existing
generic migration decision and execution unchanged. There is no active
balance feature in this stage. The [Stage 3A architecture and trace setup](ems-migration.md)
still apply. For a combined capture of initiation, stopper execution and
destination assessment, see the [Stage 3C procedure](ems-domain-pressure.md#combined-device-verification).

## Captures and independent verification

```sh
python3 -B scripts/cadenza-ems-balance-trace.py \
    ems-balance-ehmp.txt ems-balance-active.txt
```

The host reader streams the unmodified ftrace captures. It checks each
observation against the next `sched_migrate_task` record on the same
trace CPU, using PID, original CPU and destination CPU. All 7,650
retained observations matched. This establishes execution at
`set_task_cpu()`, with no measure of subsequent run time, latency, or
whether the task would have fared better on the source. Duration is
last event timestamp minus first retained timestamp.

| Metric | eHMP capture | Active EMS wake capture |
| --- | ---: | ---: |
| Duration, s | 104.900311 | 61.644557 |
| Recorded / written | 1,221,743 / 1,285,124 | 568,604 / 568,604 |
| Header difference | 63,381 | 0 |
| Wakeups | 820,202 | 405,450 |
| `sched_migrate_task` events | 334,348 | 136,102 |
| Balance observations | 6,811 | 839 |
| Fits / no fit / unknown util | 2,520 / 4,205 / 86 | 481 / 326 / 32 |
| A55 → M3 | 6,689 | 679 |
| Same-group A55 / M3 | 26 / 96 | 6 / 154 |
| No fit with idle destination | 2,390 | 200 |
| Idle no fit with CFS alone above ceiling | 576 | 95 |
| No fit with task above fair capacity | 8 | 0 |
| No fit with task above full ceiling | 6 | 0 |
| No fit with task plus CFS at or below fair capacity | 80 | 7 |

The captures represent different workloads and durations. `Compiler driver`
and `dex2oat` account for 4,322 observed eHMP moves and 3,589 of its 4,205
no-fit observations (85.4%). The eHMP buffer also overwrote records.
`sched_migrate_task` includes other CPU assignments, including wakeups.
Neither the raw event totals nor their rate differences isolate the effect
of active EMS wake placement.

## Exact decision and the apparent exceptions

The observer is called in `kernel/sched/fair.c:detach_one_task()` by the
generic fair stopper after `can_migrate_task()`. Source rq lock and IRQ
disablement protect the queued task, and stopper RCU protects the domain.
The Stage 3A trace had the complete arithmetic inputs for the result.
It did not have the two rq capacity samples used to derive fair capacity
or the state needed to infer post-move execution.

| Field | Value and meaning |
| --- | --- |
| `task_util` | Source task's raw, unboosted `p->se.avg.util_avg` sampled while it is still queued. Zero is reported as unknown. The observer neither changes its history nor subtracts it from destination. |
| `dst_cfs`, `dst_rt` | Independent `READ_ONCE` samples of destination root CFS and RT utilization averages. Raw and unclipped. The observer bypasses the capped `__cpu_util()` convenience estimate and reads no direct DL utilization. |
| `ceiling` | Capacity at the highest allowed mapped CAL-backed OPP in the published policy bounds and ACME PM QoS snapshot, using `ems_group_range()`. Same legacy normalization as Stage 2. It is a reachable ceiling, independent of instantaneous clock. |
| `fair_capacity` | Zero if orig is zero. Otherwise `floor(ceiling * min(effective, orig) / orig)` through `ems_scale_fair_capacity()`. The new event includes `dst_orig` and `dst_effective` exactly as used. `fair.c:update_cpu_capacity()` derives the effective value from `scale_rt_capacity()`, which discounts RT PELT and scaled DL bandwidth, so there is no second CPUFreq scaling of the already capped capacity. |
| `dst_idle` | `core.c:idle_cpu()` observes the rq current is the idle task, zero runnable tasks, and an empty remote wake list. Those are lockless checks at this site, with no idle residency, hardware sleep or guarantee of future availability. It affects the new assessment label only. |
| `overutilized` | Advisory shared root-domain flag, read under RCU. It is not destination utilization and has no role in fit. |
| `eligible` | Generic migration checks already admitted the task, including affinity, Ontime/SchedTune policy and hierarchical CFS throttling. The observer rechecks that the task is queued on source and not running, the CPUs are active, target is online and allowed, both are in the balance domain, and their root domain matches. It does not call the mutating generic gate twice. It checks policy/QoS bounds again before finalizing a sample. |

Let `T = task_util`, `F = dst_cfs`, `R = dst_rt`,
`A = fair_capacity`, and `C = ceiling`. A usable nonzero task fits exactly
when both inequalities hold.

```text
F + T     < A
F + T + R < C
```

Equality fails by design because the predicate requires positive headroom.
The kernel uses short-circuit subtractions to avoid addition overflow or
unsigned underflow. It uses no separate capacity margin, no clipping,
no boost and no energy comparison. It does not test `F + T + R < A`.
RT influences two parallel bounds, and their intersection is equivalent
to comparing CFS demand with the smaller of `A` and `C - R` when
`R < C`. It is not a second subtraction from the reduced fair capacity.
The RT sample used in effective rq capacity may differ from the one now
read. Scaling, flooring, DL reservation and independent update timing
can make either bound tighter in a sample.

All fitness decisions reproduced. Of the 80 eHMP exceptions, 9 exactly
equaled `A` and also failed the combined ceiling test. The other 71 were
strictly below `A` and failed only the ceiling test. All seven active
EMS exceptions were below `A` and failed only the ceiling test. In the
full no-fit population the fair-only / ceiling-only / both counts
were 10 / 71 / 4,124 and 0 / 7 / 319 respectively.

## Why an idle CPU still carries utilization

`fair.c:update_cfs_rq_load_avg()` explicitly tracks both runnable and
blocked entities. A CFS task can sleep while its history remains attached.
`attach_entity_load_avg()` adds entity histories, hierarchy propagation
can change aggregates, and deferred `removed_util_avg` is reconciled
during a later update. No ceiling clamp applies to this raw CFS aggregate.
Historical utilization can have accrued at a different frequency or
capacity, and Cadenza's freqvar accounting can also affect the signal.
The current cap may be lower than the cap when that demand accrued.

The decay is updated by CFS scheduler activity and
`fair.c:update_blocked_averages()` in ordinary balancing, including the
new-idle path. The deferred stopper can run after those updates, and it
does not update the destination rq clock or CFS aggregate immediately
before observing it. Even perfectly aged PELT would retain recent
history. Independent remote reads can also straddle a wakeup or cap
change. The existing trace cannot distinguish the contribution of
blocked history, update lag, remote races, and other aggregate effects
for an individual record. It establishes neither an accounting defect
nor instantaneous runnable saturation.

For PID 25412 with a sampled idle destination, `158 + 1172 = 1330`
exceeds fair capacity 653, and adding RT gives 1369 against ceiling
679. The task itself fits. The no-fit label describes aggregate coverage
under the estimate. The observer contains no evidence that CPU5 could
not run the task immediately. Idle destinations reached raw CFS 2,226
in the eHMP capture and 1,532 in the active EMS capture. The
refinement preserves these raw magnitudes.

Samsung N975F Android 12 OSRC Linux 4.14.113 provides a relevant
distinction in `kernel/sched/ems/ontime.c:ontime_select_target_cpu()`.
It tries active, affine idle CPUs first using idle exit latency.
For busy CPUs it uses a capacity-relative coverage check with
`ml_task_attached_cpu_util()` as fallback. The donor's
`kernel/sched/ems/multi_load.c` uses USS/SSE and may use util_est.
It also clips those signals in its utilization helpers. This is
Ontime target selection, separate from the generic fair stopper
and its `kernel/sched/ems/load_balance.c:lb_need_active_balance()` trigger.
Stage 3B takes the immediate-availability versus historical-coverage
distinction, with no donor masks, thresholds, normalized signal or
execution policy imported.

## Refined assessment and policy decision

The trace system and event name, existing text keys and meanings of
`reason` / `shadow_dst` are retained. Existing captures remain readable.
The event format grows append-only. Consumers of binary ftrace records
should read the running kernel's event format. The new text keys are:

- `assessment=covered` means both strict bounds passed. The timed
  runnable state is still approximate.
- `task_above_ceiling` means the task estimate exceeds full policy
  ceiling by itself. `task_no_fair_spare` means its estimate at least
  fills fair capacity, possibly because of RT/DL reservations or
  equality, and includes the case of equality at the full ceiling.
  These labels describe model demand and do not imply inability to run.
- `idle_history` means the task fits by itself against fair capacity,
  an aggregate bound failed, and the remote idle check reported idle.
  `busy_coverage` is the analogous result without an idle observation.
- `unavailable` covers zero util, missing model/limits, no fair
  capacity, changed bounds, or structural ineligibility. The old
  `reason` still distinguishes those cases. Fields sampled before
  a detected change remain diagnostic and are not valid for a decision.
- `dst_orig` and `dst_effective` permit calculation of the reported
  fair capacity. `src_cfs` and `src_cfs_running` give the source
  aggregate and count under the existing rq lock. Source CFS includes
  history and normally includes the selected task. The count gives
  runnable pressure, not a second per-task demand estimate.
  `src_fair_capacity` uses the source's live OPP ceiling and cached
  rq capacity ratio with source policy and QoS recheck. Zero means
  there was no usable source capacity.
- `relief=possible` requires multiple runnable CFS tasks, source
  aggregate at least as large as source fair capacity, strictly more
  estimated fair capacity at the destination, and the candidate's
  estimate below that destination fair capacity. Both same-group
  and cross-group comparisons are allowed. This flag quantifies no
  throughput or capacity gain beyond the recorded difference. It can
  coexist with `idle_history` or `busy_coverage`. `not_seen` means
  the evidence was insufficient for that hint; `unavailable` means
  the comparison lacked usable inputs.

Source runnable count and task state are sampled under the existing
lock. Rq capacities and policy/QoS pairs can still change independently,
and a matching repeat read does not detect change and restoration.
Destination utilization, idle state and RT history are advisory and
are not refreshed by acquiring another rq lock. The extra source
lookup and bounded OPP query occur only when the feature and listener
are enabled and destination arithmetic is available. No additional
locks, sleeping calls, allocation, energy evaluation or task walks
were added.

**No active veto is justified by these captures.** Even the six
above-ceiling estimates can represent useful progress on a larger
CPU or reduction in source contention. The data cover moves the
generic stopper chose, with no counterfactual or source pressure in
the Stage 3A records. A failed fit cannot distinguish a migration that
worsens completion time from one that makes progress despite excess
demand. The donor's idle-first exception in a different policy does
not establish a safe generic stopper veto. An active policy would
first need comparable source/destination runnable availability,
post-move latency or progress evidence from equivalent workloads, and
an explicit contract for misfit, asymmetry, forced retry and
balance-failure escape. Any eventual veto must preserve forward
progress when it sees the same pair repeatedly.

The sole hook still runs after existing eligibility and returns
`void`. It cannot change the selected task, return early from the
stopper, alter balance stats, or skip `active_balance` clearing,
attachment or local IRQ restore. Mandatory affinity, cpuset,
hotplug/evacuation, Ontime and non-stopper pulls do not enter it.
No cleanup, retry or starvation behavior changes in Stage 3B.

## Device validation

Follow the [ADB trace setup and teardown](ems-migration.md#device-validation)
using a dedicated instance. Keep the observer off for a control pass
with the listener on, then enable it using
`echo EMS_BALANCE_SHADOW > /sys/kernel/debug/sched_features`. Use
repeated short, comparable runs with the same app/workload and
affinity, first with active wakeup EMS off, then with it on. Use
`sched_wakeup` and `sched_migrate_task` alongside the observer. When
investigating a specific task, add PID-filtered `sched_switch`
events in a short run and match its first destination execution
against the move. Record per-CPU buffer stats and preserve the raw
capture off-tree. On the host, run the reader above over each new
capture. Expect complete matching within the retained window and
zero reason, assessment and detail mismatches. A window boundary or
buffer overwrite can break a pair.

Exercise within-group and cross-group runnable contention, busy and
idle destinations, and ordinary policy/thermal caps. Compare outcomes
by workload, assessment and source pressure rather than by total
migration count. Check that restricted or bandwidth-throttled tasks
follow generic eligibility and that ordinary hotplug evacuation
continues without observer events. Finish with
`echo NO_EMS_BALANCE_SHADOW > /sys/kernel/debug/sched_features`
and restore any Stage 2 feature settings. The observer can report
`idle_history` and `relief=possible` for the same actual migration.
Neither field is a policy verdict.

## Host validation

`python3 -B scripts/cadenza-ems-fixture.py` runs the existing EMS
energy and wakeup dispatch checks and the Stage 3B coverage checks.
The latter exercise idle history, busy coverage, caps, RT/DL
reservation, stale destinations, source pressure, equality and
overflow, and exhaustively compare the old and new fit predicates
over a bounded integer domain. The hook remains after generic
eligibility and before the unchanged detach.

Targeted Clang 23 LLVM and ThinLTO object compilation uses disposable
config headers and outputs with the saved build commands. Enabled
`fair.o`, `core.o`, `placement.o` and `migration.o` and disabled
`fair.o`/`core.o` configurations were tested. Two independent stub
signature fixes restore object compilation when eHMP or scheduler
debugging is disabled. Both signatures date to Cadenza's
`578c394f3407` Samsung N960F OSRC import. These probes do not certify
a full eHMP-disabled kernel link or boot. No fresh device run was
performed for the Stage 3B refinement.
