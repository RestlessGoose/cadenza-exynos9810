# Exynos9810 freqbench and EMS calibration audit

## Findings

The November 26 crownlte capture supports a provisional **single-worker
incremental battery-power curve** per tested OPP. It cannot determine CPU-rail
power, separate core and shared costs, or calibrate multicore placement. Both
production capacity and energy tables should remain unchanged.

The raw power correction matters. The harness subtracts the **median**
housekeeping sample (599.939756 mW), while its JSON summary stores the **mean**
(642.884268 mW). Adding the mean back overstates every active and paired
incremental estimate by 42.944512 mW. The CSV's published power, energy, and
ULPMark columns all use the original housekeeping subtraction.

| CPU and MHz | CoreMark iter/s | Active device mW | Paired idle device mW | Active minus idle mW |
| --- | ---: | ---: | ---: | ---: |
| A55 455 | 1686.5 | 440.1 | 484.1 | **−44.0** |
| A55 1794 | 6658.0 | 637.9 | 507.1 | 130.8 |
| M3 962 | 6625.4 | 727.4 | 445.1 | 282.3 |
| M3 1469 | 10460.3 | 1002.6 | 453.9 | 548.6 |
| M3 1794 | 12605.0 | 1478.9 | 682.9 | 796.0 |
| M3 1924 | 13603.4 | 1673.3 | 679.8 | 993.5 |
| M3 2314 | 16118.2 | 2360.4 | 770.2 | 1590.2 |
| M3 2704 | 19030.7 | 3895.6 | 1093.2 | 2802.4 |

See [the 28-OPP derived CSV](ems-freqbench-derived.csv) for unrounded values,
sample counts, mean/median, sample SD, extremes, percentiles, drift, fit and
validity status. At comparable CoreMark throughput the A55 1794 point is
0.49% faster than M3 962 and draws about 89.5 mW less whole-device power in
this experiment. Their idle baselines and online CPU masks differ. Whole-device
M3 efficiency is broad around 1066–1469 MHz (roughly 10.1–10.4 iterations/mJ,
highest at 1469 in this capture, about 4.9 at 2704). A55 1690 and 1794 are
around 10.6 and 10.4 iterations/mJ. These are results for this CoreMark binary,
board state and test harness.

## Reproduction and provenance

Run from the repository root with Python 3.8 or later. Standard output is CSV
and standard error contains the run-level checks. Inputs are read-only.

```bash
python3 -B scripts/cadenza-freqbench.py ./fb3 > /tmp/ems-freqbench-derived.csv
python3 -B scripts/cadenza-freqbench.py ./fb3 --scenarios > /tmp/ems-freqbench-scenarios.csv
cmp /tmp/ems-freqbench-derived.csv Documentation/cadenza/ems-freqbench-derived.csv
cmp /tmp/ems-freqbench-scenarios.csv Documentation/cadenza/ems-freqbench-scenarios.csv
python3 -B scripts/cadenza-ems-fixture.py
```

The analyzed `results.json` SHA-256 is
`bd2f06cca4e133c06692cc65c86e52cda1e6aaf9b29e1fb917e241720fdb8d77`.
The inspected local freqbench checkout is `9eb16ad` plus local Exynos9810
changes. Its `bench.py` and `rd/bench.py` match SHA-256
`c0cfdb5975eb4fc94655589a3ffb7b9bd5c79b1dcb061b9795d013f29fb299c2`.
The matching logs and arithmetic support this harness attribution. The capture
does not contain the ramdisk executable hashes or a complete installed kernel
configuration. The CSV artifacts here are derived statistics and synthetic
model results. The captures stay outside version control.

### Method and capture checks

