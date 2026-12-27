# R01 performance defaults

These settings are native defaults. The qualification scripts are optional
root-shell tools. Use one writer between workloads and inspect status before
changing any selector. A reboot reapplies the compiled defaults unless a
later writer overrides them.

## GPU

| Setting | GPU-II (current) | Original R01 | Original GPU-I-C A |
|---|---|---|---|
| Power policy | coarse_demand | coarse_demand | adaptive |
| Inter-frame power-off | disabled | disabled | enabled |
| Shader timer | fixed two 400 µs ticks | fixed two 400 µs ticks | adaptive |
| DVFS poll interval | 8 ms | 16 ms | 30 ms |
| Highspeed target | 546000 kHz | 455000 kHz | 338000 kHz |
| Highspeed load | 70% | 85% | 94% |
| Runtime autosuspend delay | 250 ms | 50 ms | 50 ms |
| Top-end `up` (`546`/`572` MHz) | 85% | 99% | 99% |
| Mid-high `staycnt` (`455`/`546` MHz) | 3 | 1 | 1 |

All profiles use interactive DVFS, zero highspeed delay, and a qualified
maximum of 598000 kHz. `staycnt` remains 5 on 572000/598000 kHz and 1 on
260000–385000 kHz; `598000 kHz` `up` stays at 100 (inert at max clock).
The ceiling is not a lock. Thermal limits, hints and power state can
affect readback. The fixed budget starts at shader idle. Timer delivery
may be later.

Additional GPU-II defaults and fixes (`0e637f02fcb3`–`35985a377bea`):

- Pure OpenCL fallback: `build_cl_pmqos_table()` inherits `mif_min`,
  `little_min`, `middle_min` and `big_max` from `clock_table` when
  `gpu_cl_pmqos_table` is omitted in DT (`0e637f02fcb3`).
- Cold-wake bump: `gpex_pm_power_on()` / `gpex_clock_reconcile_locked()`
  raises cold wake from runtime suspend to at least 385000 kHz without
  pinning (`61dd623e07dd`).
- Touch busy hint: `ib_set_booster()` calls non-waking `gpex_pm_mark_busy()`
  on the `IB_HMPBOOST` rising edge (`35985a377bea`).
- On-device verification (Note9 `crownlte`): Geekbench 6 Vulkan scored
  4787 (598 MHz ~91.8% busy residency, 40 °C, MIF at 1794 MHz);
  `always_on` made no difference to UI feel.
- Boot trace cleanup (`6c030d5b9b4b`, `6ee4d93ae658`): removed the 4
  Samsung OSRC `trace_printk()` / `trace_puts()` callers (`mm/vmscan.c`,
  `ion_rbin_heap.c`, `mstdrv.c`, `decon_core.c`) to silence the
  `trace_printk() being used` boot banner on the next full build.

The shared Mali node selects the initial policy and interactive parameters.
The cadenza,fixed-shader-hysteresis flag selects the full tick budget during
timer initialization. The cadenza,ifpo-supported flag keeps the IFPO control
available when gpu_inter_frame_pm starts at zero. Runtime suspend remains
independent of the inter-frame gate.

With the R00 qualification copy of gpu-i-c.sh, use the following commands.

- `sh gpu-i-c.sh snapshot` reads settings and available counters.
- `sh gpu-i-c.sh r01` restores production settings, equivalent to profile
  E 85 followed by `set shader_fixed 1`. E alone clears fixed hysteresis.
- `sh gpu-i-c.sh legacy` restores A. The historical `restore` alias and
  failed-write fallback still target A. Verify the readback on failure.
- A–E and individual `set` operations remain available for experiments.

The profiles check the governor, timer and delay. They do not reset
external frequency locks, thermal conditions, hints or counter history.

## Memory and display

Both selectors start at 1 before any vote. BTS uses the existing adaptive
MIF curve with 40/45/55/65% anchors. INT keeps 70%, four channels and the
16-byte divisor. Display uses the workload estimate on the first frame.
No monitor or ALT-DVFS path is enabled.

| display-h.sh argument | Adaptive BTS | Workload display |
|---|---|---|
| r01 or FH | on | on |
| legacy | off | off |
| F | on | off |
| H | off | on |

BTS reconciles existing votes immediately. Display latches the selected
policy at the next frame calculation. After a switch, submit a new frame
and check the active controller's committed value during motion. The
standalone bts-f.sh accepts r01 or adaptive for on and legacy for off.
It leaves the display selector unchanged.

### Device checks and restoration

Run from the directory containing the R00 qualification scripts, as root.
Before making changes, check the untouched boot with the screen active.

~~~sh
sh gpu-i-c.sh snapshot
sh display-h.sh status
~~~

Check for coarse_demand, fixed shader timing, IFPO off, 8 ms polling,
546000/70/0 highspeed settings, 250 ms autosuspend delay and interactive
DVFS. In debugfs check
bts/bandwidth for policy=adaptive and decon/bandwidth for selected=1
and committed=1 on an active composition. Current frequency may vary.
Check that runtime suspended time advances across an idle interval.

To reproduce the original legacy controls, run both commands.

~~~sh
sh gpu-i-c.sh legacy
sh display-h.sh legacy
~~~

To restore the frozen production controls, run both commands.

~~~sh
sh gpu-i-c.sh r01
sh display-h.sh r01
~~~

These commands assume unmodified fixed divisors of 65 and 70. If altered
manually, first select legacy, write 65 to bts/mif_util and 70 to
bts/int_util under the debugfs mount, then select the desired profile.
The selectors preserve all correctness fixes. No tracing is started.
