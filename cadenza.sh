#!/usr/bin/env bash
set -Eeuo pipefail

readonly CADENZA_REVISION="00"
readonly HOST_FLAGS="-Wall -Wmissing-prototypes -Wstrict-prototypes -O2 -fomit-frame-pointer -std=gnu89 -fcommon"
readonly KOR_FRAGMENT=arch/arm64/configs/exynos9810-kor.config
readonly DTB_HW_REV_START=26
readonly DTB_HW_REV_END=255
readonly BUILD_OUTPUT=out
# Google's official Linux x86-64 Android Clang prebuilt. Pinned to the exact
# upstream commit that introduced clang-r639965 (LLVM 24.0.1, build 17033917)
# so a moving branch can never change what this tree compiles with.
readonly CLANG_PREBUILTS_REPO="https://android.googlesource.com/platform/prebuilts/clang/host/linux-x86"
readonly CLANG_DEFAULT_REVISION=r639965
declare -A CLANG_COMMIT=(
    [r639965]=c85766b30cc6996057b3414cb30a8b2f0f98f75c
    [r614150]=clang-23.0.1-r614150
)
declare -A CLANG_DIR=(
    [r639965]=clang-r639965
    [r614150]=clang-23.0.1-r614150
)
declare -A CLANG_MAJOR=(
    [r639965]=24.0.1
    [r614150]=23.0.1
)

stage=initialization
scratch=
publish_dir=
batch_dir=

usage() {
    cat <<'EOF'
Usage: ./cadenza.sh
       ./cadenza.sh [--gcc | --clang [--lld|--llvm [--thinlto]]]
                    [--all | --device=crownlte|starlte|star2lte [--region=INTL|KOR]]
                    [--ksu|--no-ksu]
                    [--selinux=enforcing|--selinux=permissive] [-c|--clean]
                    [--clang-version=r639965|r614150]
       ./cadenza.sh --download-toolchain [--clang-version=r639965|r614150]
       ./cadenza.sh --help

With no arguments, an interactive terminal opens the build wizard. Pass
at least one option to build unattended.

Build a single boot image under Cadenza/Product. Defaults to crownlte INTL.
--all (or --device=ALL) builds one Universal ZIP for all six variants.
Requires Go 1.22+, bsdiff and bspatch.

KernelSU Next defaults to enabled and requires SELinux enforcing, patch,
tar and the pinned submodule. Initialize it with
git submodule update --init --checkout -- KernelSU-Next
or use --no-ksu for a build without the driver.
The ZIP replaces the full boot image. See scripts/cadenza-installer/README.md.
Native EMS is the shipped scheduler policy.

The default compiler is Samsung GCC. --clang uses Clang 24 with its integrated
assembler and the GNU kernel linker. Add --lld to use Clang's LLD for kernel
links, or --llvm for the complete LLVM target toolchain. Add --thinlto to
--clang --llvm for experimental ThinLTO. Set CADENZA_CLANG_BIN to override
the Clang bin directory.

Clang revisions are pinned to an exact upstream prebuilt commit and installed
under ../compiler/ relative to this repository. A missing revision is
downloaded automatically on first use; an existing valid one is reused without
network access. --clang-version selects r639965 (Clang 24, default) or
r614150 (Clang 23). Set CADENZA_COMPILER_ROOT to relocate the compiler
directory. --download-toolchain provisions a revision and exits without
building.

Single targets and Universal builds share out/, reusing unchanged objects
across variants while staging each validated boot image separately.
Command-line builds with --no-ksu
keep the template's original permissive boot arguments unless --selinux is
specified. The wizard defaults to enforcing. Existing build objects are
preserved unless -c or --clean is explicitly selected. These options run
Kbuild mrproper in out/ once before building.
Set JOBS to override the number of parallel build jobs.
EOF
}

init_style() {
    accent= reset=
    local colors
    if [[ -t 1 && ! -v NO_COLOR && ${TERM:-dumb} != dumb ]] &&
       colors=$(tput colors 2>/dev/null) && [[ $colors =~ ^[0-9]+$ ]] && (( colors >= 8 )); then
        accent=$'\033[1;36m'
        reset=$'\033[0m'
    fi
}

log() {
    printf '%s[Cadenza]%s %s\n' "$accent" "$reset" "$*"
}

die() {
    printf 'Cadenza (%s): %s\n' "$stage" "$*" >&2
    exit 1
}

