# TUNE-Ic Energy Step recurrence calibration

The source-extracted selection fixture uses all 14 A55 and 16 M3 admitted
rows captured at HC12. Each synthetic timeline starts with an empty PART
epoch and samples every completed 8 ms window. The first busy window is
averaged with a missing predecessor of zero. Power values are USS core
model proxies in µW. They do not represent measured rail power. Fixed
divisor comparisons use patient 0, 25% measured headroom, zero SPC and no
PART forecast, fork, I/O or DL votes.

Per step, the governor maps the preceding recurrence result into the live
eligible range, adds the fixed power increment and takes the first
eligible row at or above the budget, saturating at the last eligible row.
It scales the row's capacity by the mean of the two newest PART windows.
The step result then competes with other demand. A final upward OPP
rounding follows the capacity-to-frequency projection. The deferred
backend separately applies the 4 ms cadence, existing OPP-distance
eligibility, and driver limits. The tables show selections before those
operations. [Selection](../../kernel/sched/ems/energy_step_select.c),
[merge and resolver](../../kernel/sched/ems/energy_step.c),
[deferred backend](../../kernel/sched/cpufreq_deferred.c).

## Sustained full occupancy

| Domain | Divisor | Increment (µW) | Step-only progression (MHz) |
| --- | ---: | ---: | --- |
| A55 | 4 | 37714 | 715 → 1690 → 1950 → 2002 → 2002 → 2002 → 2002 |
| A55 | 5 | 30171 | 598 → 1690 → 1950 → 2002 → 2002 → 2002 → 2002 |
| A55 | 6 | 25142 | 598 → 1248 → 1690 → 1950 → 2002 → 2002 → 2002 |
| A55 | 8 | 18857 | 455 → 949 → 1690 → 1950 → 2002 → 2002 → 2002 |
| M3 | 4 | 258196 | 858 → 1586 → 2106 → 2314 → 2314 → 2314 → 2314 |
| M3 | 5 | 206557 | 741 → 1586 → 1924 → 2106 → 2314 → 2314 → 2314 |
| M3 | 6 | 172131 | 741 → 1469 → 1794 → 2106 → 2314 → 2314 → 2314 |
| M3 | 8 | 129098 | 650 → 1261 → 1586 → 1924 → 2106 → 2314 → 2314 |

A55 divisors 4 and 5 both reach the top on window 4, and 6 and 8
take five windows. M3 reaches the top on windows 4, 5, 5 and 6 respectively.
These are completed-history positions, not time-to-applied-frequency.
For A55 with divisor 4, window 2 starts from 715 MHz, adds 37,714 µW and
selects the 1456 MHz power row. Capacity 303 then projects to 1,458,187 kHz
and rounds to 1690 MHz. Divisor 5 takes the same rounded step from a
598 MHz first request. Divisor 8 changes more intermittent selections but
still jumps from 949 to 1690 MHz under full occupancy. The divisor is a
power increment, and neither frequency increments nor energy differences
are proportional to it. All four divisors produce progress under full
occupancy. Inbound driver and thermal constraints can still cap transitions.

## Other timelines

Each cell gives the recurrence-only OPP / final requested OPP in MHz for
the indicated windows. A dash denotes zero contribution from the
recurrence. Idle gaps and windows omitted for readability are described
below. Full output can be reproduced with
`ESG_TIMELINES=1 python3 scripts/energy-step-validation/run-selection-fixture.py`.

