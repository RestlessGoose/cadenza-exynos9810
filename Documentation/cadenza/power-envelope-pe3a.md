# PE3A Exynos9810 envelope qualification

This page records the PE3A.2 development checkpoint. Use the
[PE3C guide](power-envelope-pe3c.md) for the current DTS configuration
and device checks after that checkpoint.

The crownlte development defconfig selects the PE3A.2 experimental
envelope. `CONFIG_CADENZA_POWER_ENVELOPE_EXPERIMENTAL` still defaults
off in Kconfig. The provider admits this profile on the revision-26
crownlte DT with the known static ACME policy and all required
CAL-derived OPPs. Electrical qualification at stock voltage remains
outstanding.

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

### PE3A.1 policy ownership (before development enablement)

The legacy mechanisms were alternatives for setting the sustained
software maximum. The distinction is visible in both OSRC releases:

| Input | Legacy source and effect | Cadenza ownership |
| --- | --- | --- |
| ACME `max-freq` | `drivers/cpufreq/exynos-acme.c:init_domain()` caps `domain->max_freq` without the workload governor. `init_table()` then invalidates higher CAL entries, and `init_pm_qos()` seeds the maximum from the resulting domain range. With the governor compiled, the table and default QoS maximum instead use the CAL range. SEC_PM still imports the DT value into `max_usable_freq`, which `drivers/cpufreq/exynos-ufc.c` uses for its frequency presentation and requests. | The protected M3 table remains CAL-backed. The provider retains the DT value as one input to its persistent guard. UFC retains its independent use of the value. |
| ACME `policy-max` | `set_policy()` assigns `policy->max` after registration in both builds. It does not filter the OPP table or update `user_policy.max`. `drivers/cpufreq/cpufreq.c:cpufreq_update_policy()` rebuilds from `user_policy`, runs the ADJUST notifiers and verifies the result. | The provider retains the DT value as the second input to the guard. On M3, the normal verifier and notifier path owns the initial and later policy. The legacy post-registration assignment is removed for M3. |
| `dual_freq`, `triple_freq`, `quad_freq` | `drivers/soc/samsung/exynos-hotplug_governor.c:get_hpgov_maxfreq()` uses CAL max for one, DT dual for two and DT quad for three or four once the governor is active. When the registered governor is disabled or suspended, ADJUST uses quad. Its separate scale and startup checks use the physical-count table. | The provider selects the active nominal ceiling from protected physical CPUs and verifies startup, independently of workload policy. It applies the smaller of the two retained DT caps. |

The firmware-facing DM policy receives the aggregate from ACME. In
`drivers/soc/samsung/exynos-dm.c:__policy_update_call_to_DM()`, the
optional ACPM `POLICY_REQ` carries the resolved maximum. It is a
software request, not evidence of a separate fuse or regulator limit.
The TMU's `exynos9810_tmu_read()` uses the ECT `limited_frequency`
with ACPM thermal status, CPU cooling constrains ADJUST, and MAX77705
uses its own `charger,cpu_max_freq` table. These are independent of the
two ACME DT values. In the supplied hardware sample, ACME's 2704000
kHz CAL request is the live PM QoS maximum and the thermal and charger
requests are at their default values. That does not lift the provider
ceiling. The 40-second ACME boot QoS path also remains in place.

| Configuration | ACME table and steady-state M3 policy upper bound, in kHz |
| --- | --- |
| Original Samsung, workload governor compiled and active | CAL/ECT/ASV table. On a unit reporting 2704000 as CAL max, the nominal count limits are 2704000 / 2314000 / 1794000 / 1794000, subject to available OPPs and lower runtime caps. |
| Original Samsung, workload governor absent | CAL entries above the DT 1794000 maximum are invalidated. Policy rebuilds stay within the filtered table. |
| Cadenza PE1 and PE2 | CAL entries stay available to ACME. The provider combines the count limit with the retained DT guard. PE1 also holds quad while its workload governor is disabled. PE2 uses the count without the workload governor. |
| Cadenza PE3A and PE3A.1 conservative | Same board-capped limits as PE2. |
| Cadenza PE3A and PE3A.1 experimental | The candidate changes the nominal table when the live OPP checks pass. The DT guard remains in force. Rev 26 alone can reach 1924000 with three or four protected M3 CPUs. |

PE3A.1 retained both DT inputs as an enforced guard. Production use of
the revised limits would require a board- or firmware-backed limit
covering the relevant revisions, regulator, battery and silicon range,
plus sustained stock-voltage characterization with validated current and
temperature margins and normal protections active.

The protected policy verifier now rounds a non-OPP maximum down to
the highest valid row under both the incoming policy maximum and the
provider ceiling. The generic verifier alone can round upward when
there is no OPP in the requested interval. A maximum below all valid
rows is rejected. This also prevents an above-ceiling verified policy
from being reported to EMS when the matching OPP is absent.

### PE3A.2 development policy

