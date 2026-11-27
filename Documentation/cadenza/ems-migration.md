# EMS Stage 3A migration and load balancing

> Historical stage record. For current activation, build and device
> instructions, see [native EMS](ems-native.md).


Stage 3A observes capacity coverage for the already-selected task and CPU
in the generic fair active-balance stopper. It makes no migration or
wakeup decision. The Exynos9810 legacy model remains the capacity source.
The audit starts at Cadenza `826744a419da`. The primary donor is Samsung
N975F Android 12 OSRC Linux 4.14.113 under
`SM-N975F_EUR_12_Opensource/Kernel`. References below are paths within the
respective trees.

See the [Stage 3B assessment](ems-balance-assessment.md) for the hardware
results, expanded trace and current compilation status.

## Cadenza execution and decision points

| Path | Source and ownership | Relationship to EMS wakeup placement |
| --- | --- | --- |
| Periodic fair balancing | Generic tick invokes `fair.c:trigger_load_balance()`, which raises `SCHED_SOFTIRQ` when due and skips a NULL domain. `run_rebalance_domains()` handles pending remote nohz idle balance before `rebalance_domains()` traverses RCU-protected `SD_LOAD_BALANCE` domains. Intervals, serialization, balance owner, weighted group/rq statistics, runnable imbalance, bounded detach batches and pinned retries are generic machinery. | A later pull can move a task placed by EMS, even within one performance group. The earlier wake result is not a reservation. |
| Newly idle | `fair.c:pick_next_task_fair()` invokes `idle_balance()` when looking for runnable work. It drops the local rq lock, updates blocked averages, searches eligible `SD_BALANCE_NEWIDLE` domains and measures a search budget against predicted idle time. It reacquires the lock and checks for newly enqueued work or higher classes. The non-EAS early return additionally uses `rd->overload` and migration cost. | New-idle pulls can run shortly after another CPU's wakeup choice. Wakeup, newly idle and periodic paths share balancing infrastructure but their latency and imbalance goals differ. |
| nohz idle balancing | `nohz_kick_needed()`, `nohz_balancer_kick()` and `nohz_idle_balance()` serve idle CPUs with stopped ticks. Kicks use runnable pressure, EAS overutilization and misfit signals, reduced capacity and asymmetry. `nohz_balance_enter_idle()` also updates Samsung hotplug load. | Extra balance opportunities may change later residency. Keep generic remote idle housekeeping even if migration policy changes. |
| Cross-group gate | `fair.c:find_busiest_group()` gathers group statistics, then uses `ehmp.c:ehmp_trigger_lb()` under the `EXYNOS_HMP` feature. The current gate uses the first CPU in the selected busiest scheduling group. eHMP tests the source's `sd_ea` scheduling-group mask, bottom overutilization for same-group balance and root-domain top overutilization across groups. Without the eHMP branch the Android EAS gate uses `energy_aware() && !rd->overutilized`. | eHMP still admits or blocks pulls for EMS-placed workloads. An isolated, inactive or policy-capped representative cannot stand for all CPUs of a physical group. Any replacement must start from actual balance participants and domain masks. |
| Capacity and overload | Android EAS plus Samsung adjustments in `fair.c:__task_fits()`, `task_fits_max()`, `task_tick_fair()`, `update_sg_lb_stats()`, `update_sd_lb_stats()`, and `calculate_imbalance()` use effective capacity, SchedTune demand, capacity margin and misfit/group types. Misfit influences busiest-group choice and imbalance when a better group fits. A tick or lower-domain pass can set `rd->overutilized`; the top-level scan recalculates it and separately updates `rd->overload`. `ehmp.c:cpu_overutilized()` uses a configured top threshold or the fair effective-capacity test. The crownlte top ratio is disabled, falling back to the fair formula; the bottom ratio is 35%. | These shared signals also gate EMS wakeup placement. Replacing the producers or their scope would affect wakeup dispatch and needs its own review. |
| Task migration eligibility | `fair.c:can_migrate_task()` runs under source rq lock. Capacity downmigration can be rejected by SchedTune `prefer_perf` or eHMP `ontime_can_migration()` with `CONFIG_CGROUP_SCHEDTUNE`. The Ontime helper can release its task flag as a side effect. Generic checks then cover hierarchical CFS bandwidth, affinity, running tasks, cache locality and balance-failure exemptions; pinning can retry another CPU in the destination group. `detach_tasks()` also checks weighted load, imbalance and migration budget. | An EMS wake decision grants no later eligibility. Keep source locking, hierarchy throttling and the effective task mask. A diagnostic must never repeat `can_migrate_task()` or Ontime's mutating release check. |
| Generic active balance | `fair.c:need_active_balance()` first handles asym packing for new-idle; the eHMP feature selects `exynos_need_active_balance()` for capacity asymmetry, source CFS count, global boost, overutilization and balance failures. `load_balance()` reserves `active_balance`/ `push_cpu` under the source lock and queues `active_load_balance_cpu_stop()`. The stopper validates source and a spanning balance domain, then invokes `detach_one_task()`; the selected task still passes generic eligibility. | The trigger uses runqueue/domain statistics, so the task selected in the stopper can differ from the earlier current task. A capacity recommendation needs a task observed at the stopper, not a saved pointer to the earlier current task. |
| Migration execution and accounting | `detach_task()` marks `TASK_ON_RQ_MIGRATING`, deactivates, takes the existing ordered rq pair for `set_task_cpu()`, then drops the pair. `attach_task()` activates under destination lock. `core.c:task_rq_lock()` and the migrating state serialize concurrent task operations. `set_task_cpu()` calls the class migration callback; `fair.c:migrate_task_rq_fair()` handles CFS load attachment/history and wake-specific bookkeeping. Existing `update_capacity_of()` can request a source OPP update after detaches. | Capacity observations must not re-age, transfer or subtract source PELT. Actual accounting remains part of execution. |
| eHMP Ontime push | `run_rebalance_domains()` independently calls `ehmp.c:ontime_migration()` after ordinary balance. A trylocked global pass uses `sd_ea` and active CPUs to pick heavy or VIP tasks and a target; source rq lock, a task reference, Ontime flags and the shared `active_balance` flag reserve separate per-CPU stopper work. `ontime_migration_cpu_stop()` rechecks state and task rq, takes the ordered rq pair, finds a spanning destination domain under RCU, then moves the exact task if still eligible to that vendor path. Its local execution checks and policy flags differ from the fair stopper. | This can redirect a task selected by either wakeup policy. Ontime also constrains ordinary downmigration and can override or bypass EMS during wakeup. Default crownlte thresholds use separate Ontime runnable accounting. A replacement must transfer trigger, wake control and retention ownership coherently and leave only one runnable-task push mechanism for that policy. |
| Boosting and prefer-idle | `ehmp.c:exynos_select_cpu()`, `find_boost_target()`, `find_prefer_idle_target()` and `ontime_wakeup()` order signed SchedTune, global boost, prefer-idle, synchronous wakeup, energy choice and Ontime. `tune.c` owns SchedTune cgroup settings and kernel priority requests. Fair downmigration uses prefer-perf; prefer-idle is primarily a placement policy. | Stage 2 active EMS supplies eligible ordinary energy choices through the existing dispatcher only. Preserve all control contracts independently of who provides the energy choice. |
| RT and deadline | `rt.c:select_task_rq_rt_fluid()` and `find_lowest_rq_fluid()` include `ehmp.c:exynos_select_cpu_rt()` for vendor idle/boost selection; generic RT and deadline push/pull, priority/bandwidth constraints and class execution remain separate. RT PELT and DL bandwidth reserve fair capacity. | Ordinary migration can see capacity loss or new higher-class work after a fair wake. Neither the fair wake selector nor the Stage 3A observation owns those classes. |
| Affinity, cpusets and hotplug evacuation | `core.c:sched_setaffinity()` uses cpuset masks with recheck; the affinity/exec stopper `migration_cpu_stop()`, `move_queued_task()`, `select_fallback_rq()` and `migrate_tasks()` handle required moves. `sched_cpu_activate()`/`sched_cpu_deactivate()` update active state, synchronize RCU and rebuild cpuset domains. `partition_sched_domains()`, `rq_attach_root()` and `update_top_cache_domain()` give rq/domain and `sd_ea` lifetimes and omit isolated CPUs from default balancing partitions. NUMA hooks are generic and NUMA is off on crownlte. | These required migrations and eligibility changes may supersede either placement policy. Physical CPU groups alone do not identify eligible members. Neither a wake decision nor a policy fit test may block evacuation. |
| Samsung hotplug and electrical limits | `task_tick_fair()` and nohz idle entry call `exynos_hpgov_update_rq_load()`; the driver uses CFS samples, capped capacity and independent heavy/idle policy thresholds. `sched_cpu_deactivate()` and driver maximum-frequency updates call `exynos_hpgov_update_cpu_capacity()`, which follows the active M3 `sd_ea` under RCU and updates the relevant group. `get_hpgov_maxfreq()`, the policy notifier and `exynos_hpgov_validate_scale()` in the ACME transition path protect the core-count frequency envelope. | Different core counts can change both available CPUs and M3 capacity. A migration decision does not authorize CPU onlining, an OPP or an electrical state. Keep these hooks until a separately reviewed driver owns workload and envelope functions. |
| Thermal, QoS and frequency capacity | `drivers/cpufreq/cpufreq.c:scale_freq_capacity()` and `arch/arm64/kernel/topology.c:scale_cpu_capacity()` distinguish current/policy-max and policy-max/hardware-max. Fair rq capacities incorporate the latter and RT/DL; `capacity_curr_of()` adds current/policy-max. ACME, DM, CPU cooling and PM QoS resolve driver-supported OPPs. Existing `ems/model.c` publishes immutable groups and coherent policy min/max; `ems/energy.c:ems_group_range()` intersects policy and QoS with CAL-backed rows. | A previously fitting placement can lose available headroom when limits change. Do not derive capacity from current clock alone or multiply a capped capacity by the maximum-frequency scale again. See [capacity audit](ems-freqbench.md). |

