#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
set -eu
umask 077

if [ "$#" -ne 2 ] || [ ! -t 0 ]; then
	printf 'Run in a terminal: %s EXPECTED_UNAME_R NEW_RESULTS_DIR\n' "$0" >&2
	exit 2
fi

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
adb=${ADB:-adb}
results=$2
local_abi=
remote_abi=

fail()
{
	printf '%s\n' "$*" >&2
	exit 1
}

as_root()
{
	# Callers supply literal commands or the validated staging path only.
	"$adb" shell -T "if [ \"\$(id -u)\" = 0 ]; then $1; else su -c '$1'; fi"
}

cleanup()
{
	if [ -n "$remote_abi" ]; then
		"$adb" shell -T "rm -f $remote_abi/ext4-session $remote_abi/ext4-compat $remote_abi/run-ext4.sh && rmdir $remote_abi" ||
			printf 'Could not remove staged ABI helpers at %s\n' "$remote_abi" >&2
	fi
	if [ -n "$local_abi" ]; then
		rm -f -- "$local_abi/ext4-session" "$local_abi/ext4-compat" \
			"$local_abi/run-ext4.sh" "$local_abi/SHA256SUMS"
		rmdir -- "$local_abi"
	fi
}

snapshot()
{
	[ "$("$adb" shell -T cat /proc/sys/kernel/random/boot_id)" = "$boot_id" ] ||
		fail 'Device disconnected or boot ID changed during the checkpoint.'
	as_root "sh -s $1" < "$here/cadenza-perf-i-collect.sh" > "$results/$1.txt"
	printf 'Saved %s/%s.txt\n' "$results" "$1"
}

prompt()
{
	printf '%s\nPress Enter to continue.\n' "$1"
	IFS= read -r reply || fail 'Checkpoint interrupted.'
}

release=$("$adb" shell -T uname -r | tr -d '\r')
[ "$release" = "$1" ] || fail "Expected kernel $1, got $release."
[ "$("$adb" shell -T getprop sys.boot_completed)" = 1 ] || fail 'Android boot is incomplete.'
[ "$(as_root 'id -u')" = 0 ] || fail 'Existing root access is required for the EXT4 ABI gate.'
boot_id=$("$adb" shell -T cat /proc/sys/kernel/random/boot_id)
[ -n "$boot_id" ] || fail 'Unable to read the boot ID.'

mkdir -- "$results"
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
printf 'Verified boot-completed kernel %s\n' "$release"
snapshot baseline
prompt 'Use the phone normally for about a minute. Scroll or switch apps, then open a small local file in an ordinary app.'
snapshot interactive
prompt 'Turn the screen off and leave the phone unplugged long enough to suspend. Wake and unlock it, then reconnect ADB if needed.'
snapshot resumed

local_abi=$(mktemp -d "${TMPDIR:-/tmp}/cadenza-checkpoint-abi.XXXXXX")
"$here/ext4-validation/build.sh" "$local_abi"
staging=$("$adb" shell -T mktemp -d /data/local/tmp/cadenza-perf-abi.XXXXXX)
suffix=${staging#/data/local/tmp/cadenza-perf-abi.}
case "$suffix" in
	"$staging"|''|*[!a-zA-Z0-9]*) fail 'Unexpected device staging path.' ;;
esac
remote_abi=$staging
for item in ext4-session ext4-compat run-ext4.sh; do
	local_path=$local_abi/$item
	case "$adb" in
		*.[eE][xX][eE]) local_path=$(wslpath -w "$local_path") ;;
	esac
	"$adb" push "$local_path" "$remote_abi/$item"
done
"$adb" shell -T "chmod 700 $remote_abi/ext4-session $remote_abi/ext4-compat $remote_abi/run-ext4.sh"
abi=0
as_root "$remote_abi/run-ext4.sh abi" > "$results/ext4-abi.txt" 2>&1 || abi=$?
cat "$results/ext4-abi.txt"
snapshot post-abi
[ "$abi" -eq 0 ] && grep -qx 'PASS abi' "$results/ext4-abi.txt" &&
	grep -q '^PASS AArch32 GETFLAGS, FSGETXATTR and FSSETXATTR ' "$results/ext4-abi.txt" &&
	grep -qx 'PASS native verification of persistent AArch32 FSSETXATTR' "$results/ext4-abi.txt" ||
	fail "EXT4 AArch32 gate failed or was unavailable. See $results/ext4-abi.txt."
printf 'EXT4 AArch32 passed. Review the snapshots for real suspend, healthy performance state and new kernel errors.\n'
