# Cadenza native EMS implementation and parity ledger

The native mode is an experimental functional port for crownlte's
Exynos9810. With `EMS_NATIVE` enabled and the model available, it owns
fair wakeup policy, optional balancing pressure and active initiation,
Ontime wake promotion and balancing demotion, and Fluid RT target
ranking. Generic fair and RT still own eligibility, locks, bookkeeping,
execution, and mandatory moves. The legacy scheduler remains the
default and the fallback when the master mode is off or unready.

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
| **USS/SSE and blocked/runnable accounting**. `multi_load.c:update_multi_load()`, `init_multi_load()`, `attach_entity_multi_load()`, `detach_entity_multi_load()`, `remove_entity_multi_load()`, `apply_removed_multi_load()`, `update_tg_multi_load()`, `ml_cpu_util_wake()` and `ml_task_attached_cpu_util()`; donor fair calls the accounting hooks. `kernel/fork.c:copy_process()` initializes SSE and `copy_mm()` classifies from mmap base. Donor carries separate group/CPU state, task lists and util_est. | Essential inputs provided through one existing PELT signal. Actual dual-signal parity is deferred. Cadenza lacks per-class Exynos9810 capacities/costs and a validated classification across fork/exec, thread clones and compatibility execution. A second array by itself would silently disagree on ownership, cgroup hierarchy and frequency demand. Policy uses fair/RT signals already maintained at the original attach, detach, exit and migration sites. |
| **Initial utilization**. `init_util.c:exynos_init_entity_util_avg()`, `base_cfs_rq_util[_multi_load]()`, `base_inherit_parent_util[_multi_load]()`, `initial_util_type` and `initial_util_ratio`. | Optional tuning and accounting policy. Retained existing Cadenza post-init PELT and the existing legacy initializer when compiled. Native wakeup declines ordinary zero-demand energy selection. No donor initialization percentages or alternate class initializers are introduced. |
| **LBT/domain pressure**. `load_balance.c:init_lbt()`, `parse_lbt_overutil()`, `update_lbt_overutil()`, `lbt_overutilized()`. Donor `fair.c:update_overutilized_status()`, `set_sd_overutilized()`, `update_sd_lb_stats()` and `find_busiest_group()` share pressure across a domain and promote selected observations to parents. | Essential functional equivalent, scan-local in Cadenza. Native uses the already computed busiest group and its actual participating CPUs. It does not use CPU0, a representative CPU, or donor arrays indexed by domain depth. Inner-domain 35% is the existing crownlte bottom ratio; cross-group pressure uses the current fair margin and effective capacity. The existing root latch remains the only persistent pressure state for wakeup and nohz. Full donor per-level shared state is deferred. Cadenza only attaches `sched_domain_shared` at cache-sharing levels, and its current retries can scan reduced masks. A persistent replacement needs topology-owned allocations and a complete-scan/partial-scan producer contract. |
| **Passive/active balancing and eligibility**. Donor `fair.c:can_migrate_task()`, `find_busiest_group()`, `find_busiest_queue()`, `need_active_balance()`; `ems/load_balance.c:lb_need_active_balance()`, `lb_add_cfs_task()`, `lb_prefer_cfs_tasks()`, `lb_check_priority()`. | Essential. Native gate and initiation replace eHMP policy when active. Generic scheduling still owns weighted imbalance, active reservations, CPU stopper work, affinity and throttle checks. Explicit misfit initiation is adapted to Cadenza's Boolean marker and group classification. Donor USS/SSE split lists, newer generic misfit task load and a standalone targeted Ontime execution path are not imported. |
| **Ontime**. `ontime.c:ontime_select_fit_cpus()`, `ontime_select_target_cpu()`, `ontime_task_wakeup()`, `ontime_can_migration()`, `ontime_migration()`, `ontime_migration_cpu_stop()`, `init_ontime()`; donor tune supplies `schedtune_ontime_en()`. | Essential. Native has wake promotion, downmigration protection with donor-style contention escape, and cross-group active initiation for generic misfit. Generic fair picks the queued task, so this is not donor task-specific timed promotion. Native uses one demand signal and hardware groups with source/destination capacity thresholds, avoiding task-residency flags or a second private stopper. Donor per-cgroup enabling, runnable bands and timed residency are parity gaps. |
| **Wake dispatcher and proper CPU**. `core.c:exynos_wakeup_balance()`, `select_proper_cpu()`, `sync_entity_load_avg()` interaction, `eff_mode` and `sched_topology` sysfs. | Essential. Native takes ordinary wakes at `fair.c:select_task_rq_fair()` and leaves fork/exec to generic fair. It has a spare-capacity fallback and returns to generic fair for missing/invalid snapshots or no fit. Cadenza cannot call the donor 4.14 PELT synchronizer on the 4.9 accounting path. |
| **Task preferences**. `pcf.c:select_perf_cpu()`, `st_addon.c:prefer_perf_cpu()`, `prefer_idle_cpu()`, `energy.c:select_eff_cpu()` and `select_best_cpu()`. | Implemented with reachable capacity and actual affine/online fitting candidates. Performance uses available fair capacity; idle chooses the lowest fitting performance group and prefers an idle CPU within it. Energy-first mode uses the existing CAL model and hysteresis rather than the donor's per-class efficiency ratio. The donor sync choice remains a hint inside the ordinary native flow. |
| **SchedTune, userspace, service and global boosts**. `kernel/sched/tune.c`, `service.c:kpp_request()`, `build_prefer_cpus()`, `select_service_cpu()`, `global_boost.c`. | Essential normal ABI retained. Input/UFC prefer-perf requests and the GPU/camera/Argos global boost registry now work independently of legacy scheduling policy. Optional native service masks use existing SchedTune levels with normal/light/heavy rules. Rules are absent on shipped Exynos9810 DTs. Donor service SSE thresholds, request-object KPP ABI and writable per-service tuning are deferred. Signed boost has native preference meaning, with actual PELT demand unchanged. |
| **Process bands**. `band.c:alloc_bands()`, `newbie_join_band()`, `sync_band()`, `update_band()`, `band_play_cpu()`, `band_schedule`; `core.c` new task hook, `tune.c` cgroup attach hooks, `kernel/exit.c` leave. | Optional and deferred. No equivalent stock Cadenza band ABI or masks. Requires consistent thread-group/cgroup membership, RCU lifetime across wake/fork/exit, and an output mask intersected with per-task affinity and active domains. Copying donor process grouping alone would introduce stale membership and a new userspace-dependent policy without Exynos9810 policy data. |
| **Fluid RT**. Donor `kernel/sched/rt.c:frt_find_prefer_cpu()`, `find_lowest_rq_fluid()`, `frt_cpu_util_wake()`, `frt_parse_dt()`; per-group `coverage-ratio` and `active-ratio`, and `frt_disable_cpufreq`. | Native CPUpri-constrained ranker implemented. It prefers idle, then capacity preference and spare capacity. Unavailable/no-fit estimates go to the generic RT priority/cache order. No new RT victim override, active-domain mask tracking, or governor bypass. The existing legacy FRT still serves legacy mode. |
| **Frequency governor and PART**. Donor `multi_load.c:update_cpu_active_ratio()`, `part_cpu_active_ratio()`, `init_part()`; `kernel/sched/cpufreq_schedutil.c:sugov_get_util()` and `ems/freqvar_tune.c` bind multi-load/PART and FRT requests to frequency requests. | Hardware-specific coupled policies deferred. Cadenza keeps schedutil, freqvar, CFS and RT accounting as the one production frequency input. Donor `freqvar-tune`, PART sysfs/history or util_est would change demand semantics for all policies and require an independent coordinated test. |
| **Hotplug and topology lifecycle**. Donor per-domain state follows the scheduler topology and ACME-backed performance groups. Donor sched-group and FRT lists are constructed from three service/performance groups. | Exynos9810-specific. Use actual validated groups, scheduler active/online masks and root/domain RCU lifetimes. Keep Samsung workload hotplug and its cap/validation interfaces, ACME/DM, QoS, FIPS and thermal/OCP unchanged. |
| **Tunables**. Donor `core.c:init_sysfs()`, LBT, Ontime, band, service, init-util, PART and FRT attributes; `include/trace/events/ems.h`. | Existing Cadenza sysfs and Stage 2/3 tracing retained. Added two runtime scheduler feature flags, native wake attribution, and read-only model diagnostics for native Ontime/service data. No duplicate donor sysfs policy hierarchy. |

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
3. `fair.c:update_sg_lb_stats()` records an EMS pressure sample in the
   scan's group statistics. It shares the scan and balance masks with
   generic group selection. A domain local to one physical group uses
   the original-capacity bottom threshold. Across groups, compare
   capped CFS+RT against effective capacity and the existing 125%
   margin. Missing capacity permits an attempt. The chosen group
   must have pressure or a generic overload, misfit, affinity-imbalance,
   asymmetric-packing, or retry escape. The result controls the existing
   optional balance pass. No pressure is written to a new latch.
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
   optional work still goes through generic affinity, bandwidth, and
   running-task checks. This is separate from hotplug/affinity
   evacuation, which never consults the guard.
