#!/usr/bin/env bash
set -Eeuo pipefail

readonly CADENZA_REVISION="00"
readonly HOST_FLAGS="-Wall -Wmissing-prototypes -Wstrict-prototypes -O2 -fomit-frame-pointer -std=gnu89 -fcommon"
readonly DEFCONFIG=exynos9810-crownlte_defconfig
readonly DTB_TARGET=exynos/exynos9810-crownlte_eur_open_26.dtb
readonly DTB_HW_REV_START=26
readonly DTB_HW_REV_END=255
readonly BUILD_ROOT=out-cadenza

stage=initialization
scratch=
publish_dir=

usage() {
    cat <<'EOF'
Usage: ./cadenza.sh [--clang [--lld|--llvm [--thinlto]]] [-c|--clean]
       ./cadenza.sh --help

Build the Cadenza Note9 kernel and package a boot image under Cadenza/Product.
The default compiler is Samsung GCC. --clang uses Clang 23 with its integrated
assembler and the GNU kernel linker. Add --lld to use Clang 23's LLD for kernel
links, or --llvm for the complete LLVM target toolchain. Add --thinlto to
--clang --llvm for experimental ThinLTO. Set CADENZA_CLANG_BIN to override
the Clang bin directory.

Builds use out-cadenza/crownlte/<profile>/template. The previous out and
out-clang23* directories are retained as reference builds.
-c and --clean run Kbuild mrproper in the selected output directory first.
Set JOBS to override the number of parallel build jobs.
EOF
}

log() {
    if [[ -t 1 ]]; then
        printf '\033[1;36m[Cadenza]\033[0m %s\n' "$*"
    else
        printf '[Cadenza] %s\n' "$*"
    fi
}

die() {
    printf 'Cadenza (%s): %s\n' "$stage" "$*" >&2
    exit 1
}

cleanup() {
    if [[ -n $scratch ]]; then
        rm -rf -- "$scratch"
    fi
    if [[ -n $publish_dir ]]; then
        rm -rf -- "$publish_dir"
    fi
}

check_inputs() {
    stage=preflight
    local tool suffix tf path
    [[ $root != *[[:space:]:]* ]] || die "Kbuild requires a path without whitespace or colons"
    [[ $CADENZA_REVISION =~ ^[0-9]{2}$ ]] || die "CADENZA_REVISION must be two digits"
    [[ $jobs =~ ^[1-9][0-9]*$ ]] || die "JOBS must be a positive integer"
    for tool in make gcc g++ python3 openssl readelf bc sort which cpio gzip flock find clear rev sha256sum; do
        command -v "$tool" >/dev/null || die "missing host tool: $tool"
    done
    if [[ $use_llvm == true ]]; then
        for suffix in ar nm objdump objcopy readelf strip; do
            [[ -x $clang_bin/llvm-$suffix ]] || die "missing LLVM executable: $clang_bin/llvm-$suffix"
        done
    else
        for suffix in as ld ar nm objdump objcopy strip; do
            [[ -x $toolchain$suffix ]] || die "missing toolchain executable: $toolchain$suffix"
        done
    fi
    if [[ $use_clang == true ]]; then
        [[ -x $clang_bin/clang ]] || die "missing Clang executable: $clang_bin/clang"
        if [[ $use_llvm == false ]]; then
            [[ -x ${toolchain}elfedit ]] || die "missing GNU elfedit for Clang cross-tool discovery"
        fi
        local clang_version
        clang_version=$("$clang_bin/clang" --version) || die "Clang failed to run"
        [[ ${clang_version%%$'\n'*} == *'clang version 23.0.1 '* ]] ||
            die "expected Clang 23.0.1"
        if [[ $use_lld == true || $use_llvm == true ]]; then
            [[ -x $clang_bin/ld.lld ]] || die "missing LLD executable: $clang_bin/ld.lld"
            local lld_version
            lld_version=$("$clang_bin/ld.lld" --version) || die "LLD failed to run"
            [[ $lld_version == 'LLD 23.0.1 '* ]] || die "expected LLD 23.0.1"
        fi
    else
        [[ -x ${toolchain}gcc ]] || die "missing Samsung compiler wrapper"
        "${toolchain}gcc" --version >/dev/null || die "Samsung compiler wrapper failed to run"
    fi
    for path in "$root/$BUILD_ROOT" "$root/$BUILD_ROOT/$device" \
                "$root/$BUILD_ROOT/$device/$profile" "$out" "$out/init" "$root/Cadenza" "$aik" "$template" "$product" \
                "$template/ramdisk" "$template/split_img"; do
        [[ ! -L $path ]] || die "expected a real directory: $path"
    done
    [[ -x $aik/repackimg.sh && -x $aik/bin/linux/$(uname -m)/mkbootimg ]] ||
        die "AIK and its Linux host mkbootimg are required"
    [[ -d $template/ramdisk && -d $template/split_img ]] || die "missing Template staging directories"
    [[ -s $template/boot-header.bin ]] || die "missing reference boot header"
    for suffix in base board cmdline dttype hashtype imgtype kernel_offset os_patch_level os_version \
                  pagesize ramdisk.cpio.gz ramdisk_offset ramdiskcomp second_offset tags_offset tailtype; do
        tf=$template/split_img/boot.img-$suffix
        [[ -s $tf && -r $tf ]] || die "missing template input: $tf"
    done
    [[ ! -e $template/split_img/boot.img-kernel && ! -L $template/split_img/boot.img-kernel ]] ||
        die "Template must not contain a kernel"
    gzip -t "$template/split_img/boot.img-ramdisk.cpio.gz"
}

