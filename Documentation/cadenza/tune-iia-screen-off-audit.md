# TUNE-IIa screen-off activity and suspend efficiency

Audit baseline `c674fef0dba3`. HC12-C summary records 45 successful cycles in
216.14 s, one alarmtimer EBUSY and no failed resumes or reboots. The available
local `cadenza-hc12-final.txt` tail is a smaller view. It records seven Wi-Fi
and one MAX77705 explicit resume IRQs, six clean Argos exits, six health-check
launches and 72 kernel audit denials attributed to those health checks. The
local HC12 boot capture independently contains 20 Argos exits and 20
health-check launches. The boot capture has a median 5.013 s between
Argos starts and 33 ms from start to exit on the printk clock. These are
retained-line counts. The first capture has
eight suspend entries and nine exits, so its boundaries already cut across a
cycle. Neither the count nor subtraction of printk timestamps reconstructs
total residency.

## Confirmed compatibility issue and background activity

**The crownlte DT node names break FloydROM's Argos discovery.** The exact
FloydROM Build 22 archive member `vendor/bin/argosd` is AArch64 ELF with
build ID `374ace33bae14dc33b77e5b62bf78c82`. Static disassembly shows:

- At `0x1150–0x1194` it opens `/proc/device-tree/argos`, counts names with an
  `@`, and takes the failure branch on a zero count. The resulting
  `-ENODEV` at `0x143c` returns to main, which logs the monitor failure and
  returns status 0 at `0x10d0`. The branch precedes the QoS device open at
  `0x11d0`. No Android binary was executed.
