# Cadenza native EMS implementation and parity ledger

The native mode is an experimental functional port for crownlte's
Exynos9810. With `EMS_NATIVE` enabled and the model available, it owns
fair wakeup policy, optional balancing pressure and active initiation,
Ontime wake promotion, timed task promotion and balancing demotion,
process-band placement when configured, and Fluid RT target ranking.
Generic fair and RT still own eligibility, locks, bookkeeping, execution
and mandatory moves. Transitional builds keep eHMP as the default. Standalone builds request
native mode at boot and use generic scheduling until it is ready.

## Donor and feature inventory

References in this section are from Samsung N975F Android 12 OSRC Linux
4.14.113 at `SM-N975F_EUR_12_Opensource/Kernel`.
`init/Kconfig` defines `SCHED_EMS`, `SIMPLIFIED_ENERGY_MODEL` and
`SCHED_USE_FLUID_RT`. The donor
`arch/arm64/configs/exynos9820-d2s_defconfig` enables all three and
`FREQVAR_TUNE`. `kernel/sched/Makefile` selects `ems/`, whose Makefile
builds `core`, `pcf`, `global_boost`, `ontime`, `energy`, `init_util`,
`band`, `multi_load`, `load_balance` and `service`. `st_addon` and
`freqvar_tune` are conditional. The standalone `ems/lbt.c` is present
but the built LBT is in `ems/load_balance.o`.
`include/linux/ems.h` specifies interfaces and policy state.
The three donor performance groups are described in
`arch/arm64/boot/dts/exynos/exynos9825.dts` under the CPU map and EMS,
virtual CPU topology and frequency-domain data. Cadenza uses its
validated CPUFreq/coregroup descriptors for CPUs 0–3 and 4–7.