configure() {
    stage=configuration
    local config=$out/.config path
    if [[ $clean == true ]]; then
        stage=clean
        log "Cleaning $out with Kbuild mrproper"
        # Also allow UH payload links left by older builds.
        while IFS= read -r -d '' path; do
            case $path in
                "$out/source"|"$out/init/uh.elf"|"$out/init/uh.8g.elf") ;;
                *) die "unexpected symlink in clean output tree: $path" ;;
            esac
        done < <(find "$out" -type l -print0)
        "${kmake[@]}" mrproper
        stage=configuration
    fi
    [[ ! -L $config ]] || die "refusing a symlink for $config"
    if [[ ! -s $config || $root/arch/arm64/configs/$DEFCONFIG -nt $config ]]; then
        log "Configuring $DEFCONFIG"
        "${kmake[@]}" "$DEFCONFIG"
    fi
    if ! grep -Fxq '# CONFIG_LOCALVERSION_AUTO is not set' "$config" ||
       ! grep -Fxq 'CONFIG_LOCALVERSION=""' "$config"; then
        "$root/scripts/config" --file "$config" --disable LOCALVERSION_AUTO --set-str LOCALVERSION ''
    fi
    if [[ $use_thinlto == true ]] && ! grep -Fxq 'CONFIG_LTO_CLANG=y' "$config"; then
        "$root/scripts/config" --file "$config" --disable LTO_NONE --enable LTO_CLANG
    fi
    "${kmake[@]}" olddefconfig
    local option
    for option in SCHED_EMS SCHED_EHMP DEBUG_FS DM_VERITY SECURITY_SELINUX \
                  CRYPTO_FIPS EXYNOS_FMP_FIPS TRUSTONIC_TEE \
                  F2FS_FS F2FS_FS_XATTR F2FS_FS_SECURITY F2FS_FS_ENCRYPTION FS_ENCRYPTION; do
        grep -Fxq "CONFIG_$option=y" "$config" || die "CONFIG_$option must be enabled in $config"
    done
    if [[ $use_clang == true ]]; then
        grep -Fxq 'CONFIG_CC_STACKPROTECTOR_STRONG=y' "$config" ||
            die "strong stack protection must be enabled in $config"
        if [[ $use_thinlto == true ]]; then
            for option in LTO_CLANG THIN_ARCHIVES RANDOMIZE_MODULE_REGION_FULL ARM64_MODULE_PLTS; do
                grep -Fxq "CONFIG_$option=y" "$config" || die "CONFIG_$option must be enabled in $config"
            done
            if grep -Fxq 'CONFIG_LD_DEAD_CODE_DATA_ELIMINATION=y' "$config"; then
                die "the ThinLTO profile requires section garbage collection to be disabled"
            fi
        else
            grep -Fxq 'CONFIG_LTO_NONE=y' "$config" ||
                die "this Clang profile requires LTO to be disabled"
        fi
    fi
}