The supported crownlte configuration enables `SCHED_EHMP`, `SCHED_EMS`,
SchedTune, CFS bandwidth, Fluid RT, energy-aware default, MC topology
and nohz idle. `EMS_ACTIVE` is runtime opt-in. `sd_ea` is a pointer to
an energy-aware scheduling domain, `rd` owns root pressure and capacity
state, and the immutable EMS groups are physical CPUFreq groups. None of
those three objects is a substitute for another. Passive migration, both
stopper paths and core/cpuset evacuation can all change residency after
wakeup. A trace of `sched_migrate_task` may also represent wakeup CPU
assignment; it needs context to attribute a fair balance move.

## N975F donor comparison

| Donor source | Mechanism and adaptation |
| --- | --- |
| `kernel/sched/fair.c:can_migrate_task()` (around 8630), `detach_tasks()` (around 8730), `load_balance()` and `active_load_balance_cpu_stop()` | Retains generic balance traversal, affinity, throttling, running-task rejection and stopper execution. Calls Ontime checks and selects task lists by utilization class. Keep Cadenza's 4.9 lock and rq API. Its single CFS list is sufficient for a one-signal policy. |
| `kernel/sched/ems/load_balance.c:lb_need_active_balance()`, `lb_prefer_cfs_tasks()`, `lb_check_priority()` | Donor active-balance trigger shares the outline of Cadenza's Samsung hook. The donor uses capacity for the current task's USS/SSE class, domain-level LBT overutilization, global boost, and the retry threshold. Split task lists require donor task classification and load tracking; do not port them for an active-balance comparison. The sufficiency of the source's current-task signal versus the stopper's actual task is a separate policy question. |
| `kernel/sched/ems/load_balance.c:lbt_overutilized()`, `update_lbt_overutil()`, `parse_lbt_overutil()` and donor `fair.c:sd_overutilized()`, `update_sd_lb_stats()`, `find_busiest_group()` | Thresholds and overutilization live at each sched-domain level, with propagation to a parent. Idle/nohz/periodic paths consume those level flags; the busiest-group gate tests that domain, not a first-CPU eHMP proxy. Adapting this needs level lifetimes, a single producer/reset protocol and new consumer semantics. Donor `kernel/sched/ems/lbt.c` is also present in the snapshot, but `kernel/sched/ems/Makefile` links the LBT code in `load_balance.o`. |
| Donor `fair.c:update_misfit_status()`, group misfit handling and asym capacity flags | The donor uses the newer misfit-load and asymmetric-capacity machinery rather than Cadenza's Boolean rq misfit throughout. It affects new-idle cost, busiest group/source selection and imbalance. A wholesale fair.c backport would introduce those dependencies and risk losing Cadenza stable and vendor fixes. |
| `kernel/sched/ems/ontime.c:ontime_select_fit_cpus()`, `ontime_select_target_cpu()` | Per-coregroup lower/upper runnable boundaries select stay or promotion groups. Candidate selection prefers appropriate idle CPUs, applies capacity-relative coverage on busy targets, and compares donor energy across group representatives. Stage 3A adapts only the capacity-coverage principle at an existing target, using live reachable capacity and Cadenza PELT. It does not import the donor percentage, idle preference or energy comparison. |
| `kernel/sched/ems/ontime.c:ontime_migration()`, `ontime_migration_cpu_stop()`, `ontime_can_migration()`, `ontime_task_wakeup()` | The donor controls its own stopper for selected tasks and has a matching wakeup entry. It allows same-group and upward moves for participating tasks, then gates downward moves by runnable lower boundary and a busy-source coverage/relative task-size exception. Cadenza instead has Ontime migration time, absolute thresholds and mutable retention flags. Treat these as one policy lifecycle when replacing them. |
| `kernel/sched/ems/multi_load.c:ml_task_runnable()`, `ml_cpu_util_wake()`, `ml_task_attached_cpu_util()`, and `kernel/sched/tune.c:schedtune_ontime_en()` | Capacity and runnable/active utilization use donor USS/SSE and additional SchedTune membership. Those APIs and numbers do not map directly to Cadenza's PELT history, SchedTune ABI or electrical limits. Cadenza can retain the existing PELT/RT signals and SchedTune inputs; a new Ontime ABI is a separate decision. |
| `kernel/sched/ems/core.c:exynos_wakeup_balance()`, `energy.c:select_eco_cpu()`, `band.c`, `pcf.c`, `service.c`, and donor FRT | Placement dispatch, service/band masks and boost policies add platform constraints independent of generic migration execution. FRT has its own donor data. None is a prerequisite to a bounded generic stopper observation. |