cleanup() {
    if [[ -n $scratch ]]; then
        rm -rf -- "$scratch"
    fi
    if [[ -n $batch_dir ]]; then
        rm -rf -- "$batch_dir"
    fi
    if [[ -n $publish_dir ]]; then
        rm -rf -- "$publish_dir"
    fi
}

compiler_root() {
    # Resolve relative to the kernel repository, never the caller's cwd.
    printf '%s\n' "${CADENZA_COMPILER_ROOT:-$root/../compiler}"
}

clang_dir_for() {
    local revision=$1
    [[ -n ${CLANG_DIR[$revision]:-} ]] ||
        die "unknown Clang revision: $revision (supported: ${!CLANG_DIR[*]})"
    printf '%s\n' "${CLANG_DIR[$revision]}"
}

# An installation counts as valid only when the compiler runs, reports the
# expected version and every LLVM utility this tree links against is an
# executable. Symlinks are followed so a broken link fails the check.
validate_clang() {
    local bin=$1 major=$2 tool
    [[ -x $bin/clang ]] || return 1
    "$bin/clang" --version >/dev/null 2>&1 || return 1
    "$bin/clang" --version 2>/dev/null |
        grep -q "clang version ${major} " || return 1
    for tool in ar nm objdump objcopy readelf strip; do
        [[ -x $bin/llvm-$tool ]] || return 1
    done
    return 0
}

provision_clang() {
    stage=toolchain
    local revision=$1 dir bin root_dir archive tmp lock_fd url major
    dir=$(clang_dir_for "$revision")
    major=${CLANG_MAJOR[$revision]:-}
    [[ -n $major ]] || die "no known version for Clang revision: $revision"
    root_dir=$(compiler_root)
    bin=$root_dir/$dir/bin

    if validate_clang "$bin" "$major"; then
        log "Reusing $dir at $bin"
        return 0
    fi
    # r614150 predates this script's downloader; it is only ever reused.
    [[ ${CLANG_COMMIT[$revision]:-} == *[!0-9a-f]* ]] &&
        die "$revision is not installed and has no pinned upstream commit"
    command -v curl >/dev/null || die "missing curl utility"

    mkdir -p -- "$root_dir" || die "cannot create $root_dir"
    # Serialize concurrent builds so two downloads cannot interleave into the
    # same installation directory.
    exec {lock_fd}>"$root_dir/.toolchain.lock"
    flock -w 1800 "$lock_fd" || die "another Cadenza process holds the toolchain lock"

    if validate_clang "$bin" "$major"; then
        log "Reusing $dir at $bin"
        return 0
    fi

    url=$CLANG_PREBUILTS_REPO/+archive/${CLANG_COMMIT[$revision]}/$dir.tar.gz
    log "Downloading $dir from the Android Clang prebuilts repository"
    tmp=$(mktemp -d -- "${TMPDIR:-/tmp}/cadenza-clang.XXXXXX") ||
        die "cannot create a temporary directory"
    # Drop the staging area if this process is interrupted, not just on the
    # ordinary failure paths below.
    trap 'rm -rf -- "$tmp"' EXIT INT TERM

    # Write to a partial name and rename only after a clean extraction, so an
    # interrupted download can never leave a usable-looking tree behind.
    if ! curl --fail --location --retry 3 --retry-delay 5 --silent --show-error \
              --output "$tmp/$dir.tar.gz.part" -- "$url"; then
        rm -rf -- "$tmp"
        die "failed to download $dir (see the URL above)"
    fi
    mkdir -p -- "$tmp/extract"
    if ! tar --extract --gzip --file "$tmp/$dir.tar.gz.part" \
             --directory "$tmp/extract"; then
        rm -rf -- "$tmp"
        die "$dir archive is truncated or corrupt"
    fi

    if [[ ! -d $tmp/extract/bin ]] || ! validate_clang "$tmp/extract/bin" "$major"; then
        rm -rf -- "$tmp"
        die "downloaded $dir failed validation (version or LLVM utilities)"
    fi

    # Replace atomically: move any incomplete tree aside, install the new one,
    # then drop the old copy.
    if [[ -e $root_dir/$dir ]]; then
        mv -- "$root_dir/$dir" "$tmp/stale" || {
            rm -rf -- "$tmp"
            die "cannot replace an invalid $dir installation"
        }
    fi
    mkdir -p -- "$root_dir"
    if ! mv -- "$tmp/extract" "$root_dir/$dir"; then
        [[ -d $tmp/stale ]] && mv -- "$tmp/stale" "$root_dir/$dir"
        rm -rf -- "$tmp"
        die "cannot install $dir into $root_dir"
    fi
    rm -rf -- "$tmp/stale" "$tmp"
    trap - EXIT INT TERM

    validate_clang "$bin" "$major" ||
        die "$dir failed validation after installation"
    log "Installed $dir at $bin"
}