- `device.txt` identifies a Crown rev0.6 Exynos9810 board.
  `versions.txt` records Cadenza 4.9.337, Clang 23.0.1 #6 and Python 3.8.5.
  Benchmark-branch commit `ee7c807f639d` enables `NO_HZ_FULL`, RCU callback
  offload, 100 Hz and the userspace governor and disables CPU frequency-times
  accounting. `cmdline.txt` confirms `isolcpus=1-7 nohz_full=1-7 rcu_nocbs=0-7`.
  `init.sh` pins the harness and sampler to CPU0, tries to disable automatic
  hotplug for manual control and keeps results in tmpfs during sampling.
  `bench.py` pins CoreMark to the measured CPU for 300,000 iterations.
  The process list is a minimal benchmark environment with kernel threads,
  and uptime is about 29 minutes when saved. Full tickless isolation did not
  eliminate interrupts or housekeeping.
- Initial baseline has CPU0 and the required CPU4 anchor online at their
  minimum frequencies. The A55 sweep adds CPU1, so CPU0 and CPU1 share the
  frequency request while CPU4 remains online at 650 MHz. The M3 sweep
  offlines CPU1, leaves CPU0 at minimum and loads CPU4 with CPUs5–7 offline.
  The kernel records CPU1 online at 86.144 s and shutdown at 1070.479 s.
  `cpuinfo.txt` and the post-run IRQ header show CPUs0 and 4. The pre-run IRQ
  header shows all eight, and MCT tick IRQ counters include 181527 for CPU0
  and 46760 for CPU4 at the end. Those accumulated counters cannot establish
  the disturbance of any one sample. The dataset has 1784.580 s elapsed and
  1462.961 s of timed CoreMark commands.
- `run.log`, JSON and CSV agree on all 10 CPU1 requests (455–1794 MHz) and
  18 CPU4 requests (650–2704 MHz). The harness sets min/max and checks their
  readback, then verifies `scaling_cur_freq == requested` after a 100 ms
  settling interval before each idle/load pair. Successful completion
  therefore establishes the pre-test software readback for all steps, and
  CPUFreq residency files have nonzero time at each, including 2704 MHz.
  `total_trans` reports 13 and 20 for policies 0 and 4. The counters are
  cumulative and there is no continuously sampled frequency, delivered-clock
  trace, transition matrix, or per-phase QoS/thermal state. The capture
  cannot establish whether any transient restriction occurred.
- Kernel logs show 60 discharging readings with no cable. Battery monitor
  snapshots show voltage 3963–4245 mV, net current −914 to −95 mA and fuel-gauge
  SOC 97–100%. Battery temperatures span 25.4–27.0 °C, USB 25.2–27.1 °C and
  charger sensor 25.4–32.6 °C. Zone 0 reports 27, 28 and 33 °C at boot times
  515, 1035 and 1555 s. Active cooling and stock voltage tables are reported
  by the operator. The files do not log the cooler settings, per-step die
  temperature, OPP rail voltage or electrical headroom. Battery voltage
  falls during the ascending sweep, especially at high M3 loads.
- The harness prefers a Maxim `batt_current_ua_now` node, falls back to
  `current_now` and applies the Exynos mA quirk using a magnitude heuristic.
  Cadenza's Samsung battery driver supplies the explicit µA node and exports
  battery `voltage_now` in µV. The MAX77705 fuel-gauge API supports both
  current units. The harness converts to mA and mV then records
  `abs(mA * mV / 1000)` as mW. Current sign and individual voltage readings
  were not saved in the JSON. Kernel log discharge sign supports treating the
  recorded magnitudes as battery output. The capture cannot verify which
  sysfs node or scaling branch was selected per sample. Voltage may be
  cached by the driver. The analysis takes no absolute value of a difference.
- Sampling sleeps ahead of the first read. The housekeeping window is 60 s
  at roughly two-second intervals in the harness (29 samples). Its JSON
  duration/energy is erroneously computed with a five-second literal and
  was not used. Per OPP the harness settles power for another 3 s and
  samples idle for 5 s, yielding four samples. Active samples are about one
  second apart, 44–177 per A55 OPP and 15–64 per M3 OPP. Time stamps per
  sample are absent. Power uses an unweighted arithmetic mean; energy is
  mean times measured command time. The tool restores the offset to each
  active sample before aggregating and computes paired idle differences.
  Whole-device iterations/mJ use actual workload iterations divided by
  reconstructed active energy; throughput still uses CoreMark's own timer.