compile() {
    stage=compilation
    log "Building Image and $DTB_TARGET with $jobs jobs"
    "${kmake[@]}" -j"$jobs" Image "$DTB_TARGET"
    [[ -s $image ]] || die "missing compiled Image: $image"
    [[ -s $out/arch/arm64/boot/dts/$DTB_TARGET ]] || die "missing compiled DTB: $DTB_TARGET"
    local release
    read -r release < "$out/include/config/kernel.release"
    [[ $release == *-"$version" ]] || die "unexpected kernel release: $release"
    LC_ALL=C grep -aFq "Linux version $release (" "$image" ||
        die "Image does not contain the configured kernel release"
}

stage_image() {
    stage=staging
    scratch=$(mktemp -d "$aik/.cadenza-repack.XXXXXXXX")
    mkdir "$scratch/ramdisk" "$scratch/split_img"
    cp -a -- "$template/ramdisk/." "$scratch/ramdisk/"
    local file split=$scratch/split_img
    for file in "$template/split_img/"*; do
        [[ ${file##*/} != boot.img-dt ]] || continue
        cp -a -- "$file" "$split/"
    done
    python3 "$boot_tool" pack-dtbh "$out/arch/arm64/boot/dts/$DTB_TARGET" \
        "$out/scripts/dtc/dtc" "$DTB_HW_REV_START" "$DTB_HW_REV_END" "$split/boot.img-dt"
    cp -- "$image" "$split/boot.img-kernel"
}

package_image() {
    stage=packaging
    log "Repacking with the template ramdisk and newly built kernel and DTBs"
    # AIK writes image-new.img in this fresh working directory.
    (cd "$scratch" && TERM=dumb "$aik/repackimg.sh" --local --original)
    local candidate=$scratch/image-new.img split=$scratch/split_img
    [[ -s $candidate ]] || die "AIK did not create an image"

    stage=validation
    python3 "$boot_tool" validate-boot "$candidate" "$template/boot-header.bin" \
        "$image" "$split/boot.img-ramdisk.cpio.gz" "$split/boot.img-dt"

    stage=publishing
    local destination=$product/$version-$build_time.img
    publish_dir=$(mktemp -d "$product/.cadenza-publish.XXXXXXXX")
    cp -- "$candidate" "$publish_dir/image"
    # A hard link publishes the already validated image atomically and rejects collisions.
    ln -T -- "$publish_dir/image" "$destination" || die "cannot publish $destination"
    log "Boot image: $destination"
    printf 'Size: %s bytes\n' "$(stat -c %s "$destination")"
    sha256sum -- "$destination"
}

defaults() {
    device=crownlte
    selinux=template
    clean=false
    use_clang=false
    use_lld=false
    use_llvm=false
    use_thinlto=false
}

parse_args() {
    local option
    for option in "$@"; do
        case $option in
            --clang) use_clang=true ;;
            --lld) use_lld=true ;;
            --llvm) use_llvm=true ;;
            --thinlto) use_thinlto=true ;;
            -c|--clean) clean=true ;;
            *) die "unknown option: $option (see --help)" ;;
        esac
    done
    [[ $use_lld == false || $use_clang == true ]] || die "--lld requires --clang"
    [[ $use_llvm == false || $use_clang == true ]] || die "--llvm requires --clang"
    [[ $use_llvm == false || $use_lld == false ]] || die "--lld and --llvm select different profiles"
    [[ $use_thinlto == false || $use_llvm == true ]] || die "--thinlto requires --clang --llvm"
}