check_inputs() {
    stage=preflight
    local tool suffix tf path
    [[ $root != *[[:space:]:]* ]] || die "Kbuild requires a path without whitespace or colons"
    [[ $CADENZA_REVISION =~ ^[0-9]{2}$ ]] || die "CADENZA_REVISION must be two digits"
    [[ $jobs =~ ^[1-9][0-9]*$ ]] || die "JOBS must be a positive integer"
    for tool in make gcc g++ python3 openssl readelf bc sort which cpio gzip flock find clear rev sha256sum stat; do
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
        [[ ${clang_version%%$'\n'*} == *"clang version $clang_major "* ]] ||
            die "expected Clang $clang_major"
        if [[ $use_lld == true || $use_llvm == true ]]; then
            [[ -x $clang_bin/ld.lld ]] || die "missing LLD executable: $clang_bin/ld.lld"
            local lld_version
            lld_version=$("$clang_bin/ld.lld" --version) || die "LLD failed to run"
            [[ $lld_version == "LLD $clang_major "* ]] || die "expected LLD $clang_major"
        fi
    else
        [[ -x ${toolchain}gcc ]] || die "missing Samsung compiler wrapper"
        "${toolchain}gcc" --version >/dev/null || die "Samsung compiler wrapper failed to run"
    fi
    for path in "$out" "$out/init" "$root/Cadenza" "$aik" "$template" "$product" \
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
        [[ ! -L $tf && -s $tf && -r $tf ]] || die "missing or unsafe template input: $tf"
    done
    [[ ! -e $template/split_img/boot.img-kernel && ! -L $template/split_img/boot.img-kernel ]] ||
        die "Template must not contain a kernel"
    gzip -t "$template/split_img/boot.img-ramdisk.cpio.gz"
}

build_inputs() {
    local arg name tool
    local -a tools=()
    # LOCALVERSION includes the artifact date. Kbuild tracks its changes itself.
    printf '%s\0' v2 "$ksu" "$root" "$device" "$DEFCONFIG" "$DTB_TARGET" "$profile" "$selinux"
    if [[ $ksu == enable ]]; then
        sha256sum -- "$root/scripts/cadenza-ksu.py" "$root"/scripts/ksu-patches/* || return
    fi
    sha256sum -- "$root/arch/arm64/configs/$DEFCONFIG" || return
    if [[ $region == KOR ]]; then
        sha256sum -- "$root/$KOR_FRAGMENT" || return
    fi
    for arg in "${kmake[@]}"; do
        [[ $arg == LOCALVERSION=* ]] || printf '%s\0' "$arg"
    done
    for name in PATH KAFLAGS KCPPFLAGS LDFLAGS KBUILD_KCONFIG KCONFIG_STRICT \
                CADENZA_DTB_TOOLS SEC_BUILD_OPTION_VTS TARGET_BUILD_VARIANT \
                SEC_BUILD_OPTION_PRODUCT_SHIP SEC_BUILD_OPTION_SELINUX_ENFORCE; do
        printf '%s\0' "$name=${!name-}"
    done
    for tool in make gcc g++ readelf; do
        tools+=("$(command -v "$tool")")
    done
    if [[ $use_clang == true ]]; then
        tools+=("$clang_bin/clang")
    else
        tools+=("${toolchain}gcc")
        # The Samsung GCC front end is a wrapper around a separate executable.
        local gcc_bin=${toolchain%/*}
        local real_gcc=$gcc_bin/real-${toolchain##*/}gcc
        if [[ -e $real_gcc ]]; then
            tools+=("$real_gcc")
        fi
        local cc1
        cc1=$("${toolchain}gcc" -print-prog-name=cc1) || return
        if [[ -f $cc1 ]]; then
            tools+=("$cc1")
        fi
    fi
    if [[ $use_lld == true || $use_llvm == true ]]; then
        tools+=("$clang_bin/ld.lld")
    fi
    if [[ $use_llvm == true ]]; then
        for tool in ar nm objdump objcopy readelf strip; do
            tools+=("$clang_bin/llvm-$tool")
        done
    else
        for tool in as ld ar nm objdump objcopy strip; do
            tools+=("$toolchain$tool")
        done
        if [[ $use_clang == true ]]; then
            tools+=("${toolchain}elfedit")
        fi
    fi
    stat -Lc '%n %d:%i:%s:%y:%z' -- "${tools[@]}"
}