## Uncertainty and model identification

Housekeeping spans 462–862 mW with sample SD 114.8 mW. The first eight
samples average 812.5 mW and the remaining 21 average 578.3 mW. The offset
can be reconstructed exactly, but this window is unsuitable as a fixed
physical baseline. At each OPP, use that OPP's adjacent idle window.

- A55 active sample SD spans 26.8–50.1 mW; paired idle SD spans 6.2–58.6 mW.
  At 455 MHz the active samples range 341.8–601.7 mW and idle 453.3–540.3
  mW. The active mean in the second half drops 28.5 mW. The signed −44.0 mW
  estimate spans zero when using the descriptive quantile envelope
  (−138.9 to +56.7 mW), so this row is unsupported for fitting. The envelope
  also spans zero at 598, 715, 832, 1053 and 1248 MHz despite positive means.
- M3 active sample SD spans 27.7–60.9 mW and paired idle SD 7.7–58.7 mW.
  The largest active half-window shift is about +43 mW at 1794. All M3
  incremental envelopes stay positive. At 2704 the envelope is
  2749.9–2840.2 mW. Tukey fences flag 25 A55 active and 1 idle sample,
  and 13 M3 active and 4 idle samples. A55 455 alone accounts for six
  active flags. No samples are discarded. With four idle readings and
  fuel-gauge autocorrelation, neither the outlier flags nor
  `[P10(active) - P90(idle), P90(active) - P10(idle)]` are confidence
  intervals for the mean. No repeat or randomized order is present.
- CPU0 shared frequency on A55, the mandatory M3 anchor, PMIC losses,
  cooling/temperature drift, gauge latency and system background power all
  contribute. The M3 idle rise from 392 to 1093 mW includes frequency
  dependence but cannot be attributed exclusively to the M3 cluster.
  Crownlte DTS `cpufreq-domain` DM constraints include CPU-to-MIF
  `mif-perf` data and MIF guidance. ACME's `init_constraint_table_dt()`
  and `init_constraint_table_ect()` build those constraints, and memory
  traffic can vote independently. No MIF/INT residency, rail voltage or
  rail current accompanies these power rows.
- The retained provisional curve fits the positive per-OPP incremental
  means with equal-OPP-weight isotonic least squares (pool adjacent
  violators). This checks the effect of smoothing while making no
  (V^2 f) assumption without rail measurements. M3 is already monotone.
  A55 gives about 29.6 mW at 598–832 MHz, 57.4 at 949–1248, 98.4 at
  1456–1690 and 130.8 at 1794. The negative 455 MHz row is signed in
  the CSV with a missing fitted value. Positive but noise-sensitive rows
  retain explicit flags. No interpolation or extrapolation fills this
  gap. The fit imposes monotonicity as an experimental constraint, with
  no claim that the hardware's incremental system power is monotone.

One aggregate at a frequency can estimate (P(1 {
m busy}) -
P(0 {
m busy})) for this workload and online mask. Any combination
of core dynamic cost, shared activation, idle residency redistribution
and MIF response with the same sum can explain that row. Using
whole-device power as per-core cost would charge housekeeping repeatedly.
Adding existing Samsung shared coefficients to the measured increment
would mix relative units with battery units and may count shared power
twice. This dataset supports a provisional aggregate only. It supports
neither a component decomposition nor a multicore calibration.

## Capacity normalization audit

`382390d66c5d` uses a common nominal 1024 scale
(`include/linux/sched.h`, `SCHED_CAPACITY_SCALE`). Three distinct quantities
matter. The DT maximum is the model's uncapped capacity. Runqueue
`capacity_orig` already reflects CPUFreq policy maximum. Effective fair
capacity additionally accounts for non-fair use. Current frequency is
another factor. Applying an absolute frequency ratio to a value already
scaled by policy maximum can count the policy cap twice.

