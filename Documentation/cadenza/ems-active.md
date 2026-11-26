# EMS Stage 2B active fair wakeup placement

`EMS_ACTIVE` defaults to off. It uses the existing Stage 2A model,
CAL-backed OPP mapping, ranking, and Samsung N975F OSRC 4.14.113
whole-system migration margin. `EMS_SHADOW` remains an independent
default-off comparison feature. When both are enabled, active mode owns
the ordinary energy branch, including its fallbacks and ontime bypass.
It does one EMS evaluation at most and does not generate a shadow
comparison for those wakeups. Active mode works with tracing disabled.
Disabling the feature returns subsequent wakeups to the old dispatcher;
an evaluation already in progress may finish.

## Dispatcher and concurrency

With active mode off, eHMP still validates its domain, checks existing
boost triggers, honors an eligible synchronous wake, and handles
prefer-idle. If it reaches the energy-aware branch on a non-overutilized
root domain, it selects the eHMP candidate. The normal ontime pass
then handles that candidate. Shadow mode can compare a surviving eHMP
energy candidate after ontime. Sync wakes that return early skip
ontime as before. The fair dispatcher handles an unsuccessful eHMP
result using its original domain and wake-affinity paths.

With active mode on, the new hook runs at that energy-aware branch for
ordinary fair wakeups without synchronous, boost, or prefer-idle
requests. Both positive and negative SchedTune values use eHMP because
both can change its payoff. The existing fork and exec paths remain in
place. EMS can
return a CPU directly only on the same side-effect-free branch of
`ontime_wakeup()` that returns its argument unchanged: `NOT_ONTIME`
and ontime load at or below the up threshold.

Ontime can set or clear per-task classification based on the target
CPU. For tasks already subject to ontime or above its up threshold,
the dispatcher keeps the original eHMP choice and runs ontime once.
If ontime becomes relevant during an EMS evaluation, the dispatcher
discards that EMS candidate and runs the same eHMP-plus-ontime path.
The original path also runs on a missing model, zero task utilization,
a required limit failure, no fitting CPU, or invalidated snapshots.
A successful EMS choice avoids the entire eHMP energy computation.
Fluid RT, fair load balancing, and migration retain their existing
handlers.

The wakeup caller holds `p->pi_lock` with IRQs disabled, so task
affinity stays stable through CPU selection. The eHMP dispatcher
holds RCU across domain use. The model is immutable and lives for the
kernel lifetime. EMS checks active and online status, effective
affinity and the eHMP domain span, common root-domain membership
and absence of overutilization, CFS throttling, fair capacity after
RT and DL reservations, and CFS plus RT demand. The selected CPU
and its bounds are rechecked before returning. Model policy and QoS
readouts remain lockless estimates, and independent changes can
occur after a sample. There are no extra runqueue locks, allocations,
or sleeping calls.

The scheduler core still checks online status and allowed affinity
before enqueue and performs its existing generic fallback if needed.
The hotplug path clears the active bit then waits for RCU and
preemption-disabled users before teardown. An inactive CPU seen by the
EMS destination check sends the wakeup through eHMP. The final CPU
in a diagnostic is the eHMP dispatcher's return, before the normal
fair and core fallback checks.

## Controlled validation on device

Use a test kernel and a root shell. Confirm that both features are
off at boot and inspect the model before comparing placements.

```sh
adb shell 'su -c "sh -s"' <<'DEVICE'
set -e
D=/sys/kernel/debug
mountpoint -q "$D" || mount -t debugfs debugfs "$D"
cat "$D/sched_features"
cat "$D/ems/model"
for p in /sys/devices/system/cpu/cpufreq/policy*; do
    printf '\n%s\n' "$p"
    cat "$p/related_cpus" "$p/scaling_available_frequencies" \
        "$p/scaling_min_freq" "$p/scaling_max_freq" "$p/scaling_governor"
done
DEVICE
```