legacy_output() {
    local path
    for path in "$out/kernel/sched/"{ehmp.o,.ehmp.o.cmd} \
                "$out/drivers/soc/samsung/"{exynos-hotplug_governor.o,.exynos-hotplug_governor.o.cmd}; do
        if [[ -e $path || -L $path ]]; then
            return 0
        fi
    done
    [[ -f $out/.config ]] &&
        grep -Eq '^CONFIG_(SCHED_EHMP|EXYNOS_HOTPLUG_GOVERNOR)=[ym]$' "$out/.config"
}

clean_output() {
    stage=clean
    local reason=$1 path
    log "Cleaning $out with Kbuild mrproper ($reason)"
    # Also allow UH payload links left by older builds.
    while IFS= read -r -d '' path; do
        case $path in
            "$out/source"|"$out/init/uh.elf"|"$out/init/uh.8g.elf") ;;
            *) die "unexpected symlink in clean output tree: $path" ;;
        esac
    done < <(find "$out" -type l -print0)
    rm -f -- "$out/.cadenza-build"
    "${kmake[@]}" mrproper
    if legacy_output; then
        die "Kbuild did not remove obsolete scheduler or workload-hotplug artifacts"
    fi
    stage=configuration
}

generate_config() {
    local config=$out/.config
    log "Configuring $DEFCONFIG"
    "${kmake[@]}" "$DEFCONFIG"
    if [[ $region == KOR ]]; then
        KCONFIG_CONFIG="$config" "$root/scripts/kconfig/merge_config.sh" -m "$config" "$root/$KOR_FRAGMENT"
    fi
    "$root/scripts/config" --file "$config" --"$ksu" KSU --disable LOCALVERSION_AUTO --set-str LOCALVERSION ''
    if [[ $use_thinlto == true ]]; then
        "$root/scripts/config" --file "$config" --disable LTO_NONE --enable LTO_CLANG
    fi
    "${kmake[@]}" olddefconfig
}

configure() {
    stage=configuration
    local config=$out/.config state=$out/.cadenza-build
    local inputs previous_config= current_config temp

    [[ ! -L $config && ! -L $state ]] || die "refusing a symlink for build configuration or state"
    inputs=$(build_inputs | sha256sum) || die "cannot identify build inputs"
    inputs=${inputs%% *}
    if [[ -s $config ]]; then
        previous_config=$(sha256sum < "$config")
    fi

    if [[ $clean == true ]]; then
        clean_output "clean build requested"
        clean=false
        generate_config
    elif [[ -f $state && -n $previous_config ]] &&
         [[ $(<"$state") == "$inputs ${previous_config%% *}" ]]; then
        "${kmake[@]}" olddefconfig
        current_config=$(sha256sum < "$config")
        if [[ $current_config != "$previous_config" ]]; then
            log "Kconfig changed; preserving existing build objects"
        fi
    else
        if [[ -n $(find "$out" -mindepth 1 -maxdepth 1 -print -quit) ]]; then
            log "Build inputs changed or state unrecognized; refreshing configuration without cleaning"
        fi
        generate_config
    fi

    if legacy_output; then
        log "Warning: obsolete scheduler or workload-hotplug artifacts detected; preserving output as requested"
    fi
    if [[ $universal == true ]]; then
        local board=${device%lte} code=100
        [[ $region != KOR ]] || code=200
        grep -Fxq "CONFIG_CAMERA_${board^^}=y" "$config" &&
            grep -Fxq "CONFIG_WLAN_REGION_CODE=$code" "$config" ||
            die "configuration does not match $artifact"
    fi
    local option
    if [[ $region == KOR ]]; then
        while IFS= read -r option; do
            [[ $option == CONFIG_*=* ]] || continue
            grep -Fxq "$option" "$config" || die "unresolved Korean setting $option"
        done < "$root/$KOR_FRAGMENT"
    fi
    if [[ $ksu == enable ]]; then
        for option in KSU KSU_MANUAL_HOOK CROWNTRAIL_KSU_LEGACY_34; do
            grep -Fxq "CONFIG_$option=y" "$config" || die "missing CONFIG_$option"
        done
    elif grep -Eq '^CONFIG_KSU=[ym]$' "$config"; then
        die "KernelSU unexpectedly enabled"
    fi
    for option in SCHED_EMS SCHED_USE_FLUID_RT CGROUP_SCHEDTUNE ARM_EXYNOS_ACME \
                  DEBUG_FS DM_VERITY SECURITY_SELINUX \
                  CRYPTO_FIPS EXYNOS_FMP_FIPS TRUSTONIC_TEE \
                  F2FS_FS F2FS_FS_XATTR F2FS_FS_SECURITY F2FS_FS_ENCRYPTION FS_ENCRYPTION; do
        grep -Fxq "CONFIG_$option=y" "$config" || die "CONFIG_$option must be enabled in $config"
    done
    if [[ $selinux != template ]]; then
        grep -Fxq 'CONFIG_SECURITY_SELINUX_DEVELOP=y' "$config" ||
            die "SELinux mode selection requires CONFIG_SECURITY_SELINUX_DEVELOP=y"
        if grep -Fxq 'CONFIG_CMDLINE_FORCE=y' "$config"; then
            die "CONFIG_CMDLINE_FORCE overrides the staged SELinux boot arguments"
        fi
        if [[ $selinux == permissive && ${SEC_BUILD_OPTION_VTS:-} == false &&
              ${TARGET_BUILD_VARIANT:-} == user && ${SEC_BUILD_OPTION_PRODUCT_SHIP:-} == true &&
              ${SEC_BUILD_OPTION_SELINUX_ENFORCE:-} == true ]]; then
            die "Samsung build settings force SELinux enforcing"
        fi
    fi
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

    current_config=$(sha256sum < "$config")
    temp=$(mktemp "$out/.cadenza-build.XXXXXXXX")
    printf '%s %s\n' "$inputs" "${current_config%% *}" > "$temp"
    mv -fT -- "$temp" "$state"
}

