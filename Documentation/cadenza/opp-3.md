## Crownlte rev26 A55 1950 and 2002 MHz

The board's `/cpufreq/domain@0` lists 1950000 and 2002000 kHz in
`cadenza,extra-high-opp-khz`. The CL0-only property uses the same
ordered cells and exact CAL/FVMAP checks as the low-rate allowlist.
Its entries must be above the original ACME maximum and at or below
the accounting reference. Each must have one exact CAL LUT row, one
unique nonzero FVMAP voltage at that rate, and successful PM OPP
registration. The CPUFreq maximum is the highest admitted rate.
If both entries fail, it remains 1794 MHz. Independent low-rate
admission and the M3 domain retain their existing rules.

The Note9 ECT dump contains both A55 rates in DVFS and ASV. Its CL0
MINMAX rows still select 455–1794 MHz with 1053 MHz for boot and resume.
ACME uses the same CAL boot and resume values and keeps the 1794 MHz
ceiling during its initial boot QoS window. The normal runtime policy
continues to apply thermal and QoS limits. The CL0-to-MIF performance
table now explicitly requests 845 MHz at 2002 MHz, extending the
existing 1690/1794/1950 MHz plateau. This covers a gap in the
original DT table, whose lookup returns no vote above its highest
row. The Note9 ECT has no CL0 MINLOCK guidance domain.

### Frequency reference and estimated costs

The common CL0 `cadenza,capacity-ref-khz` and its EMS calibration
`reference-khz` are both 2002000 kHz. This fixed reference corresponds
to the top row of the legacy and split curves. It also applies when
zero or one of the optional high rates is admitted. Generic frequency
scaling uses the current rate divided by policy maximum, paired with
maximum-frequency capacity scaling relative to the fixed reference.
Split PELT uses current frequency relative to the fixed reference.
The scheduler's existing fixed-point rounding still applies.

The M3 anchor stays at 2704 MHz and index 10000. Values in the
USS/SSE capacity columns of existing rows are preserved because their
rates and the A55 indices of 5496 and 5510 are preserved. The legacy
anchor uses 221 capacity at 2002 MHz, the closest integer extension
of 198 at 1794 MHz. Mapping the existing A55 OPPs against this anchor
preserves their legacy capacity values.

For each row, scale the 1794 MHz cost by the frequency ratio and the
mean of the squared voltage ratio across all 16 groups in the Note9
ECT A55 ASV v5 table. The combined factors are 1.269166613 at
1950 MHz and 1.389925119 at 2002 MHz. Round up the legacy relative
costs and round the split single-worker aggregate costs to the nearest
µW. The shared fraction in the split model still comes from the paired
legacy curves. These extrapolations carry uncertainty about activity,
leakage and shared or interconnect power. Live per-device FVMAP data
supplies actual OPP voltages.

| Rate | Legacy capacity | Legacy core / shared cost | USS / SSE capacity | Estimated USS / SSE aggregate power |
|---|---:|---:|---:|---:|
| 1950 MHz | 215 | 318 / 74 | 405 / 406 | 172340 / 158342 µW |
| 2002 MHz | 221 | 348 / 81 | 416 / 417 | 188738 / 173408 µW |

### Existing thermal behavior for hardware qualification

The ECT LITTLE 20–75 °C cooling row still caps at 1950 MHz. A 2002 MHz
entry in `cpuinfo_max_freq` or `scaling_available_frequencies` indicates
successful enumeration. It can remain unreachable while the cooling
vote is active. If firmware admits 2002 but omits 1950, the Exynos
cooling lookup returns an invalid intermediate level and the OF
thermal binding selects its strongest available cooling state for that
row. This conservative fallback can be more restrictive.

```sh
adb shell su -c 'cat /sys/devices/system/cpu/cpufreq/policy0/cpuinfo_max_freq /sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq /sys/devices/system/cpu/cpufreq/policy0/scaling_available_frequencies'
adb shell su -c 'cat /sys/kernel/debug/asv_summary /sys/kernel/debug/exynos_cpufreq_readback /sys/kernel/debug/ems/model'
adb shell su -c 'dmesg' | grep -E 'extra OPP|valid FVMAP pair|Parsed From ECT|acpm.*(fail|timeout)'
```

Compare the CL0 FVMAP pairs using the [OPP-1 commands](opp-1.md).
Check the fixed 2002000 kHz reference, the admitted rows, and
1053000 kHz boot and resume fields. Repeat after normal suspend and
resume. Compare `cal_khz` and CPUFreq residency under normal workloads
with the effective maximum and active thermal constraints.

### Separate TMU consumer override design

A later, separately qualified board opt-in can be consumed in
`drivers/thermal/samsung/exynos_tmu.c:exynos_tmu_parse_ect()`, in
the AP_THERMAL path before copying the selected range's frequency to
`__tz->tbps[i].value`. Scope it to the rev26 LITTLE TMU node and
require the exact original 20–75 °C, 1950000 kHz, SW-trip 0, flag 0 row
plus an admitted replacement OPP. Leave the original ECT value in effect
if the zone, range, OPP or input is mismatched. The higher-temperature
cooling rows, trip temperatures and hotplug flags, hardware thresholds,
and other thermal or QoS providers retain their authority. OPP-3 does
not install that override or alter TMU bindings.