| Domain | Divisor | Burst W1, W4 | Alternating W1, W7 | Moderate W2, W7 | Limited W3–W7 |
| --- | ---: | --- | --- | --- | --- |
| A55 | 4 | 455/598, 715/949 | 715/715, 832/832 | 832/832, 832/832 | 1053/1053, 1053/1053, 1690/1690, 1950/1950, 2002/2002 |
| A55 | 5 | 299/598, 598/949 | 598/598, 832/832 | 715/715, 832/832 | 1053/1053, 1053/1053, 1690/1690, 1950/1950, 2002/2002 |
| A55 | 6 | 299/598, 598/949 | 598/598, 832/832 | 598/598, 832/832 | 1053/1053, 1053/1053, 1690/1690, 1950/1950, 2002/2002 |
| A55 | 8 | 208/598, 455/949 | 455/455, 598/598 | 455/598, 598/598 | 1053/1053, 1053/1053, 1690/1690, 1950/1950, 2002/2002 |
| M3 | 4 | 598/598, 858/1170 | 858/858, 858/858 | 858/858, 858/858 | 1469/1469, 1469/1469, 1924/1924, 2314/2314, 2314/2314 |
| M3 | 5 | 598/598, 741/1170 | 741/741, 858/858 | 741/741, 858/858 | 1469/1469, 1469/1469, 1924/1924, 2106/2106, 2314/2314 |
| M3 | 6 | 598/598, 741/1170 | 741/741, 741/741 | 741/741, 741/741 | 1469/1469, 1469/1469, 1794/1794, 2106/2106, 2314/2314 |
| M3 | 8 | 598/598, 650/1170 | 650/650, 650/650 | 650/650, 650/650 | 1469/1469, 1469/1469, 1794/1794, 2106/2106, 2314/2314 |

- **Burst** has 50% occupancy in window 1 and 100% in window 4, with
  measured demand of 20% and 38% of reference capacity at those points.
  All idle windows request minimum in this synthetic sequence. Changing the
  divisor alters the step lane while all four final burst requests agree
  within each domain.
- **Alternating** uses full busy and zero idle windows with no measured
  vote. Idle windows suppress the recurrence output. **Moderate** alternates
  occupancy 640/384 with continuous local runnable state and 20% measured
  demand. Several divisor choices converge to the same rounded plateau.
- **Limited** adds a ceiling in windows 3–4 (A55 1053 MHz, M3 1469 MHz)
  and a floor in window 4 (A55 715 MHz, M3 1066 MHz). Limits constrain
  eligible rows while the increment stays fixed. After the limits are
  removed, the recurrence continues from its latest computed result.
- **Measured-dominated** adds a sustained measured vote of 95% of reference
  capacity. Its headroom saturates at the policy reference, so every
  divisor requests the top OPP from window 1 while recurrence-only
  progress follows the sustained table. Margins and step settings need
  separate experiments.

## Patient qualification

Samsung checks that all inspected completed history entries are strictly
greater than 950/1024. Its window is 4 ms, with ten history entries.
Cadenza has ten 8 ms windows, with generation and epoch tracking and
completed-entry validation. Donor patient 1 uses one nominal 4 ms
window. Cadenza patient 1 and 2 qualify against one or two nominal
8 ms windows. Window alignment and partial first windows matter.
A new recurrence still computes while its contribution is masked, so a
qualified window can immediately expose the cached result. For example,
newest-first 1024/950 passes patient 1 and fails patient 2. The gate can
suppress the recurrence contribution to short bursts while measured
demand, PART, fork and I/O remain available. Frame and wake latency
therefore still require matched device comparisons before adopting a
nonzero default. [Donor patient loop](../../../SM-G998B_15_Opensource/Kernel/kernel/sched/ems/energy_step.c#L949),
[donor PART](../../../SM-G998B_15_Opensource/Kernel/kernel/sched/ems/multi_load.c#L240),
[native window](../../kernel/sched/ems/part.h#L8).

The checkpoint #13 single-variable matrix and control lifetimes are in
[Energy Step calibration](energy-step-calibration.md). Start from 25%
headroom, divisor 4 and patient 0 in both domains. Compare M3 divisor 6
first, then A55 divisor 6 only if its step lane often wins. For patient
qualification, compare 1 against 0 with all divisors restored. Evaluate 2
separately if the one-window result supports testing a stronger gate.
Return to the baseline between trials and keep headroom comparisons
separate.