| Path and source | Capacity input and consequences |
| --- | --- |
| Topology and DT | `kernel/sched/energy.c:init_sched_energy_costs()` resolves CPU `sched-energy-costs` phandles to per-core and per-cluster `busy-cost-data` (capacity/cost pairs) and `idle-cost-data`. In `arch/arm64/kernel/topology.c`, the MC/DIE topology provides `cpu_core_energy()` and `cpu_cluster_energy()`; `update_cpu_capacity()` uses the last core row for the static topology scale, 198 on CPUs0–3 and 1024 on CPUs4–7. Capacity here follows those tables, with no independent `capacity-dmips-mhz` calibration on this board. Core and shared capacities must match for EMS. |
| Frequency invariance | `drivers/cpufreq/cpufreq.c:scale_freq_capacity()` records current/policy-max and policy-max/cpuinfo-max independently in Q10. `arch/arm64/include/asm/topology.h` selects the frequency accessor. `topology.c:scale_cpu_capacity()` uses static scale times the maximum-frequency factor. `fair.c:capacity_curr_of()` multiplies `capacity_orig` by current/policy-max. Thus current/cpuinfo-max is applied once in the ordinary path, subject to fixed-point floors and update timing. |
| Fair PELT and freqvar | `kernel/sched/fair.c:__update_load_avg()` scales elapsed contributions by frequency and the running utilization sum also by CPU capacity. `CONFIG_SCHED_WALT` is off. `CONFIG_FREQVAR_TUNE` uses `kernel/sched/freqvar_tune.c:freqvar_boost_vector()`, which starts with architectural capacity and can increase the task contribution by a frequency-indexed margin. The crownlte `schedutil/domain@0` and `domain@1` boost tables differ. Runqueue and task utilization contain decaying history and reflect where and at what speed it accrued. A single wakeup conversion from prior cluster or instantaneous OPP cannot rescale migrated/history-bearing PELT consistently. |
| Reservations and load balancing | `fair.c:update_cpu_capacity()` caches `cpu_capacity_orig` and its 125% margin, updates the root-domain maximum and eHMP, then uses `scale_rt_capacity()` to reduce effective capacity using RT PELT and DL bandwidth (the DL term divides by architectural capacity). It propagates effective capacity into group min/max/sum. `sched.h:capacity_of()`, `capacity_orig_of()`, `__cpu_util()` expose these values; the latter clamps CFS plus RT to orig. `fair.c:update_group_capacity()`, `group_has_capacity()`, `group_is_overloaded()` and the busiest-group/active-balance paths consume them. A scale change also changes normalized load and the relative capacity of domains. |
| SchedTune | `fair.c:schedtune_task_margin()` and `schedtune_cpu_margin()` use the corresponding CPU's `capacity_orig` for positive headroom; negative boost is proportional to the signal itself. `boosted_task_util()` and `boosted_cpu_util()` serve legacy placement and the governor. `tune.c` derives a legacy platform energy normalization range from the scheduler group tables, used by `fair.c:normalize_energy()` / `energy_diff()` for payoff. That energy range is separate from utilization calibration. Current EMS dispatch preserves eHMP for signed nonzero SchedTune constraints. |
| eHMP, overutilization and Ontime | `ehmp.c:cpu_util_wake()`, the energy-placement helpers and migration paths compare demand with orig/current capacity or policy-specific thresholds. `cpu_overutilized()` falls back to the fair formula using effective capacity and margin when the crownlte top threshold is disabled. `lbt_update_overutilized()` derives the bottom threshold at 35% of capacity on crownlte. `ontime_update_load_avg()` separately accumulates runnable demand using architecture and frequency scales. `init_ontime()` reads board thresholds 79 up, 128 down, 8192 µs residency, overriding derived defaults. Changing capacity while leaving those absolute load thresholds alters Ontime's effective behavior. |
| Fluid RT | `kernel/sched/rt.c:update_rt_rq_load_avg()` uses architecture/frequency scaling; `select_task_rq_rt_fluid()`, `find_lowest_rq_fluid()` and the victim choice use task/CPU demand, orig/architecture capacity and separate RT thresholds. These paths remain active independent of EMS fair-class placement. |
| Samsung hotplug | `drivers/soc/samsung/exynos-hotplug_governor.c:exynos_hpgov_max_freq_control()` and `exynos_hpgov_update_cpu_capacity()` update policy limits and rebuild the affected scheduling-group capacity view after changes. Cluster loading in `exynos_hpgov_update_avg_cl_load()` uses orig capacity and clipped CFS util, while its heavy/idle classification uses absolute board thresholds (M3 600/106, A55 180/46). Core-count frequency constraints are separate from these load thresholds. `get_hpgov_maxfreq()` uses CAL max for one, the board's 2314 MHz cap for two and its 1794 MHz quad cap for three or four, subject to live policy/QoS. The production DTS separately declares an M3 policy maximum of 1924 MHz. A standalone single-core 2704 result cannot change those controls. |
| Schedutil and ACME | `kernel/sched/cpufreq_schedutil.c:sugov_get_util()` uses boosted util, optionally discounts a configured RT fraction, clips PELT util at architectural capacity and passes that capacity as the governor denominator. `get_next_freq()` maps util/max with the freqvar tipping point and policy maximum (current frequency if non-invariant), then resolves an actual OPP. Shared-policy selection compares the utilization fractions. ACME and DM enforce policy, PM QoS, firmware OPPs and thermal/platform constraints downstream. Re-scaling util or capacity exclusively in EMS does not change the OPP the governor selects for that load. |
| EMS | `kernel/sched/ems/model.c` snapshots the legacy DT model, physical CPUFreq grouping and CAL-backed OPPs. `opp.c:ems_map_opp()` computes floor(last capacity × OPP/ref frequency) once and interpolates costs with upward integer rounding inside the legacy capacity range. `energy.c:ems_group_range()` derives the reachable OPP interval from policy and ACME QoS including the verified DM conflict handling. `placement.c:ems_fair_capacity()` applies the runqueue's effective/orig fraction to that fresh ceiling, so it preserves RT/DL capacity reservation without applying policy-max reduction twice. CFS demand fits the fair remainder, CFS plus RT fits the OPP ceiling, and RT is counted as busy demand once. Current frequency is sampled for reporting, not to shrink the candidate ceiling. The waking task's attached PELT is subtracted from its accounting CPU where applicable and added once to each hypothetical destination. |