Donor `arch/arm64/boot/dts/exynos/exynos9825.dts` has two physical
cluster nodes and three performance coregroups (0–3, 4–5, 6–7).
Its `ems/ontime`, `ems/lbt` and `ems/frt` nodes encode those groups and
level-specific percentages. Crownlte's actual validated model has two
CPUFreq groups (0–3 and 4–7). Policy must discover eligible members from
runtime masks and the Cadenza topology and frequency model, even when
an anchor CPU is offline. The donor supplies structure and provenance,
with no numeric thresholds imported.

## Policy ownership and sequence

- **Eligibility and execution** remain generic. Affinity and cpusets,
  active/online constraints, scheduling-domain membership, bandwidth,
  running state and required migration are independent of the platform's
  preference. Generic fair owns rq locks, task state, stopper scheduling,
  runnable bookkeeping, clock updates, balance limits and retries.
- **EMS** should eventually supply platform-specific fit, domain pressure
  and queued-work migration preference at explicit decision points.
  A policy result can defer an optional balance with appropriate
  starvation escape; it cannot override generic validation. Each
  decision point should have one active platform policy.
- **Thermal, QoS, CAL/ACPM and electrical enforcement** own permitted
  operating bounds. **CPU hotplug** owns the online lifecycle and
  evacuations, with Samsung's current governor still owning workload-based
  core-count policy as well as its existing frequency-envelope hooks.
  The future power-envelope driver is an independent review and does not
  follow from EMS taking migration-policy ownership.

