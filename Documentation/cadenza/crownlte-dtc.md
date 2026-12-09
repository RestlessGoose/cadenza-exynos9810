# Crownlte device-tree warning audit

The inventory and reproduction steps below describe the original
eight-revision audit through `2741e5093398`. Phase XIII-E.1 kept the
revision-26 source under `arch/arm64/boot/dts/samsung/` and moved shared
nodes to `arch/arm64/boot/dts/exynos/exynos9810.dts`. The new revision-26
DTB retains the same 101 diagnostics. Kbuild emits only
`samsung/exynos9810-crownlte_eur_open_26.dtb`.

The source split follows the SoC and board separation in the N770F and
N975F OSRC trees. The Cadenza board includes the shared source at
compile time and still produces one flat DTB. It keeps Crown wiring,
reserved memory, aliases, symbols, the M3 envelope and PART settings.
Binary FDT comparison against the previous revision-26 target matched
all 1,382 node paths and 10,517 property payloads, including 794 phandle
IDs and 794 symbols. The boot CPU ID, reservation map and lookup order
among nodes sharing a name or compatible matched. The serialized
ordering of unrelated nodes and properties can differ. The packaged
DTBH entry retains the original revision bounds of 26 through 255.

TUNE-IIb restored the original `/argos/boot_device@1` through
`boot_device@9` names after static inspection showed that FloydROM Build
22's daemon discovers entries by those paths. The board still builds one
rev26 DTB. The names add nine expected `unit_address_vs_reg` diagnostics
when that check is enabled. A before/after compiled-tree comparison
verified that the correction preserves the full table data and child
order. Run the ABI check on the current artifact with:

```sh
python3 scripts/tune-iib-validation/check-argos-dtb.py \
    out/arch/arm64/boot/dts/samsung/exynos9810-crownlte_eur_open_26.dtb
```

Baseline `b7f9d398103e` has 128 DTC warnings on each supported
crownlte revision. The eight matching Samsung N960F EUR QQ OSRC
warning logs are identical to Cadenza's baseline logs. Samsung N770F
EUR 13 OSRC has a different board tree, `exynos9810.dts`. Its 81
warnings include 77 matching baseline node/category keys. None of
the 128 crownlte warnings are new relative to the matching N960F
source. The [warning inventory](crownlte-dtc-warnings.tsv) lists
each unique warning, matching OSRC warnings and its disposition.
The source-line column gives locations in the baseline
`arch/arm64/boot/dts/exynos/exynos9810-crownlte_eur_open_<rev>.dts`
files, in the stated revision order. These are flat board sources.
No included DTSI contributed these warnings.

| Revision | Baseline | Final |
| --- | ---: | ---: |
| 17 | 128 | 101 |
| 18 | 128 | 101 |
| 19 | 128 | 101 |
| 21 | 128 | 101 |
| 23 | 128 | 101 |
| 24 | 128 | 101 |
| 25 | 128 | 101 |
| 26 | 128 | 101 |

The single warning category, `unit_address_vs_reg`, contained 99
unique nodes with a unit name and no `reg`, and 29 with `reg` or
`ranges` and no unit name. The final counts are 72 and 29. No other
warning category appeared when compiling the original or modified DTBs
with the existing DTC and the unit-address check enabled. The
existing Kbuild default leaves this warning disabled. The audit ran
without that suppression and did not change the default.

## Renamed subnodes and consumers

- **CoreSight ETF graph, four endpoints per revision**
  (`b7cc2444296e`). Each affected port has one endpoint. The local
  graph binding permits an unnumbered `endpoint`, and
  `drivers/of/base.c:of_graph_parse_endpoint()` takes its ID from
  `reg` or supplies zero. CoreSight walks the graph and resolves
  `remote-endpoint` phandles in
  `drivers/hwtracing/coresight/of_coresight.c`. The ETF devices,
  port nodes, port IDs, endpoint direction and remote phandles are
  preserved. Four `/__symbols__` strings per revision were updated
  so overlay references by symbol still reach the same endpoints.
- **Input booster and GPIO keys, 14 children**
  (`5da8c90c90df`). `drivers/input/input.c` reads child
  `input_booster,label`, type and table properties.
  `drivers/input/keyboard/gpio_keys.c` takes the child label,
  Linux key code and GPIO/interrupt properties. Samsung power-off and
  hard-reset code look up the parent `/gpio_keys` and select children
  by key code. Parents, sibling order, key labels and settings are
  preserved.
- **ARGOS, nine children** (`602207993bd3`).
  `drivers/staging/samsung/sec_argos.c` iterates children and selects
  records by `net_boost,label`. The kernel lookup survived the
  historical rename. FloydROM's userspace discovery required the original
  names, which TUNE-IIb restored. The parent, entry order, labels,
  path properties and boost data are preserved.

The audit searched exact node names and full paths, name/path/child
lookup calls, direct OF name comparisons, DTS references and the
driver parsers for the changed groups. The renamed entries are
configuration or graph children. The parent platform or AMBA devices
keep their names and bindings. A renamed OF node can still change its
raw `/sys/firmware/devicetree/base` path. No local consumer of the
renamed paths was identified. Android binaries, out-of-tree overlays
using literal target paths and bootloader behavior remain unverified.

## Intentionally retained

