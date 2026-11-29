# Exynos9810 offline USS/SSE calibration

This calibration yields a complete **single-worker CoreMark model** for the
28 measured OPPs and both execution classes. The CSV contains class capacities
in the donor's integer scale and class-specific, per-OPP *aggregate* power
candidates for offline scoring. It does not install a kernel model. A CPU-core
and shared-domain decomposition is still unidentified.

## Inputs and reconstruction

| Capture | Use | Trials |
| --- | --- | ---: |
| `fb64-32` | Performance for both clusters and classes, incremental power for M3 | 168 |
| `fb-diag3` | Corrected power at 455, 715, 1248 and 1794 MHz for both A55 classes | 24 |
| `fb-diag` | Earlier diagnosis of a biased A55 idle baseline. Excluded from every fit | 6 diagnostic windows |

Both sweeps report the same Exynos9810 Crown rev0.6 characterization kernel
and identical CoreMark build manifests. They use Alpine, verified AMOLED
powerdown, 180 seconds of stabilization, CPU0 housekeeping, a CPU4 anchor,
tickless isolation of CPUs 1–7, 300,000 iterations per worker and three
repetitions per architecture. A55 trials run on CPU1 with CPUs 0, 1 and 4
online. M3 trials run on CPU4 with CPUs 0 and 4 online. In the corrected sweep
the runner verifies SICD off with CPD on and logs restoration of SICD afterward.
The original M3 sweep has no equivalent SICD-off capture. Its positive deltas
are usable as those campaign's measurements, with an idle-mode systematic
uncertainty that the repetition spread does not bound.

The utility reconciles all JSON and journal trials, checks identities and
derived columns against CSV, and recomputes results from 14,648 samples.
It checks discharging status, CPU mask, worker affinity, sampled frequency and
phase residency counters. These establish the recorded measurement conditions.
Samples and software counters cannot prove instantaneous delivered clock
between samples. The measured kernel and power supply supply the only hardware
evidence here.

Battery power is `-I_µA × V_µV / 10^9` in mW for verified discharging samples.
Integrate adjacent samples by timestamp and hold the endpoint values to the
phase boundaries. Estimate the idle power at the active phase by interpolating
the before- and after-idle phase means by their mean sample timestamps.
Subtract that paired idle value from the active phase per trial, preserving
the sign. Median reduction is applied separately to the three repetitions.
Throughput uses completed iterations divided by the wall duration of the
active window, consistent across both builds. Energy per iteration is
`1000 × incremental_mW / iterations_per_second` in µJ/iteration.

The old A55 sweep has 59 negative deltas across 60 trials. All 24 corrected
A55 deltas are positive. A55 throughput moved at most 0.0079% across the
eight overlapping class/OPP medians, so one complete sweep supplies the
performance curve. Corrected A55 sampled LITTLE temperature was 23–26 °C
and battery voltage 4.152–4.206 V. The M3 sweep recorded 23–55 °C on BIG and
3.864–4.199 V. The MIF telemetry varied in both sweeps (reported raw values
421000–845000 for corrected A55 and 421000–1794000 for M3). No separately
controlled MIF sweep or rail-power measurement is present. Before/after idle
means differ by up to 48.0 mW on corrected A55 and 48.7 mW on M3. The range of
trial deltas is descriptive, with three repetitions and potentially
correlated gauge samples. It does not quantify absolute error.

## Power rows

A measured row uses the median of the three **paired deltas**, which may
differ from subtracting separately reported medians. Six missing A55 OPPs
per architecture use piecewise-linear interpolation in frequency between
adjacent corrected anchors. All estimates are internal to the measured range.
The sensitivity range on an interpolated row is the full observed min–max
of the six adjacent anchor deltas. This is a deliberately wide bracket
conditional on the intervening curve staying within those endpoints, with
no confidence-level or guaranteed-bound interpretation. These rows have
blank measured-only columns and zero power trials. The fit uses no voltage
estimate, extrapolation, clipping or enforced monotonic smoothing. The
measured medians and interpolated estimates happen to be monotonic in both
classes on both clusters.

| A55 MHz | AArch64 incremental mW (trial range) | AArch32 incremental mW (trial range) |
| ---: | ---: | ---: |
| 455 | 13.60 (4.94–15.67) | 14.42 (13.34–15.03) |
| 715 | 26.17 (7.19–29.71) | 16.76 (11.16–20.78) |
| 1248 | 54.85 (51.74–58.19) | 61.67 (56.01–74.43) |
| 1794 | 135.79 (122.63–140.79) | 124.76 (118.58–131.23) |