| Order | Independent review boundary and rollback |
| --- | --- |
| 3A | Observe destination coverage for the single already-selected generic stopper task. Establish reason/eligibility telemetry and measured event volume under both wakeup settings. Runtime feature off restores the dormant path; no actual policy changes occur. |
| Next review | Compare the eHMP active trigger and donor active trigger semantics with actual stopper observations. Define how much apparent no-fit comes from transient pressure and reservations. If adopting a first active policy, use one explicitly opt-in hook only for optional active balancing. Specify conservative fallback for unavailable data, safe escape for imbalance retries and misfit, and when eligibility is revalidated. Preserve the existing stopper API. |
| Domain pressure | Extract a single owner for overutilization and the eHMP load-balance gate. Compare existing eHMP/Android EAS signals against any donor-inspired per-domain signal in shadow first. Exercise topology rebuild, rapidly changing caps, idle pulls, workload spreading and missed-balance/starvation behavior. Retain old producers/consumers until replacement semantics are agreed together. |
| Ontime | Compare the current task classification and retention rules with a PELT-based policy using observed eligible groups. Separate wake overrides, demotion permission and proactive promotion in the interface, then replace their owner coherently. Keep SchedTune prefer-perf and existing cgroup contracts. Reuse generic stopper machinery where it can preserve task identity and required revalidation. Do not run two active push policies. |
| Retire eHMP adapters | Move remaining boost/prefer-idle/performance, initial-util, wake fallback and Fluid RT services behind their respective owners, preserving behavior first. Replace direct eHMP-owned `sd_ea` helpers or expose neutral topology information needed by hotplug. Remove eHMP only after its callers are gone and both Kconfig/build profiles and device stress tests pass. Pre-existing eHMP-disabled stub mismatch needs repair here or as a prerequisite. |
| Separate power work | Replace or reorganize the hotplug load-driven policy and electrical-envelope owner separately, retaining CPUFreq/thermal safety and CPU evacuation tests. Keep capacity/energy recalibration independently gated by Stage 2E follow-up measurements. |