| Component and donor source | Cadenza equivalent, dependency and status |
| --- | --- |
| **Energy and capacity**. `energy.c:init_sched_energy_table()`, `fill_power_table()`, `fill_cap_table()`, `sched_cpufreq_policy_callback()`. ACME `drivers/cpufreq/exynos-acme.c` passes frequency/voltage rows. CPU properties include `capacity-mips[-s]` and `power-coefficient[-s]`. | Essential. Reused the Stage 1/2 immutable CAL OPP and legacy per-core/shared tables, with real reachable limits. Donor voltage-squared costs and normal/SSE scales are not suitable Exynos9810 calibration. No production coefficients, scaling, frequency table or voltage changes. |
| **Energy selection**. `energy.c:find_min_util_cpu()`, `calculate_energy()`, `select_eco_cpu()`, `select_energy_cpu()`. | Essential. Stage 2's selector and strict Samsung whole-system hysteresis now serve native fair directly. Cadenza retains modeled shared/idle costs, its PELT demand and an independently verified destination. Donor multiplies modeled class-specific active utilization by cost. |
| **USS/SSE and blocked/runnable accounting**. `multi_load.c:update_multi_load()`, `init_multi_load()`, `attach_entity_multi_load()`, `detach_entity_multi_load()`, `remove_entity_multi_load()`, `apply_removed_multi_load()`, `update_tg_multi_load()`, `ml_cpu_util_wake()` and `ml_task_attached_cpu_util()`; donor fair calls the accounting hooks. `kernel/fork.c:copy_process()` initializes SSE and `copy_mm()` classifies from mmap base. Donor carries separate group/CPU state, task lists and util_est. | Split accounting is deferred. `copy_process()` clears `p->sse` and `copy_mm()` sets it only for a nonzero mmap base that fits in 32 bits. This is a fork-time address-layout classifier, not an inference about instruction mix. The donor maintains two frequency- and class-capacity-scaled CPU running sums and a separate per-task runnable signal that includes waiting time. `__normalize_util()` translates between capacity scales before combining sums. Cadenza implements continuous single-class running and separate unweighted task-runnable signals. Ontime uses runnable demand for promotion, timed residency for active work, and running demand for destination fit. The two-bucket calibration remains outstanding. Exact split consumption requires paired per-OPP USS/SSE capacities and costs, an exec/compat classification contract, and a verified 4.9 cgroup attach/detach and blocked-history implementation. |
| **Initial utilization**. `init_util.c:exynos_init_entity_util_avg()`, `base_cfs_rq_util[_multi_load]()`, `base_inherit_parent_util[_multi_load]()`, `initial_util_type` and `initial_util_ratio`. | Optional tuning and accounting policy. Retained existing Cadenza post-init PELT and the existing legacy initializer when compiled. Native wakeup declines ordinary zero-demand energy selection. No donor initialization percentages or alternate class initializers are introduced. |
| **LBT/domain pressure**. `load_balance.c:init_lbt()`, `parse_lbt_overutil()`, `update_lbt_overutil()`, `lbt_overutilized()`. Donor `fair.c:update_overutilized_status()`, `set_sd_overutilized()`, `update_sd_lb_stats()` and `find_busiest_group()` share pressure across a domain and promote selected observations to parents. | Implemented persistent domain pressure on existing RCU-owned `sched_domain_shared` objects for non-overlapping domains. Enqueue and tick can raise pressure. Group scans acknowledge only previously observed events and only after covering the whole active domain. Native wake energy selection, busiest-group gating and nohz consume it. Cadenza retains the Exynos9810 local 35% and current cross-group fair margin. Writable LBT ratios are available for local and cross-group domains. There is no third topology level or writable CPU membership in the Cadenza interface. |
| **Passive/active balancing and eligibility**. Donor `fair.c:can_migrate_task()`, `find_busiest_group()`, `find_busiest_queue()`, `need_active_balance()`; `ems/load_balance.c:lb_need_active_balance()`, `lb_add_cfs_task()`, `lb_prefer_cfs_tasks()`, `lb_check_priority()`. | Native gating and initiation replace eHMP policy when active. Generic scheduling still owns weighted imbalance, active reservations, eligibility and migration. Explicit misfit initiation uses the existing Boolean marker. Timed Ontime uses the same generic work item and exact-task detach. Donor USS/SSE split candidate lists and newer generic misfit load remain outstanding. |
| **Ontime**. `ontime.c:ontime_select_fit_cpus()`, `ontime_select_target_cpu()`, `ontime_task_wakeup()`, `ontime_can_migration()`, `ontime_migration()`, `ontime_migration_cpu_stop()`, `init_ontime()`; donor tune supplies `schedtune_ontime_en()`. | Native wake promotion, contention-aware demotion and task-specific sustained promotion are implemented. The running fair task accrues execution-time residence after crossing the local PELT fit threshold. The shared active stopper validates the same task and destination. A bounded search ranks up to five queued entities alongside the current task. Donor per-cgroup Ontime enablement, class-specific runnable and coverage bands, and admission of never-resident queued tasks remain different. |
| **Wake dispatcher and proper CPU**. `core.c:exynos_wakeup_balance()`, `select_proper_cpu()`, `sync_entity_load_avg()` interaction, `eff_mode` and `sched_topology` sysfs. | Essential. Native takes ordinary wakes at `fair.c:select_task_rq_fair()` and leaves fork/exec to generic fair. It has a spare-capacity fallback and returns to generic fair for missing/invalid snapshots or no fit. Cadenza cannot call the donor 4.14 PELT synchronizer on the 4.9 accounting path. |
| **Task preferences**. `pcf.c:select_perf_cpu()`, `st_addon.c:prefer_perf_cpu()`, `prefer_idle_cpu()`, `energy.c:select_eff_cpu()` and `select_best_cpu()`. | Implemented with reachable capacity and actual affine/online fitting candidates. Performance uses available fair capacity; idle chooses the lowest fitting performance group and prefers an idle CPU within it. Energy-first mode uses the existing CAL model and hysteresis rather than the donor's per-class efficiency ratio. The donor sync choice remains a hint inside the ordinary native flow. |
| **SchedTune, userspace, service and global boosts**. `kernel/sched/tune.c`, `service.c:kpp_request()`, `build_prefer_cpus()`, `select_service_cpu()`, `global_boost.c`. | Existing provider ABI retained. Camera and ARGOS keep their requests with eHMP disabled. Optional service masks are absent in shipped Exynos9810 DTs. Donor SSE light/heavy thresholds, the request-object KPP ABI and writable per-service tuning remain deferred. Signed boost supplies a preference while accounting retains actual demand. |
| **Process bands**. `band.c:alloc_bands()`, `newbie_join_band()`, `sync_band()`, `update_band()`, `band_play_cpu()`, `band_schedule`; `core.c` new task hook, `tune.c` cgroup attach hooks, `kernel/exit.c` leave. | Functional opt-in stage placement via `schedtune.band` and ordered DT stages. Cadenza reads the task/leader SchedTune membership under RCU and evaluates stage pressure on use. The donor active-member sum is telemetry and does not choose the stage. No private finite band pool, cached stages, per-thread join/leave lists or writable stage table. Stock DTs have no band stages. |
| **Fluid RT**. Donor `kernel/sched/rt.c:frt_find_prefer_cpu()`, `find_lowest_rq_fluid()`, `frt_cpu_util_wake()`, `frt_parse_dt()`; per-group `coverage-ratio` and `active-ratio`, and `frt_disable_cpufreq`. | Native CPUpri-constrained fit ranker plus normalized lower-priority RT incumbent fallback within the same CPUpri bucket. Generic RT/DL priorities, bandwidth and push/pull remain authoritative. Native code does not set or honor legacy victim flags. Donor cross-bucket victim search, availability-domain masks and governor bypass are excluded. |
| **Frequency governor and PART**. Donor `multi_load.c:update_cpu_active_ratio()`, `part_cpu_active_ratio()`, `init_part()`; `kernel/sched/cpufreq_schedutil.c:sugov_get_util()` and `ems/freqvar_tune.c` bind multi-load/PART and FRT requests to frequency requests. | Deferred to governor work. `part_cpu_active_ratio()` has one policy consumer, donor `sugov_get_util()`. PART tracks active wall-clock slots independently of PELT and may boost or zero the governor input. Tracking it now without that consumer would add hooks and state without functional benefit. Existing donor FRT frequency interaction and freqvar tuning are also outside this phase. |
| **Hotplug and topology lifecycle**. Donor per-domain state follows the scheduler topology and ACME-backed performance groups. Donor sched-group and FRT lists are constructed from three service/performance groups. | Exynos9810-specific. Use actual validated groups, scheduler active/online masks and root/domain RCU lifetimes. Keep Samsung workload hotplug and its cap/validation interfaces, ACME/DM, QoS, FIPS and thermal/OCP unchanged. |
| **Tunables**. Donor `core.c:init_sysfs()`, LBT, Ontime, band, service, init-util, PART and FRT attributes; `include/trace/events/ems.h`. | Existing controls, Stage 2/3 tracing and native wake trace remain. Native adds Ontime queue/detach tracing, read-only model residency/band count and the donor-style opt-in SchedTune band bit. No replacement vendor sysfs hierarchy. |

