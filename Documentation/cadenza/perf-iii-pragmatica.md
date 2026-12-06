# Cadenza PERF-III Pragmatica and M3 turbo audit

M3 turbo retains its existing power model, 1794 MHz reference, both credit capacities and refill rates, and the 2314 MHz electrical ceiling. This phase changes when the governor services exhausted credit, how it handles changes to the applied OPP and profile, and when it settles an in-flight transition during stop. The audit starts at `581deb4e314b`.

## Source and implementation history

| Source | Behavior carried forward |
| --- | --- |
| `4a1457059673` | Shapes thermal turbo limits by modeled power, with SoC and chassis recovery hysteresis. This is separate from the M3 energy-credit bucket. |
| `ea6c3e4f4b0f` | Adds gradual A55 demand headroom above light load and reevaluation after runnable SchedTune boost changes. |
| `f3499fe11cfb`, `6be398f62778` | Share the Optimal/Powersave selection between both policies, with separate parameter banks. The profile cutover settles runqueues at the prior adaptive PELT rate in the stop-machine boundary. |
| `bbf8c21b254a`, `161ac790ee5d`, `b616aac94e67` | Eliminate the worker-wake/runqueue lock inversion, coalesce requests through one timer and a normal-priority unbound worker, bound retries, and trace worker results. |
| `09ab345b76b3`, `d5be50301855` | Use the EMS-calibrated M3 energy bucket, account committed CPUFreq transitions, and use the same deferred worker for expiry. Keep credit across governor stop/start. |

The local CrownTrail tree at `~/kernels/exynos9810-kernel` contains `b447b902f235` and its `kernel/sched/cpufreq_pragmatic.c`. Its credit estimator uses load and millisecond windows, with tiered fixed frequency caps as credit falls. The local Pragmatic v1.2 archive also tests a separate 16 ms top-OPP watchdog and a stricter peak gate. Those are distinct policy choices. Cadenza uses committed-OPP boundaries and modeled marginal power with one deferred timer. The observed 2314 MHz shares of roughly 15.4% originally and 2.5% after PRAG-II, plus 16.9% at 1794 MHz and 58.9% at 598 MHz after PRAG-II, are historical cumulative samples from unmatched workloads. They cannot establish performance or energy differences.

## Policy, demand and limits