At uncapped peaks, the legacy ratio is 1024/198 = 5.17. CoreMark implies
19030.7/6658.0 = 2.86, or A55 358 if floored on an M3-2704-anchored scale.
The measured throughput columns show what that normalization would mean
for this workload; at A55 1794 and M3 962 they give 358 and 356, whereas
production capacities at those OPPs are 198 and 364. Replacing the EMS
capacity column alone would allow tasks against a larger theoretical
ceiling while their PELT, eHMP fit, RT/DL reserve, hotplug and schedutil
remain in the old scale. Replacing the DT endpoints alone also changes
all the dependent paths above and may distort fixed thresholds.

The official N975F donor is Android 12 OSRC Linux 4.14.113. Its
`kernel/sched/ems/energy.c` reads `capacity-mips[-s]` and
`power-coefficient[-s]`, fills frequency-keyed power from
coefficient × frequency × voltage², and fills normal/SSE capacity from
frequency × MIPS relative to the fastest reference. `init_sched_energy_table()`
publishes the maximum scale through `topology_set_cpu_scale()`, updates
domain capacity and triggers topology refresh.
`sched_cpufreq_policy_callback()` and the CPU frequency-capacity update
path rescale from the saved original capacity. Its ARM64 topology hooks
use topology CPU/frequency scales, and its EMS energy evaluation
`calculate_energy()` weights the normal and SSE active contributions
at the coregroup state chosen by peak utilization. It has separate
utilization signals and no equivalent of Cadenza's shared idle charges
in that estimator. `select_eco_cpu()` compares the absolute costs against
the previous CPU using the strict 1/64 margin. This is evidence for a
coordinated capacity source and policy, not a source of Exynos9810
coefficients.