Check that the model is ready, the groups match the policies, and the
mapped hardware OPPs, including M3 1690000 and 1794000 kHz, match the
reported CPUFreq table. Confirm `NO_EMS_ACTIVE` before starting.
Run the same short UI workload with active off and on using this
dedicated trace instance. The first call starts the eHMP baseline.

```sh
adb shell 'su -c "sh -s"' <<'DEVICE'
set -e
D=/sys/kernel/debug
T=$D/tracing
[ -d "$T/instances" ] || T=/sys/kernel/tracing
I=$T/instances/ems-stage2b
mkdir -p "$I"
echo NO_EMS_ACTIVE > "$D/sched_features"
echo NO_EMS_SHADOW > "$D/sched_features"
echo 0 > "$I/tracing_on"
echo 0 > "$I/events/enable"
echo mono > "$I/trace_clock"
: > "$I/trace"
for ev in ems/ems_active_choice ems/ems_energy_timing ems/ems_shadow_limits \
          sched/sched_wakeup sched/sched_migrate_task; do
    echo 1 > "$I/events/$ev/enable"
done
echo 1 > "$I/tracing_on"
DEVICE
```

Run the workload, collect the baseline, and start the active capture.

```sh
adb shell 'su -c "sh -s"' > ems-stage2b-ehmp.trace <<'DEVICE'
set -e
T=/sys/kernel/debug/tracing
[ -d "$T/instances" ] || T=/sys/kernel/tracing
I=$T/instances/ems-stage2b
echo 0 > "$I/tracing_on"
cat "$I/trace"
: > "$I/trace"
DEVICE
adb shell 'su -c "sh -s"' <<'DEVICE'
set -e
D=/sys/kernel/debug
T=$D/tracing
[ -d "$T/instances" ] || T=/sys/kernel/tracing
echo EMS_ACTIVE > "$D/sched_features"
echo 1 > "$T/instances/ems-stage2b/tracing_on"
DEVICE
```

Repeat the workload. Disable active EMS before collecting its capture.

```sh
adb shell 'su -c "sh -s"' > ems-stage2b-active.trace <<'DEVICE'
set -e
D=/sys/kernel/debug
T=$D/tracing
[ -d "$T/instances" ] || T=/sys/kernel/tracing
I=$T/instances/ems-stage2b
echo NO_EMS_ACTIVE > "$D/sched_features"
echo 0 > "$I/tracing_on"
cat "$I/trace"
echo 0 > "$I/events/enable"
DEVICE
```

`ems_active_choice` reports the raw best, hysteresis-adjusted EMS CPU,
any eHMP fallback candidate, and the dispatcher CPU. A CPU of -1
marks an absent candidate or a dispatcher fallback to fair policy.
`outcome=accepted` has no eHMP candidate. `ontime_bypass` has no EMS
evaluation. `ontime_override_fallback` records a newly applicable
ontime policy. `declined_fallback` reports the Stage 2A numeric reason
(1 absent model, 2 zero utilization, 3 unsupported accounting,
4 throttled source, 5 unavailable limits, 6 no eligible CPU,
7 no fitting CPU, 8 changed snapshot). `invalid_fallback` marks a
post-selection validity failure. Correlate PID and timestamp with
`sched_wakeup` and `sched_migrate_task` for the enqueue CPU.

Compare `ems_energy_timing` paths `ehmp` and `active` across the two
runs and count `ehmp_fallback` separately. The active interval includes
selection and its destination check. The eHMP interval covers the
original energy selector. Neither interval includes ontime execution or
trace emission. For the fallback cost, account for both measurements
when both occurred. Check for lost entries.

With the trace events disabled, toggle active mode through
`echo EMS_ACTIVE > /sys/kernel/debug/sched_features` and
`echo NO_EMS_ACTIVE > /sys/kernel/debug/sched_features` as root.
Repeat a brief workload and confirm rollback without reboot. Use
affinity-restricted workloads, normal hotplug with offline siblings,
and thermal/QoS stress before longer active testing.

Run `python3 scripts/cadenza-ems-fixture.py` on the host for the
existing energy cases and dispatcher control-flow checks. These fixtures
do not establish hardware placement or wakeup latency.
