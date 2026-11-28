# Exynos9810 power envelope (PE1 and PE2)

PE1 moved the electrical ceiling out of Samsung's N770F-derived workload
governor. PE2 removes that governor and makes all boot-admitted CPUs
available by default. The independent Cadenza provider accounts for
physical online M3 CPUs and pending CPU-up reservations. The Samsung
hotplug backend still reconciles platform requests and handles suspend.
ACME, DM, CAL, thermal and PM QoS retain their existing roles. The
electrical provider has no dependency on EMS.

This guide describes the conservative PE2 profile. The crownlte
development defconfig now selects the experimental profile described
in the [PE3C qualification guide](power-envelope-pe3c.md).

## Boot and CPU availability

Linux brings up its initial secondary CPUs before driver initcalls. This
early path relies on the firmware boot OPP, as in PE1. The boot mask
records admitted CPUs and preserves kernel boot restrictions. The
Samsung backend registers its requests at arch_initcall, using the
weight of this mask as its normal online floor. It defers Exynos9810
reconciliation until ACME's device_initcall has validated the CAL and
DT inputs, installed the envelope notifiers, registered CPUFreq, and
enabled its domains. ACME then releases pending backend requests before
late EMS model initialization and Android userspace. An ACME initialization
failure leaves the backend waiting and, as in PE1, prevents normal
post-boot M3 startup without a valid provider.

PM QoS aggregates the largest online minimum and smallest online
maximum. The backend takes the lower count and bounds its mask by the
boot mask. It removes CPUs before adding replacements if necessary to
stay within the maximum. TMU thermal hotplug and UFC still supply
independent maxima. ARGOS, camera and the debug-test path can still
supply independent minimums. The backend pauses reconciliation during
suspend and reapplies the current requests on resume. Generic CPU
suspend and resume, CPUHP, CPUIdle and the CPUFreq cluster-idle
restriction remain in place. The workload governor's CPD veto was tied
to its boost modes and had no other writer. Its suspend-time request
for all CPUs was redundant with the normal floor, which is itself
subject to independent maxima.

The workload thread, timer, IRQ work, load heuristics, boostability
notifications, fair scheduler calls and two online-minimum requests are
gone. CPUFreq uses its normal policy CPU add/remove paths with
schedutil. Samsung's existing blk-mq implementation is selected
independently so retirement does not also change storage behavior.

## Userspace controls

| Interface | PE2 behavior |
| --- | --- |
| `/sys/power/cpuhotplug/min_online_cpu`, `max_online_cpu` | Retained PM QoS controls. Minima can still request CPUs, and a smaller max overrides the normal boot floor. |
| `/sys/power/cpuhotplug/enabled` | Writing 1 enables reconciliation of both minima and maxima. Writing 0 stops bringing CPUs up to meet minima, leaving manual CPU control and maximum-driven offlining. The old write-0 behavior force-onlined CPUs and ignored future backend maxima. |
| `/sys/power/cpuhotplug/profiler` | Retained backend diagnostic. |
| `/sys/devices/system/cpu/cpuhotplug` | Retained alias to the backend. |
| `/sys/devices/system/cpu/cpu*/online` | Retained generic manual lifecycle control. It goes through CPUHP and electrical checks. The backend's QoS maxima are reconciled on backend requests, not a new generic CPU-up limit. |
| `/sys/power/cpuhotplug/governor/*` and the equivalent alias | Removed workload-only controls, including `enabled`, `user_mode`, utilization thresholds and timing knobs. No substitute governor is provided. |
| `/sys/kernel/ehmp/{global_boost,ensure_perf_cpufreq,kernel_prefer_perf}` | Retained functional shared boost ABI. |

FloydROM's use of the removed governor controls remains unverified.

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
no reservations, suspend and uncertain CPU state use the quad ceiling.
Under PE2, independent hotplug can select the same physical-count
ceilings that PE1 used when the workload governor was enabled. The provider further caps the result by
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
   receive CPU_UP_CANCELED. PREPARE reports a policy I/O failure as a
   rejected transition, keeping it distinct from a physical startup
   error in the Samsung backend. Later cancellation removes only the
   affected reservation. CPU_DEAD permits relaxation after teardown. If Linux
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

