#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
set -eu

case "${1:-}" in
	before|after) ;;
	*) printf 'Usage: %s before|after\n' "$0" >&2; exit 2 ;;
esac
[ "$#" -eq 1 ] || exit 2
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
# The fixed phase names above are safe in the remote shell command.
exec "${ADB:-adb}" shell -T "if [ \"\$(id -u)\" = 0 ]; then
	exec sh -s $1 --daily
else
	exec su -c 'sh -s $1 --daily'
fi" < "$here/cadenza-perf-i-collect.sh"