No community implementation was used as implementation base. Directly
moved Cadenza vendor code retains the N960F OSRC provenance, and native
policy is a semantic adaptation of the identified N975F source rather
than a Git cherry-pick of an unavailable donor commit history.

## Dependencies and ownership

1. CFS and RT own PELT history, initialization, attach/dequeue, blocked
   decay, group aggregation, migration, and exit. `ems/util.h` exposes a
   read-only fair estimate. It subtracts the task exactly once on its
   accounting rq when known attached and clips aggregate CFS to the
   group's original modeled scale before fit. It floors subtraction at
   zero. Placement does not advance another CPU's clock or change CFS
   bandwidth accounting. RT sampling uses the RT entity and subtracts
   its history only on its previous rq.
2. `ems/model.c`, `opp.c`, `energy.c` and `service.c` publish an immutable
   ready model, including optional service masks and Ontime percentages.
   It survives topology rebuilds because it owns the physical group and
   OPP data and retains no sched-domain pointer. Policy notifiers and PM
   QoS give lockless bounds. Fair target selection checks policy/QoS
   stability, affinity, active/online, root/scheduling domain and CFS
   throttle under the existing wakeup serialization and RCU. The
   scheduler core retains its mandatory destination checks.
3. `fair.c:update_sg_lb_stats()` samples actual participating CPUs.
   `ems/pressure.c` stores positive and acknowledged generation counts
   in the existing shared scheduler-domain lifetime. Enqueue and tick
   can raise pressure at local and parent domains under RCU. Only a scan
   covering the whole active span acknowledges its starting generation,
   including on affinity retry. During a scan an arriving positive is
   still pending. Reordered acknowledgements can keep pressure raised
   until a later complete scan. Overlapping domains and rebuilds do not
   carry pressure forward. Native nohz, optional busiest-group selection
   and native energy admission read this state. The generic EAS root
   latch and its update rules still protect generic EAS and the legacy
   path. Generic overload, misfit, affinity, packing and retry escapes
   remain available. Capacity and load observations are approximate.
4. Native `need_active_balance()` uses generic capacity cases, then a
   cross-group misfit request when both CPUs remain active, the actual
   source rq is marked misfit and effective destination capacity is
   higher. The existing passive-failure escape still operates. CPU
   reservations and actual task eligibility run unchanged. Misfit
   initiation is a request, not a guarantee the stopper selects the
   task that set the misfit flag. No aggregate destination coverage
   veto or alternate stopper was added.
5. Native Ontime selection prefers promotion at the source reachable
   threshold. Its optional balancing guard applies only on a
   downmove to a slower physical group. The guard reads cached
   effective capacities and source runnable/utilization under the
   source rq lock, avoids an OPP scan per task, and defers on a
   missing policy. Multi-runnable source overload and a task below
   half the source estimate allow the donor-style contention escape.
   SchedTune prefer-performance remains explicit protection. Queued
   optional work still goes through generic affinity, bandwidth and
   running-task checks. Tick records the running fair task's execution time when the
   local threshold is crossed. Dequeue clears the residence, including
   sleep, class changes and moves. At a local balance opportunity, live
   CAL/QoS limits can admit a sustained task to a higher fitting group.
   The request owns one task reference and the source rq's existing
   `active_balance` slot. The source stopper rechecks the native mode
   generation, exact task membership, affinity, bandwidth, live limits
   and active shared domain, then uses generic detach/attach. Cache heat
   alone does not veto intentional promotion when migration cost is
   enabled. The existing work failure and stop completion paths release
   the source slot and reference. Promotion may move a lone runnable
   fair task. A bounded scan considers the current task and up to five
   nodes in its leaf CFS queue. A queued candidate must already have
   accumulated residence while running in the current generation.
   Running-demand fit remains independent of runnable rank. If the
   chosen queued task cannot fit, the current task gets the existing
   eligibility path. No late destination-pressure veto or second executor is
   introduced. Pending legacy work cannot share this slot.
6. Native RT runs inside the generic CPUpri result mask. It checks
   active/online, affinity and shared root; uses policy-scaled cached
   original capacity with DL reservation and CFS+RT demand. If none
   fits, it can rank a strictly lower-priority RT incumbent by its
   fraction of available CPU capacity. An unavailable or unsuitable
   rank falls through to generic RT priority/cache ordering.
   It does not program CPUFreq or change priority, throttling,
   migration locks, or RT bandwidth. Estimates may age before use,
   including after cap or topology changes.

Rqs, root domains, and scheduling domains retain their existing
lifetime and rebuild protocols. Fair scans hold the normal domain
RCU sections, and detach judgments run under their existing rq
lock. RT selection preserves CPUpri admission. Remote rq fields,
CFS hierarchy throttle, and separately sampled policy/QoS limits
remain snapshots. Retry and final validation reduce exposure to
concurrent changes but cannot prove future eligibility or detect
an intermediate change that is reverted before a reread. No added
scheduler hot-path allocations, destination rq locks, or sleeping
CPUFreq acquisitions are used. The service arrays are allocated at
model construction and never changed by a hot-path consumer.

