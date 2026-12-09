# HC13-B — Periodic Wi-Fi wakeups and standby efficiency

Build #7, Crown rev26, FloydROM Build 22. Source HEAD `8890e618b140`. Audit only.

## What the capture establishes

- The seven IRQ 407 lines are real Exynos system-resume attributions to
  `dhdpcie_host_wake`. Their paired UTC PM exit times have six spacings of
  5.000, 5.007, 4.993, 5.003, 4.991 and 4.997 seconds. The kernel printk
  clock advances about 1.16–1.46 seconds between those IRQ lines because it
  omits most suspended time. Use the embedded UTC PM timestamps for cadence.
  The next retained resume was attributed to MAX77705, so the Wi-Fi sequence
  is established for the retained 30 seconds.
- Screen-off realtime minus uptime gives 487.959 seconds asleep out of
  665.477 seconds (73.32%). The wider kernel snapshots span 707.61 seconds
  from `/proc/uptime` and show +134 successful suspends and +6 aggregate
  failures. Four failures were added to the device-suspend-stage counter.
  The recent failure ring names PCIe `0000:01:00.0` at the suspend stage
  with `-16`. The capture contains no DHD branch-specific failure line for
  those attempts. The boot ID is unchanged, and the Argos daemon
  remained running with PID 5383.
- All seven retained Wi-Fi resumes precede the BBD post-suspend callback
  and the MMC rescan. In the first six cycles the next PM attempt began
  about 0.66–0.95 seconds after the prior PM exit. This is a recurring
  post-resume cost. The source and timing provide no basis to attribute
  the initial Wi-Fi interrupt to either Android wake lock.

Source data: `Downloads/cadenza-hc13-standby.txt`, paired sections beginning
at lines 2 and 4201, and retained IRQ/exit pairs at lines 4825–6850.

## Wi-Fi cadence and ownership

The active source is `bcmdhd_101_16`, corroborated by build #7's HAL banner
(DHD 101.16.85, BCM4361 B2 firmware 13.50.37). The FloydROM archive has that
B2 image (FWID `01-c47464bc`), B0 firmware 13.38.62, a CLM blob and three B2
board NVRAM files. The NVRAM files carry `host_wake_opt=0`; its firmware
meaning cannot be inferred from the name. The archive's
`vendor/etc/init/wifi_brcm.rc`, `vendor/etc/wlan_vendor_rc`, and
`vendor/etc/wifi/*supplicant*.conf` contain Wi-Fi initialization, permissions
and supplicant defaults. They contain no five-second keepalive setting.
Live HAL requests, network-provided timing and internal firmware timers
are outside those files. The build #7 boot log shows APF v2 capability
(2048-byte program limit) and program-install requests. This establishes
framework use, but gives no standby-window APF program readback.

