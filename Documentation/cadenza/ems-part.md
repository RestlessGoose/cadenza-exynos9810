# Phase XII: Periodic Active Ratio Tracking

Crownlte enables `CONFIG_SCHED_EMS_PART` alongside native EMS and USS/SSE.
PART contributes to schedutil's demand estimate. It leaves EMS placement,
PELT, CPUFreq OPP selection, thermal and QoS policy, and Cadenza's
independent electrical limits in their existing roles.

## Donor and 4.9 integration

The reference is Samsung N975F Android 12 OSRC, Linux 4.14.113,
`kernel/sched/ems/multi_load.c` from the Periodic Active Ratio Tracking
section onward. See `kernel/sched/core.c` for the donor's enqueue,
dequeue, fork and first-tick hooks and
`kernel/sched/cpufreq_schedutil.c:sugov_get_util()` for its only policy
consumer.

PART counts wall-clock time during which a runqueue has runnable work.
It stores ten 8 ms periods in a ring. The incomplete period and each
history entry are fractions of a full period on a 0–1024 scale.
History supplies the last, maximum and average ratios. For recurring
low activity, the donor's estimator groups adjacent windows, ignores
zero pairs, and uses their mean and sample standard deviation.
Schedutil applies one of the six donor policies, with
`MAX_RECENT_LAST` selected initially. The 16 ms new-task boost,
per-group PART limit, idle high-pattern guard, and PELT comparison
retain the donor's precedence.

In 4.9, changes to the effective runnable count catch the zero/nonzero
boundaries for fair, RT and deadline tasks and account for bandwidth
throttling. A scheduler tick can initialize a quiet CPU. There are no
PART timers, CPUIdle callbacks, or forced tick wakeups. Monotonic
time is common across CPUs and excludes system suspend. Reads fold
missed periods into the ring with work bounded by the history length.
Schedutil ages that history and expires boost before evaluating demand.
This corrects stale decisions when NO_HZ delays the next update.
Physical CPU teardown and startup discard prior history and boost under
the runqueue lock. A scheduling-domain rebuild does not reset the tracker.

The N975F consumer combines USS/SSE before comparing PELT to PART.
With Cadenza's calibrated model ready, schedutil converts the combined
fair demand back to its existing per-cluster scale, adds ordinary RT
utilization once, and reuses the existing SchedTune boost. Cadenza's
existing RT adjustment and utilization clamp then run before PART.
Legacy PELT supplies the base when the split model is unavailable or
native EMS is disabled. PART's wall-clock ratios do not inherit frequency
scaling or a class's capacity. Schedutil continues to handle deadline
requests, rate limits, shared-policy selection and driver resolution.

## DT and runtime controls

The donor binding is `/cpus/ems/part/coregroupN`. Number groups in the
order of their first possible logical CPU. Exynos9810 uses the possible
CPUs' MPIDR package affinity, which remains known when a group leader is
offline. Each group accepts the optional u32 percent properties
`active-ratio-limit` and `active-ratio-boost` in 0–100. Unconfigured
groups have both values zero, so their schedutil input is unchanged.
Disabled PART DT nodes are ignored.

The common `arch/arm64/boot/dts/exynos/exynos9810.dts` supplies these
settings under `/cpus/ems/part`. Boards can override individual ratios.
Cortex-A55 uses the donor A55 ratios (43% limit, 42% fork boost).
M3 starts with the donor's highest-capacity-group profile (30% limit,
no fork boost). These are initial donor policy settings. They do not
express an electrical or thermal limit.

The donor controls are under `/sys/kernel/ems/part`. Read `policy_list`
for the indices accepted by `policy`. Ratio writes use `CPU RATIO` in
Q10 units (0–1024) and apply to the CPU's whole group. The
`high_patten_*` and `low_patten_*` names retain Samsung's spelling.
The low-pattern count is bounded by the five history pairs.
`stats` is read-only. It exposes a consistently copied per-CPU history
and advances the copy at read time so a tickless idle CPU shows recent
zero windows. The read does not modify the governor's tracker.

## Verify on device

```sh
adb shell su -c 'zcat /proc/config.gz | grep -E "^CONFIG_SCHED_EMS(_USS_SSE|_PART)?="'
adb shell su -c 'grep -E "^(native_active|split_active)=" /sys/kernel/debug/ems/model'
adb shell su -c 'cat /sys/kernel/ems/part/policy /sys/kernel/ems/part/active_ratio_limit /sys/kernel/ems/part/active_ratio_boost'
adb shell su -c 'cat /sys/devices/system/cpu/online /sys/kernel/ems/part/stats'
adb shell su -c 'for p in /sys/devices/system/cpu/cpufreq/policy*; do cat "$p/scaling_governor" "$p/scaling_max_freq"; done'
```

Expected first-boot values are policy 4, limits 440/307, and boosts 430/0
for A55/M3. Sample `stats` during ordinary activity and after the device
becomes idle. Active CPUs should show nonzero windows, and quiet CPUs
should age toward zero. With a platform-permitted CPU offline/online
cycle, the returning CPU should build a fresh history. The same
capacity and QoS limits should remain visible in CPUFreq before and after.
No changes to the platform's CPU availability controls are required.

Host validation runs with
`python3 -B scripts/cadenza-ems-part-fixture.py` and
`python3 -B scripts/cadenza-ems-fixture.py`. The PART fixture uses actual
history, demand, lifecycle and split-to-legacy conversion code, with
injected time and simulated scheduler state. Full linking and device
behavior require a hardware build and boot.