### Native wake order

Service for a configured SchedTune preference level → Ontime promotion
→ SchedTune prefer-perf → process band → positive SchedTune boost or
the shared global boost registry → valid synchronous wake hint → optional
energy-first preference → native prefer-idle → ordinary energy selection
→ most available spare capacity for known demand → generic fair fallback.
Energy-first and ordinary energy use the same validated CAL evaluator
and are evaluated at most once on that wake. Negative signed boost
asks for energy first, then a fitting low-capacity/idle preference when
energy declines. It does not rescale physical demand. Existing signed
eHMP payoff remains the fallback behavior when native mode is off.
Both current-domain pressure and the generic root overutilization latch
suppress native energy scoring. A model that never
publishes leaves the previous scheduler in control.

### Optional DT data and feature switches

`CONFIG_SCHED_EMS` remains on in the shipped configurations. Native
mode uses the 4.9 fair scheduler, so Kconfig excludes the alternative
`SCHED_HMP` core/fair objects. `CONFIG_SCHED_DEBUG` is required for
runtime feature selection. Without it, the compiled initial policy
applies for the life of the boot. The shipped defconfig disables WALT.
A build actively using WALT CPU or task utilization stays on the
fallback path.

| Control | Meaning |
| --- | --- |
| `EMS_NATIVE` | Enable native fair, optional balance and RT policy as a unit once the CAL/PELT model is ready. Default off with `CONFIG_SCHED_EHMP=y` and on without it. A disabled or unready feature falls through to eHMP in the transitional build and generic fair/EAS and CPUpri RT in the standalone build. The Stage 2 `EMS_ACTIVE` bit is consulted only by the legacy fair dispatcher. In native mode generic fair handles a declined native wake or fork/exec; it does not run eHMP's wake preferences for those calls. |
| `EMS_NATIVE_EFF` | Try energy before prefer-idle on native wakes. Default off. Ignored outside native mode. `ENERGY_AWARE` still determines eligibility for energy scoring. |
| `EMS_ACTIVE`, `EMS_SHADOW` | Existing Stage 2 legacy-side placement and comparison. Their defaults and control names remain unchanged. |
| `EMS_BALANCE_SHADOW` | Retains Stage 3A/B destination and Stage 3C initiation/stopper traces with independent listeners, including when eHMP is disabled. Native misfit can produce the new `ems_misfit` initiation reason. |
| `/sys/kernel/debug/ems/model` | Effective `native_active`, compiled `ehmp_available`, ready/error, group/OPP table, validated Ontime percentages, timed residency and service/band counts. |
| `boost_frt_threshold` under the existing RT class sysfs | Legacy mode keeps the existing threshold semantics. In native mode a nonzero threshold requests higher fitting capacity for RT tasks at or above it. At zero native ranking prefers lower fitting capacity after idle preference. |

Optional `/cpus/ems` contains `ontime-up-pct` and `ontime-down-pct`,
integer percentages with `1 <= down <= up <= 100`. Default and invalid
fallback are both 80%, derived from the existing fair 125% margin.
These are provisional values for this PELT adaptation, independent of
the legacy eHMP runnable thresholds. They are sampled at model
publication. No shipped DT values or limits were changed.

Optional `/cpus/ems/prefer-perf-service` has available child nodes with
distinct positive `boost` values matching the SchedTune prefer-perf level.
Each has ordered `prefer-cpus` CPU-list strings, and may include
`light-prefer-cpus`, `heavy-prefer-cpus`, `light-task-threshold`, and
`heavy-task-threshold`. Threshold units are the existing PELT scale,
up to 1024. Baseline masks are required; special masks are tried first
when applicable. The selector chooses the first fitting mask, checking
eligibility against the current topology at execution time. Android
and the shipped DTs do not require this optional data. The loader
bounds rule count to 16 and mask count to discovered group count,
validates masks against possible CPUs, and discards a malformed
optional table as a unit. No property independently enables native mode.

Optional `/cpus/ems/ontime-min-residency-us` sets the minimum running
residence above the native sample threshold. It defaults to the existing
Exynos9810 8192 us value. Zero disables timed promotion while retaining
wakeup and demotion policy. Runtime capacity changes are checked again
when committing a destination.

Native `/sys/kernel/ems_lbt_ratios` reads or accepts two percentages
in the order `local cross`. Each must be 0–100. Zero preserves the
original predicate for that level. An explicit local ratio uses
original capacity. An explicit cross-group ratio uses effective fair
capacity. A write publishes both values together. Readers use the
existing topology, so the setting follows rebuilds and hotplug;
overlapping domains receive no persistent latch. An in-flight scan
uses one sampled pair and does not publish a result if the value
changed before the check. Earlier pressure may remain until a complete
scan acknowledges it. It is legal for generic balancing to proceed
during this window.

