# Building Cadenza

Run `./cadenza.sh` in a terminal to open the build wizard. Select
Galaxy Note9 (crownlte), then choose a Clang profile and SELinux mode.
The defaults are Clang 23.0.1 with LLVM tools and ThinLTO, enforcing,
KernelSU Next off, an incremental build, and no log capture. Review the
summary and press Enter to start. Declining, closing input, or pressing
Ctrl+C at a prompt cancels the build. Set `NO_COLOR` to disable colors.

The supported packaging path is the Galaxy Note9 SM-N960F boot image with
a crownlte rev 26–255 DTBH and the existing ramdisk template. The wizard
shows Galaxy S9, Galaxy S9+, and the multi-device ZIP as unavailable.
This checkout lacks the device DTS files and boot templates for the S9
and S9+, and there is no multi-device ZIP packager. KernelSU Next requires
source and build integration that this branch does not have.

## Unattended builds

| Command | Compiler and target tools |
| --- | --- |
| `./cadenza.sh --gcc` | Samsung GCC and GNU tools |
| `./cadenza.sh --clang` | Clang 23.0.1, integrated assembler, GNU kernel linker and utilities |
| `./cadenza.sh --clang --lld` | Clang and LLD with GNU utilities |
| `./cadenza.sh --clang --llvm` | Clang, LLD, and LLVM utilities |
| `./cadenza.sh --clang --llvm --thinlto` | Full LLVM profile with ThinLTO |

Use `--selinux=enforcing` or `--selinux=permissive` to select a boot
mode explicitly. CLI builds without a mode keep the original template
and DTB command lines, which request permissive. Explicit mode selection
sets the kernel's `enforcing=` parameter and Android's
`androidboot.selinux=` parameter in both staged boot inputs. The shipped
SELinux Kconfig settings and the reference template remain unchanged.
After boot, check the actual ROM result with `adb shell getenforce`.

No-argument calls from scripts or redirected sessions print usage and
exit with an error. Use `--gcc` to request the former no-argument GCC
build. `JOBS` and `CADENZA_CLANG_BIN` still override parallelism and the
Clang installation.

## Outputs and configuration

New builds use `out-cadenza/crownlte/<profile>/<mode>/`. Profiles are
`gcc`, `clang23`, `clang23-lld`, `clang23-llvm`, and `clang23-thinlto`.
The final directory is `enforcing`, `permissive`, or `template` for the
legacy CLI boot arguments. Switching modes or toolchains selects a
different tree. Incremental builds reuse the selected tree. `-c` and
`--clean` run Kbuild `mrproper` only in that tree. The old top-level
`out` and `out-clang23*` trees remain available as references.

Validated boot images are published to `Cadenza/Product` as
`cadenza-R00-YYYY-MM-DD-DEVICE.img`. A successful same-day rebuild replaces
the previous image for that device.
Wizard log capture streams stdout and stderr to the terminal and saves
them in `Cadenza/Logs` under unique, timestamped filenames. A failed
compiler run returns its exit status and stops before packaging.

Cadenza's shipped defconfig enables both eHMP and the EMS model adapter.
eHMP retains control of scheduling decisions. See [the EMS model
documentation](ems-model.md#on-device-inspection) for the debugfs checks.