The selector checks the existing root compatible `Samsung, Crown rev0.6`
and `model_info-hw_rev = <0x1a>`. It replaces only the known pair
of 1924000 kHz legacy ACME values and requires the 1794000 kHz fallback.
All candidate OPPs and the fallback must be valid in ACME's live CAL
table and within its range. Earlier DTs, unrecognized static limits or
missing OPPs fall back to the conservative policy and retain the DT guard.
The hardware identity checks use existing DT values, with Kconfig as
the only selection mechanism.

ACME's existing DT values remain available to the conservative policy
and UFC. In the admitted profile they stop acting as a second M3
maximum. The provider owns the count-dependent ceiling, bounded by
CAL, and sends it through the existing CPUFreq, DM and final ACME
validation paths. Independent thermal, charger and other legitimate
QoS requests, regulator and firmware protections remain in force.

All entries below are kHz, shown in order for one, two, three and four
protected M3 CPUs. Values describe the electrical upper bound before
a lower policy, thermal, QoS, DM or OPP limit applies.

| crownlte DT revision | Legacy guard | Conservative | Experimental requested |
| --- | ---: | --- | --- |
| 17 | 1794000 | 1794000 / 1794000 / 1794000 / 1794000 | Conservative fallback |
| 18 | 1794000 | 1794000 / 1794000 / 1794000 / 1794000 | Conservative fallback |
| 19 | 1794000 | 1794000 / 1794000 / 1794000 / 1794000 | Conservative fallback |
| 21 | 1794000 | 1794000 / 1794000 / 1794000 / 1794000 | Conservative fallback |
| 23 | 1794000 | 1794000 / 1794000 / 1794000 / 1794000 | Conservative fallback |
| 24 | 1794000 | 1794000 / 1794000 / 1794000 / 1794000 | Conservative fallback |
| 25 | 1794000 | 1794000 / 1794000 / 1794000 / 1794000 | Conservative fallback |
| 26 | 1924000 | 1924000 / 1924000 / 1794000 / 1794000 | 2704000 / 2496000 / 2314000 / 2106000 if admitted |

The benchmarked conservative nominal table is 2704000 / 2314000 /
1794000 / 1794000. Its single-core value comes from the live CAL maximum.
The experimental nominal table is 2704000 / 2496000 / 2314000 / 2106000.
Both retain the old 1794000 kHz nominal fallback for zero or invalid
count, suspend, and uncertain CPU power state. The DT sources remain
unchanged.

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
  797 at a 2106 MHz policy maximum, 728 with a 1980 MHz QoS maximum
  and 679 when a 1794 MHz QoS cap applies.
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
Build the experimental development defconfig with:

```sh
./cadenza.sh --clang --llvm --thinlto --selinux=enforcing
```

For a conservative rebuild, disable the existing option in the local
defconfig. The frontend will regenerate the same `out/`. Restore the
development selection later with `scripts/config --enable` for the
same symbol.

```sh
scripts/config --file arch/arm64/configs/exynos9810-crownlte_defconfig \
    --disable CADENZA_POWER_ENVELOPE_EXPERIMENTAL
./cadenza.sh --clang --llvm --thinlto --selinux=enforcing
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
conservative fallback. `ceiling_khz` incorporates the applicable static
guard or live CAL maximum.
`dt_max_freq_khz` and `dt_policy_max_khz` show the separate DT inputs.
`board_guard=retained_dt` indicates both remain in force.
`board_guard=dynamic_policy` and `board_max_khz=0` indicate that the
legacy guard is out of the experimental constraint path.
`admission` reports `admitted`, `not_requested`, `unsupported_board`,
`static_policy_mismatch`, or `missing_cal_opp`. `missing_opp_khz`
identifies the failing frequency in the latter case.
`cal_max_khz` is CAL's declared maximum, and `experimental_requested`
shows the build choice independently of the active `profile`.
`policy_max_khz` and `qos_max_khz` are live software snapshots.
`runtime_upper_bound_khz` is their minimum with the provider ceiling.
A zero bound indicates that no online policy was found. The actual
target can be lower due to DM constraints, OPP rounding and governor
demand. `scaling_cur_freq` can be cached, so
compare it with residency and transition logs. Battery readings, when
available, are whole-device telemetry.

On an admitted rev-26 DT with four protected M3 CPUs, check for
`applicable_nominal_khz=2106000` and `ceiling_khz=2106000`.
CPUFreq and QoS may be lower, including during the existing boot QoS
window or thermal and charger activity. Verify those limits before
comparing workloads.

If ordinary behavior is consistent, compare short controlled workloads
against the conservative image and record residency, temperatures,
current/voltage when available, rejection counts and errors. Stop at
instability, unexpected protection behavior or unexplained rejection.
Restore the known-good image if necessary. Successful short runs do
not qualify sustained operation across devices, battery conditions and
silicon bins. PE3B and Pragmatica remain separate.
