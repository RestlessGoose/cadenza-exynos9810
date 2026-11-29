# Phase XI: Exynos9810 USS/SSE

`CONFIG_SCHED_EMS_USS_SSE` opts into experimental calibrated native EMS.
The crownlte development defconfig enables it. The regular build frontend
uses that defconfig and requires no additional build options. Other
configurations can select it with EMS, arm64 compat exec and PELT.

On a test image with debugfs mounted:

```sh
adb shell su -c 'zcat /proc/config.gz | grep -E "CONFIG_SCHED_EMS|CONFIG_COMPAT="'
adb shell su -c 'cat /sys/kernel/debug/ems/model'
adb shell su -c 'dmesg | grep -i "split calibration"'
```

A matched and enabled model reports `split_active=1 split_fallback=none`.
Each group's `calibrated_opps` compares matched rows with the number of
enumerated CPUFreq OPPs at model initialization. The `uss_max` and
`sse_max` fields are full-reference capacities, with zero indicating
an unavailable value. The enumerated maxima describe the highest OPP
admitted to the model, before runtime policy and QoS restrictions.

On fallback, `split_fallback` gives the first rejection reason and
includes the group and frequency where applicable. Any calibration
failure leaves all groups on the legacy model. A ready split model
reports `native_disabled` after `NO_EMS_NATIVE` on a scheduler-debug
build. This selects generic scheduling while class history continues
to age. Clearing the Kconfig option and booting the resulting image
restores the legacy EMS policy and its original accounting overhead.

## Accounting and classification

The reference is Samsung N975F Android 12 OSRC Linux 4.14.113.
`kernel/sched/ems/multi_load.c` supplies the split running, runnable,
frequency-scaling and class-conversion semantics. The donor's
`kernel/fork.c:copy_mm()` uses the child's memory layout as a proxy for
execution class. Cadenza takes the class from the successful arm64 ELF
personality selection in `arch/arm64/include/asm/elf.h`. AArch64 and kernel
threads use USS. AArch32 uses SSE.

- Fork inherits the ABI class and starts with empty class history. This
  avoids inventing work during the first runnable interval.
- An ABI-changing exec updates the current runqueue clock and the CFS
  entity hierarchy under the existing task/runqueue locking before
  selecting the new class. Pre-exec work stays in its original bucket
  and ages normally. The hook clears the task's Ontime residency.
- Class history uses the existing CFS PELT period boundaries and decay
  table. Running work is funded only for the class of the running
  entity. A task's runnable history also includes runnable waiting time.
  Sleeping ages both buckets without adding work. The existing CFS
  clock handles idle intervals and throttling. CFS groups propagate both
  buckets to the parent. A mixed-class switch closes the running interval
  of any shared CFS ancestor that the fair picker leaves current.
- Native wake dispatch ages an attached blocked task to its source
  CFS queue's last published PELT timestamp. The wakeup path holds
  the task's PI lock and has waited for the previous CPU to finish
  switching out. The update uses the queue that owns the history,
  which can differ from the placement hint. It takes no additional
  runqueue lock and leaves queue averages to their existing owners.
- Attachment, detachment and the source queue's deferred removal
  carry both running buckets. The existing CFS task-group and
  migration paths own those operations. Exit removes the history
  under the same contract. A source queue drains deferred removals in
  pairs; a racing drain takes either both buckets of an entity or neither.
  Generic RT history lacks a class split, so
  entering CFS from RT starts empty class buckets. The generic RT/CFS
  conversion is unchanged.
- CPUFreq publishes a separate current/reference frequency fraction.
  The topology supplies each class's full reference capacity. The
  class PELT signal applies these factors once, leaving policy caps as
  separate reachable-capacity bounds. Hotplug and domain rebuilds use
  existing lifetime rules. There are no task references or policy
  acquisitions in the new per-wakeup calculation.

Generic PELT, capacity, the EAS root-domain latch and schedutil retain
their existing scale. See the native capacity contract below for the
policy conversions.