- For a positive count it addresses contiguous `boot_device@1` through
  `boot_device@N` numerically. The crownlte source and the existing compiled
  Samsung rev26 DTB both contain `boot-device-1` through `boot-device-9`.
  `602207993bd3` introduced the rename. `ed05048d2d8b` carried it into the
  current board file. The N960F Crown rev21 and N770F R7 rev05 sources
  retain the original spelling. Driver probe still succeeds because the
  kernel parser enumerates children and reads their properties.
  [Crown DT](../../arch/arm64/boot/dts/samsung/exynos9810-crownlte_eur_open_26.dts#L2642),
  [N960F rev21](../../../SM-N960F_EUR_QQ_Opensource/Kernel/arch/arm64/boot/dts/exynos/exynos9810-crownlte_eur_open_21.dts#L13463),
  [N770F rev05](../../../SM-N770F_EUR_13_Opensource/Kernel/arch/arm64/boot/dts/samsung/exynos9810-r7_eur_open_05.dts#L2125),
  [kernel DT parser](../../drivers/staging/samsung/sec_argos.c#L650),
  [device-tree proc alias](../../drivers/of/base.c#L216).
- Archive `vendor/etc/init/argos.rc` chowns `/dev/network_throughput` to
  system:system at post-fs-data. The daemon runs as system, groups system and
  radio, in class main, with ordinary restart semantics and no oneshot
  directive. This explains the retries at about five seconds after a clean
  exit. The captured init path marks repeated exits as updatable component
  failures. Archive `system/etc/init/flags_health_check.rc` responds to
  `sys.init.updatable_crashing=1` by executing the health check. Its
  property-set denials are downstream activity. They provide no evidence of
  an Argos permission failure. Disabling Argos or relaxing SELinux would
  leave the discovery mismatch unresolved.

**The rest of the Argos ABI is present in source.** The binary opens
`/dev/network_throughput` read/write, reads `net_boost,node` and
`net_boost,label`, and reads the optional big-endian
`net_boost,interval` selector. Selector 0 or a missing property falls back
to 1000 ms, with 500 and 250 ms represented by selectors 1 and 2. It samples
`/proc/net/dev` and reads `net_boost,sysnode` for counter-only entries.
The active UFS entry points at `/sys/class/scsi_host/host0/transferred_cnt`.
The numeric export exists and reads a 32-bit UFS submission counter, which
counts PRDT lengths minus one per segment, before completion. Do not use it
as exact completed bytes. Keep the existing counter ABI when restoring
discovery. The daemon submits a hex-encoded throughput and 1-based device
type through regular writes. The PM QoS misc endpoint supports binary s32
and hex writes, with an Argos notifier consuming the low four type bits
and an Mbps value. There is no Argos ioctl or private kernel event device
needed by this binary. Verify live device ownership, SELinux context and
host0 binding after accounting for the discovery failure. Returning the monitor
to service restores regular awake sampling, so the net energy effect needs
measurement.
[PM QoS device and encoding](../../kernel/power/qos.c#L177),
[write handler](../../kernel/power/qos.c#L1148),
[SCSI counter](../../drivers/scsi/scsi_sysfs.c#L268),
[UFS source](../../drivers/scsi/ufs/ufshcd.c#L1715).

Cadenza's Argos driver tracks Note9 OSRC aside from wiring the native EMS
global boost in place of eHMP. The N770F driver keeps the device protocol but
uses a different child order and named per-level DT nodes, cluster-count
dependent QoS fields, and optional Wi-Fi slowdown logic. Cadenza uses the
Note9 order and ten-cell rows. Preserve both. Throughput levels can request
CPU, MIF and INT QoS, update task and IRQ affinity and CPU-online minimums,
and vote for global performance placement. Modem IPC/CLAT and Exynos PCIe
Wi-Fi/P2P L1SS also consume the label notifiers. These are traffic-dependent
policies, independent of the GPIO wake ownership discussed below.
[Argos level application](../../drivers/staging/samsung/sec_argos.c#L543),
[N770F driver](../../../SM-N770F_EUR_13_Opensource/Kernel/drivers/samsung/sec_argos.c),
[modem registration](../../drivers/misc/modem_v1/modem_argos_notifier.c#L280),
[PCIe registration](../../drivers/pci/host/pci-exynos.c#L2152).

## Other confirmed kernel defects and potential effects

- **Argos bounds.** The decoded zero-based type rejects `type > ndevice`
  instead of `type >= ndevice` before indexing. Both donors share this
  boundary defect. This does not explain discovery failing before the QoS
  device opens. Fix the bound before restoring daemon writes.
  [Type guard](../../drivers/staging/samsung/sec_argos.c#L547).
- **Argos vote ownership.** All device types share one global EMS boost
  request despite per-device enabled states. One client losing boost can
  clear an overlapping client's vote. Task and IRQ affinity similarly
  share a per-device CPU-online QoS request but keep separate enabled bits.
  The supplied Crown rows normally toggle both affinity bits together, so
  the second mismatch is a latent ownership issue. Also, generic QoS
  device close removes the file request and can report an untyped zero.
  The Argos notifier rejects that value and does not unwind already-applied
  per-type state. Ordinary typed low-rate samples do unwind it. No
  high-level stale vote was identified in the supplied captures. Review
  ownership with fixtures separately from the DT rename, particularly what
  happens when a second producer owns a request. Avoid resetting every vote
  on the next untyped update.
  [Affinity and boost ownership](../../drivers/staging/samsung/sec_argos.c#L289),
  [typed release](../../drivers/staging/samsung/sec_argos.c#L596),
  [file release](../../kernel/power/qos.c#L1117).
- **DHD OOB registration error.** After installing the interrupt, the active
  Exynos path returns an `enable_irq_wake()` failure with registration state
  still claimed. The immediate start error path stops runtime PM and
  returns without locally unregistering that resource. A later teardown
  has cleanup. This is a failed-start unwind defect also present in N770F,
  and the successful retained IRQ resumes do not implicate it. Fix in a
  separate error-path patch if kept in TUNE-IIb, with wake-enable failure,
  ordinary unregister and retry coverage.
  [Registration](../../drivers/net/wireless/bcmdhd_101_16/dhd_pcie_linux.c#L2793),
  [start error](../../drivers/net/wireless/bcmdhd_101_16/dhd_linux.c#L9505).

## Wi-Fi wake path and suspend

Cadenza selects BCM4361 PCIe `bcmdhd_101_16`, imported from Apollo as
101.16.85 in `a9883a84bb05`. N770F selects its own 101.16 tree. N960F's
Android 10 Makefile selects 100.15 with a 100.10 path for earlier platform
versions. The Exynos board helper owns the host-wake GPIO, makes it input,
converts it to an IRQ, and supplies a rising-edge resource for the active
build. The DHD bus registers `dhdpcie_host_wake` and enables IRQ wake.
The current threaded build masks the line in the ISR, before waking the
thread. The N770F implementation masks in the threaded handler. The
current path records wake status, requests runtime-bus wake, and holds a
500 ms timed OOB wake lock only while the up device is in the D3 handshake
or acknowledged state. The bus resume path releases that hold. The D3
handshake and OOB rearm belong to the PCIe bus lifecycle, not Argos.
[Driver selection](../../drivers/net/wireless/Makefile#L21),
[GPIO and edge](../../drivers/net/wireless/bcmdhd_101_16/dhd_custom_exynos.c#L231),
[ISR and lock](../../drivers/net/wireless/bcmdhd_101_16/dhd_pcie_linux.c#L2739),
[D3 and resume](../../drivers/net/wireless/bcmdhd_101_16/dhd_pcie.c#L7058),
[N770F IRQ implementation](../../../SM-N770F_EUR_13_Opensource/Kernel/drivers/net/wireless/bcmdhd_101_16/dhd_pcie_linux.c#L2708).

System PM prepares firmware packet filtering and power-save policy via the
DHD suspend helper, then device PM coordinates runtime PM and the PCIe D3
inform/ACK. Resume restores bus and runtime PM state and reverses the
suspend configuration. The compiler recipes confirm packet-filter support,
APF, ARP offload, firmware keepalive support, and PM sleep. Actual APF
programming, ND/RA fallback, multicast behavior and DTIM depend on
firmware support, active network interface and vendor commands. The
firmware keepalive is separate from AP-originated activity. Retained IRQ
names identify the device, without distinguishing unicast/multicast,
offload misses, firmware management events and AP behavior. The observed
wakes are consistent with legitimate traffic and do not justify removing
the IRQ wake or tightening filters. The nearby alarmtimer rejection is
consistent with the native two-second guard for an imminent RTC alarm and
is not a failed resume.
[PM notifier](../../drivers/net/wireless/bcmdhd_101_16/dhd_linux.c#L983),
[firmware configuration](../../drivers/net/wireless/bcmdhd_101_16/dhd_linux.c#L1887),
[APF](../../drivers/net/wireless/bcmdhd_101_16/dhd_linux.c#L16244),
[PCI PM](../../drivers/net/wireless/bcmdhd_101_16/dhd_pcie_linux.c#L679),
[alarm guard](../../kernel/time/alarmtimer.c#L265).

## Governor, idle and hotplug

Energy Step uses scheduler accounting hooks on running CPUs, deadline and
I/O events, entry to idle, and deferred one-shot rechecks. Idle publication
clears the recurrence vote immediately. Any still-useful idle sample
expires after two PART windows (16 ms); the resolver rechecks only while
that vote can matter. A quiet policy has no recurring governor timer.
An already armed timer may run once after a request disappears, without
rearming if nothing remains. The 4 ms cadence is a front gate and backend
service interval. Busy ticks and resolver calls can reevaluate unchanged
targets, but the deferred path suppresses redundant driver requests.
This is bounded active overhead and does not establish a suspend or
residency problem.

System suspend reaches CPUFreq governor stop at the start of device
suspend. Stop disables publication, removes scheduler hooks, synchronizes
scheduler readers, drains model IRQ/work and cancels deferred timer/work.
A driver call in flight is drained. ACME also has its vendor prepare
notifier, restoring its native limits after suspend. Device resume
restarts the active governors after callbacks. CPUFreq policy-mask changes
stop/start the governor, reset active samples and deferred state, and leave
the calibrated model attached to a surviving allocation. PART ages the
retained boot CPU history on the next local accounting event; offline and
online transitions clear per-CPU history via a new epoch. NO_HZ idle is
enabled. The only EMS model retry timer is bounded during model bring-up
and stops after successful publication. The optional electrical
envelope/sampler remains disabled. No additional screen-off governor policy
is justified.

Touch and UFC own separate placement votes. Touch runs event and timeout
work and releases through its legacy reset/timeout paths. No Android
screen-state callback automatically clears UFC's userspace-owned floor:
its positive request intentionally persists until replacement or release,
including during screen-off. A sustained vote after display-off is
actionable only if its owner and floor are observed, with boot/thermal and
other QoS owners distinguished. Avoid clearing votes based solely on panel
state.
[Energy Step publisher and expiry](../../kernel/sched/ems/energy_step.c#L95),
[governor stop](../../kernel/sched/ems/energy_step.c#L671),
[deferred backend](../../kernel/sched/cpufreq_deferred.c),
[CPUFreq suspend and resume](../../drivers/cpufreq/cpufreq.c#L1694),
[PART epochs](../../kernel/sched/ems/part.c#L166),
[touch timeout](../../include/linux/input/input.h#L208),
[UFC release](../../drivers/cpufreq/exynos-ufc.c#L123).

## Background diagnostics and TUNE-IIb order

| Source | Observed or source-proven cost | Suggested disposition |
| --- | --- | --- |
| Argos/init/flags health | Repeated process creation and denied property writes in both captures. No demonstrated wake IRQ causation. | Restore the DT ABI and measure the daemon's steady awake sampling cost. Leave init and SELinux policy intact. |
| SSP | The compiled BBD driver starts a rounded 5 s timer and work item when awake and drains both in suspend. Work mixes routine state/sensor prints with fault detection and MCU recovery. Suspend/resume GPIO state prints are unconditional at error level and recur in the local capture. Sensorhub writes also call the logging helper. | Demote or gate only routine successful state/payload prints. Preserve recovery checks and real transfer/command failures. |
| DHD / ACPM | Active DHD build flags enable the resume-complete `pm_dur` diagnostic firmware query. This is extra control traffic even if the printk mask drops its line. The retained log has repeated successful ACPM TMU resume status lines. | Consider dropping/gating the diagnostic-only DHD query and demoting routine successful TMU summaries, preserving sequencing and error handling. Keep D3/IRQ fault evidence. |
| UFS command/data | Command logging is compiled and called on ordinary command issue/completion as an in-memory ring. The separate data logger and scatterlist magic-word check require the UFS `sda` SYSTEM/SUPER partition flag and matching reads. The preserved `es1.log` shows that data logging has enabled on this device; activation in the current interval was not resolved. Monitor text output is separately flag-gated. | Preserve the command/failure ring for now. Confirm the running build's data flag and benefit of payload checking before changing that expensive diagnostic path. |
| Snapshot / scheduler | IRQ entry/exit and hrtimer hooks are compiled. Snapshot base and `log_kevents` enablement gate memory records; an enabled zero IRQ-exit threshold records practically every eligible IRQ. The start timestamp in the caller is collected even if the record is skipped by runtime gating. Hrtimer logging records entry and exit of existing timers. SCHEDSTATS uses a default-off static key. SCHED_DEBUG and EMS tracepoint presence alone do not establish steady logging. | Snapshot runtime flags/threshold and schedstats first. Keep panic evidence and avoid broad logging shutdown. |

Sources [SSP PM](../../drivers/sensorhub/brcm/ssp_dev.c#L1022),
[SSP periodic work](../../drivers/sensorhub/brcm/ssp_debug.c#L511),
[DHD firmware query](../../drivers/net/wireless/bcmdhd_101_16/dhd_pcie_linux.c#L729),
[TMU resume](../../drivers/thermal/samsung/exynos_acpm_tmu.c#L234),
[UFS command ring](../../drivers/scsi/ufs/ufs-exynos-dbg.c#L1162),
[partition gate](../../drivers/scsi/sd.c#L3244),
[UFS data scatterlist](../../drivers/scsi/ufs/ufshcd.c#L1632),
[Snapshot hooks](../../drivers/trace/exynos-ss-log.c#L1168),
[schedstats](../../kernel/sched/core.c#L2433).

1. In TUNE-IIb, restore exactly the nine `boot_device@N` names and preserve
   numeric order, labels, values, sysnodes and compatible. Keep a targeted
   DTB check that applies the binary's counting and indexing contract.
   Correct the type bound and separately cover overlapping boost requests
   before qualifying extended Argos use. Verify live DT, daemon diagnostics,
   QoS ownership and service stability.
2. Make narrowly scoped routine-log reductions from the table. Group the
   DHD failed-registration unwind separately if undertaken. Preserve
   functional PM, IRQ, wake and diagnostic fault paths.
3. Defer firmware filtering changes, scheduler/CPU idle policy and the
   global Argos close/reset design until paired runtime data establishes the
   need and ownership semantics. In particular, collect whether DHD wake
   classifications and actual time asleep change after fixing Argos. Keep
   resume and networking observations separate from Argos service liveness.

## Single paired read-only collection for build #5

Use the existing authorized adb and root shell. Save this host-shell
function and run it once at each boundary. Disconnect USB during the
screen-off interval if it changes charging or sleep behavior. Keep Wi-Fi on
the same network with normal connectivity, and record approximate elapsed
wall time and whether reconnecting disturbed the last-resume record.
There is no logging stream, new mount, daemon execution or setting change.

```sh
snapshot() {
    adb shell 'su -c sh' > "tune-iia-$1.txt" <<'DEVICE'
date -u
uname -r
show() {
    [ -r "$1" ] || return 0
    printf '\n[%s]\n' "$1"
    cat "$1"
}
for f in /proc/sys/kernel/random/boot_id /proc/uptime \
    /sys/kernel/wakeup_reasons/last_suspend_time \
    /sys/kernel/wakeup_reasons/last_resume_reason \
    /sys/kernel/debug/suspend_stats /sys/kernel/debug/flexpmu-dbg/lpm_count \
    /sys/devices/system/exynos-ss/enabled \
    /sys/devices/system/exynos-ss/threshold_irqexit \
    /proc/sys/kernel/sched_schedstats /sys/kernel/ehmp/kernel_prefer_perf \
    /sys/kernel/ehmp/global_boost /sys/power/cpufreq_min_limit \
    /sys/class/scsi_host/host0/transferred_cnt; do
    show "$f"
done
getprop init.svc.argos-daemon
ls -ldZ /proc/device-tree/argos /dev/network_throughput
for p in /proc/device-tree/argos/*/net_boost,label; do
    [ -r "$p" ] || continue
    printf '%s ' "${p%/*}"
    tr -d '\000' < "$p"
    printf '\n'
done
grep -Ei 'dhdpcie_host_wake|alarmtimer|ssp|max77705' /proc/interrupts
if [ -r /sys/kernel/debug/wakeup_sources ]; then
    awk 'NR == 1 || /dhd|wlan|alarmtimer|ssp|max77705/' /sys/kernel/debug/wakeup_sources
fi
for f in /sys/devices/system/cpu/cpufreq/policy*/scaling_governor \
    /sys/devices/system/cpu/cpufreq/policy*/scaling_min_freq \
    /sys/devices/system/cpu/cpufreq/policy*/stats/total_trans \
    /sys/devices/system/cpu/cpufreq/policy*/stats/time_in_state; do
    show "$f"
done
dumpsys -t 5 batterystats | grep -E '^[[:space:]]*(Start clock time|Start count|Time on battery|Time on battery screen off|Total run time):'
dumpsys -t 5 wifi | grep -Ei '^[[:space:]]*(m?total(RxDataWake|CmdEventWake|DriverFwLocalWake)|m?rx(Unicast|Multicast|Broadcast)|m?ipv[46]RxMulticast|m?icmp[46]?(Wake|Rx)?(Count|Pkt))'
logcat -b main -b system -d -v brief -s 'ARGOS:V' | tail -80
dmesg | awk '
    NR == 1 { first=$0; sub(/\].*/, "]", first) }
    { last=$0 }
    /Resume caused by IRQ|PM: suspend (entry|exit)|alarmtimer.*(expired|busy)|argos-daemon|flags_health_check.*UPDATABLE_CRASHING|UFS data logging enabled|PM duration|D3_ACK|enable_irq_wake failed/ { print }
    /avc:.*denied.*flags_health_check/ { denied++ }
    END { sub(/\].*/, "]", last); print "retained", first, last; print "flags AVC lines", denied+0 }'
DEVICE
}
snapshot before
# Let normal screen-off activity run for a representative interval.
snapshot after
```

Compare the same boot ID, matching counters and retained log windows.
A rise in DHD IRQs includes activity while awake. Prefer resume reasons
and wakeup-source deltas for attribution. FlexPMU values count transitions.
`last_suspend_time` is one cycle only. When Android's on-battery epoch and
charging state are consistent, the change in on-battery realtime minus the
change in on-battery uptime estimates cumulative suspend duration. Omitted
debugfs or Wifi HAL statistics mean the source was unavailable. This
procedure provides evidence on the current build without a diagnostic
rebuild.
