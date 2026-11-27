# Exynos9810 power envelope (PE1)

The Cadenza provider bounds the M3 cluster using the physical online CPU
mask plus outstanding CPU-up reservations. Samsung's workload governor
still requests online CPU counts, including its boot delay and
suspend/resume behavior. It supplies the existing enable/disable signal
for count-dependent relaxation and observes CPUFreq and PM QoS for
workload boostability. Thermal, QoS, ACME, DM and CAL continue to operate
through their existing interfaces. The provider has no dependency on EMS.

## Electrical contract

The Samsung implementation used `get_hpgov_maxfreq()` at CPUFreq ADJUST,
set a prospective mask at CPU_UP_PREPARE, retried policy updates, and
compared the ACME cached rate with the ceiling. The ARM64 startup hook
separately checked CAL readback. The ACME transition check and ARM64
startup check used BUG on an excessive rate when the workload governor was
enabled and awake. The CPU notifier cleared the prospective mask on
cancellation and death. The workload layer used utilization, timers,
QoS and boostability to choose a core count. Those signals did not
determine whether a frequency was safe at a given physical count.

| Protected M3 CPUs | Nominal electrical ceiling |
| --- | --- |
| 1 | CAL maximum, 2704000 kHz in the previous characterization |
| 2 | Minimum of CAL maximum and DT `dual_freq`, 2314000 kHz on crownlte |
| 3 | Minimum of CAL maximum and DT `triple_freq`, 1794000 kHz on crownlte |
| 4 | Minimum of CAL maximum and DT `quad_freq`, 1794000 kHz on crownlte |

The provider reads the M3 mask from the ACME cluster's `sibling-cpus`,
validates the CAL ID against the existing `hotplug_governor` node, and
uses the existing DT properties and CAL maximum. Zero online CPUs with
no reservations, a disabled workload governor, suspend and uncertain CPU
state use the quad ceiling. The provider further caps the result by
ACME's `max-freq` and `policy-max`: 1794000 kHz on crownlte revisions
17, 18, 19, 21, 23, 24 and 25, and 1924000 kHz on revision 26. Existing
lower policy, QoS, thermal and DM restrictions can further limit the
reachable OPP. The old governor configuration skipped applying the DT
maximum to the CAL table and later policy rebuilds could expose a higher
nominal ceiling. PE1 keeps that CAL table and enforces the DT ceilings
through both CPUFreq policy and ACME's final target check.

The new path is:

1. CPU_UP_PREPARE reserves the incoming M3 before refreshing CPUFreq.
   Samsung's batch hotplug can prepare several CPUs before launching
   any of them. The count includes every pending reservation.
2. CPUFreq ADJUST clamps policy. ACME checks the selected hardware OPP
   under the domain mutex before programming it. An out-of-range target
   from a concurrent governor, QoS or DM request returns `-ERANGE`.
3. With an online policy, PREPARE retries a failed policy update for
   roughly 50 ms between attempts. It then drains the ACME mutex and
   requires both its cached rate and a nonzero CAL readback to be within
   the prospective ceiling. The retry window cannot bound time spent in
   the underlying CPUFreq or firmware call. The ARM64 hook independently
   checks CAL immediately before the firmware CPU-up call, including
   when the first M3 has no online policy. Failed checks reject startup.
4. Once Linux publishes CPU_ONLINE, that CPU stops needing a reservation.
   A rejecting notifier removes its own reservation because it does not
   receive CPU_UP_CANCELED. Later cancellation removes only the affected
   reservation. CPU_DEAD permits relaxation after teardown. If Linux
   cannot confirm startup completion or a clean death, the provider
   holds the quad ceiling and rejects further M3 startup until reboot.
5. Before ACME suspends DVFS, the provider imposes the quad ceiling and
   verifies it if an M3 policy is online. Frozen CPU-up keeps the tighter
   ceiling and checks CAL even while DVFS is suspended. PM_POST_SUSPEND
   releases the suspend constraint. ACME retains its existing policy
   restoration and rate programming.

CAL's rate readback matches clock registers to its rate table. Its ACPM
rate request uses firmware IPC. A policy ceiling or ACME's normal
reported rate alone does not establish that a change completed. Initial
secondary boot still precedes ACME and relies on the firmware boot
operating point. If the required ACME/DT/CAL configuration cannot be
established, initialization returns an error before registering the
CPUFreq driver. The shipped crownlte configuration leaves the optional
Linux Exynos OCP driver disabled. The extent of independent electrical
protection in firmware or hardware has not been verified.