## Stage 3A observation contract

`kernel/sched/fair.c:detach_one_task()` is called only by the generic
fair active-balance stopper. After `can_migrate_task()` passes and
immediately before the existing detach, it may call
`kernel/sched/ems/migration.c:ems_observe_active_balance()`. This is a
single-target accept/decline comparison. It looks at one candidate per
successful generic stopper selection. Dead ends, rejected candidates,
ordinary passive detaches, and Ontime's separate stopper do not emit
this event. The observation does not call task migration eligibility a
second time or touch its flags, clocks, stats, or queues. In particular
CFS throttle and Ontime eligibility are inherited from that single
generic check. This sampling does not measure the volume of missed
opportunities when no task is selected.

- Both `EMS_BALANCE_SHADOW` and the trace event listener must be on.
  The feature defaults off and is independent of `EMS_ACTIVE` and
  `EMS_SHADOW`. Tracing alone cannot trigger evaluation. Builds
  without EMS, eHMP, scheduler debug or tracing contain no hook.
- The caller still holds the source rq lock with IRQs disabled and a
  stopper-local RCU read section covering the domain. The task pointer,
  task rq, queued/running state and allowed mask are sampled under that
  lock, with no task reference retained. The throttled pair was tested
  at generic eligibility. Destination activity, online status, root
  domain and spanning-domain membership are checked before and after
  the model/QoS read, without taking its lock.
- Capacity uses the destination CPU's real policy range, PM QoS and
  highest allowed mapped OPP from the existing immutable model. The
  destination itself provides the policy snapshot even if its group's
  first CPU is offline. Fair capacity is the fresh ceiling multiplied
  by `min(effective, orig) / orig`, rounded down. The helper is the
  same arithmetic used by EMS wakeup placement. The queued CFS task
  is still attached to the source, so the comparison adds its unboosted
  PELT only to destination demand. Test CFS plus task against fair
  capacity and CFS plus RT plus task against the OPP ceiling. Both
  require strictly positive remaining headroom. No source utilization
  subtraction, energy comparison, PELT update or migration hysteresis
  is performed in this context.
- Remote CFS/RT, rq capacity and idle state are independent lockless
  samples, not a transaction. Rq capacity may lag thermal changes;
  affinity/domain checks and policy/QoS re-reads catch observable
  changes but cannot establish future eligibility or detect change
  and restoration between reads. Destination CFS throttle can
  change after generic eligibility. The root overutilized flag
  describes the sampled root domain. It informs trace interpretation
  and does not override a fit result.
- No additional locks, allocation, CPUFreq policy acquisition, rq or
  task walking, or scheduler-policy writes. The observer looks up one
  group and one bounded OPP list. A feature transition may allow an
  in-flight sample to finish. The next statements in the stopper
  still use the original target and task regardless of the sample.

## Device validation

Use a dedicated trace instance on a rooted development build. Verify
debugfs and tracefs are mounted. The commands below use
`/sys/kernel/tracing`; substitute `/sys/kernel/debug/tracing` if needed.
Leave the existing wakeup features in their chosen state for the first
capture.

