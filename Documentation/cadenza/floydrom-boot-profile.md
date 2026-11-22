# FloydROM Build 22 boot profile

`./cadenza.sh` still uses the Android 10 template and Android Image Kitchen.
Select FloydROM packaging explicitly using the original Build 22 installer ZIP:

```bash
./cadenza.sh --floydrom "$HOME/FloydROM_T_Exynos9810_Build-22.zip"
```

The source can also be the byte-identical `floyd/device/kernel/ramdisk.img`
already extracted from that ZIP. Paths may be relative to the calling directory.
Add `--clean` for a clean kernel build. The kernel build configuration and
release naming are shared with the default profile. FloydROM images are named
`Cadenza/Product/cadenza-Rxx-YYYY-MM-DD-HHMMSS-floydrom-b22.img`.

The profile checks the SHA-256 of the staged image before building. It copies the
original compressed ramdisk verbatim, including `/init`, the `encryptable=footer`
ramdisk fstab entry, and the signed `/dpolicy`. The installer’s separate vendor
fstab overlay remains part of the ROM installation.

Packaging retains the source boot header, including board `SRPQH16A013KU`,
Android 13.0.0, patch level 2024-01, 2,048-byte pages, and the Samsung load
addresses. The header command line stays `androidboot.hardware=exynos9810
loop.max_part=7`. Both Cadenza and the FloydROM source DTB carry the same stock
`/chosen/bootargs`, which includes `androidboot.hardware=samsungexynos9810`.
Check `/proc/cmdline` and `ro.boot.hardware` during a hardware test to confirm how
the bootloader combines the two sources.

The packer injects the newly built `Image` and the single-entry crownlte DTBH v2
covering hardware revisions 26–255. It updates the kernel and DTBH size fields
and recomputes the boot ID. Validation checks component bytes, preserved header
fields, and the `SEANDROIDENFORCE` footer before publication. The profile reads
the input ZIP or staged image and leaves the installed ROM and AIK staging alone.

The signed Build 22 ramdisk policy lacks a Safeplace rule for
`/system/bin/bootstrap/linkerconfig`. The previous boot also hit a separate
uncaught filesystem exception in second-stage init’s mount-property handler.
These issues remain open after switching packaging profiles.