compile() {
    stage=compilation
    if [[ $universal == true ]]; then
        # Kbuild can reuse unchanged objects across variants. Require fresh final outputs.
        rm -f -- "$image" "$out/arch/arm64/boot/dts/$DTB_TARGET"
    fi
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
    local file split=$scratch/split_img dtc=$out/scripts/dtc/dtc
    local dtb=$out/arch/arm64/boot/dts/$DTB_TARGET
    for file in "$template/split_img/"*; do
        [[ ${file##*/} != boot.img-dt ]] || continue
        cp -a -- "$file" "$split/"
    done
    if [[ $selinux != template ]]; then
        python3 "$boot_tool" set-selinux "$selinux" "$dtb" "$dtc" \
            "$split/boot.img-cmdline" "$scratch/selected.dtb"
        dtb=$scratch/selected.dtb
    fi
    local -a options=()
    if [[ $universal == true ]]; then
        options+=(--target "$artifact")
    fi
    python3 "$boot_tool" pack-dtbh "$dtb" "$dtc" \
        "$DTB_HW_REV_START" "$DTB_HW_REV_END" "$split/boot.img-dt" "${options[@]}"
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
    local validation=(validate-boot "$candidate" "$template/boot-header.bin"
        "$image" "$split/boot.img-ramdisk.cpio.gz" "$split/boot.img-dt")
    if [[ $selinux != template ]]; then
        validation+=(--cmdline "$split/boot.img-cmdline")
    fi
    python3 "$boot_tool" "${validation[@]}"

    if [[ $universal == true ]]; then
        cp -- "$candidate" "$batch_dir/$artifact.img"
        [[ -s $batch_dir/$artifact.img ]] || die "failed to stage $artifact.img"
        return
    fi

    stage=publishing
    local destination=$product/$version-$artifact.img
    publish_dir=$(mktemp -d "$product/.cadenza-publish.XXXXXXXX")
    cp -- "$candidate" "$publish_dir/image"
    # Rename the validated image on the same filesystem to replace a same-day build atomically.
    mv -fT -- "$publish_dir/image" "$destination" || die "cannot publish $destination"
    log "Boot image: $destination"
    printf 'Size: %s bytes\n' "$(stat -c %s "$destination")"
    sha256sum -- "$destination"
}

defaults() {
    universal=false
    device=crownlte
    region=INTL
    selinux=template
    ksu=enable
    clean=false
    save_log=false
    use_gcc=false
    use_clang=false
    use_lld=false
    use_llvm=false
    use_thinlto=false
    download_toolchain=false
    clang_revision=$CLANG_DEFAULT_REVISION
    # Major version reported by clang --version and ld.lld --version.
    clang_major=${CLANG_MAJOR[$clang_revision]:-}
    [[ -n $clang_major ]] || die "no known version for Clang revision: $clang_revision"
}

parse_args() {
    local option single=false
    for option in "$@"; do
        case $option in
            --all|--device=ALL|--device=all) universal=true ;;
            --device=crownlte|--device=starlte|--device=star2lte) single=true; device=${option#*=} ;;
            --region=INTL|--region=KOR) single=true; region=${option#*=} ;;
            --ksu) ksu=enable ;;
            --no-ksu) ksu=disable ;;
            --gcc) use_gcc=true ;;
            --clang) use_clang=true ;;
            --lld) use_lld=true ;;
            --llvm) use_llvm=true ;;
            --thinlto) use_thinlto=true ;;
            --selinux=enforcing|--selinux=permissive) selinux=${option#*=} ;;
            -c|--clean) clean=true ;;
            --download-toolchain) download_toolchain=true ;;
            --clang-version=*) clang_revision=${option#*=} ;;
            *) die "unknown option: $option (see --help)" ;;
        esac
    done
    [[ $universal == false || $single == false ]] || die "--all cannot select a single device or region"
    [[ $use_gcc == false || $use_clang == false ]] || die "--gcc and --clang select different compilers"
    [[ $use_lld == false || $use_clang == true ]] || die "--lld requires --clang"
    [[ $use_llvm == false || $use_clang == true ]] || die "--llvm requires --clang"
    [[ $use_llvm == false || $use_lld == false ]] || die "--lld and --llvm select different profiles"
    [[ $use_thinlto == false || $use_llvm == true ]] || die "--thinlto requires --clang --llvm"
    [[ $download_toolchain == false || $use_gcc == false ]] ||
        die "--download-toolchain cannot select Samsung GCC"
    # Validate the revision even for a download-only run so a typo fails fast.
    clang_dir_for "$clang_revision" >/dev/null
}