At 962 MHz M3, incremental draw is 223.53 mW for AArch64 and 219.85 mW
for AArch32. M3 throughput at 962 MHz is 6517 and 6340 iterations/s,
respectively, versus 6688 and 6703 at A55 1794 MHz. The corrected A55 costs
20.30 and 18.61 µJ/iteration there, against 34.30 and 34.68 for M3.
These are comparisons of one CoreMark worker under different cluster and
system conditions. In particular, all four A55 class contrasts have
overlapping trial ranges. The CSV preserves the central differences, but
they do not establish an architecture-level power advantage on A55.

The `power_*_candidate_uw` columns use rounded µW of **incremental
whole-device battery input for one worker**. They provide comparable
integer weights for the donor's dimensionless active-score calculation.
They cannot be assigned physical CPU-rail units, and the score itself is
not energy in joules. The N975F `fill_power_table()` synthesizes its rows
from `power-coefficient[-s] × f × V² / 10^9`. The captures contain no
per-OPP rail voltages or isolated CPU power, so this work supplies candidate
per-OPP rows for a future measured-table provider. It supplies no DT
`power-coefficient` or `power-coefficient-s` values. The CSV also
provides rounded mW weights for a donor-style 32-bit bounded-duty
score. Use 64-bit accumulation with the µW weights: even two fully busy
high-OPP M3 cores can overflow the donor's `unsigned int total_energy`
at µW resolution. A kernel port also needs to bound or widen the donor's
overloaded-path products, independently of the bounded-duty check.

## Common capacity normalization

On the N975F Linux 4.14.113 donor, `kernel/sched/ems/energy.c` uses `cap`
and `power` for USS (default bucket), and `cap_s` and `power_s` for SSE.
`kernel/fork.c` resets the child's `sse` to zero, then sets it in `copy_mm()`
if the child's nonzero `mmap_base` fits in 32 bits. There is no class
update on exec in this snapshot. For offline calibration, we associate
known AArch64 with USS and known AArch32 with SSE. This uses the intended
ABI distinction without adopting the donor's address-layout heuristic
as an ABI classifier. A future port needs an explicit compat ABI contract,
including exec transitions that avoid reinterpreting old utilization history.

Use **one** full hardware reference for both classes and clusters.
The fastest observed median is AArch64 M3 at 2704 MHz (18,351.443884
iterations/s), defined as capacity 1024. The CSV includes empirical
capacity `round(1024 × measured throughput / reference throughput)`.
That documents nonlinearity and does not directly replace an accounting
path built around linear frequency invariance.

For the donor-compatible columns, fit a through-origin throughput slope
to each class/cluster curve over the complete OPP set. Anchor the
reference slope at the measured 2704 MHz USS point. Express the remaining
slopes relative to that anchor and quantize them into dimensionless
`capacity-mips[-s]` indices on a common 10,000 basis. These indices are
neither physical MIPS nor values from the Samsung donor DTS. Generate
the actual rows with the donor's integer division:

```text
capacity(f, class, cluster) = floor(f_kHz × mips_index × 1024
                                    / (2704000 × 10000))
```

| Cluster | USS index | SSE index | USS/SSE at measured cluster maximum | Max. continuous fit error USS / SSE |
| --- | ---: | ---: | ---: | ---: |
| A55 | 5496 | 5510 | 373 / 374 at 1794 MHz | 0.09% / 0.08% |
| M3 | 10000 | 9671 | 1024 / 990 at 2704 MHz | 1.81% / 2.54% |

The empirical peak pair is also 373/374 on A55 and 1024/993 on M3.
M3 2002 MHz gives fitted 758/733 and empirical 745/739. M3 2314 MHz
gives fitted 876/847 and empirical 874/852. Integer division adds less
than one unit of row quantization. The near-equal A55 class coefficients
are workload-specific and should not be generalized to an ISA-wide
difference. The capacity fit shares a single denominator, preserves
both clusters' measured throughput ratios, and keeps the same scaling
when the exposed CPUFreq table or thermal policy removes high OPPs.

In the donor, `update_multi_load()` in `kernel/sched/ems/multi_load.c`
applies frequency scaling and the running task's class-specific CPU
scale. Runnable demand also includes waiting time. The `__normalize_util()`
conversion combines classes using the ratio of their capacities on the
same CPU. In USS units that is approximately
`U_uss + (cap_uss / cap_sse) × U_sse`, with the donor's Q10 truncation.
For the unsaturated energy calculation, `calculate_energy()` in
`kernel/sched/ems/energy.c` uses one selected row for the frequency group
and sums the per-CPU class terms:

