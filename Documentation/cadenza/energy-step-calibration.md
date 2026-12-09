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