Optional `/cpus/ems/band` contains up to eight available child stages in
priority order. Each has a `stage` CPU-list string and `crowd` percentage
from 0 to 100. `type = <1>` checks each active CPU in the local domain.
`type = <2>` checks aggregate pressure. Enable `schedtune.band` in a
SchedTune cgroup to opt in. A task or its process leader can provide the
opt-in. The kernel evaluates the stage afresh in the chosen domain and
prefers an eligible idle CPU, then lower estimated CFS utilization.
Live fit, affinity and constraints can disqualify the whole stage.
Shipped DTs contain no stages. A malformed table is discarded.

Disabling `EMS_NATIVE` restores the legacy or generic policy on subsequent
calls. Every activation change advances the timed-work generation so
queued requests cannot be accepted on reactivation using the old ticket.
Native or legacy work that already passed its final checks can finish.
LBT pressure can remain conservative until the first complete scan on
reactivation. PELT and legacy accounting when configured continue across
feature transitions. Task residency and scheduling history persist.
On an eHMP-disabled build, there is no legacy policy to restore. The
master feature disables native policy in favor of generic scheduling.

## Remaining eHMP dependencies and blockers

- `kernel/sched/ehmp.c`, `CONFIG_SCHED_EHMP`, `EXYNOS_HMP`,
  `include/linux/ehmp.h`, `include/trace/events/ehmp.h`, and the
  `/cpus/ehmp`/legacy sysfs tunables remain because the legacy
  dispatcher is the supported fallback. Legacy `init_entity_util_avg`,
  root-pressure top override and SchedTune group-balancing preferences
  still exist. The old private Ontime worker and legacy FRT functions
  remain compiled in the fallback configuration.
- `drivers/cpufreq/exynos-ufc.c` and the Samsung booster in
  `drivers/input/input.c` use the shared SchedTune prefer-perf provider.
  `include/linux/input/input.h` enables those requests for either EMS
  or eHMP with SchedTune. Pressure reporting belongs to the SEC touchscreen
  driver. The input event path handles `KEY_HOMEPAGE` and its boost.
  Camera FIMC/IS and ARGOS issue shared global boost requests. The registry
  and second-capacity helper live in `kernel/sched/platform_boost.c`.
- Samsung hotplug still consumes the energy-related `sd_ea` topology
  and scheduler capacity callbacks. Those are shared infrastructure
  and must survive any eHMP removal. Do not remove camera, GPU, RT,
  hotplug or frequency hooks merely because their historical names
  contain eHMP.
- The shared platform provider keeps `/sys/kernel/ehmp/global_boost`
  and `/sys/kernel/ehmp/ensure_perf_cpufreq` with or without eHMP.
  The first submits a real request to the existing boost registry. The
  second takes `domain value` and submits a cluster-minimum PM QoS
  request in kHz. Unavailable ACME domains reject writes. This preserves
  working controls for existing userspace even when native policy is off.
  `/sys/kernel/ehmp/kernel_prefer_perf` remains a read-only view of
  the shared SchedTune counters. The legacy `min_residency`,
  `up_threshold`, `down_threshold`, `top_overutil` and `bot_overutil`
  are eHMP policy. Native DT residency and LBT ratios have distinct
  semantics and receive no aliases. The ROM may still reference those
  paths. Check its init files and boot logs before removing them.
- After standalone device validation, move shared boost declarations,
  SchedTune IDs and active-balance trace enums out of `include/linux/ehmp.h`.
  Keep the shared `/sys/kernel/ehmp` ABI in `platform_boost.c`.
  Then remove `ehmp.c`, `include/trace/events/ehmp.h`,
  `CONFIG_SCHED_EHMP`, `EXYNOS_HMP`, and the Stage 2 transitional
  `EMS_ACTIVE`/`EMS_SHADOW` dispatch and shadow object. Remove legacy
  fair init-util, pressure and Ontime hooks and the legacy Fluid RT
  victim path. Review remaining guards in the older Mali variants
  before deleting their stubs. Remove `/cpus/ehmp` nodes and legacy
  sysfs policy attributes only after the ROM inspection below.
  Keep `sd_ea`, CPUFreq scaling, hotplug hooks and native balance
  tracepoints.
- The shipped Mali path uses `bv_r38p1` and its optional
  `MALI_EXYNOS_EHMP` bridge is disabled. Older unused Mali trees have
  additional EHMP or generation-specific EMS branches. Check their
  consumers if those variants become supported build targets.

### Accounting and governor follow-up

The donor's `kernel/fork.c:copy_process()` initializes the execution
class to USS. On successful `copy_mm()`, an inherited or duplicated
nonzero mmap base below 4 GiB marks SSE, including the CLONE_VM path.
Kernel threads with no mm retain USS. The audited donor has no exec
write to this flag. Copying the classifier would leave an executing
task with a classification tied to its original address layout.

The donor's `multi_load.c:update_multi_load()` ages running and
runnable sums using PELT-style periods and frequency and class-capacity
scales. The running sum accrues only during execution. Runnable also
includes eligible time waiting for a CPU. Split runqueue buckets feed
`__normalize_util()` and the class-specific energy and Ontime tables.
The normalization is a sum with a capacity-ratio conversion. For the
supported Exynos9810 single-class configuration, the second bucket is
absent and the conversion term is zero. The normalized running demand
is therefore exactly the existing CFS PELT value, including rounding,
attachment, blocked decay, migration and group propagation. There is
no added running sum to synchronize or subtract twice.

