# PE3A Exynos9810 envelope qualification

The shipped configuration retains the PE2 envelope. The build-time
`CONFIG_CADENZA_POWER_ENVELOPE_EXPERIMENTAL` option defaults off. It
selects a revised nominal table only when ACME's live CAL-derived table
has every requested nominal OPP, every board-clamped ceiling OPP, and
the conservative fallback OPP. If any are absent or invalid, the
conservative table stays active and the kernel reports the fallback.
There is no runtime override. This check establishes OPP availability,
while electrical qualification on stock hardware remains outstanding.

## Origins and effective limits

In Samsung's N960F QQ OSRC, the M3 `/cpufreq/domain@1` in all eight
crownlte revision sources sets `max-freq` and `policy-max` to
`0x1b5fd0` (1794000 kHz). N770F Android 13 OSRC uses the same two M3
values in `arch/arm64/boot/dts/exynos/exynos9810.dts`. Both OSRC drivers
skip the `max-freq` CAL-table clamp under
`CONFIG_EXYNOS_HOTPLUG_GOVERNOR`. Their `set_policy()` applies
`policy-max` as an initial policy value. Under SEC_PM, `max-freq` also
feeds `max_usable_freq`, consumed by UFC. Later CPUFreq rebuilds start
with the user policy and run the workload governor's ADJUST notifier.
Its `get_hpgov_maxfreq()` sets CAL single, DT dual, or DT quad limits
depending on physical online count and enable/suspend state. The
governor's separate scale and CPU boot checks use its per-count table.
The legacy conditional changes the guarantees actually enforced by
the two DT properties. It does not establish their electrical intent
or qualification for any board.

Cadenza commit `6386c22fa06d` raised only rev-26 ACME `max-freq` and
`policy-max` to 1924000 kHz. Despite its title, the diff leaves
`quad_freq` and the 1794000 boot QoS value unchanged. PE1 made both
ACME properties persistent upper bounds. CrownTrail commit
`13c013cc3688` changes a CAL/ECT boot-argument default in that tree.
It supplies no qualification evidence and is independent of this patch.
The retained DT `max-freq-wo-ocp` property is consumed by the optional
Linux OCP driver, which is disabled in the shipped configuration.
Firmware and hardware protection thresholds and per-bin electrical
capabilities were not independently established.

All entries below are kHz, shown in order for one, two, three and four
protected M3 CPUs. Values describe the electrical upper bound before
a lower policy, thermal, QoS, DM or OPP limit applies.

| crownlte rev | Board cap | Original and shipped effective ceilings | Experimental effective ceilings if admitted |
| --- | ---: | --- | --- |
| 17 | 1794000 | 1794000 / 1794000 / 1794000 / 1794000 | 1794000 / 1794000 / 1794000 / 1794000 |
| 18 | 1794000 | 1794000 / 1794000 / 1794000 / 1794000 | 1794000 / 1794000 / 1794000 / 1794000 |
| 19 | 1794000 | 1794000 / 1794000 / 1794000 / 1794000 | 1794000 / 1794000 / 1794000 / 1794000 |
| 21 | 1794000 | 1794000 / 1794000 / 1794000 / 1794000 | 1794000 / 1794000 / 1794000 / 1794000 |
| 23 | 1794000 | 1794000 / 1794000 / 1794000 / 1794000 | 1794000 / 1794000 / 1794000 / 1794000 |
| 24 | 1794000 | 1794000 / 1794000 / 1794000 / 1794000 | 1794000 / 1794000 / 1794000 / 1794000 |
| 25 | 1794000 | 1794000 / 1794000 / 1794000 / 1794000 | 1794000 / 1794000 / 1794000 / 1794000 |
| 26 | 1924000 | 1924000 / 1924000 / 1794000 / 1794000 | 1924000 / 1924000 / 1924000 / 1924000 |

The benchmarked conservative nominal table is 2704000 / 2314000 /
1794000 / 1794000. Its single-core value comes from the live CAL maximum.
The experimental nominal table is 2704000 / 2496000 / 2314000 / 2106000.
Both retain the old 1794000 kHz nominal fallback for zero or invalid
count, suspend, and uncertain CPU power state. All nominal values above
1924000 kHz remain inaccessible on the supported boards. Neither DT
values nor shipped configuration were changed.

## Transition and scheduler contracts

- `drivers/cpufreq/exynos-acme.c:init_domain()` obtains the CAL maximum
  and minimum. `init_table()` obtains rate and voltage rows, drops OPPs
  outside that CAL range, and registers the valid performance states.
  The CAL `vclk` code obtains its range from ECT and ASV. CAL's voltage
  table path can read the ACPM FVMAP. Transitions still go through
  `scale()`, `cal_dfs_set_rate()` and ACPM. No rates, voltages, PLLs,
  fabric constraints, or firmware tables were changed.
- `exynos_cpufreq_init_envelope()` supplies the M3 CPU mask, CAL ID,
  board ceiling and the live table to the provider before CPUFreq
  registration. CPUFreq ADJUST applies the provider ceiling and CPU
  cooling can further reduce policy maximum. TMU also writes
  `PM_QOS_CLUSTER1_FREQ_MAX`. UFC and userspace minimum requests
  cannot override a lower maximum. DM continues to resolve its
  inter-domain constraints before invoking ACME's `dm_scaler()`. ACME
  also caps the policy maximum passed to DM and its firmware policy
  channel with the prospective electrical ceiling.