## Conservative profile verification

Save the known-good native EMS image separately before the normal build
publishes its artifact. A successful same-date build can replace that
filename. Disable the experimental option as described in the qualification guide,
then use the existing compiler profile and SELinux mode:

```sh
./cadenza.sh --clang --llvm --selinux=enforcing
# Existing ThinLTO alternative
./cadenza.sh --clang --llvm --thinlto --selinux=enforcing
```

On a rooted development device with debugfs available:

```sh
adb shell 'zcat /proc/config.gz | grep -E "CADENZA_POWER_ENVELOPE|EXYNOS_HOTPLUG_GOVERNOR|SCHED_EMS|ARM_EXYNOS_ACME|BLK_EXYNOS_MQ"'
adb shell 'su -c "cat /sys/kernel/debug/cadenza_power_envelope; head -8 /sys/kernel/debug/ems/model"'
adb shell 'cat /sys/devices/system/cpu/online /sys/power/cpuhotplug/enabled; for p in /sys/devices/system/cpu/cpufreq/policy*; do echo "$p"; cat "$p/related_cpus" "$p/scaling_min_freq" "$p/scaling_max_freq" "$p/scaling_cur_freq"; done'
adb shell 'su -c "cat /sys/kernel/debug/pm_qos/cpu_online_min /sys/kernel/debug/pm_qos/cpu_online_max /sys/kernel/debug/pm_qos/cluster1_freq_min /sys/kernel/debug/pm_qos/cluster1_freq_max"'
adb shell 'su -c "cat /sys/kernel/ehmp/global_boost /sys/kernel/ehmp/ensure_perf_cpufreq /sys/kernel/ehmp/kernel_prefer_perf"'
adb shell 'su -c dmesg' | grep -Ei 'cadenza-pe|acpm|thermal|cpufreq|hotplug|WARNING:|Oops'
adb logcat -b all -d | grep -Ei 'cpuhotplug/governor|failed.*(hotplug|ensure_perf_cpufreq)|avc:.*denied'
adb shell 'su -c "grep -R -n cpuhotplug/governor /init*.rc /system/etc/init /system_ext/etc/init /vendor/etc/init /odm/etc/init /product/etc/init 2>/dev/null"'
```

Expect `0-7` online in normal conditions. In debugfs expect `ready=1`,
`online_count=4`, `protected_count=4`, a ceiling at or below 1794000
kHz, empty pending and zero uncertainty or unexpected rejections.
Independent thermal and QoS maxima can reduce availability. Recheck
after screen off/on and actual suspend/resume, during app installation,
UHD60 recording and an ordinary CPU benchmark at the stock limits.
The sampled CPUFreq files can report cached rates. Compare policy and
QoS limits, while leaving verification of each startup to the provider's
synchronous hardware checks.

This image also includes the earlier crownlte DT warning cleanup still
pending device validation. If boot fails, a rejection persists or a
platform regression appears, save kernel and Android logs where possible
and restore the saved known-good native EMS image through the usual
recovery or download workflow.

Run `python3 -B scripts/cadenza-pe1-fixture.py` and
`python3 -B scripts/cadenza-ems-fixture.py` from the repository root.
The PE fixtures use the actual provider and backend helpers with fake
CAL, CPUFreq, CPUHP and QoS interfaces. They cover boot deferral and
reconciliation, competing limits, manual mode, suspend, safety
readback, reservations, failures and cancellation. Full linking and
device electrical and lifecycle behavior remain unverified.

## PE3 boundary

PE3 would require an independently verified admission mechanism covering
every M3 execution source. Exynos CPUIdle runs WFI or a firmware idle
call and completes its PM exit path after wake. ARM64 handles interrupts
and cross-CPU IPIs outside fair placement, and RT, deadline and kernel
work can also execute on an already-online CPU. ACPM handles frequency
requests and CAL supplies rate readback, but the inspected interfaces
do not quarantine all of those execution sources until a lower rate is
confirmed. Idle therefore remains counted as online. No reliable contract
for using a higher ceiling with more online M3 CPUs was established.