The inventory enumerates all 101 paths marked `retained`.
The following groups explain why those checks were left open.

| Group | Warnings | Reason |
| --- | ---: | --- |
| Reserved memory, including modem, Snapshot and camera | 16 | Preserve bootloader and secure/modem firmware naming, reservation ownership and crash-dump layout. Snapshot uses named log items and reserved-memory declarations. |
| Samsung CoreSight register map | 15 | Vendor cluster/debug offsets form a separate layout from the generic ETF graph. Preserve the debug/panic contract. |
| ABOX firmware records and sound links | 32 | Preserve firmware-slot and sound-card topology naming until the DSP/ALSA and Android audio paths can be tested. |
| Schedutil, CPUFreq and UFC domains | 8 | These indices are logical policy records. Preserve current vendor and external paths pending a separate DVFS ABI audit. |
| USB, UFS and UFS fixed supply | 5 | Preserve enumerated device names and nested addressing. The UFS driver uses child lookups for `ufs-phy` and `ufs-phy-sys`. OF basename matching may survive an appended unit address, but platform names and full paths require separate checks. |
| Display PHYs, DECON children and panel | 6 | Preserve display probe paths and vendor addressing. DECON resolves `te_eint` and `cam-stat` by child name. |
| ACPM and IPC | 2 | Preserve firmware SRAM and modem-side integration. The modem IPC code looks up `acpm_ipc` by name. |
| Exynos PM, CAL clock wake controller, MIF data and modem shared-memory node | 4 | Preserve suspend, CAL and modem contracts. The DTC message can refer to `ranges` rather than `reg`. |
| Camera PHYs, sensor records, flash and repeater | 8 | Preserve vendor camera graph, logical I²C information, media/firmware naming and device paths until camera-specific testing is possible. |
| Thermistors | 3 | Preserve published device paths and thermal policy. |
| ITMON and console debugger | 2 | Preserve debug and crash-report paths. |

No dummy `reg`, address cells, or resource edits were made.

## Validation and reproduction

Use the same Clang 23 preprocessor as Kbuild and its existing DTC.
Run for each board source on the baseline and updated checkout.
Use distinct disposable directories for the logs and binaries.

```sh
scratch=$(mktemp -d)
clang="$HOME/kernels/compiler/clang-23.0.1-r614150/bin/clang"
dtc="$PWD/out-clang23-llvm/scripts/dtc/dtc"
for source in arch/arm64/boot/dts/exynos/exynos9810-crownlte_eur_open_*.dts; do
    name=${source##*/}
    "$clang" -E -nostdinc -Iarch/arm64/boot/dts -Iarch/arm64/boot/dts/include \
        -Idrivers/of/testcase-data -undef -D__DTS__ -x assembler-with-cpp \
        "$source" -o "$scratch/$name.pre" || break
    "$dtc" -O dtb -b 0 -a 4 -i arch/arm64/boot/dts/exynos -@ \
        -o "$scratch/${name%.dts}.dtb" "$scratch/$name.pre" \
        2>"$scratch/$name.log" || break
done
```

A binary FDT traversal checked all eight pairs. After mapping the
27 paths and four symbol strings per revision, the node order and
every property byte matched. The FDT reservation map and boot CPU ID
matched. Revisions 17 and 18 each had 1,377 nodes and 792 phandle IDs.
The other revisions each had 1,378 nodes and 794 IDs. No phandle
renumbering occurred. Every phandle still resolved to the same node
under the rename map, and all 26 graph links per revision resolved.
This covers the unchanged reserved-memory, physical resources, CPU
topology, CPUFreq/thermal and EMS values. Final warnings were exactly
the baseline warnings minus the renamed paths. No driver change or
driver object compile was required.

## Crownlte hardware handoff

Start with the normal revision-26 image and keep the known-good boot
image available. Test in commit order when isolating a regression.

1. Boot and inspect kernel logs for OF, CoreSight, modem, ACPM, UFS
   and probe errors. Verify normal calls, mobile data, Wi-Fi and
   Bluetooth. ARGOS changes can be isolated by checking sustained
   mobile and Wi-Fi traffic alongside storage I/O.
2. Check display, touch, force-touch Home, power and volume keys
   including wake from suspend, and S Pen. The input rename group is
   the first comparison point for those symptoms.
3. Check camera still capture and UHD60 recording, audio playback and
   recording, charging, USB data, storage I/O and suspend/resume.
4. Verify the ready native EMS model, CPUFreq limits and normal Samsung
   hotplug transitions. Compare against the previous image with the
   same workload. Leave the electrical and thermal settings in place.

```sh
adb shell 'su -c "dmesg"' | grep -Ei 'OF:|coresight|argos|gpio.keys|acpm|ufs|modem|failed|error'
adb shell 'su -c "head -8 /sys/kernel/debug/ems/model; cat /sys/kernel/ems_lbt_ratios"'
adb shell 'cat /sys/devices/system/cpu/online /sys/power/cpuhotplug/governor/enabled; for p in /sys/devices/system/cpu/cpufreq/policy*; do echo "$p"; cat "$p/related_cpus" "$p/scaling_max_freq"; done'
```

The ETF rename is isolated from input and ARGOS, so CoreSight
probe or graph problems can be compared with its parent commit.
DTB checks establish structural equivalence. This revision still
requires on-device testing.
