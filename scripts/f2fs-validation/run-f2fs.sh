#!/system/bin/sh
set -u
umask 022

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd) || exit 1
profile=${1:-primary}
case "$profile" in
    primary) suites="correctness features benchmark" ;;
    stress) suites="stress" ;;
    correctness|features|benchmark) suites=$profile ;;
    *) echo "FAIL usage: run-f2fs.sh [primary|correctness|features|benchmark|stress]"; exit 2 ;;
esac

[ "$(id -u)" = 0 ] || { echo "FAIL root is required"; exit 1; }
[ -x "$here/f2fs-session" ] || { echo "FAIL f2fs-session is missing or not executable"; exit 1; }
[ -x /system/bin/make_f2fs ] || { echo "FAIL /system/bin/make_f2fs is unavailable"; exit 1; }
command -v timeout >/dev/null || { echo "FAIL timeout is unavailable"; exit 1; }
results=$(mktemp -d /data/local/tmp/cadenza-f2fs-results.XXXXXX) || exit 1
chmod 0755 "$results" || exit 1
summary="$results/summary.txt"
work=
runner=

cleanup() {
    [ -n "$work" ] || return 0
    if [ -n "$runner" ]; then
        kill "$runner" 2>/dev/null || :
        wait "$runner" 2>/dev/null || :
        runner=
    fi
    if awk -v target="$work/mnt" '$5 == target { found=1 } END { exit !found }' /proc/self/mountinfo; then
        if ! timeout -k 3 15 umount "$work/mnt"; then
            echo "FAIL cleanup: mounted fixture retained at $work" | tee -a "$summary"
            return 1
        fi
    fi
    attempts=0
    while :; do
        live=
        for attr in /sys/block/loop*/loop/backing_file; do
            [ -r "$attr" ] || continue
            backing=$(cat "$attr" 2>/dev/null) || continue
            case "$backing" in
                "$work"/*) live="$attr -> $backing"; break ;;
            esac
        done
        [ -n "$live" ] || break
        attempts=$((attempts + 1))
        if [ "$attempts" -ge 10 ]; then
            echo "FAIL cleanup: attached fixture retained at $work ($live)" | tee -a "$summary"
            return 1
        fi
        sleep 1
    done
    rm -f "$work/volume.img" || return 1
    if [ -d "$work/mnt" ]; then rmdir "$work/mnt" || return 1; fi
    rmdir "$work" || return 1
    work=
    echo "PASS cleanup: scratch unmounted, owned loops detached and image removed" | tee -a "$summary"
}

interrupted() {
    echo "FAIL session interrupted" | tee -a "$summary"
    cleanup || :
    exit 1
}
trap interrupted INT TERM HUP

context() {
    date
    uname -a
    getprop ro.build.fingerprint
    getprop ro.build.version.release
    getprop ro.product.cpu.abilist
    df -k /data/local/tmp
    awk '$2 == "/data" { print "staging mount:", $0 }' /proc/self/mounts
    for file in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor +                /sys/devices/system/cpu/cpu*/cpufreq/scaling_cur_freq +                /sys/class/power_supply/battery/temp; do
        [ ! -r "$file" ] || printf '%s %s\n' "$file" "$(cat "$file" 2>/dev/null)"
    done
    for zone in /sys/class/thermal/thermal_zone*; do
        [ -r "$zone/type" ] && [ -r "$zone/temp" ] || continue
        type=$(cat "$zone/type" 2>/dev/null) || continue
        case "$type" in
            *cpu*|*CPU*|*BIG*|*LITTLE*|*ufs*|*UFS*|*batt*|*BATT*|*soc*|*SOC*)
                printf 'thermal %s %s\n' "$type" "$(cat "$zone/temp" 2>/dev/null)"
                ;;
        esac
    done
}

echo "Results $results"
context > "$results/context-before.txt" 2>&1
failed=0
for suite in $suites; do
    work=$(mktemp -d /data/local/tmp/cadenza-f2fs-scratch.XXXXXX) || exit 1
    case "$suite" in
        correctness) seconds=540 ;;
        features) seconds=300 ;;
        benchmark) seconds=360 ;;
        stress) seconds=600 ;;
    esac
    echo "RUN $suite (limit ${seconds}s)"
    if [ "$suite" = benchmark ]; then
        context > "$results/benchmark-context-before.txt" 2>&1
    fi
    status=0
    timeout -k 8 "$seconds" "$here/f2fs-session" "$suite" "$work" "$here/f2fs-compat" +        > "$results/$suite.log" 2>&1 &
    runner=$!
    wait "$runner" || status=$?
    runner=
    cat "$results/$suite.log"
    if grep -Eq '\[ASSERT\]|\[FIX\]|\[Fail\]|^FAIL' "$results/$suite.log"; then status=1; fi
    if [ "$status" -eq 0 ] && ! grep -q "^RESULT $suite PASS" "$results/$suite.log"; then status=1; fi
    if [ "$suite" = benchmark ]; then
        context > "$results/benchmark-context-after.txt" 2>&1
    fi
    if [ "$status" -ne 0 ]; then
        echo "FAIL $suite (exit $status; later checks inside this suite were not run)" | tee -a "$summary"
        failed=1
        fixture=$(awk '/^Fixture device / { n=split($3, p, "/"); print p[n]; exit }' "$results/$suite.log")
        if [ -n "$fixture" ]; then
            timeout -k 2 5 dmesg 2>&1 | grep -F "F2FS-fs ($fixture)" | tail -n 50 +                > "$results/$suite-dmesg.txt"
        fi
    else
        grep '^RESULT ' "$results/$suite.log" | tee -a "$summary"
    fi
    if ! cleanup; then
        echo "FAIL cleanup; stopping before starting another fixture" | tee -a "$summary"
        exit 1
    fi
done
context > "$results/context-after.txt" 2>&1
echo "Results $results"
exit "$failed"