6. Native RT runs inside the generic CPUpri result mask. It checks
   active/online, affinity and shared root; uses policy-scaled cached
   original capacity with DL reservation and CFS+RT demand; and falls
   back to existing priority/cache ordering if no estimate fits.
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
→ performance request (SchedTune positive boost, prefer-perf, or the
shared global boost registry) → valid synchronous wake hint → optional
energy-first preference → native prefer-idle → ordinary energy selection
→ most available spare capacity for known demand → generic fair fallback.
Energy-first and ordinary energy use the same validated CAL evaluator
and are evaluated at most once on that wake. Negative signed boost
asks for energy first, then a fitting low-capacity/idle preference when
energy declines. It does not rescale physical demand. Existing signed
eHMP payoff remains the fallback behavior when native mode is off.
Root overutilization suppresses energy scoring. A model that never
publishes leaves the previous scheduler in control.

### Optional DT data and feature switches

`CONFIG_SCHED_EMS` remains on in the shipped configurations. Native
mode uses the 4.9 fair scheduler, so Kconfig excludes the alternative
`SCHED_HMP` core/fair objects. `CONFIG_SCHED_DEBUG` is required for
runtime feature selection. A configured model with WALT runtime
utilization in use does not enter native mode.

| Control | Meaning |
| --- | --- |
| `EMS_NATIVE` | Enable native fair, optional balance and RT policy as a unit once the CAL/PELT model is ready. Default off. A disabled or unready feature retains the old behavior. The Stage 2 `EMS_ACTIVE` bit is consulted only by the legacy fair dispatcher. In native mode generic fair handles a declined native wake or fork/exec; it does not run eHMP's wake preferences for those calls. |
| `EMS_NATIVE_EFF` | Try energy before prefer-idle on native wakes. Default off. Ignored outside native mode. `ENERGY_AWARE` still determines eligibility for energy scoring. |
| `EMS_ACTIVE`, `EMS_SHADOW` | Existing Stage 2 legacy-side placement and comparison. Their defaults and control names remain unchanged. |
| `EMS_BALANCE_SHADOW` | Retains Stage 3A/B destination and Stage 3C initiation/stopper traces with independent listeners, including when eHMP is disabled. Native misfit can produce the new `ems_misfit` initiation reason. |
| `/sys/kernel/debug/ems/model` | Ready/error, group/OPP table, validated Ontime percentages and service-rule count. |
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

