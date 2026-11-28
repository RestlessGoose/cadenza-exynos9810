# PE3C DTS-driven M3 envelope

Cadenza keeps the PE2 CPU availability policy. Normal operation has all
eight CPUs online. The electrical provider selects ceilings by protected
physical M3 count, including pending CPU-up reservations. Ordinary
governors remain subordinate to the electrical, policy, thermal, QoS and
DM constraints. There is no workload or timed hotplug boost policy.
Pragmatica remains separate.

[PE3D](power-envelope-pe3d.md) compares CrownTrail's sampled workload
limits with this physical-count envelope and documents ACME request clipping.

## Device-tree properties

The optional properties belong to the M3 ACME domain at
`/cpufreq/domain@1`, identified by `PM_QOS_CLUSTER1_FREQ_MAX`.
`arch/arm64/boot/dts/exynos/exynos9810-cadenza-m3-envelope.dtsi`
provides the common configuration. Only
`exynos9810-crownlte_eur_open_26.dts` includes it. A board can override
individual properties in its own exact ACME node. Earlier crownlte
revisions 17, 18, 19, 21, 23, 24 and 25 keep their existing policy.

| Property | Format | Rev-26 development value |
| --- | --- | --- |
| `cadenza,opp-max-khz` | One nonzero 32-bit frequency cell in kHz | `<2314000>` |
| `cadenza,protected-m3-ceilings-khz` | Exactly four nonzero 32-bit frequency cells in kHz, ordered for one through four protected M3s | `<2314000 2106000 2106000 2002000>` |

Admission requires the existing experimental Kconfig selection, the
recognized rev-26 DT and legacy ACME policy values, an exact live OPP
for the configured maximum, all four nominal OPPs, and the 1794000 kHz
fallback OPP. The four entries must be non-increasing and within the
hard maximum. The existing DT and CAL bounds still apply. Malformed or
missing data, unsupported revision and missing OPPs select the
conservative count policy and retain the legacy static ACME guard.

The hard cap applies independently of the experimental selection on a
DT that supplies it. With a valid cap and a missing exact OPP, Linux
enumerates up to the highest valid OPP below it and declines the
experimental envelope. A missing or malformed cap leaves the original
CAL-backed enumeration and selects the conservative runtime guard.
A cap below all available OPPs declines the experimental configuration;
the conservative policy remains available. The earlier revisions omit
both properties and have no added enumeration maximum.

## ACME, CAL, DM and EMS

CrownTrail's characterization used changes in the CAL/ECT configuration
to control which rates were visible to ACME, including the
`arg_cpu_max_c2` change in `13c013cc3688`. PE3C instead filters the
Linux table in `drivers/cpufreq/exynos-acme.c:init_table()`. CAL
continues to provide its original rates, voltages and readback. Entries
above the hard cap are invalid before OPP registration. CPUFreq
`cpuinfo_max_freq`, available frequencies, table verification and
frequency statistics all see the restricted table. ACME initializes DM
and its QoS requests with the filtered maximum and keeps only the
corresponding paired master/slave constraint rows. Runtime DM and
ACME checks still apply the prospective and lower policy/QoS limits.

CPUFreq separately retains the pre-filter frequency reference for
scheduler scaling. EMS uses that reference while enumerating only valid
Linux OPPs. With a 2704000 kHz CAL reference, the table changes from a
top modeled capacity of 1024 to 876 at 2314000 kHz. The normal 2002000
kHz ceiling corresponds to 758 capacity units. The legacy capacity
scale, energy coefficients and scheduler policies stay intact.

| Protected M3 CPUs | Rev-26 admitted experimental | Rev-26 conservative | Earlier revisions |
| ---: | ---: | ---: | ---: |
| 1 | 2314000 kHz | 1924000 kHz | 1794000 kHz |
| 2 | 2106000 kHz | 1924000 kHz | 1794000 kHz |
| 3 | 2106000 kHz | 1794000 kHz | 1794000 kHz |
| 4 | 2002000 kHz | 1794000 kHz | 1794000 kHz |

These are upper bounds before independent runtime limits. At normal
four-M3 operation, the configuration exposes 2314000 kHz in the Linux
table and enforces 2002000 kHz electrically. Higher count-dependent
headroom requires a lower protected physical count through an ordinary
platform lifecycle event. It cannot be obtained by marking an online
CPU idle or excluding it from EMS placement. Suspend, invalid count
and uncertain firmware state retain the conservative 1794000 kHz
nominal fallback, subject to tighter applicable limits. CAL readback,
batched reservations, failure rejection and shutdown handling remain
the PE1 mechanisms.

## Build and device checks

Save the known-good image before a same-day build. Build the development
defconfig with:

```sh
./cadenza.sh --clang --llvm --thinlto --selinux=enforcing
```

After boot, check all eight CPUs, the admitted profile, enumeration,
policy, QoS and EMS. Repeat after the existing boot QoS window and after
ordinary suspend/resume.

```sh
adb shell 'cat /sys/devices/system/cpu/online; p=/sys/devices/system/cpu/cpufreq/policy4; cat "$p/cpuinfo_max_freq" "$p/scaling_max_freq" "$p/scaling_available_frequencies"; test ! -r "$p/stats/time_in_state" || cat "$p/stats/time_in_state"'
adb shell 'su -c "cat /sys/kernel/debug/cadenza_power_envelope /sys/kernel/debug/pm_qos/cluster1_freq_max; head -8 /sys/kernel/debug/ems/model"'
adb shell 'su -c dmesg' | grep -Ei 'cadenza-pe|exynos-acme|acpm|thermal|cpufreq'
```

On the admitted rev-26 DT expect `opp_max_khz=2314000`,
`enumerated_max_khz=2314000`, `dt_nominal_khz=2314000/2106000/2106000/2002000`
and, with four protected M3s, `ceiling_khz=2002000`. Check
`admission`, `opp_max_status`, `missing_opp_khz`, the retained static DT values,
`policy_max_khz` and `runtime_upper_bound_khz` to distinguish
configuration fallback from lower runtime limits. The user can select
the conservative runtime profile with:

```sh
scripts/config --file arch/arm64/configs/exynos9810-crownlte_defconfig \
    --disable CADENZA_POWER_ENVELOPE_EXPERIMENTAL
./cadenza.sh --clang --llvm --thinlto --selinux=enforcing
```

Restore the saved image if an unexpected rejection, instability or
protection change occurs. Earlier characterization supports controlled
development testing. Sustained stock-voltage current and thermal
qualification across devices, battery states and silicon bins remains
outstanding. Use stock protections throughout.