Cadenza implements the distinct task runnable sum in
`fair.c:__update_load_avg()`. It shares the CFS clock, period boundaries,
decay, frequency/architecture scale and existing throttled-clock
semantics. Each segment adds scaled time once when the task is runnable,
irrespective of its nice weight. Inactive and migration-ageing segments
only decay. Fork starts this history at zero. Exec, migration and cgroup
moves retain it on the task at the current scale. Task exit drops it
with the entity. Only task entities accumulate it, so there is no
independent aggregate or ownership transfer on attach/detach. Idle and
hotplug follow the existing CFS clock and update paths. Host fixtures
cover production accumulation and decay arithmetic. They do not
simulate whole-kernel cgroup, hotplug or exec transitions.

Energy, performance fit, LBT, process-band stages and RT/DL reservations
continue to use the original running signals. Band stages read CPU
pressure. The donor's band member utilization sum does not select a
stage. Ontime wake and timed promotion use runnable demand for the
source threshold while checking destination fit using running demand.
The demotion path keeps the validated destination-capacity and
source-contention rules. Separate calibrated USS/SSE buckets, per-class
Ontime thresholds and util_est need a paired Exynos9810 calibration and
a coordinated accounting port. The implementation does not classify
tasks with ABI or execution mode guesses.

Donor `rt.c:find_lowest_rq_fluid()` eventually visits performance groups
outside the CPUpri result. Its `find_victim_rt_rq()` compares normalized
RT weight, including comparisons where the wakee has weaker priority,
and marks the incumbent. `check_preempt_curr_rt()` then has a separate
marked-task requeue and reschedule path. Cadenza keeps the Phase VI
CPUpri constraint and generic priority semantics. It does not import
that exception or move a victim through a new executor.

PART starts on the first scheduler tick with a common `sched_clock_cpu(0)`
time base. Donor `core.c` feeds enqueue, dequeue and new-task changes.
`multi_load.c` keeps 8 ms slots and ten history entries by default, with
recent, max and averaged policies plus boost and idle-pattern logic.
`parse_part()` reads per-group ratio limits and boosts. Only schedutil
consumes the resulting demand. A later governor port needs a clock and
idle/hotplug gap contract, tests for slow and fast frequency changes,
and a controlled comparison of PART and PELT demand. Current frequency
or energy signals are unchanged.

## Validation and controlled device test

Host fixtures cover the previous Stage 2/3 tests and the native
single-signal arithmetic, saturated subtraction, RT/DL reservation,
legacy scale bounds, Ontime wake/demotion thresholds, overlap
with source pressure, local/cross-domain LBT, misfit on an active
target, unknown/zero demand, retry escape, and actual fair dispatch
with readiness, feature transitions and unavailable policies.
Prior fixtures exercise affinity/stale eligibility and reserved
capacity. Real task exit, cpuset rebuild, CPU hotplug, CFS throttle
and migration races still require hardware stressing. Phase VII also
exercises the production runnable accumulation, decay, LBT overrides
and exact-task bounded Ontime selection with host fixtures.

```sh
python3 -B scripts/cadenza-ems-fixture.py
git diff --check
```

Phase VIII passed 134 targeted Clang 23 LLVM and ThinLTO scheduler
object probes. The matrix includes the transitional build and independent
EMS-disabled, eHMP-disabled, tracing-disabled and scheduler-debug-disabled
probes, including standalone EMS without scheduler debug. ARM64 LLD
`-r` materialized 18 ThinLTO objects with eHMP, 15 without eHMP and
14 with both eHMP and scheduler debug disabled. Eleven vendor samples
per toolchain compiled. A 23-object standalone scheduler/vendor
partial link resolved the checked EMS, SchedTune, Exynos ACME, hotplug
and platform boost references under both toolchains. Both build
profiles passed the exact Kbuild configuration steps below. Full
kernel links, boot, the ROM ABI and device workload tests are pending.

Use a development build of this revision with eHMP retained as the
fallback. Start with all native features off and record status.
Run identical workloads with native mode off and on. Let the existing
boot-boost period elapse before comparing the passes.