select_target() {
    local variant=eur_open
    artifact=$device
    if [[ $region == KOR ]]; then
        variant=kor
        artifact=$device-kor
    fi
    DEFCONFIG=exynos9810-${device}_defconfig
    DTB_TARGET=samsung/exynos9810-${device}_${variant}_26.dtb
}

select_profile() {
    profile=gcc
    profile_label="Samsung GCC"
    local clang_tag=${clang_revision#r}
    if [[ $use_thinlto == true ]]; then
        profile=clang$clang_tag-thinlto
        profile_label="Clang $clang_major with LLVM tools and ThinLTO"
    elif [[ $use_llvm == true ]]; then
        profile=clang$clang_tag-llvm
        profile_label="Clang $clang_major with LLVM tools"
    elif [[ $use_lld == true ]]; then
        profile=clang$clang_tag-lld
        profile_label="Clang $clang_major with LLD and GNU utilities"
    elif [[ $use_clang == true ]]; then
        profile=clang$clang_tag
        profile_label="Clang $clang_major with GNU linker and utilities"
    fi
}

heading() {
    printf '\n%s%s%s\n' "$accent" "$*" "$reset"
}

ask() {
    local prompt=$1 default=$2 accepted=$3
    while true; do
        printf '%s ' "$prompt"
        IFS= read -r answer || return 1
        answer=${answer:-$default}
        case $answer in
            $accepted) return 0 ;;
            *) printf 'Invalid selection. Try again.\n' ;;
        esac
    done
}

