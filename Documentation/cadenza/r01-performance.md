# R01 performance defaults

These settings are native defaults. The qualification scripts are optional
root-shell tools. Use one writer between workloads and inspect status before
changing any selector. A reboot reapplies the compiled defaults unless a
later writer overrides them.

## GPU

| Setting | R01 | Original GPU-I-C A |
|---|---|---|
| Power policy | coarse_demand | adaptive |
| Inter-frame power-off | disabled | enabled |
| Shader timer | fixed two 400 µs ticks | adaptive |
| DVFS poll interval | 16 ms | 30 ms |
| Highspeed target | 455000 kHz | 338000 kHz |
| Highspeed load | 85% | 94% |

Both use interactive DVFS, zero highspeed delay, a nominal 50 ms runtime
autosuspend delay and a qualified maximum of 598000 kHz. The ceiling is
not a lock. Thermal limits, hints and power state can affect readback.
The fixed budget starts at shader idle. Timer delivery may be later.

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

Check for coarse_demand, fixed shader timing, IFPO off, 16 ms polling,
455000/85/0 highspeed settings and interactive DVFS. In debugfs check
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