Disabling `EMS_NATIVE` restores policy selection for subsequent
calls. An in-flight generic balance pass/RT selection can finish.
The legacy Ontime work generator is bypassed in native mode and
its callback handles pre-switch queued work through the existing
cleanup path if it sees native mode before moving. Legacy accounting
continues when configured, and old Ontime markers and runqueue
history are not rewound. This is policy rollback, with no promise of
reinstating identical prior task residency or utilization history.

## Remaining eHMP dependencies and blockers

- `kernel/sched/ehmp.c`, `CONFIG_SCHED_EHMP`, `EXYNOS_HMP`,
  `include/linux/ehmp.h`, `include/trace/events/ehmp.h`, and the
  `/cpus/ehmp`/legacy sysfs tunables remain because the legacy
  dispatcher is the supported fallback. Legacy `init_entity_util_avg`,
  root-pressure top override and SchedTune group-balancing preferences
  still exist. The old private Ontime worker and legacy FRT functions
  remain compiled in the fallback configuration.
- `drivers/cpufreq/exynos-ufc.c` and `include/linux/input/input.h` use
  the SchedTune prefer-perf provider. Camera FIMC/IS, GPU devfreq and
  Argos clients include `linux/ehmp.h` or issue the global boost requests.
  The global registry and second-capacity helper moved to
  `kernel/sched/platform_boost.c`, retaining the call ABI, boot boost,
  and existing eHMP sysfs attribute. The header and legacy
  `/sys/kernel/ehmp/ensure_perf` ACME PM QoS panel still need an ABI
  decision before deleting eHMP. Retain driver requests even in an
  eHMP-free configuration.