- The final M3 OPP must be below the live QoS and policy maxima. If the
  selected row is above one of them, ACME selects the greatest valid
  row at or below their minimum, or rejects the request if none
  exists. ACME then applies the existing independent electrical
  check under the domain mutex before programming the row. A max-QoS
  reduction reaches this path even with a static governor or a
  conflicting policy minimum. ACME keeps DM in that path and checks
  CAL rate plus its cached rate so DM's target reporting alone cannot
  pass a failed reduction.
- PE1's `CPU_UP_PREPARE` reserves physical CPUs before refreshing
  policy, including every member of a batch. The provider checks
  nonzero CAL readback before the ARM64 CPU_BOOT hook invokes firmware.
  Cancellation removes only the affected reservation. A failed or
  unverified transition does not admit the CPU. Uncertain firmware
  state holds the conservative quad ceiling and blocks further M3
  starts. The PE2 backend, independent online requests including
  SamsungPlug's platform interfaces, suspend/resume and the early
  firmware boot OPP assumption remain in place.
- EMS still obtains `CPUFREQ_NOTIFY` limits and reads the existing
  ACME QoS classes. `kernel/sched/ems/model.c:ems_read_opps()` maps
  existing CAL-backed OPPs through `ems_map_opp()`, which interpolates
  within the legacy capacity rows. With the saved 2704000 kHz M3
  reference, 1794/1924/2106/2314/2496/2704 MHz map to
  679/728/797/876/945/1024 capacity units. The fixture verifies both
  728 at a 1924 MHz policy max and 679 when a 1794 MHz QoS cap applies.
  No scheduler coefficients or policies changed.

The single-worker stock-voltage freqbench results establish available
rates on its sample and show rising whole-device power with frequency.
They cannot determine M3 rail current, shared cluster power, FVMAP
voltage selection on other bins, or sustained multicore margin. The
historical 2314 MHz four-core run used different cooling, power
delivery and voltage conditions. Keep normal thermal management and
firmware protections active throughout qualification.

## Device handoff

Save the known-good image before creating another same-day artifact.
Build the shipped profile with:

```sh
./cadenza.sh --clang --llvm --selinux=enforcing
```

Only after checking the conservative image, opt in locally on a clean
copy of the shipped defconfig. The frontend will rebuild the same
`out/` when the defconfig changes. The test setting is intentionally
absent from the tracked defconfig. Remove it again for a production
build.

```sh
scripts/config --file arch/arm64/configs/exynos9810-crownlte_defconfig \
    --enable CADENZA_POWER_ENVELOPE_EXPERIMENTAL
./cadenza.sh --clang --llvm --selinux=enforcing
scripts/config --file arch/arm64/configs/exynos9810-crownlte_defconfig \
    --undefine CADENZA_POWER_ENVELOPE_EXPERIMENTAL
```

On a rooted development device, check boot, idle, ordinary UI and
suspend/resume before increasing workload. Verify mode, readback-related
rejections and the policy/board/QoS hierarchy first.

```sh
adb shell 'zcat /proc/config.gz | grep -E "CADENZA_POWER_ENVELOPE|SCHED_EMS|EXYNOS_ACPM_THERMAL"'
adb shell 'su -c "cat /sys/kernel/debug/cadenza_power_envelope; head -8 /sys/kernel/debug/ems/model"'
adb shell 'su -c "cat /sys/kernel/debug/pm_qos/cluster1_freq_min /sys/kernel/debug/pm_qos/cluster1_freq_max"'
adb shell 'cat /sys/devices/system/cpu/online; for p in /sys/devices/system/cpu/cpufreq/policy*; do echo "$p"; cat "$p/related_cpus" "$p/scaling_max_freq" "$p/scaling_cur_freq"; test ! -r "$p/stats/time_in_state" || cat "$p/stats/time_in_state"; done'
adb shell 'for t in /sys/class/thermal/thermal_zone*; do cat "$t/type" "$t/temp"; done'
adb shell 'for n in /sys/class/power_supply/battery/current_now /sys/class/power_supply/battery/voltage_now; do test ! -r "$n" || cat "$n"; done'
adb shell 'su -c dmesg' | grep -Ei 'cadenza-pe|exynos-acme|acpm|thermal|cpufreq|warning|oops'
```

`applicable_nominal_khz` is the selected nominal value including any
conservative fallback. `ceiling_khz` incorporates the board cap.
`policy_max_khz` is CPUFreq's policy limit, while live QoS and DM may
trim the actual target further. `scaling_cur_freq` can be cached, so
compare it with residency and transition logs. Battery readings, when
available, are whole-device telemetry.

If ordinary behavior is consistent, compare short controlled workloads
against the conservative image and record residency, temperatures,
current/voltage when available, rejection counts and errors. Stop at
instability, unexpected protection behavior or unexplained rejection.
Restore the known-good image if necessary. Successful short runs do
not qualify sustained operation across devices, battery conditions and
silicon bins. No observed result authorizes bypassing board ceilings
or protections. PE3B and Pragmatica remain separate.
