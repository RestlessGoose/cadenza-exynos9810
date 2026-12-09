# TUNE-IVa — Demand-aware temporary performance placement

Source `502fb715601d`, device build #7. This is an audit and policy proposal.
Keep M3 measured headroom at 25%, with the existing touch and UFC settings.

## Independent capture analysis

Read the three inner gzip traces and the paired text snapshots directly from
`Downloads/cadenza-hc13-calibration.tar.gz`. Count `ems_native_wake` records
from their payloads, including `generic_fallback` rows in the denominator.
Use destination CPUs 4–7 for M3 on this device. Per-CPU overruns, commit
overruns, and dropped-event counts were zero. Each snapshot pair has the same
boot ID. Trace durations use differences on the trace clock.

| Trial | Snapshot interval | Trace interval | Performance / native wakes | M3 / native wakes | Touch only / UFC only / both |
| --- | ---: | ---: | ---: | ---: | ---: |
| A1, 25% | 31.88 s | 5.0185 s | 6810 / 18647 | 7497 / 18647 (40.20%) | 2417 / 2284 / 2109 |
| B, 20% | 31.79 s | 5.0213 s | 16751 / 34177 | 20809 / 34177 (60.89%) | 10775 / 1654 / 4322 |
| A2, 25% | 31.87 s | 5.0294 s | 0 / 15009 | 1643 / 15009 (10.95%) | 0 / 0 / 0 |

All 23,561 performance records carried `prefer_perf_selected` and a temporary
source. Totals are 13,192 touch-only, 3,938 UFC-only, 6,431 overlapping, and
zero configured SchedTune or global performance selections. Fifty-six
additional rows carried temporary-source bits but fell back to generic
placement. Zero temporary-source records in A2 describes this trace window.
A2's after snapshot already shows nonzero kernel preference counts for
indices 1 and 3. The B window has 1.83 times A1's native wakes and 2.28 times
A2's. It also began cooler (BIG 41°C vs A1's 50°C). The margin effect is
unidentified, as are changes in runtime residency, latency or energy
attributable specifically to the wake policy.

| Performance destination comparison | A1 | B | Combined |
| --- | ---: | ---: | ---: |
| Previous M3, selected M3 | 6649 | 16611 | 23260 |
| Previous A55, selected M3 | 145 | 130 | 275 |
| Selected A55, either previous tier | 16 | 10 | 26 |

Over 98% of performance selections reused the previous *tier*. This is
evidence of M3 retention in the selection stream. It gives neither a count of
actual migrations nor the number of decisions that would move to A55 under
an alternative. Counters are per wake decision, and a single thread can
dominate them.

### Wakee identity and SchedTune

Join on payload `pid` as the waking TID. The ftrace header describes the
executing context, usually the waker. Require the same UID, TGID, parent and
thread name in both `ps -T` snapshots for a bracketing identity match. Read
numeric entries under each `/dev/stune` path as TIDs and require one
unchanged group at both endpoints. This provides endpoint agreement, with
lifetime and in-window membership still unobserved. The joint identity and
group match covers 5,669/6,810 performance rows in A1 and 15,915/16,751 in B.
Group alone agrees for 6,383 and 16,068 rows respectively. Those group-only
or joint rows label 4,291 A1 and 11,032 B as top-app, and 2,090 A1 and 5,033 B
as foreground. The other five rows show background at both endpoints
despite temporary ownership in the trace. A group can change between
snapshots, and the numeric index-to-path mapping is absent. Keep those rows
unresolved. There is no basis for assigning configured group policy or
membership by process prefix.

Examples use endpoint-matched TIDs, with their source names as displayed by
the capture. Counts show performance selections for the first two trial
columns, followed by all M3-directed and all native selections in A2.

| Wakee | Endpoint SchedTune | A1 performance / all | B performance / all | A2 M3 / all |
| --- | --- | ---: | ---: | ---: |
| TikTok `mali-cmar-backe` 18291 | top-app | 459 / 459 | 1192 / 1483 | 747 / 747 |
| TikTok `RenderThread` 18282 | top-app | 231 / 231 | 443 / 443 | 0 / 17 |
| TikTok main 18160 | top-app | 348 / 387 | 434 / 478 | 114 / 114 |
| TikTok `tp-io-69` 18681 | top-app | 37 / 37 | 5202 / 7603 | 0 / 0 |
| Audio `writer` 25690 | foreground | 400 / 762 | 445 / 763 | 10 / 753 |