- Samsung hotplug still consumes the energy-related `sd_ea` topology
  and scheduler capacity callbacks. Those are shared infrastructure
  and must survive any eHMP removal. Do not remove camera, GPU, RT,
  hotplug or frequency hooks merely because their historical names
  contain eHMP.
- Split accounting, persistent topology-aware shared pressure and
  donor task-specific timed Ontime are still open. Put measured common
  capacity ranges and an agreed USS/SSE classification first if split
  accounting is required. For persistent pressure, specify rebuild
  ownership and full/partial scan semantics before switching nohz,
  placement and balance readers. A task-specific Ontime target would
  need a generic work item contract with rq/task ref ownership,
  cancel/drain semantics and a bounded fallback. A process-band
  implementation needs Android-level membership/masks with a safe
  attach/fork/exit lifecycle. Donor PART, per-class frequency hints,
  and RT victim/availability domains are separate larger changes.
- A partial eHMP-disabled scheduler link resolves the moved platform
  symbols and native paths. Boot, policy equivalence and whole-kernel
  linkage with `SCHED_EHMP=n` still need validation before that becomes
  a supported configuration or removes the fallback.

## Validation and controlled device test

Host fixtures cover the previous Stage 2/3 tests and the native
single-signal arithmetic, saturated subtraction, RT/DL reservation,
legacy scale bounds, Ontime wake/demotion thresholds, overlap
with source pressure, local/cross-domain LBT, misfit on an active
target, unknown/zero demand, retry escape, and actual fair dispatch
with readiness, feature transitions and unavailable policies.
Prior fixtures exercise affinity/stale eligibility and reserved
capacity. Real task exit, cpuset rebuild, CPU hotplug, CFS throttle
and migration races still require hardware stressing.

```sh
python3 -B scripts/cadenza-ems-fixture.py
git diff --check
```

Targeted Clang 23 LLVM and ThinLTO probes used disposable path and
configuration overlays on existing command files. Enabled scheduler,
model, service, placement, energy, RT, SchedTune, boost and tracing
objects compiled. Independent EMS-disabled, eHMP-disabled,
tracing-disabled and scheduler-debug-disabled probes compiled for
the applicable objects. LLD ARM64 `-r` materialized 16 ThinLTO
objects with eHMP and 13 without eHMP. The checked placement,
RT, model and boost symbols resolved within these groups. These
are partial scheduler links. Full linking with both standard build
profiles, boot and on-device stress have not been performed.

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
rg 'ems_native_wake:|ems_balance_initiate:|ems_balance_stop:' "$native_trace"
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
protections throughout. New policy remains default-off pending
complete device testing.