```sh
adb shell 'su -c "cat /sys/kernel/debug/sched_features; cat /sys/kernel/debug/ems/model"'
adb shell -T 'su -c sh' <<'DEVICE'
set -e
cd /sys/kernel/tracing/instances
mkdir ems_native_check
cd ems_native_check
echo 0 > tracing_on
echo 1024 > buffer_size_kb
echo 1 > events/ems_native/ems_native_wake/enable
echo 1 > events/ems_native/ems_native_ontime/enable
for event in ems_balance_initiate ems_balance_stop ems_balance_shadow; do
    echo 1 > "events/ems_migration/$event/enable"
done
echo EMS_BALANCE_SHADOW > /sys/kernel/debug/sched_features
echo NO_EMS_NATIVE > /sys/kernel/debug/sched_features
echo NO_EMS_NATIVE_EFF > /sys/kernel/debug/sched_features
echo 1 > tracing_on
DEVICE
# Run the control workload, then save its trace before resetting this instance.
adb shell 'su -c "echo 0 > /sys/kernel/tracing/instances/ems_native_check/tracing_on"'
control_trace=$(mktemp /tmp/ems-native-control.XXXXXX)
adb exec-out 'su -c "cat /sys/kernel/tracing/instances/ems_native_check/trace"' > "$control_trace"
adb shell -T 'su -c sh' <<'DEVICE'
set -e
cd /sys/kernel/tracing/instances/ems_native_check
: > trace
echo EMS_NATIVE > /sys/kernel/debug/sched_features
echo 1 > tracing_on
DEVICE
# Repeat the control workload, then save the native trace.
adb shell 'su -c "echo 0 > /sys/kernel/tracing/instances/ems_native_check/tracing_on"'
native_trace=$(mktemp /tmp/ems-native-active.XXXXXX)
adb exec-out 'su -c "cat /sys/kernel/tracing/instances/ems_native_check/trace"' > "$native_trace"
adb shell 'su -c "cat /sys/kernel/tracing/instances/ems_native_check/per_cpu/cpu*/stats"'
rg 'ems_native_wake:|ems_native_ontime:|ems_balance_initiate:|ems_balance_stop:' "$native_trace"
python3 -B scripts/cadenza-ems-balance-trace.py "$control_trace" "$native_trace"
adb shell 'su -c "echo NO_EMS_NATIVE > /sys/kernel/debug/sched_features;
    echo NO_EMS_NATIVE_EFF > /sys/kernel/debug/sched_features;
    echo NO_EMS_BALANCE_SHADOW > /sys/kernel/debug/sched_features;
    rmdir /sys/kernel/tracing/instances/ems_native_check"'
```

Substitute `/sys/kernel/debug/tracing` if that is the mounted tracefs
path. Restore any pre-existing feature choices after the test.
The observer still works in a separate legacy comparison pass.
For focused actual-migration correlation, use the PID-filtering
procedure in the [Stage 3C trace guide](ems-domain-pressure.md).
Without `sched_migrate_task`, unmatched shadow rows are expected.

Start with UI/launcher wakeups, camera capture and GPU/input boost.
Then use matched A55/M3 contention workloads and controlled affinity,
a CFS bandwidth-limited group, frequent fork/exit/exec, ordinary
thermal limits and normal hotplug. Include a bounded RT scheduling
workload and test near priority/CPUpri boundaries, render/audio
latency, and suspend/resume. Confirm no CPU misses affinity or cpuset
requirements and no blocked or unbounded balance retries. Compare
rollback and reactivation while optional work is in flight. Keep
stock frequency limits and all electrical, thermal and OCP
protections throughout. The transitional image keeps native mode
default-off for comparison.

For a focused timed promotion capture, use a sustained fair workload
whose cpuset permits both groups and whose initial CPU is in the slow
group. Correlate the queue and detach records by PID and source.
`phase=queue success=1` means a stop request was accepted.
`phase=detach success=1` means the stopper detached that exact task
for generic attach. Failed or stale requests can have
`phase=detach success=0`. Repeat while toggling the master feature,
with the workload exiting or its permitted mask changing, and during
ordinary hotplug. Use a PID-filtered `sched_migrate_task` capture for
actual moves. On stock DT, `band_stages=0` is expected. Functional band
testing requires a separate device tree with explicit experimental
stages and an opted-in group. No service or band tuning ships with
this change.

## Standalone Note9 test build

The real Kconfig symbols are `CONFIG_SCHED_EMS` and `CONFIG_SCHED_EHMP`.
`EXYNOS_HMP` is a scheduler feature. The tracked
`exynos9810-crownlte_defconfig` remains transitional and
`cadenza.sh` explicitly requires eHMP. Use the same Kbuild targets and
toolchain settings directly in a separate directory. Run from the kernel
source root with Bash. Choose `llvm` or `thinlto`.

```bash
profile=llvm
root=$PWD
clang_bin=${CADENZA_CLANG_BIN:-$HOME/kernels/compiler/clang-23.0.1-r614150/bin}
out=$(mktemp -d "/tmp/cadenza-ems-only-$profile.XXXXXX")
unset MAKEFLAGS MFLAGS GNUMAKEFLAGS KBUILD_SRC KBUILD_EXTMOD KERNELRELEASE KCONFIG_ALLCONFIG
kmake=(make O="$out" ARCH=arm64 ANDROID_MAJOR_VERSION=q PLATFORM_VERSION=13
  CROSS_COMPILE= KCFLAGS="-I$root"
  HOSTCFLAGS="-Wall -Wmissing-prototypes -Wstrict-prototypes -O2 -fomit-frame-pointer -std=gnu89 -fcommon"
  KCONFIG_CONFIG=.config LOCALVERSION="-cadenza-ems-only-$profile"
  LLVM="$clang_bin/" CLANG_TRIPLE=aarch64-linux-gnu- LLVM_IAS=1
  HOSTCC=gcc HOSTCXX=g++)
"${kmake[@]}" exynos9810-crownlte_defconfig
scripts/config --file "$out/.config" --enable SCHED_EMS --disable SCHED_EHMP \
  --disable LOCALVERSION_AUTO --set-str LOCALVERSION ''
if [[ $profile == thinlto ]]; then
  scripts/config --file "$out/.config" --disable LTO_NONE --enable LTO_CLANG
fi
"${kmake[@]}" olddefconfig
grep -E '^(CONFIG_(SCHED_EMS|SCHED_DEBUG|SCHED_USE_FLUID_RT|CGROUP_SCHEDTUNE|ARM_EXYNOS_ACME|EXYNOS_HOTPLUG_GOVERNOR|EXYNOS_ACPM_THERMAL|THERMAL|CRYPTO_FIPS|EXYNOS_FMP_FIPS|LTO_NONE|LTO_CLANG)=|# CONFIG_SCHED_EHMP)' "$out/.config"

# Manual full build after reviewing the generated configuration.
"${kmake[@]}" -j"${JOBS:-$(nproc)}" Image exynos/exynos9810-crownlte_eur_open_26.dtb
printf '%s\n' "$out/arch/arm64/boot/Image" \
  "$out/arch/arm64/boot/dts/exynos/exynos9810-crownlte_eur_open_26.dtb"
```

