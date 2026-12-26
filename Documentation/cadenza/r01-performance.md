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