```text
floor(1024 × U_uss / cap_uss) × power_uss
  + floor(1024 × U_sse / cap_sse) × power_sse
```

A pure class running at its capacity yields Q10 busy time of 1024.
Two half-busy classes on the same CPU total approximately 1024 with
integer losses. Saturation and fit policy remain scheduler decisions.
The donor also has separate overloaded-path handling. The offline
scoring check exercises the unsaturated equation, including its
full-duty boundary. It does not reproduce all donor placement policy.

### Requirements for a later kernel change

- Treat the model and accounting as a coordinated change. Cadenza's
  `arch/arm64/kernel/topology.c:update_cpu_capacity()` reads the legacy
  capacity row, and `kernel/sched/fair.c` combines architecture and
  frequency scales for PELT and derives `capacity_orig`. Replacing only
  EMS rows would compare old-scale utilization with the newly calibrated
  rows. A55's current legacy maximum of 198 illustrates the mismatch.
  Reconcile the generic capacity consumers, SchedTune, class-combined
  fitness/LBT and Ontime, RT/DL reservations and governor units together.
- Keep the fixed reference separate from policy-limited reachable
  capacity. Cadenza's `cpufreq_capacity_ref_freq()`, ACME's separate
  `capacity_ref_freq`, and `kernel/sched/ems/model.c:ems_read_opps()`
  already separate the reference from the filtered live OPP table.
  A future class tracker can use full class scale times current
  frequency over reference frequency, with a separate reachable row
  for constraints. The donor's current-frequency-over-policy-max
  convention uses a complementary policy-limited scale. Mixing that
  denominator with an additional cap reduction can apply the constraint
  twice. Do not renormalize at 2002 or 2314 MHz or assume the 2704 MHz
  calibration reference is selectable. Retain current CPUFreq, electrical,
  thermal and QoS eligibility, and leave uncaptured OPPs without a
  measured row.
- The linear class model gives a stable capacity ratio within each
  frequency group aside from rounding. An empirical per-OPP table
  could improve the fit but would also need corresponding
  frequency-to-capacity accounting and a consistent class conversion.
  This offline model selects the linear convention to match the donor.

## Shared costs and limits of offline scoring

Conceptually a measured point may contain core activity, changes in shared
cluster and interconnect activity, memory frequency changes, housekeeping
effects, and power delivery losses. For one class on one worker, a simplified
additive model has only one observation, `P1 = C + S`, and two unknowns.
Even an assumption of nonnegative additive contributions permits a continuum
of decompositions. For `n` equal workers with one shared charge, the
same idealized model gives `n·C + S`. At fixed `P1`, this ranges from
`P1` to `n·P1` under that assumption. Those extremes are a sensitivity
illustration, with no claim they bracket real hardware. For example,
M3 USS at 2002 MHz measures 937.70 mW with one worker. Four workers would
span 0.94–3.75 W in that toy model alone. Nothing here qualifies an
electrical operating region or predicts four-worker consumption.

Use the aggregate rows as a single-worker cost proxy. Applying the donor's
per-CPU sum to several CPUs would implicitly duplicate every shared
component in that proxy. Adding the old Samsung shared-cluster costs
would introduce a second estimate in incompatible units. No split,
multicore cost calibration, or idle-state power calibration is identified
by these captures. Mixed-class arithmetic is validated offline.
Mixed-class and multicore *power predictions* remain conditional on an
unmeasured decomposition.

## Reproduce and validate

Run from the repository root using Python 3.8 or later and the original
capture directories. The utility reads inputs and writes CSV to stdout.

```sh
python3 -B scripts/cadenza-uss-sse-calibrate.py \
    --full fb64-32 --a55 fb-diag3 > /tmp/ems-uss-sse-calibration.csv
cmp /tmp/ems-uss-sse-calibration.csv Documentation/cadenza/ems-uss-sse-calibration.csv
```

`fb64-32/results.json` SHA-256
`dc306cb693c08d40dc3a78fb59e2123e0ba4fe78cca11dc225b6ba5cfb3aa7c7`.
`fb-diag3/results.json` SHA-256
`e762988bea52431b1d5824dc03e7e9315adc2c7cb16d71249597fa3bb283f589`.

Validation covers matrix completeness, reconstructed sample arithmetic,
measured/interpolated provenance, integer capacity ordering, power bounds,
Q10 empty/pure/mixed scoring, fixed-reference scaling under reduced maxima,
and accumulator bounds. The CSV contains 28 paired rows (56 class/OPP
combinations), with 44 measured and 12 interpolated power entries.
No new measurements or kernel implementation changes were required.