For a calibration proposal, first collect throughput per frequency across
integer, branchy, cache/memory and vector workloads. Include mixed real
UI workloads, same-binary pinning, stable governor state and counters for
delivered frequency and stalls. Estimate a robust cluster-level peak
ratio with workload dispersion, and test whether linear scaling with
frequency is adequate under each workload. Establish a single boot-time
normalization anchor from verified silicon OPP data, independent of
current caps. Recompute both core and shared capacity rows and preserve
the meaning of the frequency factors. Audit fixed Ontime, hotplug and RT
thresholds individually, including groups, boosts, thermal caps and
root-domain updates. Start with two separate experiments, an energy-only
change using the legacy utilization/capacity scale, then coordinated
capacity calibration after workloads substantiate it. Use separate boot
profiles for any scale experiment so history does not cross scales.

## Offline scoring and interpretation

[The scenario CSV](ems-freqbench-scenarios.csv) exercises 18 deterministic
snapshots with four model variants. CPU numbers identify positions in the
fixture. A dash in the background vector marks an offline CPU. The fixtures
supply CFS loads after accounting-source subtraction, all online CPUs
eligible, zero RT/DL reservations, and fixed frequency intervals resolved
before scoring. The frequency list comes from the hardware sweep and the
legacy costs directly from the crownlte board DTS. This reproduces the
capacity interpolation and candidate scoring, with no attempt to simulate
live scheduling, QoS arbitration, idle states or locking.

For each model, choose the lowest allowed OPP whose capacity covers peak
group demand. Clip base per-CPU demand to the reachable cap, and require
`background + task < ceiling` for placement. Prune to the least-loaded
nonprevious CPU per group plus the previous CPU if it fits. Compute

```text
B = floor(sum(clipped loads) * 1024 / selected capacity)
Q = min(B, 1024)
E = B*core + (busy_cores*1024 - B)*core_shallow
    + (online_cores - busy_cores)*1024*core_deep
    + Q*shared + (1024 - Q)*selected_shared_idle
```

Shared idle uses shallow for a busy group and deep otherwise. Sum group
costs across the whole synthetic system, keep signed gains above the base,
break ties on previous CPU then CPU number, and accept a migration only
if `best_total < prev_total - (prev_total >> 6)` whenever previous fits.
The CSV lists each ranked candidate as CPU:signed-gain:kHz (a question
mark means an unavailable gain). Totals retain the 1024 busy scale.
Legacy power is relative. Fit power is rounded to integer µW and **only
the synthetic alternatives** assign 0%, 50% or 100% of the fitted increment
to shared active power, with the remainder assigned to per-core power.
These variants use zero idle cost and omit housekeeping throughout each
comparison, because these terms are unidentified. They share capacities
with the legacy model to isolate the change in costs. Models cannot
compare numerical totals across unit systems. The split extremes are
sensitivity cases, not physical bounds. At one fully loaded core each
split exactly reproduces the aggregate fitted increment at that OPP.
Unmeasured A55 455 MHz with work causes the comparison to decline. The
fixture does not skip to a higher modeled state.

- Idle periodic wakes and wakes with an already-active M3 are
  unresolved at the normal 455 MHz A55 floor. At an explicit 598 MHz
  floor all variants retain the A55 in those snapshots. That is
  sensitivity to a noise-sensitive A55 fit, not validation of a new
  minimum frequency.
- Light A55 load retains the A55. A saturated A55 group sends the
  synthetic wake to M3 for every model. The 832 MHz boundary scenario
  moves the A55 to 949 MHz and changes relative costs without changing
  the winning CPU. The equal-throughput A55 1794 / M3 962 comparison is
  supported as a single-worker measurement in the first table. Inputting
  it as one common scheduler utilization would mix the two scales.
- Activating an idle M3 and the 1690 MHz pinned-M3 case both switch to M3
  for the 0% and 50% shared fits, and stay on A55 for the 100% shared
  fit and legacy costs. Splits also change multiworker outcomes for
  two online M3 cores. At high synthetic demand the 1-/2-core ceiling
  scenarios permit 2002 MHz, while the 3-/4-core ceiling scenarios
  decline (1794 MHz cap). Their frequency limits are from vendor policy
  design and do not certify any multiworker operating point.