select_output() {
    profile=out
    if [[ $use_thinlto == true ]]; then
        profile=out-clang23-thinlto
    elif [[ $use_llvm == true ]]; then
        profile=out-clang23-llvm
    elif [[ $use_lld == true ]]; then
        profile=out-clang23-lld
    elif [[ $use_clang == true ]]; then
        profile=out-clang23
    fi
    output_name=$BUILD_ROOT/$device/$profile/$selinux
    out=$root/$output_name
}

build() {
    trap 'printf "Cadenza (%s): command failed at line %s\n" "$stage" "$LINENO" >&2' ERR
    trap cleanup EXIT
    local clang_bin llvm=
    if [[ $use_clang == true ]]; then
        local clang_path=${CADENZA_CLANG_BIN:-$HOME/kernels/compiler/clang-23.0.1-r614150/bin}
        clang_bin=$(cd -- "$clang_path" && pwd -P) || die "invalid Clang bin directory: $clang_path"
        [[ $clang_bin != *[[:space:]:]* ]] || die "Clang path contains whitespace or colons"
    fi
    aik=$root/Cadenza/AIK
    template=$root/Cadenza/Template
    product=$root/Cadenza/Product
    image=$out/arch/arm64/boot/Image
    boot_tool=$root/scripts/cadenza-boot.py
    if [[ $use_llvm == true ]]; then
        toolchain=
        llvm=$clang_bin/
    else
        toolchain=$HOME/kernels/compiler/samsung-gcc49/toolchain/gcc-cfp/gcc-ibv-jopp/aarch64-linux-android-4.9/bin/aarch64-linux-android-
    fi
    jobs=${JOBS:-$(nproc)}
    local timestamp
    timestamp=$(date '+%F %H%M%S')
    read -r build_date build_time <<< "$timestamp"
    version=cadenza-R$CADENZA_REVISION-$build_date
    check_inputs
    mkdir -p -- "$out" "$product"
    local lock_fd
    exec {lock_fd}<"$out"
    flock -n "$lock_fd" || die "another Cadenza build holds the out directory lock"

    # Keep implicit make flags and a caller's Kbuild paths out of this build.
    unset MAKEFLAGS MFLAGS GNUMAKEFLAGS KBUILD_SRC KBUILD_EXTMOD KERNELRELEASE KCONFIG_ALLCONFIG
    # This tree uses the q sdcardfs sources. Kbuild derives the C macros
    # ANDROID_VERSION and ANDROID_MAJOR_VERSION from PLATFORM_VERSION.
    kmake=(make O="$output_name" ARCH=arm64 ANDROID_MAJOR_VERSION=q PLATFORM_VERSION=13
           CROSS_COMPILE="$toolchain" KCFLAGS="-I$root" HOSTCFLAGS="$HOST_FLAGS"
           KCONFIG_CONFIG=.config LOCALVERSION="-$version" LLVM="$llvm")
    if [[ $use_clang == true ]]; then
        kmake+=(CLANG_TRIPLE=aarch64-linux-gnu- LLVM_IAS=1)
        if [[ $use_llvm == true ]]; then
            kmake+=(HOSTCC=gcc HOSTCXX=g++)
        else
            kmake+=(CC="$clang_bin/clang")
            if [[ $use_lld == true ]]; then
                kmake+=(LD="$clang_bin/ld.lld")
            fi
        fi
    else
        kmake+=(LLVM_IAS=0)
    fi
    configure
    compile
    # AIK adjusts permissions on its shared helper binaries.
    local package_lock_fd
    exec {package_lock_fd}<"$aik"
    flock "$package_lock_fd"
    stage_image
    package_image
}

main() {
    if [[ $# == 1 && $1 == --help ]]; then
        usage
        return
    fi
    root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
    cd -- "$root"
    defaults
    parse_args "$@"
    select_output
    build
}

if [[ ${BASH_SOURCE[0]} == "$0" ]]; then
    main "$@"
fi
