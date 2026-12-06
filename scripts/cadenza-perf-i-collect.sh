#!/system/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Run once per workload boundary and redirect stdout to the host.

show_file()
{
	[ -r "$1" ] || return 0
	printf '\n[%s]\n' "$1"
	cat "$1"
}

printf 'Cadenza bus performance snapshot %s\n' "${1:-unlabeled}"
date -u '+%Y-%m-%dT%H:%M:%SZ'
uname -r
show_file /proc/uptime

for domain in mif int disp fsys0; do
	for dev in /sys/class/devfreq/*."devfreq_$domain"; do
		if [ ! -d "$dev" ]; then
			printf '\nNo devfreq device visible for %s\n' "$domain"
			continue
		fi
		for attr in governor polling_interval available_frequencies \
			min_freq max_freq cur_freq target_freq scaling_devfreq_min \
			exynos_devfreq_get_freq exynos_devfreq_info time_in_state \
			trans_stat interactive/use_delay_time interactive/delay_time; do
			show_file "$dev/$attr"
		done
		if [ "$domain" = mif ]; then
			for attr in last_monitor_period um_cur_freq interactive/target_load \
				interactive/hold_sample_time; do
				show_file "$dev/$attr"
			done
		fi
	done
done

for dm in /sys/devices/platform/*exynos-dm*/exynos_dm; do
	for domain in cpu_cl0 cpu_cl1 mif int disp fsys0; do
		show_file "$dm/dm_policy_dm_$domain"
		show_file "$dm/constraint_tables_dm_$domain"
	done
done

debug=/sys/kernel/debug
if [ -d "$debug/pm_qos" ]; then
	for class in bus device display fsys0 cam intcam; do
		show_file "$debug/pm_qos/${class}_throughput"
		show_file "$debug/pm_qos/${class}_throughput_max"
	done
else
	printf '\nPM QoS debugfs unavailable\n'
fi

for attr in scenario qos qmax_read qmax_write qbusy idq mif_util int_util; do
	show_file "$debug/bts/$attr"
done

show_file "$debug/ect/minlock_table"
show_file "$debug/asv_summary"
ect="$debug/ect/dvfs_table"
if [ -r "$ect" ]; then
	printf '\n[%s, MIF levels and limits]\n' "$ect"
	awk '/\[DOMAIN NAME\]/ { show = $NF == "dvfs_mif"; if (show) print; next }
	     show && /\[(BOOT LEVEL IDX|RESUME LEVEL IDX|MAX FREQ|MIN FREQ|NUM OF LEVEL|LEVEL)\]/ { print }' "$ect"
fi

ect="$debug/ect/general_parameter"
if [ -r "$ect" ]; then
	printf '\n[%s, bus MINMAX rows]\n' "$ect"
	awk '/\[TABLE NAME\]/ { show = $NF ~ /^MINMAX_dvfs_(mif|int|disp|disp_evt1|fsys0)$/ }
	     show { print }' "$ect"
fi

show_file /proc/diskstats
for ufs in /sys/devices/platform/*ufs*; do
	for attr in clkgate_delay_ms latency_hist power/runtime_status power/runtime_active_time \
		power/runtime_suspended_time; do
		show_file "$ufs/$attr"
	done
done
for host in /sys/class/scsi_host/host*; do
	for attr in sense_err_count SEC_UFS_op_cnt SEC_UFS_err_sum; do
		show_file "$host/$attr"
	done
done

show_file "$debug/decon/recovery_cnt"
for log in "$debug"/decon/event[0-2]; do
	[ -r "$log" ] || continue
	printf '\n[%s, latest 60 lines]\n' "$log"
	tail -n 60 "$log"
done

printf '\n[Recent display, clock and UFS kernel messages]\n'
dmesg | grep -Ei 'underrun|shadow update timeout|hibern8|ufs.*(gear|power mode|link|error|reset)|exynos-devfreq|acpm.*(fail|timeout)|acpm_noti_mif_callback|MIF CAL request' | tail -n 100