- The util-10 OPP-boundary scenario gives legacy previous and best
  totals 636884 and 626986. The saving of 9898 falls short of the
  strict margin of 9951, so the raw M3 recommendation stays on A55
  after hysteresis. The fitted variants rank A55 first or tie with it.
  The negative fitted gain on A55 in some variants comes from
  a capacity-state change on a smoothed cost plateau, where the Q10
  busy fraction drops for all cores. It is a model result, with no
  demonstrated hardware saving.

The data make reduced M3 recommendations plausible in some cases,
especially when a low-use A55 is already active. They can also increase
recommendations in others. Stage 2A's small-task distribution cannot be
predicted reliably from these curves. No local EMS shadow/active capture
was found in the workspace or the neighboring source trees searched.
Even the described trace events carry selection summaries rather than
the full per-CPU post-subtraction CFS/RT/DL snapshot, eligible mask, OPP
bounds and state needed for replay. Retrospective replay needs those
fields from the same evaluation. The scenario results are synthetic.

## Integration after characterization

Keep the current selector, eligibility, constraints, OPP lookup, accounting
and hysteresis. Add a validated data provider at model initialization
only when a board/silicon-specific characterization is complete. Key
immutable rows by CAL-backed physical frequency. Carry reference
capacity, core busy, shared busy and per-idle-state costs with explicit
units, test provenance and operating range. Convert units once during
initialization, verify row coverage under QoS/hotplug changes and check
arithmetic bounds. Require a coherent provider for every participating
group. Fall back as a whole to the legacy model if data is missing or
unsupported, avoiding mixed relative and physical costs in the same
total. A future device-specific DTS binding could select static tables
with characterized provenance, while the constraints and actual
supported frequencies still come from CAL/ACME at runtime.

If measurements expose a substantial CPU↔MIF dependency, characterize
it separately from per-cluster cost. A shared interconnect cost, if
eventually modeled, belongs to the common scope once. An initial
integration can limit its calibration to measured shared-domain conditions
while leaving deployment on the legacy path elsewhere. The hot path
should use precomputed/native tables and existing snapshots, with no
allocation or interpolation. Expose selected provider, OPP coverage
and calibration bounds through the existing read-only diagnostics.
Keep the independent capacity-scale proposal outside that first
energy-provider experiment.

## Minimal supplementary measurements

1. Repeat 455, 598, 949 and 1248 MHz A55 plus a 1794 reference, and M3
   962/1469 MHz as comparison anchors. Interleave paired idle/load/idle
   blocks with matching online masks and housekeeping. Stabilize display,
   radios, gauge cadence, charge state and starting temperature, and use
   long enough idle/load blocks to observe drift and gauge settling.
   Save timestamped signed current and voltage separately, achieved
   OPP, CPU residency and clocks, temperature and MIF/INT residency.
   Report repeated block-to-block effects with paired uncertainty.
2. Add a second CPU-heavy workload with a different instruction mix and
   a cache/memory workload at those OPPs. For the A55/M3 ratio, use the
   same binaries and check throughput, delivered frequency and stalls.
   Add a small UI-style periodic workload for latency and residency.
3. At already verified safe frequencies for the tested online mask,
   run 0–4 active workers with the online mask held constant. Include
   synchronized and staggered worker bursts for comparable summed busy
   time and different shared busy time. Fit the incremental
   `n=1..4` slopes and the cluster-active intercept against matched
   idle controls and measured shared residency. Repeat with the other
   cluster idle and lightly active, with comparable MIF state, then test
   differing measured MIF workloads. If additivity fails, retain the
   measured aggregate and report residual interactions instead of
   assuming a core/shared split. Independent rail measurements would
   make this attribution more defensible.
4. Keep stock voltages and all Samsung hotplug, thermal and electrical
   controls. Verify the existing allowed ceiling for the actual mask
   during each block and stop on frequency/thermal deviation. Do not
   infer safe concurrent frequencies from one-worker testing. Start
   multicore comparisons below existing limits at jointly validated
   frequencies. Leave high single-core points to single-core tests.