- Each CPU contributes a runqueue demand sample. The policy owns the combined demand, energy cache, deferred target, timer, failure state and M3 bucket. The provider builds class-aware fair demand from native EMS, with PELT and `util_est`, combines it with RT, SchedTune and delivered-capacity-normalized PART forecasts, and tracks the highest per-CPU demand ratio in the policy. A deadline request starts at the upper range. Fresh I/O or PART burst state can add headroom. Native EMS independently chooses placement and migration using calibrated capacity, task class, load and fit. Its choice changes which CPUs contribute demand to each policy. [Demand sampling](../../kernel/sched/cpufreq_pragmatica.c#L96), [EMS provider](../../kernel/sched/ems/pragmatica.c), [Native EMS](../../kernel/sched/ems/native.c#L331), [shared policy sampling](../../kernel/sched/cpufreq_schedutil.c#L776).
- Optimal uses PELT multiplier 2 and Powersave uses 1 at profile cutover, with a separate manual sysctl available. Default demand headroom is 25% Optimal and 10% Powersave. The respective additional burst-headroom factors are 100% and 40% of base headroom. Crownlte A55 Optimal uses 40% base plus up to 35% additional high-demand headroom and energy weight zero. A55 Powersave uses 10% base with up to 10% additional high-demand headroom and the default energy weight. M3 both profiles retain default energy weighting. [Profile defaults](../../kernel/sched/pragmatica_config.h#L38), [profile cutover](../../kernel/sched/pragmatica_config.c#L166), [board data](../../arch/arm64/boot/dts/samsung/exynos9810-crownlte_eur_open_26.dts#L6697).
- The frequency chooser first rounds the demand target to an admissible OPP. With a valid capacity and energy model, it keeps a demand OPP that fits the predicted work. Where the demand OPP cannot fit, it scores fitting higher OPPs with per-class completion time, core power and shared cluster power, then applies the profile's weighting. Calibrated USS/SSE projections support this ranking and the turbo debit. The board tables include an estimated M3 598 MHz row and estimated A55 208/299/1950/2002 MHz rows. The top M3 calibration reference is 2704 MHz for normalization. The protected 2314 MHz cap still controls admission. [OPP cost and selection](../../kernel/sched/cpufreq_pragmatica.c#L307), [energy score](../../kernel/sched/cpufreq_pragmatica.c#L432), [calibration rows](../../arch/arm64/boot/dts/exynos/exynos9810.dts#L3330).
- Ordinary service on crownlte is 5 ms, the larger of the 4 ms tick and 100 µs ACME transition latency times 50. Scheduler hooks publish the latest request under `update_lock`. The hrtimer transfers ownership to a normal-priority `system_unbound_wq` worker and queues it after dropping the spin lock. The worker revalidates live limits, caches stable outcomes and allows one automatic retry per failure streak. Backoff is capped at 80 ms. Fresh turbo exhaustion gets one immediate reassessment, even if the outcome for the same older target was cached. Later attempts use the normal retry rules. [Cadence setup](../../kernel/sched/cpufreq_schedutil.c#L1368), [timer and handoff](../../kernel/sched/cpufreq_schedutil.c#L286), [worker](../../kernel/sched/cpufreq_schedutil.c#L896), [ACME latency](../../drivers/cpufreq/exynos-acme.h#L109).
- The shared thermal model apportions sustainable power from inferred activity and temperature headroom. Modeled SoC and chassis pressure smoothly reduce the turbo range independently of the energy bucket. CPUFreq policy and PM QoS floors can force an OPP above the governor's soft ceiling. ACME still independently checks the live ceiling, platform protection and final table entry before issuing the rate change. The protected M3 table caps 1/2/3/4 online cores at 2314/2106/2106/2002 MHz as applicable. The optional EMS workload ceiling table is disabled in the current build. CPU-to-MIF DVFS Manager constraints follow CPU OPP changes. MIF remains vote-driven, and a CPU utilization sample by itself does not measure memory traffic. [Thermal power reduction](../../kernel/sched/pragmatica_budget.c#L172), [governor/driver limits](../../kernel/sched/cpufreq_pragmatica.c#L256), [ACME enforcement](../../drivers/cpufreq/exynos-acme.c#L410), [PERF-II MIF architecture](perf-ii-mif.md).

## Energy credit and timing

| Setting | Optimal | Powersave |
| --- | ---: | ---: |
| M3 reference | 1794 MHz | 1794 MHz |
| Capacity | 12 mJ | 6 mJ |
| Recharge power | 40 mW | 20 mW |
| Rearm threshold | 9 mJ | 4.5 mJ |
| Recharge from zero to threshold at a non-spending OPP | 225 ms | 225 ms |
| Demand gate for OPPs at or above twice reference power | 98% | 99% |

The board enables the bucket for M3. A55 has a configured 2002 MHz maximum and no M3-style bucket. Each valid M3 OPP uses the higher modeled single-core class power plus shared power, which reconstructs the higher calibrated single-worker aggregate. A rate above reference spends the excess power. An applied rate at or below the reference replenishes at the profile's constant rate. The credit uses µW·ns, preventing per-update truncation to whole microjoules. The deadline divides the remaining credit by the excess power, rounding up to the next nanosecond. Long intervals saturate at zero or capacity before multiplication. Accounting ignores timestamps at or before the previous stamp. [Profile values](../../kernel/sched/pragmatica_config.c#L236), [M3 board enable](../../arch/arm64/boot/dts/samsung/exynos9810-crownlte_eur_open_26.dts#L6709), [credit arithmetic and deadlines](../../kernel/sched/pragmatica_turbo.c#L9).

| M3 applied OPP | Model power above reference | Modeled uninterrupted time from full credit, Optimal / Powersave |
| --- | ---: | ---: |
| 1924 MHz | 161.782 mW | 74.174 / 37.087 ms |
| 2002 MHz | 227.941 mW | 52.645 / 26.323 ms |
| 2106 MHz | 443.030 mW | 27.086 / 13.543 ms |
| 2314 MHz | 777.257 mW | 15.439 / 7.719 ms |

These are budget-expiry calculations assuming each OPP is actually admitted and sustained. The first available OPP at twice the 709.755 mW modeled reference is 2314 MHz. The gate restricts that range below peak demand unless deadline demand applies. A fully charged bucket permits a short 2314 MHz burst when the driver and thermal limits admit it. A short burst charges for its elapsed applied time, so close bursts can consume the same bucket across several frequency changes. Above-reference OPPs spend credit even when utilization falls, and they cannot rearm a locked bucket. The model intentionally uses the applied OPP as a power proxy rather than multiplying by per-CPU utilization.

CPUFreq calls the turbo hook with its committed transition outcome after the normal notifications. A failed request supplies the prior rate even though legacy notifier consumers can observe provisional events. Accounting uses the elapsed interval at the previous rate up to that callback. Queueing, coalescing and selecting a target do not change the applied rate. Profile switches account under the old bank, clamp the remaining absolute credit to the new capacity, and use the budget's last committed OPP for the new bank. Only charged or locked policies with a pending rearm boundary need a clock check in the common selection path. No timer is started solely to refill credit. [CPUFreq completion](../../drivers/cpufreq/cpufreq.c#L482), [Pragmatica transition hook](../../kernel/sched/cpufreq_schedutil.c#L395), [profile settlement](../../kernel/sched/pragmatica_turbo.c#L139).

Stop blocks new work first. The profile write lock waits for in-flight governor and thermal requests under their profile read locks. Their transition outcomes can still reach the active accounting stamp before the budget is frozen. Hook removal drains RCU readers and cancels hrtimer and work before policy teardown. Resume re-arms after PM unpauses, including aborted suspend with a parked or expired budget. An ordinary governor stop/start, including partial hotplug or suspend, keeps credit without counting the stopped interval. Full policy offlining or a governor switch can free the governor instance and create a new bucket later. [Governor start/stop](../../kernel/sched/cpufreq_schedutil.c#L1368), [PM pause and resume](../../kernel/sched/pragmatica_thermal.c#L756), [CPU offline](../../drivers/cpufreq/cpufreq.c#L1432), [CPUFreq suspend](../../drivers/cpufreq/cpufreq.c#L1706).

## Findings and implementation

| Classification | Finding and disposition |
| --- | --- |
| Confirmed timing defect | The old timer used the later service time for a parked credit deadline and could keep an already-pending request on a later slot. A cached failed outcome could also suppress the expiry downshift. An earlier budget deadline now wins, a fresh expiry displaces the cached result once, and a stale early timer cannot dispatch ordinary work ahead of cadence. [Timer](../../kernel/sched/cpufreq_schedutil.c#L305), [worker](../../kernel/sched/cpufreq_schedutil.c#L896). |
| Confirmed correctness defect | A profile cutover sampled `policy->cur`, which can temporarily hold a failed transition's provisional target. It now uses the bucket's committed OPP. Entering a charged OPP under an external constraint with the bucket already locked now requests one reassessment even with no live expiry timer. [Budget state](../../kernel/sched/pragmatica_turbo.c#L96). |
| Confirmed correctness defect | Stop froze accounting before an already-running worker could report an OPP. Stop now settles the result before freezing the bucket. PM unpause explicitly re-arms pending work, which previously depended on a later scheduler or thermal event. [Stop](../../kernel/sched/cpufreq_schedutil.c#L1474), [rearm after PM](../../kernel/sched/cpufreq_schedutil.c#L426). |
| Confirmed inefficiency | Locked selection materialized credit on scheduler callbacks even when no rearm was possible. Eligibility now checks an absolute rearm boundary only when non-spending; catch-up at committed transitions preserves the elapsed credit. This avoids repeated clock and division work under the policy spin lock. |
| Hardware or firmware restriction | A soft expiry cannot preempt the worker or a driver call already in flight, and a live floor can make the downshift unavailable. ACME limits and protects the electrical OPP. Residents should be compared with the live CPU count, QoS, OCP/driver caps and thermal policy. |
| Plausible optimization requiring runtime evidence | The committed timestamp follows CPUFreq POSTCHANGE notifications and is a proxy for the hardware boundary. Pair short traces and driver timing before changing core notifier ordering or adding finer hardware accounting. A model that discounts idle time while a high OPP remains applied needs power and transition measurements. |
| No change recommended | Keep both bucket sizes, recharge powers, the 75% rearm threshold, the demand peak gates, the calibrated frequency tables, and the profile/thermal parameters through the next checkpoint. Current host timelines establish the policy behavior. They cannot establish a better hardware tuning point. |

| Commit | Implementation |
| --- | --- |
| `8fa66de5f5a4` | Track turbo rearm at the applied OPP and avoid sampling a provisional rate on profile changes. |
| `5df558cf2eb6` | Service expiry before ordinary backoff and re-arm on PM unpause. |
| `38f95607bca9` | Add a read-only turbo budget snapshot and extend the checkpoint collector. |
| `ef2f4e9a0bf9` | Settle committed turbo credit after in-flight work when stopping. |
| `7311d93aa3e8` | Retain permanent source-extracted accounting, selection and lifecycle fixtures. |

## Validation and next hardware checkpoint

Targeted Kbuild compiled nine arm64 objects with Clang 23.0.1, LLVM integrated assembly and `-flto=thin` and LLD linked them into an AArch64 relocatable. Targets covered schedutil/Pragmatica, turbo, config, budget, thermal, EMS provider, CPUFreq core and ACME. PERF-I, PERF-II and PERF-III passed with GCC and Clang under ASan/UBSan. The new fixtures extract kernel accounting, OPP resolution, timer, worker and completion logic, using the crownlte M3 calibration and source profile defaults on a deterministic mock clock. They cover short bursts, delayed and coalesced work, saturation, exact rearm, failed transitions, policy limits and thermal ceilings, pause and stop/start. They do not execute real SMP scheduling or hardware transitions. The collector passed shell syntax and fake-sysfs smoke checks. No device measurements were taken.

The read-only collector keeps its display, bus and storage data and adds CPU policy frequencies, CPUFreq residency, transition counts, Pragmatica profile and headroom settings, PELT multiplier, CPU QoS, EMS coverage and both thermal and turbo budget snapshots. The turbo debugfs file projects credit on a private copy. It updates no state and enables no tracing. [Collector](../../scripts/cadenza-perf-i-collect.sh), [turbo snapshot](../../kernel/sched/cpufreq_schedutil.c#L440).

```sh
adb shell 'su -c "sh -s baseline"' < scripts/cadenza-perf-i-collect.sh > baseline.txt
```

- Compare deltas of CPUFreq residency and transition counts in controlled repeated launches, scrolling, short pinned M3 bursts, sustained single- and multi-core CPU load, and matched A55 workloads. Record completion latency, energy, thermal readings and active core count in both profiles. The residency file uses CPUFreq `clock_t` units and has coarse granularity relative to individual turbo bursts.
- Use bounded captures of the existing `power:pragmatica_deferred_update`, `power:pragmatica_turbo_budget` and `power:cpu_frequency` events to separate the model's expiry time, the worker's decision and the applied downshift. Include CPU QoS constraints, MIF/INT residency, and concurrent camera/display/storage activity where relevant. The credit parameters and headroom can be reviewed once matched traces show whether legitimate bursts are clipped or spending continues well beyond expiry.
- Include screen-off idle, suspend/resume and ordinary hotplug. Compare before/after credit, profile, thermal model readiness and first-burst response. The debugfs files and trace events may be restricted by the device policy.
