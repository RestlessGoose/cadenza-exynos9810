# Cadenza Universal recovery ZIP

Choose **4** in the build wizard or run the following from the kernel root.
Use the same compiler and SELinux options you would use for a single target.

```sh
./cadenza.sh --all --clang --llvm --thinlto --selinux=enforcing
```

`--device=ALL` also selects the Universal build. Omit `--region` for this
mode. The usual CLI default retains the template boot arguments. The
wizard defaults to enforcing. A single-device build still produces an
individual boot image and needs none of the additional ZIP tools.

## Build requirements and output

Install Go 1.22 or newer on the Linux build host and put `go`, `bsdiff`
and `bspatch` on PATH. Both patch commands are in the Debian bsdiff
package. The installer uses only Go's standard library, with cgo disabled.
The ZIP includes the tool notices. No host patch executable runs in recovery.

Allow room for six object trees under `out-universal/`. Repeated builds
reuse Kbuild objects within each variant. If configuration or toolchain
identity changes, rerun with `--clean` to reset the six Universal caches.
This leaves the single-target `out/` alone.

Each target gets a fresh Image, its own rev26 DTB and a fresh AIK repack
using the Cadenza template. KOR adds the existing configuration fragment
and Korean DTB. The build checks the board, region, DTBH, header, image ID,
ramdisk and trailer. It stages only the current invocation's images.

The packager measures both complete ZIPs and keeps the smaller one.
The delta layout uses a DEFLATE-compressed Crown INTL image and five
BSDIFF40 patches. The other layout compresses six images independently.
The build checks every patch with bspatch and runs the recovery decoder
against all six original images before replacing the final file.

The output is `Cadenza/Product/cadenza-RNN-YYYY-MM-DD-universal.zip`.
The printed SHA256 should be distributed through a trusted channel.
The ZIP is unsigned. Internal checks detect corruption and incorrect
reconstruction. They cannot authenticate a replacement installer.

## Recovery requirements

Use a compatible ARM64 custom recovery supporting the standard Android
update-binary interface, a readable ZIP and the Exynos9810 UFS partition
layout. Back up BOOT before installing. The installer uses the bootloader
from /proc/cmdline and checks the board in /proc/device-tree/compatible.

| Board | INTL bootloader prefix | KOR bootloader prefix |
| --- | --- | --- |
| Galaxy Note9 (crownlte) | N960F | N960N |
| Galaxy S9 (starlte) | G960F | G960N |
| Galaxy S9+ (star2lte) | G965F | G965N |

Exactly one androidboot.bootloader value is required, with eight uppercase
alphanumeric firmware characters after the prefix. Missing, conflicting
or unknown identities stop installation. There is no region override.

The installer reconstructs only the chosen image in RAM. Allow space for
the reference, patch and output plus at least 32 MiB headroom. Each input
and output is capped at 64 MiB. No data partition or extracted image
directory is needed. The only writable destination is
`/dev/block/platform/11120000.ufs/by-name/BOOT`. The installer checks
the block partition name, capacity and image SHA256 before writing, then
syncs and checks the written range. It never formats or mounts filesystems.

**The installer replaces the full boot image, including the ramdisk.**
Existing boot patches are lost. Recovery preparation can fail without
touching BOOT. A power loss during the actual write can
leave BOOT incomplete. Restore the backup before rebooting after a failed
write or readback.

## Host regression checks

From this directory run `go test main.go patch.go main_test.go`.
The package builder additionally supplies the archive and image directory
for the byte-for-byte checks. No test mode or alternative block destination
is compiled into the recovery executable.
