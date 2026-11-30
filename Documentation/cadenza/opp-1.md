## Crownlte rev26 M3 598 MHz

`cadenza,extra-low-opp-khz` in the board's `/cpufreq/domain@1` lists
598000 kHz. The inherited 650 MHz minimum remains the
default. On CL1, ACME requires the extra row to be within the selected
CAL range and below the inherited minimum. It requires one exact CAL
rate, one exact nonzero rate/voltage pair in the live ACPM FVMAP snapshot,
and successful PM OPP registration. A missing property keeps the default.
Invalid input or failed admission keeps the default and logs the reason.
An accepted row becomes the Linux CPUFreq minimum and uses the existing
M3-to-MIF DM row for 598 MHz. The CPUFreq maximum, electrical ceilings,
thermal constraints and CAL-selected boot and resume rates retain their
existing definitions.

The revision-26 ECT dump lists 598 MHz in the M3 DVFS table and gives
598/1066/741 MHz as the minimum/boot/resume rates for the M3 MINMAX
versions present in the dump. ECT describes the available levels.
Runtime admission uses the FVMAP rate and voltage exported by this
device's firmware. A successful firmware transition and a matching raw
CAL frequency readback still need device verification.

### EMS calibration

The common EMS DT adds an estimated M3 row of **137275 USS / 124912 SSE
µW**, each calculated from the corresponding 650 MHz row by multiplying
by 598/650 and rounding to the nearest µW. This local extrapolation assumes
constant voltage and effective switching activity. It estimates aggregate
single-worker incremental power. Fixed overhead, voltage variation,
interconnect power and the division between core and shared costs remain
uncertain. The existing provisional core/shared decomposition applies
to the estimated row as well.

The measured/interpolated calibration CSV and existing DT rows retain
their original values. The 2704 MHz and 10000 normalization anchors give
598 MHz capacities of 226 USS and 219 SSE. Legacy EMS maps the new rate
to capacity 226 and interpolates the existing legacy core/shared model.
Both models consume the extra rate only if CPUFreq enumerates it.

### Device verification

```sh
adb shell su -c 'cat /sys/kernel/debug/asv_summary'
adb shell su -c 'dmesg' | awk '
    /dvfs_type :/ { cpu = /dvfs_cpucl[01]/; if (cpu) print }
    cpu && /lv :/ { print }
    /extra OPP|no valid FVMAP pair/ { print }
'
adb shell su -c 'cat /sys/devices/system/cpu/cpufreq/policy4/cpuinfo_min_freq /sys/devices/system/cpu/cpufreq/policy4/scaling_available_frequencies'
adb shell su -c 'cat /sys/kernel/debug/exynos_cpufreq_readback /sys/kernel/debug/cadenza_power_envelope'
adb shell su -c 'cat /sys/kernel/debug/ems/model'
```

`asv_summary` reports the fuse version, the kernel's CAL ECT selector and
the effective CL0/CL1 group numbers. Use the firmware FVMAP pairs in the
boot log to check the voltage table actually provided on the device.
The CAL selector describes the kernel's selection input and does not
identify a private ACPM firmware ASV table. These checks cover both CPU
clusters.

Expect 598000 in the policy4 frequency list and the M3 EMS rows when
admitted. Under ordinary light load, sample `exynos_cpufreq_readback` to
look for `cal_khz=598000` on CPUs 4–7. The `cal_khz` field decodes live
clock registers and reports zero when the cluster is unavailable or the
rate cannot be decoded. `cached_khz` is ACME's cached rate.
The diagnostic uses the same CAL hardware check as CPU startup
validation. It avoids sending an ACPM `FREQ_GET` IPC request, whose
polling timeout may panic on this kernel.
CPUFreq `stats/time_in_state` can show Linux-tracked residency when
available. Review the kernel log for ACPM or ACME transition errors.

See [OPP-2](opp-2.md) for the A55 allowlist and voltage-aware estimates.