```sh
adb shell 'su -c "cat /sys/kernel/debug/sched_features"'
adb shell 'su -c "
    mkdir /sys/kernel/tracing/instances/ems_stage3a &&
    cd /sys/kernel/tracing/instances/ems_stage3a &&
    echo 0 > tracing_on &&
    echo 2048 > buffer_size_kb &&
    echo 1 > events/ems_migration/ems_balance_shadow/enable &&
    echo 1 > events/sched/sched_migrate_task/enable &&
    echo 1 > events/sched/sched_wakeup/enable &&
    echo 1 > tracing_on"'
```

With only the listener registered, briefly exercise the same workloads
and verify there are no `ems_balance_shadow` events. Then enable the
feature and repeat the captures.

```sh
adb shell 'su -c "echo EMS_BALANCE_SHADOW > /sys/kernel/debug/sched_features"'
# Run the selected workload and then stop and save the capture.
adb shell 'su -c "echo 0 > /sys/kernel/tracing/instances/ems_stage3a/tracing_on"'
trace_file=$(mktemp /tmp/ems-stage3a.XXXXXX)
adb exec-out 'su -c "cat /sys/kernel/tracing/instances/ems_stage3a/trace"' > "$trace_file"
adb shell 'su -c "cat /sys/kernel/tracing/instances/ems_stage3a/per_cpu/cpu*/stats"'
rg 'ems_balance_shadow:|sched_migrate_task:|sched_wakeup:' "$trace_file"
adb shell 'su -c "
    echo NO_EMS_BALANCE_SHADOW > /sys/kernel/debug/sched_features &&
    rmdir /sys/kernel/tracing/instances/ems_stage3a"'
```

Use short repeated runs with foreground interaction plus pinned light
background workers. Use masks within one group and masks allowing both
groups, an already-busy destination, and restricted task affinities or
a bandwidth-limited cgroup. Repeat with supported thermal/QoS caps
and normal hotplug events within the existing envelope. The observer
only emits if there is a successful generic active-stop selection, so
a short UI trace or deliberately rejected affinity/throttle alone may
produce no records. Repeat with `EMS_ACTIVE` off and on as documented in
[Stage 2B](ems-active.md), preserving and restoring the original
feature settings. The migration observer does not need the wakeup
comparison enabled. For attribution, correlate wakeup and migration by
PID, source, destination and timestamp; optional `sched_switch` or
existing wakeup-active tracing helps distinguish an enqueue from
subsequent execution. Keep captures short or check per-CPU overruns
before interpreting missing events.

`scheduler_dst` is the existing stopper's pending detach target.
`shadow_dst` is that target if the comparison fits, or −1 when it
declines. It never names an executed migration. Compare a following
`sched_migrate_task` with the same PID/source/destination for execution.
The event reports eligibility, domain level, same-group and idle
status when sampled, reachable ceiling, fair capacity, CFS/RT/task
demand, and a reason. Fields from later stages of a declined
sample can be zero because they were not collected. `no_fit` alone
does not imply an invalid generic migration. Use repeated traces to
estimate selection disagreement and compare wake-to-later-move
patterns before proposing a change to active balancing.

## Host validation scope

Run `python3 -B scripts/cadenza-ems-fixture.py` for the existing OPP and
wakeup dispatch fixtures and the added queued-state, affinity, hotplug,
domain, capacity and advisory-overutilization cases. The fixture also
checks the placement of the hook after the existing migration gate.
Throttling and wakeup interactions in a live stopper are hardware
validation items.

Targeted Clang 23 object probes use saved LLVM and ThinLTO command lines
with temporary config-header and output overlays. Enabled `fair.o`,
`core.o`, `placement.o` and `migration.o` compiled in both profiles.
`fair.o` and `core.o` also compiled with EMS disabled and with tracing
disabled. Symbol inspection verified the observer reference is absent
from the disabled `fair.o` probes. Additional baseline limitations
found in unsupported experimental configurations were the conflicting
eHMP-disabled `exynos_select_cpu()` stubs in `include/linux/ehmp.h`
and the scheduler-debug-disabled `dirty_sched_domain_sysctl()`
argument mismatch in `kernel/sched/sched.h` / `core.c`. They are
independent of the observer. No full link or device run was performed.