The audio writer often received A55 on ordinary selections within A1/B.
The recurring GPU-related thread stayed on M3 throughout A2 under ordinary
selection, and B's `tp-io-69` stayed on M3 for all 2,401 non-performance
selections in B. The latter was present before A2 and absent after it.
These are useful within-thread contrasts. Thread role,
wake count and previous CPU still do not measure demand or deadline slack.
A tiny audio or rendering activation may be time-sensitive.

## Source findings

- **Placement precedence.** Native EMS handles `SD_BALANCE_WAKE`; generic
  fair owns fork and exec selection and also runs when native selection
  declines. Native EMS tries the matching service rule with the original
  positive preference, runnable-based wake ontime, task/group performance,
  band, global performance, efficiency, prefer-idle, ordinary energy and
  spare fallback. The compiled Crown rev26 DT contains disabled service
  and band nodes, and the model readers skip unavailable nodes. The HC13
  traces exercise neither policy. The performance picker checks class-aware
  fit on eligible CPUs, then favors the highest class-specific reachable fair
  capacity. Idle, spare and locality break later ties. Thus a temporary
  group-wide vote can favor M3 even when A55 fits. This behavior is in
  native code and the trace attributes its use. [Wake dispatch](../../kernel/sched/fair.c#L7264) · [Native policy](../../kernel/sched/ems/native.c#L337) · [Fit and rank](../../kernel/sched/ems/native.c#L54) · [Service reader](../../kernel/sched/ems/service.c#L88) · [Band reader](../../kernel/sched/ems/band.c#L24)
- **Ownership and QoS are independent.** The SchedTune helper reads
  configured `prefer_perf` and source bits for the two numeric kernel
  group indices under RCU. Effective preference is max of configured
  preference and the count of asserted temporary bits. The overlap can
  change the effective numeric preference, including service rule lookup.
  Read the bits for an actual policy gate even with tracing off. The
  current trace's `global_active` is a later observation, separate from
  `global_selected`. A real gate must check the live global vote. Input
  and boosted UFC also set separate CPU-frequency floors. Touch can vote
  for bus and DMA latency. UFC's positive replacement and nonpositive
  release own only its own placement bit, and its QoS-only interface
  does not acquire that bit. The proposed bypass does not release,
  resize, or shorten any of these votes. [Ownership](../../kernel/sched/tune.c#L677) · [Input bridge](../../include/linux/input/input.h#L73) · [Crown touch policy](../../arch/arm64/boot/dts/samsung/exynos9810-crownlte_eur_open_26.dts#L202) · [UFC](../../drivers/cpufreq/exynos-ufc.c#L102) · [Trace](../../kernel/sched/ems/native.c#L443)
- **Demand on the correct scale.** The wake path ages blocked PELT before
  selection. Calibrated reads choose the larger coherent USS/SSE demand
  from measured running PELT and class UTIL_EST, with the attached wakee
  removed from the candidate's fair background on its prior accounting
  CPU exactly once. The reachable OPP's class capacity converts the
  candidate demand. The destination budget subtracts RT PELT and DL
  reservations once. Remaining runnable demand can warn of service
  pressure, and should not be summed with running demand. Reachable
  capacity is ceiling-limited; delivered capacity is tied to the applied
  OPP. UTIL_EST's completed activation can survive sleep and PELT's
  timestamp is refreshed during wake. Neither timestamp nor small util
  alone establishes confidence. Fork starts without trained estimates,
  exec resets estimates and can change the execution class, and PART
  fork boost is an independent CPUFreq lane. The shadow predictor
  is trace-gated observation. [Wake accounting](../../kernel/sched/fair.c#L7280) · [Class demand](../../kernel/sched/ems/util.h#L151) · [RT/DL budget](../../kernel/sched/ems/util.h#L297) · [UTIL_EST](../../kernel/sched/fair.c#L3621) · [Applied OPP lookup](../../kernel/sched/ems/energy.c#L25) · [Fork PART hook](../../kernel/sched/core.c#L2729)
- **Latency, locality, and balance.** Ordinary energy selection can take
  the uncontended sync-waker shortcut. The energy scan compares projected
  group and shared OPP costs, keeps the previous CPU within the existing
  whole-system 1/64 energy margin, and uses idle exit latency in candidate
  selection and ties. A cheap energy winner does not establish wake-to-run
  latency. The root domain, affinity, throttling, live caps and pressure are
  revalidated. Active ontime can promote on the same effective temporary
  preference even when wake ontime required runnable demand. The
  lower-tier migration veto in native balance and generic
  `can_migrate_task()` also sees effective temporary preference. Preserve
  these paths and the class-aware misfit relief for a wake-only trial.
  A wake change can therefore be reversed while a temporary vote remains.
  SchedTune group-balance bookkeeping has a disabled default interval
  and no current native decision caller of `schedtune_need_group_balance()`.
  CFS balancing, EMS pressure, and optional band staging have their own
  effects. The archive has no group-balancer, rq pressure, or migration
  stream to quantify them. [Energy entry](../../kernel/sched/ems/native.c#L263) · [Energy and locality](../../kernel/sched/ems/placement.c#L128) · [Revalidation](../../kernel/sched/ems/placement.c#L410) · [Active ontime](../../kernel/sched/fair.c#L10782) · [Migration veto](../../kernel/sched/ems/native.c#L518) · [Group balance defaults](../../kernel/sched/tune.c#L1187)

## Proposed first candidate and admission rules

Start with **warm A55 locality**, a wake-only exception. The ordinary
energy path must independently choose to keep the task on its previous
lower-tier CPU. This avoids inventing a ranking, forcing a migration off
M3, or interpreting a low current frequency as permanent incapacity.

1. Keep service and wake ontime in their existing order with the original
   preference. Within a successful performance branch, consider an
   exception only for touch and/or UFC with zero configured positive
   `prefer_perf` and no live global vote. Read source bits independently
   of trace enablement. For the first candidate also retain the original
   branch on an applicable band policy, explicit prefer-idle, nonzero
   SchedTune boost, or a sync wake with the sync shortcut enabled. Keep
   the protection when the domain is pressured or overutilized. These
   conservative exclusions are for the first trial. They need counts in
   shadow to establish useful coverage.
2. The existing picker must have selected a strictly higher nominal
   capacity tier than `prev` for this task's class. Identify the lower
   tier from calibrated model capacities, with no fixed CPU IDs or
   group indices. Require an eligible, idle previous CPU in the driver's
   shallowest published idle state for the first candidate. Crown's
   Exynos idle driver uses WFI at index 0 with 1 µs modeled exit latency.
   Reuse the published state index and require a valid state pointer.
   Unknown idle state, a deeper state,
   runnable competitors, hotplug, domain change, or a throttled source
   or destination all keep the original performance choice. This uses
   a latency property the model can check today, without an invented
   application deadline or queue-delay estimate.
3. Require trustworthy demand from a recent completed activation in the
   current execution class. A fork, exec/class reset, no completed sample,
   long-sleep or unknown history all keep the original policy. The current
   `last_update_time` and cached UTIL_EST alone cannot provide this
   readiness predicate. Observe sample ages first. The live candidate
   remains blocked unless a reliable existing signal or a separately
   justified minimal scheduler-owned freshness signal is available.
   Keep the predictor out of the selection input.
4. Read the actual applied OPP for that CPU using the existing CPUFreq
   and model lookup pattern. Require the row to be admitted by live
   policy and QoS. In common USS units at the applied OPP, subtract RT/DL
   once and require strict spare capacity for fair background plus task
   demand. Use the larger of its running/UTIL_EST demand and runnable
   demand for this conservative veto, with runnable serving as a
   pressure check. Do not require a forthcoming frequency transition
   to serve the wake. Also require normal reachable fit and revalidation.
   Unavailable delivered capacity or a changing policy/rate is an
   uncertainty and keeps the original result.
5. Only then run the unchanged ordinary energy selector, including its
   locality margin and group costs. Accept its result only when it
   chooses the existing lower-tier CPU and the sampled limits, eligibility,
   idle state, capacity and votes still pass. Otherwise keep the original
   performance candidate. Do this in the wakeup serialization/RCU
   context with no remote rq locking or sleeping. The cheap prechecks
   must precede an extra scan. For shadow evaluation measure evaluation
   time and fraction of wakes entering the second scan. A production
   prototype needs that overhead bounded against today’s path before
   considering more candidate work.
6. Keep active migration, ontime, misfit and group balancing untouched.
   If shadow shows negligible coverage, finish the experiment without
   expanding into cross-tier demotion, busy-core latency heuristics, or
   global boost changes. At most 275 recorded performance choices went
   from a previous A55 CPU to M3, about 1.2% of all performance records.
   This bounds the direct opportunities for this particular rule in
   the observed decisions. Indirect effects on later placements and
   locality remain unknown.

The phase does not propose using names, hard CPU masks, or new user-facing
tunables. Preserve both temporary sources and their frequency votes even
on a shadow-qualified wake. The term `touch` names the kernel placement
owner. The flag carries no matching physical input timestamp, and the
board input-booster includes multiple input classes.

## Missing evidence and validation design

**This trace cannot replay candidate choices.** It can compare observed
policy decisions and previous/destination tier. `ems_native_wake` has
wakee TID, previous and returned CPU, label and reason bits. There are no
`sched_switch`, `sched_wakeup`, `sched_waking`, `sched_migrate_task` or
`ems_demand_shadow` records in any trial. A2 has two ontime records, which
do not supply its wake-time candidate state. The Energy Step sample's
`cpu` is a sampled member of a policy and its `measured` value is
aggregate CPU demand including RT adjustment. The ftrace header adds
emitter identity only. Applied `cpu_frequency` records still give no
task demand, cap/floor epoch, or preselection contention. Endpoint
frequency limits and group memberships cannot fill those gaps.

A future bounded, tracepoint-gated shadow pass at the actual temporary
preference branch should record the following for sampled decisions.
Reuse the exact candidate-validation inputs so remote rq snapshots do
not have to be reconstructed offline.

- Wakee TID, TGID and start-time cookie, SchedTune index and configured
  preference, temporary and global bits at the decision, class, sync
  status, and accounted source. Record presence and age of a valid
  completed, current-class activation, recent runnable/running class
  samples, and class UTIL_EST. Report unknown sample state explicitly.
- Baseline winner, ordinary-energy winner and candidate rejection
  reason. For the considered lower-tier destination record eligibility,
  pressure, idle state and exit latency, `nr_running`, applicable
  policy/QoS floor and cap, applied OPP, RT/DL budget, fair utilization
  excluding the wakee, and projected demand. Include the candidate's
  incremental energy and locality result when the energy scan runs.
- A small matched stream of enqueue/switch and migration records for
  the sampled wakees, with a lifetime key and pairing rules for
  repeated wakes. This measures actual wake-to-first-run and whether
  ontime or another balancer promptly moves them. Correlate with
  frame or audio deadlines where available. Compare tail latency and
  missed frames, rather than just median utilization. Record trace
  losses. Use scripted interaction and matched start temperatures and
  repeat with tracing off to assess the overhead/thermal effect.

For an implementation, extend the source-extracted native/placement and
ownership fixture patterns. Test temporary source alone and overlap,
explicit/global/service/band precedence and source replacement, trace
on/off equivalence, calibrated USS/SSE fit with attached subtraction and
RT/DL saturation, known-idle versus contended/unknown/deep-idle, applied
OPPs below and above the admitted range, QoS/cap or affinity changes,
cpuset/root-domain changes, and pressure/throttle exits. Exercise
new task, old task after long sleep, exec/class change, and recent small
activation followed by a large runnable burst. Use deterministic timelines
for source overlap and late changes. Compare baseline and shadow output
on failed revalidation, original same-tier winners, sync wake handoff,
and active ontime/misfit after an eligible exception. Check by source that
the selector never writes QoS nor mutates votes. These fixtures would
cover decision logic, with actual latency and interleavings still requiring
hardware evaluation. [Placement fixture](../../scripts/cadenza-ems-placement-fixture.c.in) · [Native fixture](../../scripts/cadenza-ems-native-fixture.c) · [Ownership fixture directory](../../scripts/tune-ib-validation)

**Recommendation.** Do not turn on demand-aware placement yet. The capture
confirms heavy use of the temporary branch, but it does not identify a
safe set of avoidable M3 decisions. The next justified step is a bounded
shadow measurement with unchanged placement. Advance to a wake-only
prototype only if the data establish enough qualified cases and acceptable
latency and scan overhead. Keep the governor default at 25% throughout.
