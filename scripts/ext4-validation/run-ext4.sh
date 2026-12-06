#!/system/bin/sh
set -u
umask 077

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd) || exit 1
case "${1:-all}" in
    all) suites="io4k io1k ranges stress pressure quota trim abi" ;;
    io4k|io1k|ranges|stress|pressure|quota|trim|abi) suites=$1 ;;
    *) echo "FAIL usage: run-ext4.sh [all|io4k|io1k|ranges|stress|pressure|quota|trim|abi]"; exit 2 ;;
esac
[ "$(id -u)" = 0 ] || { echo "FAIL root is required"; exit 1; }
[ -x "$here/ext4-session" ] && [ -x "$here/ext4-compat" ] ||
    { echo "FAIL both packaged executables must be present and executable"; exit 1; }
command -v timeout >/dev/null || { echo "FAIL timeout unavailable"; exit 1; }
[ -r /proc/self/mountinfo ] && [ -d /sys/block ] ||
    { echo "FAIL mountinfo and sysfs are required for cleanup"; exit 1; }

results=$(mktemp -d /data/local/tmp/cadenza-ext4-results.XXXXXX) || exit 1
chmod 0755 "$results" || exit 1
umask 022
summary="$results/summary.txt"
printf 'Results %s\n' "$results"
work=
runner=
report() { echo "$*" | tee -a "$summary"; }

cleanup() {
    [ -n "$work" ] || return 0
    case "$work" in
        /data/local/tmp/cadenza-ext4-scratch.*) ;;
        *) return 1 ;;
    esac
    [ -d "$work" ] && [ ! -L "$work" ] || return 1
    if awk -v target="$work/mnt" '$5 == target { found=1 } END { exit !found }' /proc/self/mountinfo; then
        report "FAIL cleanup found a mounted fixture at $work"
        return 1
    fi
    # The runner unmounts in its private namespace. On timeout, exiting the
    # namespace and closing its descriptors releases the autoclear loop.
    attempts=0
    while :; do
        live=
        for attr in /sys/block/loop*/loop/backing_file; do
            [ -e "$attr" ] || continue
            backing=$(cat "$attr" 2>/dev/null) || {
                [ ! -e "$attr" ] && continue
                report "FAIL cleanup cannot verify $attr"
                return 1
            }
            case "$backing" in
                "$work"/*) live="$attr"; break ;;
            esac
        done
        [ -n "$live" ] || break
        attempts=$((attempts + 1))
        if [ "$attempts" -ge 10 ]; then
            report "FAIL cleanup retained attached scratch $work ($live)"
            return 1
        fi
        sleep 1
    done
    # Keep the successfully checked 1 KiB image for an independent host check.
    # Only do this after confirming that the fixture is no longer attached.
    if [ "${1:-}" = keep-io1k ]; then
        [ -f "$work/volume.img" ] && [ ! -L "$work/volume.img" ] || return 1
        mv "$work/volume.img" "$results/io1k.img" || return 1
        report "INFO retained detached image $results/io1k.img"
    else
        rm -f "$work/volume.img" || return 1
    fi
    if [ -d "$work/mnt" ]; then rmdir "$work/mnt" || return 1; fi
    rmdir "$work" || return 1
    report "PASS cleanup removed $work"
    work=
}

interrupt() {
    report "FAIL session interrupted"
    if [ -n "$runner" ]; then
        kill -TERM "$runner" 2>/dev/null || :
        wait "$runner" 2>/dev/null || :
    fi
    cleanup || report "FAIL cleanup retained possible live resources"
    exit 1
}
trap interrupt INT TERM HUP

{
    date
    uname -a
    getprop ro.build.fingerprint
    getprop ro.product.cpu.abilist
    df -k /data/local/tmp
} > "$results/context.txt" 2>&1

failed=0
for suite in $suites; do
    work=$(mktemp -d /data/local/tmp/cadenza-ext4-scratch.XXXXXX) || exit 1
    chmod 0700 "$work" || exit 1
    case "$suite" in stress|pressure) seconds=300 ;; *) seconds=180 ;; esac
    report "RUN $suite (limit ${seconds}s)"
    status=0
    retain=
    timeout -k 8 "$seconds" "$here/ext4-session" "$suite" "$work" "$here/ext4-compat" \
        > "$results/$suite.log" 2>&1 &
    runner=$!
    wait "$runner" || status=$?
    runner=
    cat "$results/$suite.log"
    if [ "$status" -eq 0 ] && grep -qx "RESULT $suite PASS" "$results/$suite.log" &&
       ! grep -q '^FAIL ' "$results/$suite.log"; then
        report "PASS $suite"
        if [ "$suite" = io1k ]; then retain=keep-io1k; fi
    elif [ "$status" -eq 77 ] && grep -q "^RESULT $suite SKIP " "$results/$suite.log"; then
        report "SKIP $suite"
    else
        report "FAIL $suite (exit $status)"
        failed=1
    fi
    cleanup "$retain" || { report "FAIL cleanup retained possible live resources; stopping"; exit 1; }
done
report "SKIP dirty-journal replay and orphan recovery on Android; use the controlled host-image plan"
printf 'Results %s\n' "$results"
exit "$failed"