EMS consumes the clamped CPUFreq policy range through its existing
policy notifier and applies the existing ACME QoS/OPP checks. The
provider retains the scheduler's capacity refresh on M3 hotplug, using
the existing energy-aware domain under RCU. The EMS model, utilization,
coefficients and placement policy are unchanged.

## Device verification

Save the known-good native EMS image separately before the normal build
publishes its artifact. A successful same-date build can replace that
filename. Use the existing compiler profile and SELinux mode:

```sh
./cadenza.sh --clang --llvm --selinux=enforcing
# Existing ThinLTO alternative
./cadenza.sh --clang --llvm --thinlto --selinux=enforcing
```

On a rooted development device with debugfs available:

```sh
adb shell 'su -c "cat /sys/kernel/debug/cadenza_power_envelope; head -8 /sys/kernel/debug/ems/model"'
adb shell 'cat /sys/devices/system/cpu/online /sys/power/cpuhotplug/governor/enabled /sys/power/cpuhotplug/governor/user_mode; for p in /sys/devices/system/cpu/cpufreq/policy*; do echo "$p"; cat "$p/related_cpus" "$p/scaling_min_freq" "$p/scaling_max_freq" "$p/scaling_cur_freq"; if test -r "$p/cpuinfo_cur_freq"; then cat "$p/cpuinfo_cur_freq"; fi; done'
adb shell 'su -c dmesg' | grep -Ei 'cadenza-pe|HP_GOV|acpm|thermal|cpufreq|cpu.*failed'
```

Check once after boot, again after the workload governor's usual delayed
start, during ordinary workload-driven transitions, and after
suspend/resume. On rev 26 the M3 ceiling must be at most 1794000 kHz with
three or four protected CPUs; with one or two it can be at most 1924000
kHz, subject to tighter policy or QoS limits. At rest pending should be
empty, protected count should match online M3 count and `uncertain`
should be zero. The sampled CPUFreq files can lag or report cached rates,
so they are useful for observation and cannot substitute for the
provider's synchronous bring-up checks. Check native EMS remains ready.
Use normal UI, app installation and suspend/resume workloads. An
unexpected rejection, uncertain state, or failed suspend calls for
collecting logs and recovering with the previous known-good image.

The host fixture extracts the actual selector and transition functions
and substitutes firmware, CPUFreq and hotplug state. It covers count
boundaries, the old nominal table, board clamps, missing readback, failed
frequency and policy updates, CPU-up cancellation, batched reservations,
offline completion, thermal/QoS restrictions and suspend/resume. Run
`python3 -B scripts/cadenza-pe1-fixture.py` and
`python3 -B scripts/cadenza-ems-fixture.py` from the repository root.
A full kernel link and device tests remain necessary.

## PE2 and PE3 boundaries

For PE2, first test a configuration with `EXYNOS_HOTPLUG_GOVERNOR=n`
and `CADENZA_POWER_ENVELOPE=y`. Keep the provider, ARM64 protection,
ACME updates, generic CPU hotplug, and the Samsung backend in
`exynos-cpu_hotplug.c`. Remove the timed workload thread, its own CPU
online QoS requests, both fair-scheduler `exynos_hpgov_update_rq_load()`
calls, and workload-only sysfs and DT controls in a separate commit.
Keep the electrical DT properties, including their existing node until a
binding change is justified. Separate the boot CPU minimum handoff in
`exynos_cpu_hotplug_gov_activated()` from workload-governor startup, so
ordinary boot leaves all eight CPUs online unless an independent QoS,
manual, thermal or suspend requirement intervenes. Review the governor's
`block_cpd()` calls in `exynos-powermode.c` and its suspend online
request before removing them. Preserve the backend's own PM notifier,
CPU online QoS limits and all generic online/offline lifecycle paths.
With workload relaxation absent the provider selects the quad ceiling.

PE3 would require an independently verified admission mechanism covering
every M3 execution source. Exynos CPUIdle runs WFI or a firmware idle
call and completes its PM exit path after wake. ARM64 handles interrupts
and cross-CPU IPIs outside fair placement, and RT, deadline and kernel
work can also execute on an already-online CPU. ACPM handles frequency
requests and CAL supplies rate readback, but the inspected interfaces
do not quarantine all of those execution sources until a lower rate is
confirmed. Idle therefore remains counted as online. No reliable contract
for using a higher ceiling with more online M3 CPUs was established.