The only scheduler config delta is eHMP. The device DTB matches the
Cadenza Note9 target. Use the existing device-specific boot image
preparation workflow on the resulting Image and DTB. The command emits
separate artifacts and does not package a boot image. Keep the validated
transitional boot image available for recovery.

## Phase VIII device checks

On the transitional image, run a control pass before enabling native
mode. On the standalone image, expect `native_active=1 ehmp_available=0`
with a ready model after boot, without a feature write. The feature
listing shows the requested state. Use the model header to see actual
ownership. If debugfs is unmounted, mount the existing debugfs filesystem
as root where permitted by the development ROM.

```sh
adb shell 'zcat /proc/config.gz | grep -E "SCHED_EMS|SCHED_EHMP|SCHED_DEBUG|SCHED_USE_FLUID_RT|EXYNOS_HOTPLUG_GOVERNOR|ARM_EXYNOS_ACME|LTO_(NONE|CLANG)"'
adb shell 'su -c "cat /sys/kernel/debug/sched_features; head -8 /sys/kernel/debug/ems/model"'
adb shell 'su -c "cat /sys/kernel/ehmp/global_boost /sys/kernel/ehmp/ensure_perf_cpufreq /sys/kernel/ehmp/kernel_prefer_perf /sys/kernel/ems_lbt_ratios; ls /sys/kernel/ehmp"'
adb shell 'su -c "dmesg" | grep -Ei "EMS:|ACME|BUG:|WARNING:|Oops|watchdog|RCU stall|lockdep"'
adb logcat -b all -d | grep -Ei '(/sys/kernel/ehmp|ensure_perf_cpufreq|kernel_prefer_perf|avc:.*denied)'
adb shell 'su -c "grep -R -n -E "/sys/kernel/ehmp|ensure_perf_cpufreq|kernel_prefer_perf" /init*.rc /system/etc/init /system_ext/etc/init /vendor/etc/init /odm/etc/init /product/etc/init 2>/dev/null"'
```

Static init matches and errors are evidence of consumers. Their absence
does not rule out native binaries or apps. Compare boot logs and
behavior with the same FloydROM release on both configurations.

1. Exercise launcher and scrolling, application install and dex
   compilation, suspend/resume and the pressure-sensitive Home button
   with the screen off and on. Use `adb shell 'su -c "getevent -lp"'` to
   find the relevant input device when diagnosing missing key events.
2. Check camera stills and UHD60 recording. Repeat under normal thermal
   limits and observe online CPU membership with
   `adb shell cat /sys/devices/system/cpu/online`.
3. Add short controlled RT contention and sustained fair load, with
   affinity restricted in one pass and both clusters eligible in the
   next. Exercise normal hotplug and cpuset changes. Use the existing
   focused Ontime trace only if a specific migration needs inspection.
4. For recovery, write `NO_EMS_NATIVE` to
   `/sys/kernel/debug/sched_features`. Transitional builds return to the
   configured legacy dispatcher. Standalone builds return to generic
   scheduling. A reboot restores each build's default. If the device
   cannot boot, restore the saved transitional boot image via the existing
   recovery workflow. Unsupported boot or hardware validation remains a
   reason to keep the transitional fallback.

### Phase VIII correctness review

- The runnable sum is task-local. Fork resets it, and sleep and migration
  reuse CFS's clock and decay, including the backwards-clock guard.
  Dequeue, throttled CFS clocks and cgroup reattachment follow existing
  entity accounting. Exit frees the signal with the task. Migration
  carries common-scale history across clusters. No aggregate running sum
  is charged twice. Runnable history triggers promotion, while running
  demand provides capacity fit. Timed residency counts execution time
  and does not accrue while waiting or suspended.
- Native policy starts after the late-init model checks generic energy
  tables, ACME related masks and CAL OPP data, then release-publishes the
  immutable model. The CPUFreq policy notifier maintains live bounds.
  ACME's own hotplug and PM notifiers and Samsung hotplug's scheduler
  hooks remain independent of eHMP. Temporarily unavailable domains
  cause native candidate rejection. Mandatory affinity, CPU evacuation
  and cpuset rebuilds keep their generic execution paths.
- An accepted stopper request owns its source reservation until callback
  cleanup. Rejected generic and legacy submissions now clear it, and
  rejected legacy requests release their task reference and destination
  marker. Native work also holds a task reference and uses the same
  generic optional stopper. The worker checks active CPUs, domain,
  task membership, bandwidth, affinity, limits and generation before
  detaching. Legacy work checks generation before and after taking the
  destination lock. Work that already passed its final checks may finish.
  Rollback does not reset utilization history.