Each split average publishes both classes through one aligned arm64
word. Wake energy scoring uses one sampled task vector for both the
source deduction and destination addition. Remote load reads remain
approximate across different queues, and destination attachment can
precede the next source drain. Subtraction is saturating, as with core
CFS PELT. The existing affinity, cpuset, CFS bandwidth, hotplug, policy
and root-domain checks still apply.

## Energy estimation

The [calibration ledger](ems-uss-sse-calibration.md) and its CSV preserve
the measured and interpolated provenance. M3 capacity 1024 still refers
to the 2704 MHz calibration point, even with the lower enumerated
CPUFreq maximum. There is no OPP addition or rescaling of the live
reference. Phase XIII-E.2 puts the fixed performance indices and
integer aggregate estimates in `/cpus/ems/calibration` in the common
Exynos9810 DTS. ARM64 topology initialization validates the complete
table and installs the class PELT scales before bringing up secondary
CPUs. Once ACME is ready, EMS checks each live OPP and the observed
topology against that table and admits both groups together. A missing
or invalid DT table selects the legacy model and is reported in
`split_fallback`. A board can override a complete table or group in
the merged DT.

At every live OPP, the estimator divides class work by
that row's class capacity to calculate duty. A mixed core uses both
columns. For an already saturated core, the score caps total duty at
one while preserving the class mix to Q10 precision.

The battery delta for one worker is an aggregate proxy. To make a
provisional multicore comparison, estimate one shared charge from the
legacy dimensionless shared-to-total active cost ratio, multiplied by
the smaller of the two measured or interpolated class totals. Each
class gets the remainder as its core proxy. This constrains estimates
to nonnegative values and preserves each single-worker aggregate.
The shared-domain estimate is charged once, at the sum of the core
duties capped at one. Neither proxy is a separately measured rail
cost. An additive legacy cost in the battery-delta unit would double
count unknown shared work. Idle and leakage charge cannot be calibrated
from the paired deltas, so the split scorer uses incremental active
costs and applies the existing migration margin to their comparable
whole-system sums. This may change placement and hysteresis relative to
the legacy scorer. The estimate needs device validation and does not
bound real multicore power.

The N975F `kernel/sched/ems/energy.c:calculate_energy()` motivates
class-specific duty and OPP selection. Its `unsigned int` accumulator
is too narrow for the µW-derived input weights. This implementation
uses 64-bit arithmetic for capacity products, costs and signed
deltas. The two clusters contain at most four modeled cores each.
With Q10 duty and the size of the input table values, all products and
whole-model sums are well within signed 64-bit range.

## Native capacity contract

The group's full reference capacity defines the units of PELT history
and nominal performance-group ordering. The reference stays fixed
when CPUFreq or QoS caps a cluster. The highest admitted model row
from the CPUFreq policy and PM QoS snapshot supplies its reachable
capacity. OPP bounds use the same ACME/DM-compatible range resolver
for both legacy and calibrated models.

The reachable row defines the USS/SSE ratio for fit and occupancy.
An SSE sample converts to USS units by multiplying by the row's
USS capacity and dividing by its SSE capacity, rounding demand up.
Energy scoring retains the two demand buckets and checks their
combined duty against each candidate OPP. For fair admission,
subtract RT PELT and DL bandwidth from reachable capacity with
saturation. RT PELT already includes frequency and generic CPU
capacity scaling. DL `avg_bw` uses Q20 system bandwidth
(`kernel/sched/core.c:to_ratio()`), reduced to Q10 using a fixed
divisor. Both reservations convert from generic to EMS units through
the ratio of full reference capacities. The resulting fair budget
compares with CFS demand alone. RT demand also contributes once to
the energy score as a USS activity proxy. DL bandwidth reserves
capacity and supplies no measured energy demand.

LBT uses the reachable and reserved capacities for its existing local
and cross-group predicates respectively. Process-band occupancy uses
the fair budget. Ontime tracks runnable demand against the reachable
ceiling for promotion, revalidates destination fit against its fair
budget, and evaluates demotion with separate source and destination
budgets. Performance preference converts capacity after reservations
using the active image's class when ranking performance. Legacy
absolute DT service thresholds retain their original units.

