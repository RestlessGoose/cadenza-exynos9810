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
  buckets to the parent.
- Attachment, detachment and the source queue's deferred removal
  carry both running buckets. The existing CFS task-group and
  migration paths own those operations. Exit removes the history
  under the same contract. Generic RT history lacks a class split, so
  entering CFS from RT starts empty class buckets. The generic RT/CFS
  conversion is unchanged.
- CPUFreq publishes a separate current/reference frequency fraction.
  The topology supplies each class's full reference capacity. The
  class PELT signal applies these factors once, leaving policy caps as
  separate reachable-capacity bounds. Hotplug and domain rebuilds use
  existing lifetime rules. There are no task references or policy
  acquisitions in the new per-wakeup calculation.

Generic PELT, capacity, the EAS root-domain latch and schedutil retain
their existing scale. The calibrated axis is used by EMS. Each
candidate converts mixed history to USS-equivalent work using that
destination group's class ratio. Reachable capacity comes from the live
compatible OPP table. The scheduler's reservation fraction applies to
that reachable cap. Generic RT demand is translated once from legacy
units where included in wakeup fit and energy. Optional balance pressure
and process bands convert cached capacity to the same scale as their
split utilization. Ontime uses calibrated runnable history and
distinct source/destination conversions for demotion. Performance
ranking uses the active image's class. Legacy absolute DT service
thresholds keep their original units. Fluid RT and generic priority
and eligibility rules retain their existing inputs.

Remote load reads remain approximate scheduler snapshots. The
existing affinity, cpuset, CFS bandwidth, hotplug, policy and
root-domain revalidation still applies. The extra task history remains
local to the original task and the CFS queues that account for it.

## Energy estimation

The [calibration ledger](ems-uss-sse-calibration.md) and its CSV preserve
the measured and interpolated provenance. M3 capacity 1024 still refers
to the 2704 MHz calibration point, even with the lower enumerated
CPUFreq maximum. There is no OPP addition or rescaling of the live
reference. At every live OPP, the estimator divides class work by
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

## Validation scope

`python3 -B scripts/cadenza-ems-fixture.py` runs the existing EMS
fixtures and the Phase XI class fixture. The latter compiles the actual
class PELT helpers, model validation, and energy estimator. It checks
pure and mixed histories, exec ageing, migration transfer and exit
subtraction, pure and mixed energy, undersized OPPs, shared charging,
overflow beyond a 32-bit score, and all-or-legacy model publication.
Kernel call-site checks cover the connection to lifecycle hooks. Host
tests do not run the full kernel scheduler or assert hardware timing.

Targeted arm64 Clang 23 LLVM and ThinLTO probes covered the touched
scheduler, ELF, topology and CPUFreq objects. Relocatable linking
materialized ThinLTO objects. Additional probes covered legacy EMS,
EMS disabled, and tracing and scheduler debugging disabled. There was
no full link or device run. Test an opt-in image through repeated
native/compat exec transitions, task fork/exit and cgroup migration,
CPU hotplug and suspend/resume before considering a broader rollout.
