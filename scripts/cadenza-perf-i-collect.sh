#!/system/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Run once per workload boundary and redirect stdout to the host.

show_file()
{
	[ -r "$1" ] || return 0
	printf '\n[%s]\n' "$1"
	cat "$1"
}

kernel_errors()
{
	printf '\n[Kernel events in retained dmesg]\n'
	if ! messages=$(dmesg 2>/dev/null); then
		printf 'dmesg unavailable\n'
		return
	fi
	if [ -z "$messages" ]; then
		printf 'dmesg empty\n'
		return
	fi
	printf '%s\n' "$messages" | awk -v daily="$daily" '
		NR == 1 { first = $0; sub(/\].*/, "]", first) }
		{ line = tolower($0); last = $0 }
		line ~ /warning:|kernel bug|oops:|kernel panic|call trace:|rcu.*stall|watchdog.*lockup|pm:.*(failed|early wake)/ { warnings++; report=1 }
		line ~ /underrun|shadow update timeout/ { display++; report=1 }
		line ~ /acpm.*(fail|timeout)|mif cal request|dvfs[ _-]*manager.*(fail|error)|dmc_freq_scaler.*(fail|error)/ { firmware++; report=1 }
		line ~ /ufs.*(error|timeout|reset|fail)|i\/o error|ext4-fs error|f2fs.*(error|corrupt)|zram.*(error|fail)/ { storage++; report=1 }
		!daily && (report || line ~ /pm: (suspend|resume)|enter suspend scenario|mif (down|blocked)|early wakeup|ufshcd.*(hibern8|gear|power mode)|ufs data logging enabled|exynos-devfreq|acpm_noti_mif_callback/) {
			entries[count++ % 100]=$0
		}
		{ report=0 }
		END {
			for (i = count > 100 ? count - 100 : 0; i < count; i++) print entries[i % 100]
			printf "matched lines warnings=%d display=%d firmware=%d storage=%d\n", warnings, display, firmware, storage
			if (first ~ /^\[/ && last ~ /^\[/) {
				sub(/\].*/, "]", last)
				printf "retained dmesg timestamp range %s through %s\n", first, last
			}
		}'
}

daily=0
[ "${2:-}" != --daily ] || daily=1
debug=/sys/kernel/debug
printf 'Cadenza performance snapshot %s\n' "${1:-unlabeled}"
date -u '+%Y-%m-%dT%H:%M:%SZ'
uname -r
show_file /proc/sys/kernel/random/boot_id
show_file /proc/uptime
show_file /sys/kernel/wakeup_reasons/last_suspend_time
show_file "$debug/flexpmu-dbg/lpm_count"
show_file /proc/swaps
for kind in cpu memory io; do
	show_file "/proc/pressure/$kind"
done
for zram in /sys/block/zram*; do
	for attr in disksize initstate backing_dev mm_stat io_stat bd_stat stat; do
		show_file "$zram/$attr"
	done
done
show_file "$debug/pragmatica_turbo"
show_file "$debug/pragmatica_thermal"

if [ "$daily" -eq 1 ]; then
	for attr in capacity status temp charge_counter charge_full current_now voltage_now; do
		show_file "/sys/class/power_supply/battery/$attr"
	done
	for zone in /sys/class/thermal/thermal_zone*; do
		[ -r "$zone/type" ] || continue
		case "$(cat "$zone/type" | tr '[:upper:]' '[:lower:]')" in
			*cpu*|*big*|*little*|*mif*|*gpu*|*soc*|*battery*)
				show_file "$zone/type"
				show_file "$zone/temp"
				;;
		esac
	done
	printf '\n[Android battery and screen aggregate]\n'
	if command -v dumpsys >/dev/null 2>&1; then
		dumpsys -t 5 battery 2>/dev/null | awk '
			/^[[:space:]]*(Charge counter|level|scale|temperature|voltage|status):/ { print }'
		if aggregates=$(dumpsys -t 5 batterystats 2>/dev/null); then
			printf '%s\n' "$aggregates" | awk '
				/^[[:space:]]*(Start clock time|Start count|Time on battery|Time on battery screen off|Total run time|Screen on|Screen doze):/ { print; found=1 }
				END { if (!found) print "No recognized battery aggregates" }'
		else
			printf 'batterystats unavailable\n'
		fi
		unset aggregates
	fi
else
	show_file /proc/version
	show_file /proc/sys/kernel/sched_pelt_multiplier
	show_file /proc/sys/kernel/sched_schedstats
	show_file /sys/devices/system/exynos-ss/enabled
	show_file /sys/devices/system/exynos-ss/threshold_irqexit
fi

for policy in /sys/devices/system/cpu/cpufreq/policy*; do
	[ -d "$policy" ] || continue
	for attr in related_cpus scaling_governor scaling_min_freq scaling_max_freq \
		scaling_cur_freq scaling_available_frequencies cpuinfo_transition_latency \
		stats/time_in_state stats/total_trans pragmatica/profile \
		pragmatica/demand_headroom_pct pragmatica/high_demand_headroom_pct \
		pragmatica/race_to_idle_pct pragmatica/energy_weight_pct; do
		show_file "$policy/$attr"
	done
done

for domain in mif int disp fsys0; do
	for dev in /sys/class/devfreq/*."devfreq_$domain"; do
		if [ ! -d "$dev" ]; then
			printf '\nNo devfreq device visible for %s\n' "$domain"
			continue
		fi
		if [ "$daily" -eq 1 ]; then
			for attr in cur_freq time_in_state; do
				show_file "$dev/$attr"
			done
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

if [ "$daily" -eq 1 ]; then
	kernel_errors
	exit 0
fi

for dm in /sys/devices/platform/*exynos-dm*/exynos_dm; do
	for domain in cpu_cl0 cpu_cl1 mif int disp fsys0; do
		show_file "$dm/dm_policy_dm_$domain"
		show_file "$dm/constraint_tables_dm_$domain"
	done
done

show_file "$debug/ems/model"
if [ -d "$debug/pm_qos" ]; then
	for cluster in cluster0 cluster1; do
		show_file "$debug/pm_qos/${cluster}_freq_min"
		show_file "$debug/pm_qos/${cluster}_freq_max"
	done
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

kernel_errors