FluidRT compares split-aware fair occupancy and reachable capacity
inside the CPUpri result, with RT demand and DL bandwidth on the same
axis. It preserves the legacy RT boost threshold and strictly
lower-priority victim admission. If the capacity sample is missing,
native wake and RT searches skip that candidate, optional Ontime
demotion leaves the decision to the generic balancer, and LBT does
not suppress balancing. No extra runqueue lock is taken by the EMS
readers. Frequency bounds are rechecked where candidates are accepted;
load and reservation samples can still change remotely.

## Donor utilization estimation

The N975F carries a generic estimate in `kernel/sched/fair.c`
(`util_est_enqueue()`, `util_est_dequeue()`) and an EMS estimate in
`kernel/sched/ems/multi_load.c` (`enqueue_multi_load()`,
`dequeue_multi_load()`, `cfs_se_util_change_multi_load()`). EMS uses
a per-task last completed activation sample and a one-quarter-weight
EWMA. `UTIL_EST` controls the queue accounting and the SchedTune
`util_est_en` property controls per-task learning and usage. It maintains
separate root CFS queue totals for the two classes. The estimate uses
running PELT. Dequeue subtracts the queued contribution and learns a
sample on sleep after PELT changed during the activation.
`ml_task_util_est()`, `ml_cpu_util_wake()` and
`ml_task_attached_cpu_util()` fold the estimate into placement; donor
energy, bands, service placement, LBT and schedutil also use those
signals directly or via `ml_cpu_util()`.

A Cadenza port needs to save the exact queued contribution and its
class until removal. A task can change its ABI at exec and can move
between SchedTune groups while queued. Recomputing a deduction from the
current class, current PELT or a newly changed opt-in value can leave
stale demand behind. Define how exec closes the previous activation
and how bandwidth throttling affects estimates visible in ancestors.
Keep historical PELT in its original classes. Maintain separate
per-class estimates or explicitly reset the estimator on ABI
transitions; either choice needs fork, migration, exit, reclassification
and throttle coverage.

Estimation should provide a floor on the corresponding observed demand
after wake-source subtraction, with comparable capacity units at the
destination. Cadenza's generic PELT and schedutil still use the legacy
scale, so passing split values to those consumers requires an explicit
conversion. Keep PART and RT reservations distinct from fair estimates.
The estimate and SchedTune ABI are deferred in Phase XIII-B.

## Validation scope

`python3 -B scripts/cadenza-ems-fixture.py` runs the existing EMS
fixtures and the Phase XI class fixture. The latter compiles the actual
class PELT helpers, model validation, and energy estimator. It checks
pure and mixed histories, exec ageing, migration transfer and exit
subtraction, pure and mixed energy, undersized OPPs, shared charging,
overflow beyond a 32-bit score, and all-or-legacy model publication.
Phase XIII-B also exercises the real PELT update with a frozen CFS
bandwidth clock, long sleep and an injected race between deferred removal
and drain. Kernel call-site checks cover the connection to lifecycle
hooks. Host tests do not run the full kernel scheduler or assert
hardware timing.

Phase XIII-C covers the capped OPP row's mixed-class ratio, combined
RT/DL reservations, saturating capacity, CPUpri victim arithmetic and
Ontime's source-contention escape. The expanded probe compiles and
partially links the fair and RT schedulers with native EMS, including
ThinLTO materialization. LLVM probes also cover legacy EMS accounting
and the EMS-disabled configuration.

Targeted arm64 Clang 23 LLVM and ThinLTO probes covered the touched
scheduler, ELF, topology and CPUFreq objects. Relocatable linking
materialized ThinLTO objects. Additional probes covered legacy EMS,
EMS disabled, and tracing and scheduler debugging disabled. There was
no full link or device run. Test an opt-in image through repeated
native/compat exec transitions, task fork/exit and cgroup migration,
CPU hotplug and suspend/resume before considering a broader rollout.
