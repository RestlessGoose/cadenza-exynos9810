# Energy Step measured-headroom calibration

On an ARM64 debugfs build, Energy Step exposes
`/sys/kernel/debug/energy_step_m3_measured_headroom` (root read/write) after
initializing the Exynos 9810 M3 policy. With debugfs already mounted:

```sh
cat /sys/kernel/debug/energy_step_m3_measured_headroom
printf '20\n' > /sys/kernel/debug/energy_step_m3_measured_headroom
```

Valid values are `15`, `20` and `25` in decimal, with an optional trailing
newline. Each policy starts at 25%. The A55 policy is fixed at 25%. A write
takes effect at the next normal Energy Step evaluation and does not force
work on an idle policy. The M3 value survives governor stop/start on the
same policy allocation and late energy-model adoption. Exiting Energy Step
or recreating its policy allocation resets the next instance to 25%. The
debugfs file returns ENODEV while Energy Step has no M3 policy. There is no
persistent setting.

This setting controls the measured fair-plus-RT demand margin before branch
selection and SchedTune boost. It leaves the separate I/O allowance and the
4 ms cadence and OPP-distance delays unchanged. Calibrated and generic
fallback demand both use their own policy capacity units.

## Step recurrence and patient mode

The same ARM64 debugfs build exposes these root read/write controls for
Exynos 9810:

| Debugfs filename | Values | Default |
| --- | --- | --- |
| `energy_step_a55_step_divisor` | 4, 5, 6, 8 | 4 |
| `energy_step_m3_step_divisor` | 4, 5, 6, 8 | 4 |
| `energy_step_a55_patient_windows` | 0, 1, 2 | 0 |
| `energy_step_m3_patient_windows` | 0, 1, 2 | 0 |

Each accepts one decimal digit with an optional trailing newline. Controls
remain independent between policy domains. They apply to the calibrated
recurrence and have no effect on generic fallback selection. A value set
before model adoption is used when the calibrated model becomes available.
As with the headroom control, settings survive stop/start on the same
allocation. Exiting the governor or recreating the policy resets defaults.
Files return ENODEV while their policy has no Energy Step allocation.

The divisor sets the per-step increment from the fixed span between the
lowest and highest admitted USS core power proxies. Temporary frequency
constraints limit eligible rows without changing that span. When the
increment or eligible rows change, a recalculation of the same completed
PART generation uses its original input. The patient gate changes only
whether the cached recurrence result contributes to the final request. It
does not reset the recurrence. Setting 0 disables qualification. Settings
1 and 2 require every inspected completed 8 ms PART window to exceed
950/1024 activity. A partial first window can qualify if its measured
occupancy exceeds that threshold. Measured demand, PART and fork forecasts,
I/O boost and deadline urgency retain their existing behavior.

Changing either recurrence control withdraws a queued target and schedules
a single recheck through the existing deferred backend if calibrated
samples are available. A driver call already submitted can finish. The
next resolver reconciles against the latest settings and applied rate using
the existing cadence and distance postponement.

For checkpoint #13, restore the baseline after each trial and vary one
control on one cluster. Compare M3 divisor 6 against 4 first. Use 5 to
bracket a measurable difference or 8 to test a stronger change. On A55,
compare 6 against 4 if step votes frequently win. Test patient 1 against 0
only if the trace shows recurrence-driven spikes in intermittent activity.
Test 2 separately if 1 preserves frame and wake latency. Keep the measured
margin at 25% for recurrence trials. Use the existing wake, governor and
applied-frequency traces in short matched captures. Compare frame and wake
latency, sustained throughput, frequency residency and energy with tracing
disabled for the endurance runs.
