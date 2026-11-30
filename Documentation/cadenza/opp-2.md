## Crownlte rev26 A55 208 and 299 MHz

This records the OPP-2 configuration. [OPP-3](opp-3.md) extends the
A55 range and updates the frequency reference without changing the
208 or 299 MHz energy rows or absolute EMS capacities.

The board's `/cpufreq/domain@0` opts into 208000 and 299000 kHz using
`cadenza,extra-low-opp-khz`. This property takes a strictly increasing
list of nonzero rates in kHz. Each rate must be below the normal ACME
floor, at or below the existing maximum, appear exactly once in the
CAL LUT, have a unique nonzero voltage at that exact rate in the
firmware FVMAP, and register successfully as a PM OPP. Entries whose
admission fails are skipped individually. An absent or malformed list
or a list with no admissible entries retains the 455 MHz floor.
The CL0 board exception extends the ACME floor below the selected
CAL MINMAX range. CL1 retains its OPP-1 CAL range requirement.

The Note9 ECT dump lists both low rates in the DVFS and ASV tables.
MINMAX selects 455–1794 MHz for CL0 and 1053 MHz for both boot and
resume. ACME still obtains these boot and resume rates from CAL.
Its A55 frequency-invariance reference stays at 1794 MHz. CPUFreq and
split EMS frequency scales are 118/1024 and 170/1024 at the two low
rates when the policy maximum is 1794 MHz.

The explicit CL0-to-MIF performance table gives both new rows the
same zero minimum vote as 455 MHz. This leaves other MIF requests
in effect. The Note9 dump has no CL0 ECT MINLOCK domain. On firmware
that supplies one, ACME prefers an exact MINLOCK row and otherwise
reuses the previous floor's vote for the additional rates. DM omits
rejected rows when an extension is admitted.

### Estimated energy rows

For each curve, scale the 455 MHz cost by `f / 455 MHz` and by the
arithmetic mean of `(V(f, group) / V(455 MHz, group))²` across the 16
groups in the Note9 ECT A55 ASV v5 table. Both low rates share the
same voltage row, so their voltage factor is 0.909430489. Round
legacy relative costs up and the split aggregate costs to the nearest
µW. The same dynamic-power proxy is applied to the legacy shared
curve and the split aggregate. These are model estimates, with
uncertainty in voltage, activity, leakage and shared or interconnect
power. Admission uses the live per-device FVMAP voltage.

| A55 rate | Legacy capacity | Legacy core / shared relative costs | USS / SSE capacity | USS / SSE aggregate µW |
|---|---:|---:|---:|---:|
| 208 MHz | 22 | 10 / 1 | 43 / 43 | 5655 / 5997 |
| 299 MHz | 33 | 14 / 1 | 62 / 62 | 8129 / 8620 |

The legacy maximum stays at 198. The split normalization remains
2704 MHz at index 10000, with A55 indices 5496 and 5510. Existing
calibrated capacities and power rows are preserved.

### Device verification

Use the ASV, FVMAP and CAL readback commands from [OPP-1](opp-1.md).
Check the CL0 records and policy0 after boot.

```sh
adb shell su -c 'cat /sys/devices/system/cpu/cpufreq/policy0/cpuinfo_min_freq /sys/devices/system/cpu/cpufreq/policy0/cpuinfo_max_freq /sys/devices/system/cpu/cpufreq/policy0/scaling_available_frequencies'
adb shell su -c 'cat /sys/kernel/debug/exynos_cpufreq_readback /sys/kernel/debug/ems/model'
```

Check for the applicable low rates, a 1794000 kHz maximum, and 1053000
kHz boot and resume fields. Confirm actual operation via `cal_khz` or
CPUFreq residency during normal light load and repeat the diagnostic
after suspend and resume. Check the log for ACME or ACPM transition
errors. These host-side checks do not establish firmware admission
at runtime.