| Candidate | Source evidence and interpretation |
| --- | --- |
| Fixed keepalive | The actual build uses `CUSTOM_KEEP_ALIVE_SETTING=30000`. The STA preinit routine programs a 30,000 ms firmware null packet in slot 0. The generic 55,000 ms constant is not the effective period here. Firmware can send it autonomously, and a transmission need not cause host wake. [STA preinit](../../drivers/net/wireless/bcmdhd_101_16/dhd_linux.c#L11648) · [Firmware command](../../drivers/net/wireless/bcmdhd_101_16/dhd_common.c#L6031) |
| Runtime keepalive | Android's vendor command accepts a supplied `period_msec` and sends the packet/slot to the dongle. The private `KEEPALIVE` command can also replace slot 0. Neither installs a host periodic timer. A runtime override or a remote response remains testable, with no evidence it happened in HC13. [Vendor command](../../drivers/net/wireless/bcmdhd_101_16/wl_cfgvendor.c#L8722) · [Firmware slot](../../drivers/net/wireless/bcmdhd_101_16/wl_cfg80211.c#L20526) · [Private command](../../drivers/net/wireless/bcmdhd_101_16/wl_android.c#L8647) |
| Host watchdog and PCIe idle | The built host watchdog defaults to 0 ms and `wlan_wd_wake` had no activations. The D3 path stops an enabled host watchdog. DHD's private runtime PM idle timer uses 100 ms default ticks and operates on the awake host, with runtime PM quiesced by system suspend prepare. The 5,000 ms ioctl and TX completion values are work-dependent deadlines. The idle-P2P 5,000 ms comparison is event-driven. None accounts for five-second GPIO assertions during full suspend. Firmware-internal watchdog timing remains unknown. [Build flags](../../drivers/net/wireless/bcmdhd_101_16/Makefile#L128) · [Runtime defaults](../../drivers/net/wireless/bcmdhd_101_16/dhd.h#L3362) · [System PM prepare](../../drivers/net/wireless/bcmdhd_101_16/dhd_pcie_linux.c#L679) · [D3 watchdog handling](../../drivers/net/wireless/bcmdhd_101_16/dhd_pcie.c#L7016) |
| PNO and scans | DHD programs firmware `pfn_set` from requested intervals, with a 30 s fallback in the legacy path and a 10 s minimum for the shown GSCAN configuration. Samsung's special PNO value 10 is a multiplier on a 500 ms *post-event* control wake lock, so `WLC_E_PFN_NET_FOUND` can hold the host for 5 s. It is no scan timer. `wlan_ctrl_wake`, `wlan_evt_wake`, and `wlan_scan_wake` were flat in this capture. That weakens the case for repeated host-delivered scan results, while the firmware's private scan/roam state is still unknown. [PFN setup](../../drivers/net/wireless/bcmdhd_101_16/dhd_pno.c#L449) · [PNO event hold](../../drivers/net/wireless/bcmdhd_101_16/dhd_linux.c#L4390) |
| Packet and multicast filtering | The PM notifier sends suspend settings, including station packet filters, APF when installed, firmware `ipmcast_l2filter`, and beacon/DTIM policy. DTIM is derived from AP beacon timing and association state. The active `MAX_DTIM_ALLOWED_INTERVAL=517` is the skip calculation's bound in ms. DTIM controls radio listening and buffered delivery, with no direct mapping to a host interrupt per DTIM. The station filters and offloads intentionally allow some reachability traffic. The active build allows firmware roaming in suspend and programs `roam_time_thresh=6000`. These are useful discriminators if roam or link events grow. [Suspend policy](../../drivers/net/wireless/bcmdhd_101_16/dhd_linux.c#L1942) · [DTIM calculation](../../drivers/net/wireless/bcmdhd_101_16/dhd_common.c#L5885) |
| ARP and IPv6 ND | STA ARP offload can answer or filter through firmware host-address tables. The active IPv6 notifier builds the firmware address list and can enable ND offload for supported firmware. The alternate `NDO_CONFIG_SUPPORT` suspend configuration is absent from the active flags. Firmware RA filtering in suspend is the fallback when firmware supports NDO but lacks APF. ARP probes, IPv6 RS/RA/NS/NA and other multicast/broadcast that pass the actual live filters remain possible traffic sources. Nothing in these paths generates an unconditional five-second host trigger. [ARP/ND helpers](../../drivers/net/wireless/bcmdhd_101_16/dhd_common.c#L5090) · [IPv6 notifier](../../drivers/net/wireless/bcmdhd_101_16/dhd_linux.c#L12851) · [Suspend RA fallback](../../drivers/net/wireless/bcmdhd_101_16/dhd_linux.c#L2040) |
| Dongle events and firmware logging | Firmware may wake for link/roam, rekey, scans, control/events or logging. The excess-awake iovar gets raw value 120 in suspend and 0 on resume for this build, with a separate percentage of 70. There is no evidence that it fires at five seconds. Firmware log suppression only issues the suspend-time `logtrace` update for verbose ring level 1. The ROM sets `.logtrace.info` at init, but that alone gives neither the active ring level nor a wake classification. [Excess-awake iovar](../../drivers/net/wireless/bcmdhd_101_16/dhd_linux.c#L924) · [Firmware log suppression](../../drivers/net/wireless/bcmdhd_101_16/dhd_debug_linux.c#L264) |
| Host-wake ownership | The bus registers the GPIO IRQ for wake, masks it in the handler, and resumes the bus before rearming. The OOB handler records the edge and protects a D3-state IRQ with bounded wake-lock time. Firmware or the Wi-Fi device asserts the line. The IRQ itself carries no packet type or firmware event ID. [OOB handler and registration](../../drivers/net/wireless/bcmdhd_101_16/dhd_pcie_linux.c#L2753) · [Resume unlock](../../drivers/net/wireless/bcmdhd_101_16/dhd_pcie.c#L7373) |

**Triage order.** First distinguish RX data from firmware events. RX and
TX-flow activations rose substantially while the Wi-Fi control, scan,
event and PM wake locks were flat. That makes periodic traffic passing a
filter a useful first hypothesis. The lock deltas include normal awake
traffic and cannot identify the first frame. Even with a regular phase,
the pulse could be external LAN/AP traffic, a response to firmware
traffic, or an autonomous dongle event. A packet classified as a wake
packet can be the first received item after an IRQ rather than the exact
triggering operation. No source-confirmed five-second host generator or
failed offload is established.

## MMC, BBD and PCIe suspend cost

| Wakeup source | Activation delta | Event delta | Active time delta |
| --- | ---: | ---: | ---: |
| `mmc0_detect` | 140 | 280 | 92.139 s |
| `bbd_wake_lock` | 140 | 140 | 72.131 s |
| `wlan_oob_irq_wake` | 135 | 135 | 3.460 s |
| `wlan_txfl_wake` | 155 | 266 | 86.906 s |
| `wlan_rx_wake` | 153 | 208 | 84.519 s |

These are live `wakeup_sources` deltas across the wider snapshots. Active
times overlap and must not be added or subtracted from standby uptime
as independent costs. `active_count` is the count of active intervals,
`event_count` can increment again inside one interval, and
`wakeup_count` counts events reported during wakeup checks. In particular
the OOB source added zero to that last field despite the platform's
explicit IRQ-attributed resumes. RX and TX-flow holds default to 500 ms
and can be refreshed by subsequent work. DHD explicitly unlocks the OOB
hold in the resume path. The fact that both non-Wi-Fi locks gained 140
activations for 134 successful suspends plus six failures is consistent
with notifier cleanup on unsuccessful attempts as well. Exact ownership
of each failed attempt needs the corresponding log. [Counter semantics](../../drivers/base/power/wakeup.c#L1128) · [Suspend unwind](../../kernel/power/suspend.c#L308) · [DHD hold constants](../../drivers/net/wireless/bcmdhd_101_16/dhd.h#L1915)

**MMC.** Wi-Fi is PCIe. Crown's `11500000.dwmmc2` is a removable SD slot
with GPIO card detection, and the same controller's Linux MMC host is
`mmc0` in the capture. The MMC PM notifier disables and cancels rescans
on prepare, then calls `_mmc_detect_change(host, 0, false)` on post-suspend.
That takes 500 ms protection for removable media and queues the rescan.
`mmc_rescan()` then takes another 500 ms hold at completion. The 280 events
for 140 activations fit a rearm within each active interval. The recurring
400/300 kHz identification clock requests after the captured resumes
show real probe work. They do not alone identify card presence or show
which SD/MMC commands succeeded. The separate five-second
`pm_wakeup_event()` requires `cd_irq=true`, a wake-capable host and no
polling. The periodic post-resume notifier uses `false`. The external
`tflash_det` IRQ is independently wake-enabled and must continue to handle
card insertion/removal. DW-MMC's hardware resume resets and restores the
controller separately from the scheduled MMC scan. Both Samsung 9810
donors contain the same PM rescan and timed hold. [Crown SD host](../../arch/arm64/boot/dts/exynos/exynos9810.dts#L6825) · [MMC detection and hold](../../drivers/mmc/core/core.c#L2091) · [Rescan completion](../../drivers/mmc/core/core.c#L2949) · [PM notifier](../../drivers/mmc/core/core.c#L3092) · [External IRQ](../../drivers/mmc/host/dw_mmc-exynos.c#L1443) · [Hardware restore](../../drivers/mmc/host/dw_mmc.c#L4389)

**BBD.** The PM notifier invokes SSP suspend/resume. Resume restores
GPIO and sensor state, restarts the SSP debug timer, and sends the MCU
`0xd3` resume command via the async transport. BBD then unconditionally
takes a 500 ms hold. The retained log has actual MCU time-sync messages
tens of milliseconds later and a later sensor algorithm message around
0.56 s after exit on one cycle. This supports preserving resume protection
until the protocol's completion and late-message requirements are
understood. It does not establish that 500 ms is essential in every
instance. BBD also unconditionally busy-waits 20 ms at suspend prepare.
The notifier timing log measures approximately 20 ms for every observed
cycle. Both 9810 donors contain this wait and the post-resume hold.
[BBD notifier](../../drivers/sensorhub/brcm/bbdpl/bbd.c#L993) · [SSP resume](../../drivers/sensorhub/brcm/ssp_dev.c#L1049) · [Resume command transport](../../drivers/sensorhub/brcm/ssp_i2c.c#L182)

**PCIe EBUSY.** In the configured DHD runtime-PM branch,
`dhdpcie_pm_suspend()` rejects a non-idle busy mask with `-EBUSY` before
entering the bus suspend. The subsequent bus D3 path has a second
`-EBUSY` return for a TX request in progress. A busy mask can reflect
TX, send work, DPC, IOVAR, or PM activity rather than a PCIe link fault.
The distinct post-D3-ACK wake-lock rollback restores D0 and returns
`BCME_ERROR` (-1). Missing D3 ACK returns `-ETIMEDOUT`. Lower-level PCI
power-state failures are propagated with their own diagnostic. The
recorded `-16` fits an ordinary traffic/control-work race, with no evidence
of an ACK timeout or failed resume. The TX early return is after the
watchdog stop, so watchdog restoration is worth checking on other
configurations if that branch is confirmed with a nonzero watchdog.
Build #7 defaults it to zero. [PM callback](../../drivers/net/wireless/bcmdhd_101_16/dhd_pcie_linux.c#L642) · [D3 TX check](../../drivers/net/wireless/bcmdhd_101_16/dhd_pcie.c#L7016) · [D3 rollback](../../drivers/net/wireless/bcmdhd_101_16/dhd_pcie.c#L7144) · [Busy-mask definitions](../../drivers/net/wireless/bcmdhd_101_16/dhd.h#L149)

## Build #7 diagnostics and bounded collection

- `/proc/interrupts`, `/sys/kernel/wakeup_reasons/{last_resume_reason,last_suspend_time}`,
  and existing `wakeup_sources` and `suspend_stats` distinguish platform
  wake IRQs, last-cycle timings, hold times, and failures. IRQ totals also
  include awake interrupts. `last_suspend_time` reports awake transition
  time followed by sleep time for the last cycle. `/sys/class/sec/sdcard/cd_cnt`
  when exported counts physical CD IRQs separately from rescans.
  [Wakeup reason ABI](../../kernel/power/wakeup_reason.c#L44)
- DHD's compiled `DEBUG_GET_WAKE_REASON_STATS` Google OUI vendor command
  returns host-side wake-tagged data and per-event counters from driver
  memory. For PCIe, the OOB ISR marks a pending wake when `chk_pm` is set
  and the receive path consumes the marker. The event histogram and RX
  unicast/multicast/broadcast counts, ARP, and IPv6 ICMP/RA/NA/NS splits are
  more informative than OOB totals. The RX-ICMP attribute is filled from
  `rx_arp` in this driver. A missing or zero driver/FW-local field does
  not classify an otherwise uncounted IRQ. This is a first-item
  heuristic, with no promise of a one-to-one correspondence with PM exits.
  The ROM's `libwifi-hal.so` exports `wifi_get_wake_reason_stats`. Standard
  Android 13 `dumpsys wifi` requests the HAL wake counts. Check for a
  populated line on FloydROM. The call can emit DHD's cumulative firmware
  event-name histogram to the kernel log if its existing mask permits.
  [Vendor reply](../../drivers/net/wireless/bcmdhd_101_16/wl_cfgvendor.c#L1364) · [OOB wake tag](../../drivers/net/wireless/bcmdhd_101_16/dhd_pcie_linux.c#L1110) · [RX classification](../../drivers/net/wireless/bcmdhd_101_16/dhd_linux.c#L4388) · [Android 13 Wi-Fi service](https://android.googlesource.com/platform/packages/modules/Wifi/+/refs/heads/android13-release/service/java/com/android/server/wifi/WifiServiceImpl.java#4801)
- `/sys/wifi/wifiver` returns cached identity. `/sys/wifi/pm`, where present,
  reports the vendor override value, not a full firmware suspend-policy
  readback. The archive does not ship an `iw`, `wl`, or `dhd` executable
  for querying firmware slots. The DHD debug memory node and firmware log
  rings are unsuitable for this snapshot. Their reads can access device
  memory or drain diagnostic records. The build can emit a bounded
  packet preview into the kernel log when its existing mask permits.
  Keep only its wake classification marker, without the payload.
  [Sysfs attributes](../../drivers/net/wireless/bcmdhd_101_16/dhd_linux_exportfs.c#L756) · [Ring reader](../../drivers/net/wireless/bcmdhd_101_16/dhd_linux_exportfs.c#L70) · [Wake marker](../../drivers/net/wireless/bcmdhd_101_16/dhd_linux.c#L4305)

### One three-minute window

Keep the same Wi-Fi association and normal standby settings. Take a
before snapshot, release ADB traffic and leave the display off for about
180 seconds, then take the after snapshot. If using USB, disconnect for
the window and note the cable events. Any ADB or screen interactions at
the boundaries belong outside the interval used for cadence. The
Wi-Fi service dump may itself query the device and collect diagnostics.
Run it only at the boundaries. Filtered output avoids keeping Wi-Fi
configuration, full logs, packet payloads or Android user data.

```sh
snapshot() {
    adb shell 'su -c "sh -s"' <<'ANDROID'
date -u
uname -r
cat /proc/uptime /proc/sys/kernel/random/boot_id
for p in /sys/kernel/debug/suspend_stats \
         /sys/kernel/wakeup_reasons/last_resume_reason \
         /sys/kernel/wakeup_reasons/last_suspend_time \
         /sys/class/sec/sdcard/status /sys/class/sec/sdcard/cd_cnt \
         /sys/wifi/wifiver /sys/wifi/pm \
         /sys/bus/pci/devices/0000:01:00.0/power/runtime_status; do
    printf '\n%s\n' "$p"
    if [ -r "$p" ]; then cat "$p"; else echo unavailable; fi
done
grep -Ei 'dhdpcie_host_wake|tflash_det|bbd|bcm.*spi|alarmtimer' /proc/interrupts
p=/sys/kernel/debug/wakeup_sources
if [ -r "$p" ]; then
    awk 'NR == 1 || $1 ~ /^(mmc0_detect|bbd_wake_lock|wlan_.*wake|alarmtimer)$/' "$p"
else
    echo 'wakeup_sources unavailable'
fi
iface=$(getprop wifi.interface)
iface=${iface:-wlan0}
for key in rx_packets rx_dropped multicast tx_packets; do
    p="/sys/class/net/$iface/statistics/$key"
    if [ -r "$p" ]; then printf '%s ' "$key"; cat "$p"; fi
done
ANDROID
    adb shell dumpsys -t 5 batterystats |
        grep -E '^  Time on battery( screen off)?:'
    adb shell dumpsys -t 5 wifi |
        awk '/^[[:space:]]*(Wlan Wake Reasons:|m?total(RxDataWake|CmdEventWake|DriverFwLocalWake)|m?rx(Unicast|Multicast|Broadcast)|m?ipv[46]RxMulticast|m?icmp[46]?[A-Za-z]*Count)/ {
                 print
                 if ($0 !~ /Reasons:[[:space:]]*(null)?[[:space:]]*$/) found=1
             }
             /^[[:space:]]*(mScanPending |pnoScan[A-Za-z]+Count)/ { print }
             END { if (!found) print "Wi-Fi wake counters unavailable" }'
    adb shell 'su -c "dmesg"' |
        grep -Ei 'PM: suspend (entry|exit)|Resume caused by IRQ|Bus not IDLE|Tx Request is not ended|Suspend failed because of wakelock|D3.?ack.*(time|fail)|pci_set_power_state error|0000:01:00.0.*(fail|error)|pwake_count_info|wl_cfgvendor_get_wake_reason_stats.*WLC_E_|dhdpcie_host_wake caused by packets|bbd_notifier|mmc_host mmc0: Bus speed' |
        tail -180
}
```

Run `snapshot > hc13-b-before.txt` first. After the screen-off window,
run `snapshot > hc13-b-after.txt` in the same host shell.

Compare counters only within the same boot and WLAN interface lifetime.
Keep ranges and lifetimes separate for kernel snapshots, the Android
battery screen-off segment, and the finite printk ring. If RX wakes
rise, the class split can identify where to look next. If event wakes
rise, compare named PFN, roam/link, excess-PM and trace events. If the
HAL lacks counters or the wake remains unclassified, the same bounded
window can be correlated with already-available AP-side packet timing
and protocol metadata for this device. AP traffic matching the wake
phase supports a network cause, while lack of visibility does not prove
an internal firmware timer. Endpoint-only counters cannot attribute
individual five-second pulses. No diagnostic setting changes are needed
for this first collection.

## Bounded optimization candidates

1. **Separate cause from cost.** Establish RX vs firmware event and the
   PCIe busy-path reason before changing Wi-Fi behavior. If matched
   evidence confirms unwanted periodic multicast/ARP/ND delivery, inspect
   why that traffic passes the active filter or offload. If periodic
   trace events dominate, examine firmware ring-level ownership and the
   existing suspend suppression condition. Preserve valid networking
   wakeups, roaming, rekey, and keepalives.
2. **MMC hold and redundant rescans.** Compare physical CD IRQ deltas,
   slot/card status and the number/duration of post-suspend probes.
   A confirmed stable empty slot with a working wake IRQ may allow
   skipping a redundant empty probe. A completion-scoped wake hold is
   another candidate if the rescan's notification and hotplug delivery
   are accounted for. Preserve controller restore, insertion/removal,
   occupied-card recovery, and suspend-failure unwind. Suspend without
   external CD wake or with a missed edge must retain revalidation.
3. **BBD wait and completion.** The measured 20 ms busy wait is a concrete
   CPU overhead. A sleepable delay in the blocking notifier could
   preserve the minimum settle time while reducing CPU use, subject to
   SSP handshake and notifier-latency qualification. This alone does
   not remove 20 ms of wall time. Replacing the 500 ms hold would require
   evidence of a trustworthy MCU-completion event and safe handling of
   late messages and aborted suspend. Keep SSP/GPIO/MCU resume intact.

No functional kernel change is justified by this capture. The likely
immediate wake source is the connected BCM4361 device, with actual
packet versus event attribution still pending. MMC and BBD are measured
post-resume costs rather than identified causes of its cadence.