wizard() {
    local kernel branch answer= build_kind='Incremental' thinlto=Off logs=Off
    kernel=$(awk -F '[[:space:]]*=[[:space:]]*' '
        $1 == "VERSION" { major = $2 }
        $1 == "PATCHLEVEL" { minor = $2 }
        $1 == "SUBLEVEL" { patch = $2 }
        $1 == "EXTRAVERSION" { print major "." minor "." patch $2; exit }
    ' Makefile)
    branch=$(git symbolic-ref --quiet --short HEAD 2>/dev/null ||
             git rev-parse --short HEAD 2>/dev/null) || branch=unknown
    heading "Cadenza | Build configuration"
    printf 'Linux %s  ·  %s\n' "$kernel" "$branch"
    printf '%s\n' '----------------------------------------'

    heading "1 / 8  Target device"
    printf '%s\n' '  1) Galaxy S9 (starlte)' \
                   '  2) Galaxy S9+ (star2lte)' \
                   '  3) Galaxy Note9 (crownlte)' \
                   '  4) ALL / Universal ZIP (all six variants)'
    while true; do
        ask 'Select a device [1–4]:' '' '[1-4]' || return 1
        case $answer in
            1) device=starlte; break ;;
            2) device=star2lte; break ;;
            3) device=crownlte; break ;;
            4) universal=true; device=ALL; break ;;
        esac
    done

    heading "2 / 8  Region"
    if [[ $universal == true ]]; then
        region='INTL + KOR'
        printf '%s\n' "$region"
    else
        printf '%s\n' '  1) INTL (default)' '  2) KOR'
        ask 'Select a region [1]:' 1 '[1-2]' || return 1
        case $answer in
            1) region=INTL ;;
            2) region=KOR ;;
        esac
    fi

    heading "3 / 8  Compiler profile"
    printf '%s\n' "  1) Clang ${clang_major} (GNU linker and utilities)" \
                   "  2) Clang ${clang_major} LLVM" \
                   "  3) Clang ${clang_major} LLVM ThinLTO (default)"
    ask 'Select a compiler [3]:' 3 '[1-3]' || return 1
    case $answer in
        1) parse_args --clang ;;
        2) parse_args --clang --llvm ;;
        3) parse_args --clang --llvm --thinlto; thinlto=On ;;
    esac

    heading "4 / 8  SELinux"
    printf '%s\n' '  1) Permissive' '  2) Enforcing (default)'
    ask 'Select policy mode [2]:' 2 '[12]' || return 1
    case $answer in
        1) selinux=permissive ;;
        2) selinux=enforcing ;;
    esac

    heading "5 / 8  KernelSU Next"
    if [[ $selinux == enforcing ]]; then
        ask 'Enable KernelSU Next? [Y/n]' y '[yYnN]' || return 1
        if [[ $answer == [nN] ]]; then ksu=disable; fi
    else
        printf 'KernelSU Next requires enforcing mode and will be disabled.\n'
        ksu=disable
    fi

    heading "6 / 8  Clean build"
    ask 'Clean build? [y/N]' n '[yYnN]' || return 1
    if [[ $answer == [yY] ]]; then
        clean=true
        build_kind=Clean
    fi

    heading "7 / 8  Build logs"
    ask 'Save build logs? [y/N]' n '[yYnN]' || return 1
    if [[ $answer == [yY] ]]; then
        save_log=true
        logs="On (Cadenza/Logs)"
    fi

    select_profile
    local output=$BUILD_OUTPUT
    heading "8 / 8  Build summary"
    printf '%-16s %s\n' \
        'Target' "$device ($region)" \
        'Compiler' "$profile_label" \
        'ThinLTO' "$thinlto" \
        'SELinux' "$selinux" \
        'KernelSU Next' "${ksu}d" \
        'Build' "$build_kind" \
        'Logs' "$logs" \
        'Output' "$output/" \
        'Scheduler' 'Native EMS'
    printf '%s\n' '----------------------------------------'
    ask 'Proceed with build? [Y/n]' y '[yYnN]' || return 1
    [[ $answer == [yY] ]]
}

build_with_log() {
    local logs=$root/Cadenza/Logs logfile stamp
    local -a statuses
    [[ ! -L $root/Cadenza && ! -L $logs ]] || die "expected a real log directory: $logs"
    mkdir -p -- "$logs"
    stamp=$(date '+%F-%H%M%S')
    logfile=$(mktemp -- "$logs/$artifact-$profile-$selinux-$stamp-XXXXXXXX.log")
    log "Build log: $logfile"
    accent= reset=
    set +e
    (set -e; build) 2>&1 | tee -- "$logfile"
    statuses=("${PIPESTATUS[@]}")
    set -e
    if (( statuses[0] != 0 )); then
        return "${statuses[0]}"
    fi
    return "${statuses[1]}"
}

