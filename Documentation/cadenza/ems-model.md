# Exynos9810 EMS model adapter

> Historical stage record. For current activation, build and device
> instructions, see [native EMS](ems-native.md).


`CONFIG_SCHED_EMS` defaults to off in Kconfig and is enabled by Cadenza's
shipped crownlte defconfig. It depends on ARM64, Exynos9810, SMP,
SCHED_MC, OF and the Exynos ACME CPUFreq driver. eHMP remains enabled and
continues to own placement, migration, and load balancing. EMS also leaves
schedtune and schedutil in place.

The adapter follows the separation of EMS model and CPUFreq domain setup in
the Samsung N975F OSRC 4.14.113 snapshot
(`kernel/sched/ems/energy.c` and `drivers/cpufreq/exynos-acme.c`). It reads
Cadenza's existing Exynos9810 legacy EAS data. No Exynos9825 calibration
data or new binding is needed.

## State and lifetime

ARM64 loads the legacy cost tables during SMP preparation. The adapter uses
the loader's success flag before inspecting the tables. SMP topology is
populated during CPU bring-up and ACME registers at device initcall level.
The adapter attempts construction at late initcall level and retries
transient policy, hotplug, or allocation failures up to five times at
one-second intervals. Debugfs reports the current state without initiating
construction. Failures leave the model unpublished and the boot initcall
successful. The legacy loader and eHMP keep their boot-time assumptions.

The late initcall and a single delayed work item serialize construction.
Construction holds the CPU hotplug read lock. It takes a CPUFreq policy
reference for each online CPU and checks `related_cpus` under the policy
read semaphore. The possible-CPU topology
must form disjoint groups and every group's policy must match its possible
mask. If the first CPU is offline, the online siblings still supply the
policy. A group whose complete physical topology or policy has never been
observed delays first publication.

`ems_model_get()` reads the release-published, immutable model with acquire
semantics. The model owns its group masks and borrows the immutable boot
energy arrays. The published data lives for the kernel lifetime. It keeps
no `sched_domain`, `sched_group` or CPUFreq policy pointers. Cpuset changes and
domain rebuilds do not change the physical groups. After publication a
whole group may go offline. The group stays in the physical model and has
no eligible CPU while offline. A sleepable `ems_group_check_policy()` call
under the hotplug read lock reports the current policy match. Future
placement callers must use current task affinity, active CPUs, scheduling
domains, and capacity limits at the point of selection.

## Units and grouping

Each group has a possible CPU mask, a core cost table applicable to each
individual core, and a single shared cost table for the whole group. Shared
costs are accounted once per group in any future scoring implementation.
Core and shared capacity indices must agree within a group. The adapter
checks the DT property lengths and parsed table dimensions, the ordering
and bounds of capacities, and consistency of the legacy costs across each
group's CPUs. Power-cost values can stay flat or decrease.

Capacity values are legacy normalized compute capacity states on the
`SCHED_CAPACITY_SCALE` scale, which is 1024 on this target. They are the
raw model rows, before dynamic policy and thermal limits. Active rows pair
a capacity with a legacy relative power cost. Idle rows carry the legacy
relative cost by idle-state index. The source assigns no physical unit of
watts or joules to these costs. The legacy rows contain no frequency or
CPUFreq OPP index. Stage 2A also exposes a separate map of valid hardware
OPPs and interpolated costs derived at initialization.

## Manual test build

For normal builds see the [Cadenza build guide](build.md). The commands
below generate configurations from the shipped defconfig in a fresh
directory and build only kernel images and the Note9 DTB.

```bash
set -e
repo=$PWD
llvm="${CADENZA_CLANG_BIN:-$HOME/kernels/compiler/clang-23.0.1-r614150/bin}"
llvm=${llvm%/}
ems_out=$(mktemp -d "${TMPDIR:-/tmp}/cadenza-ems-test.XXXXXXXX")
printf 'EMS builds in %s\n' "$ems_out"

for profile in llvm thinlto; do
    out=$ems_out/$profile
    mkdir -p "$out"
    build=(make O="$out" ARCH=arm64 ANDROID_MAJOR_VERSION=q PLATFORM_VERSION=13
           LLVM="$llvm/" LLVM_IAS=1 CLANG_TRIPLE=aarch64-linux-gnu-
           HOSTCC=gcc HOSTCXX=g++ KCFLAGS="-I$repo" LOCALVERSION="-cadenza-ems-$profile"
           HOSTCFLAGS="-Wall -Wmissing-prototypes -Wstrict-prototypes -O2 -fomit-frame-pointer -std=gnu89 -fcommon")
    "${build[@]}" exynos9810-crownlte_defconfig
    "$repo/scripts/config" --file "$out/.config" --disable LOCALVERSION_AUTO
    if [[ $profile == thinlto ]]; then
        "$repo/scripts/config" --file "$out/.config" --disable LTO_NONE --enable LTO_CLANG
    fi
    "${build[@]}" olddefconfig
    grep -Fx CONFIG_SCHED_EMS=y "$out/.config"
    grep -Fx CONFIG_SCHED_EHMP=y "$out/.config"
    if [[ $profile == thinlto ]]; then
        grep -Fx CONFIG_LTO_CLANG=y "$out/.config"
    else
        grep -Fx CONFIG_LTO_NONE=y "$out/.config"
    fi
    "${build[@]}" -j"$(nproc)" Image samsung/exynos9810-crownlte_eur_open_26.dtb
done
```

## On-device inspection

Run after boot with root access and debugfs available. The following only
reads scheduler and CPUFreq data, apart from mounting debugfs if needed.

```bash
adb shell su -c 'mountpoint -q /sys/kernel/debug || mount -t debugfs debugfs /sys/kernel/debug'
adb shell su -c 'cat /sys/kernel/debug/ems/model'
adb shell su -c 'cat /sys/devices/system/cpu/possible /sys/devices/system/cpu/online'
adb shell su -c 'for p in /sys/devices/system/cpu/cpufreq/policy*; do
    echo "$p"
    cat "$p/related_cpus" "$p/affected_cpus" "$p/scaling_max_freq"
done'
```

Expect `model=ready groups=2`. Possible masks must be `0-3` and `4-7`.
On the saved Note9 rev 26 DTB the core and shared rows span capacities
46–198 and 212–1024 respectively, with 11 and 21 active rows and three idle
rows per table. While Cadenza's normal hotplug policy changes the online
CPUs, reread the model. The possible masks and cost rows should stay fixed,
and the displayed online and active masks should reflect the sample. A
fully offline group can report an unavailable policy.

[Stage 2A](ems-shadow.md) reads the published model for hypothetical fair
placement decisions and leaves scheduling under the existing eHMP policy.
