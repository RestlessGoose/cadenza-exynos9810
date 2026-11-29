# PE3D CrownTrail reconciliation

## CrownTrail workload control

CrownTrail commits `2bbeae44287f` and `9efccff3ee70` implement the
controller in `kernel/sched/ems/power_envelope.c`. In the combined version,
`pe_cpu_util()` adds the two EMS capacity-normalized USS/SSE CFS ratios
from `kernel/sched/ems/multi_load.c:ml_cpu_util_ratio()` and clips the
result to 1024. `pe_envelope()` samples CPUs 4–7. A CPU is marked busy at
25% utilization and cleared at or below 15%, or when offline. Zero or one,
two, and three or four marked CPUs select 2314000, 2002000 and 1794000 kHz,
respectively.

`pe_workfn()` runs with a nominal 10 ms delay on a workqueue. The combined
version bounds elapsed time attributed to a sample at 100 ms. It combines
the count limit with the boost limiter and optional modeled power budget.
`power_envelope_init()` starts with the single-workload ceiling.
`pe_workfn()` updates its persistent `PM_QOS_CLUSTER1_FREQ_MAX` request
when the combined ceiling changes. The optional power budget is disabled
by the zero value in the `samsung,exynos9810-cl1-envelope` node of
CrownTrail's `arch/arm64/boot/dts/exynos/exynos9810-crownlte_eur_open_26.dts`
at `4899de1d9cce`.

`kernel/sched/ems/boost_limiter.c` began in `e371e31f7622` as a separate
limit suggestion. In `9efccff3ee70`, the envelope worker calls
`boost_limiter_step()` with summed and peak utilization, cached CPUFreq
frequency and elapsed time. Credit, spike limits and battery temperature
further restrict the suggested ceiling. Commit `dc1502c69acf` moves the
turbo/heat accounting into `kernel/sched/cpufreq_pragmatic.c`, leaving the
sampled CL1 QoS client in place. Commit `29f63af37b2b` uses
`pr_effective_freq()` before request caching in `pr_commit()` so the
governor accounts for current QoS restrictions.

CrownTrail's `drivers/cpufreq/exynos-acme.c:apply_pm_qos()` and
`exynos_cpufreq_target()` combine frequency requests and policy limits
with the QoS vote, including the Exynos DM path. The sampled workload
controller governs that vote. An IRQ, IPI, timer, RT task or concurrent
wakeup can start executing on an online M3 before the next sample and
before any requested frequency drop completes. The controller has no
execution admission or hardware frequency confirmation before those
wakeups. Historical stability establishes that the controller worked for
the tested workloads and conditions. Stock-voltage qualification for
arbitrary concurrent execution remains open.

## Cadenza constraint ownership

ACME now clips protected-domain demand to the same intersection of CPUFreq
policy, Cadenza electrical ceiling and PM QoS maximum that it sends to
Exynos DM. This adapts CrownTrail's request reconciliation at the driver
boundary so it also applies to other governors. DM still propagates
constraints. The final ACME scaler checks the live limits and handles
OPP rounding and concurrent changes. The provider continues to count
physical M3 CPUs and pending CPU-up reservations independently of EMS or
frequency demand, and to require CAL readback before an additional CPU
starts. See `drivers/cpufreq/exynos-acme.c:exynos_cpufreq_target()`,
`__exynos_cpufreq_target()`, and
`drivers/soc/samsung/cadenza-power-envelope.c:pe_hotplug()`.

The PE3C rev26 DTS supplies a non-increasing table. For a snapshot with
`P` protected physical CPUs and `B` marked busy CPUs, `B <= P` and
`limit(max(1, B)) >= limit(P)` for `P` from one to four. The lower of
those limits is always the physical-count value. Importing the sampled
worker with this table would consume CPU time without changing the
ceiling. A future demand controller can still ask for lower OPPs within
the independently enforced operating region.

| Protected M3 CPUs | Rev26 admitted experimental upper bound |
| ---: | ---: |
| 1 | 2314000 kHz |
| 2 | 2106000 kHz |
| 3 | 2106000 kHz |
| 4 | 2002000 kHz |

All eight CPUs normally stay online, so 2106000 and 2314000 kHz remain
enumerated but cannot be selected in that state. Higher limits require an
ordinary CPU lifecycle event to reduce the protected count, an admitted
profile and valid OPP, and policy, QoS, thermal and DM limits that allow
the OPP. Suspend and uncertain hardware state still use the conservative
1794000 kHz fallback, subject to legitimate lower limits. A safely higher
all-online ceiling would require verified hardware or firmware execution
admission, or independent electrical qualification at the higher OPP
with all four M3s able to execute.

Use the [PE3C build and device checks](power-envelope-pe3c.md#build-and-device-checks)
for boot, policy and residency inspection. With all CPUs online, expect
`cpuinfo_max_freq=2314000` and `scaling_max_freq <= 2002000` on rev26.
The PE host fixture exercises the actual ACME-to-DM request function and
checks all sampled/physical count combinations and lower QoS and policy
limits. Those checks cover request handling and leave device operation
and electrical qualification to hardware validation.