build_target() {
    log "Building $device $region with $profile ($selinux SELinux mode)"
    local clang_bin llvm=
    if [[ $use_clang == true ]]; then
        provision_clang "$clang_revision"
        local clang_path=${CADENZA_CLANG_BIN:-$(compiler_root)/$(clang_dir_for "$clang_revision")/bin}
        clang_bin=$(cd -- "$clang_path" && pwd -P) || die "invalid Clang bin directory: $clang_path"
        [[ $clang_bin != *[[:space:]:]* ]] || die "Clang path contains whitespace or colons"
    fi
    image=$out/arch/arm64/boot/Image
    boot_tool=$root/scripts/cadenza-boot.py
    if [[ $use_llvm == true ]]; then
        toolchain=
        llvm=$clang_bin/
    else
        toolchain=$HOME/kernels/compiler/samsung-gcc49/toolchain/gcc-cfp/gcc-ibv-jopp/aarch64-linux-android-4.9/bin/aarch64-linux-android-
    fi
    jobs=${JOBS:-$(nproc)}
    check_inputs
    mkdir -p -- "$out" "$product"
    local lock_fd=
    if [[ $universal == false ]]; then
        exec {lock_fd}<"$out"
        flock -n "$lock_fd" || die "another Cadenza build holds the out directory lock"
    fi

    # Keep implicit make flags and a caller's Kbuild paths out of this build.
    unset MAKEFLAGS MFLAGS GNUMAKEFLAGS KBUILD_SRC KBUILD_EXTMOD KERNELRELEASE KCONFIG_ALLCONFIG
    # This tree uses the q sdcardfs sources. Kbuild derives the C macros
    # ANDROID_VERSION and ANDROID_MAJOR_VERSION from PLATFORM_VERSION.
    kmake=(make O="${out#"$root/"}" ARCH=arm64 ANDROID_MAJOR_VERSION=q PLATFORM_VERSION=13
           CROSS_COMPILE="$toolchain" KCFLAGS="-I$root" HOSTCFLAGS="$HOST_FLAGS"
           KCONFIG_CONFIG=.config LOCALVERSION="-$version" LLVM="$llvm")
    if [[ $selinux != template ]]; then
        kmake+=(CADENZA_DTB_TOOLS=1)
    fi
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
    exec {package_lock_fd}<&-
    if [[ -n $lock_fd ]]; then
        exec {lock_fd}<&-
    fi
    rm -rf -- "$scratch"
    scratch=
}

build() {
    trap 'printf "Cadenza (%s): command failed at line %s\n" "$stage" "$LINENO" >&2' ERR
    trap cleanup EXIT
    aik=$root/Cadenza/AIK
    template=$root/Cadenza/Template
    product=$root/Cadenza/Product
    local build_date
    build_date=$(date '+%F')
    version=cadenza-R$CADENZA_REVISION-$build_date
    if [[ $universal == false ]]; then
        build_target
        return
    fi

    stage="universal preflight"
    local tool lock_fd
    local destination=$product/$version-universal.zip
    for tool in go bsdiff bspatch; do
        command -v "$tool" >/dev/null || die "missing universal build tool: $tool"
    done
    [[ ! -L $out && ! -L $root/Cadenza && ! -L $product ]] || die "unsafe output directory"
    mkdir -p -- "$out" "$product"
    exec {lock_fd}<"$out"
    flock -n "$lock_fd" || die "another Cadenza build holds the out directory lock"
    batch_dir=$(mktemp -d "$product/.cadenza-universal.XXXXXXXX")
    for device in crownlte starlte star2lte; do
        for region in INTL KOR; do
            select_target
            build_target
        done
    done
    stage="universal ZIP"
    python3 "$root/scripts/cadenza-installer/package.py" "$batch_dir" "$batch_dir/installer.zip"
    mv -fT -- "$batch_dir/installer.zip" "$destination"
    exec {lock_fd}<&-
    log "Universal ZIP: $destination"
    sha256sum -- "$destination"
}

main() {
    if [[ $# == 1 && $1 == --help ]]; then
        usage
        return
    fi
    root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
    out=$root/$BUILD_OUTPUT
    cd -- "$root"
    init_style
    defaults
    if (( $# == 0 )); then
        if [[ ! -t 0 || ! -t 1 ]]; then
            usage >&2
            die "no interactive terminal. Pass a command-line build option"
        fi
        trap 'printf "\nBuild cancelled.\n"; exit 130' INT
        if ! wizard; then
            printf '\nBuild cancelled.\n'
            return 0
        fi
        trap - INT
    else
        parse_args "$@"
        select_profile
    fi
    if [[ $ksu == enable ]]; then
        [[ $selinux != permissive ]] || die "KernelSU Next requires enforcing mode. Use --no-ksu for permissive builds."
        selinux=enforcing
        command -v patch >/dev/null || die "missing patch utility"
        command -v tar >/dev/null || die "missing tar utility"
        python3 "$root/scripts/cadenza-ksu.py" || die "KernelSU Next preflight failed"
    fi
    if [[ $universal == true ]]; then
        artifact=universal
    else
        select_target
    fi
    if [[ $download_toolchain == true ]]; then
        provision_clang "$clang_revision"
        return 0
    fi
    if [[ $save_log == true ]]; then
        build_with_log
    else
        build
    fi
}

if [[ ${BASH_SOURCE[0]} == "$0" ]]; then
    main "$@"
fi
