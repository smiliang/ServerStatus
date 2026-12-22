#!/bin/bash

# Configuration comes from the environment or an env file -- never from
# editing this script. Precedence: real environment > env file > defaults.
# Exception: a USER= line in the env file always wins over the ambient
# environment. Shells and systemd always export USER as the *login*
# name, so trusting the ambient value would authenticate as the OS
# user instead of the sergate user. Set SERVERSTATUS_USER to override
# the file from the environment.
# The env file is the first existing of $SERVERSTATUS_ENV, client.env next
# to this script, or ./client.env. See clients/client.env.example.
# Only the keys below are read; values may be quoted, an "export" prefix
# and "#" comments are allowed. No shell expansion is performed.
load_env_file () {
	local file=""
	if [[ -n ${SERVERSTATUS_ENV:-} ]]; then
		file="$SERVERSTATUS_ENV"
		[[ -f $file ]] || { echo "ServerStatus: env file not found: $file" >&2; exit 1; }
	elif [[ -f "$(dirname -- "${BASH_SOURCE[0]}")/client.env" ]]; then
		file="$(dirname -- "${BASH_SOURCE[0]}")/client.env"
	elif [[ -f ./client.env ]]; then
		file="./client.env"
	else
		return 0
	fi
	local line key value
	while IFS= read -r line || [[ -n $line ]]; do
		line="${line%$'\r'}"
		[[ $line =~ ^[[:space:]]*(#|$) ]] && continue
		line="${line#export }"
		[[ $line == *=* ]] || continue
		key="${line%%=*}"
		key="${key//[[:space:]]/}"
		value="${line#*=}"
		if [[ $value =~ ^[[:space:]]*(.*[^[:space:]])[[:space:]]*$ ]]; then
			value="${BASH_REMATCH[1]}"
		fi
		if (( ${#value} >= 2 )) && [[ "${value:0:1}" == "${value: -1}" && ( "${value:0:1}" == '"' || "${value:0:1}" == "'" ) ]]; then
			value="${value:1:${#value}-2}"
		fi
		case "$key" in
			SERVER|PORT|PASSWORD|INTERVAL|SSLENABLED|SSLCERTPATH|SSLHOSTNAME|TRAFFIC_RST_DAY|SERVERSTATUS_USER)
				# Real environment wins over the file.
				if [[ -z ${!key+x} ]]; then
					printf -v "$key" '%s' "$value"
				fi
				;;
			USER)
				# Env file always wins over ambient USER (see header).
				printf -v USER '%s' "$value"
				;;
		esac
	done < "$file"
}
load_env_file

SERVER="${SERVER:-}"
PORT="${PORT:-35601}"
# SERVERSTATUS_USER (env or file) beats the file's USER= and any
# ambient USER; otherwise the file's USER= or the environment's USER.
USER="${SERVERSTATUS_USER:-${USER:-}}"
PASSWORD="${PASSWORD:-}"
INTERVAL="${INTERVAL:-1}"
SSLENABLED="${SSLENABLED:-0}"
SSLCERTPATH="${SSLCERTPATH:-}"
SSLHOSTNAME="${SSLHOSTNAME:-}"
TRAFFIC_RST_DAY="${TRAFFIC_RST_DAY:-1}"

if [[ -z $SERVER || -z $USER || -z $PASSWORD ]]; then
	echo "ServerStatus: SERVER, USER and PASSWORD must be set. Copy clients/client.env.example to client.env next to this script (or set SERVERSTATUS_ENV), or export them in the environment." >&2
	exit 1
fi

echo "ServerStatus: connecting to $SERVER:$PORT as $USER (password not shown)" >&2

command_exists () {
	type "$1" &> /dev/null ;
}

days_in_month () {
	local year=$1 month=$2
	case $month in
		1|3|5|7|8|10|12)
			echo 31
			;;
		4|6|9|11)
			echo 30
			;;
		2)
			if (( (year % 4 == 0 && year % 100 != 0) || year % 400 == 0 )); then
				echo 29
			else
				echo 28
			fi
			;;
	esac
}

check_network () {
	local host port
	if [[ $1 == 4 ]]; then
		host="ipv4.google.com"
	else
		host="ipv6.google.com"
	fi
	for port in 80 443; do
		if command_exists timeout; then
			if timeout 2 bash -c 'exec 3<>/dev/tcp/$1/$2' _ "$host" "$port" 2> /dev/null; then
				return 0
			fi
		elif command_exists nc; then
			if nc -w 2 -z "$host" "$port" 2> /dev/null; then
				return 0
			fi
		elif bash -c 'exec 3<>/dev/tcp/$1/$2' _ "$host" "$port" 2> /dev/null; then
			return 0
		fi
	done
	return 1
}

network_speed () {
	local totals rx tx i sum_rx sum_tx l
	totals=$(awk 'NR > 2 { iface = $1; sub(/:$/, "", iface); if (iface == "lo" || iface ~ /tun/ || iface ~ /veth/ || iface ~ /docker/ || iface ~ /^br-/) next; rx += $2; tx += $10 } END { print rx + 0, tx + 0 }' /proc/net/dev 2> /dev/null)
	read -r rx tx <<< "$totals"
	rx=${rx:-0}
	tx=${tx:-0}
	RX_HIST+=("$rx")
	TX_HIST+=("$tx")
	if (( ${#RX_HIST[@]} > 10 )); then
		RX_HIST=("${RX_HIST[@]:1}")
		TX_HIST=("${TX_HIST[@]:1}")
	fi
	sum_rx=0
	sum_tx=0
	for (( i = 1; i < ${#RX_HIST[@]}; i++ )); do
		# counters can reset (restart/reboot); never report negative rates
		(( RX_HIST[i] > RX_HIST[i - 1] )) && sum_rx=$(( sum_rx + RX_HIST[i] - RX_HIST[i - 1] ))
		(( TX_HIST[i] > TX_HIST[i - 1] )) && sum_tx=$(( sum_tx + TX_HIST[i] - TX_HIST[i - 1] ))
	done
	l=${#RX_HIST[@]}
	if (( l > 0 && INTERVAL > 0 )); then
		SpeedRx=$(( sum_rx / l / INTERVAL ))
		SpeedTx=$(( sum_tx / l / INTERVAL ))
	else
		SpeedRx=0
		SpeedTx=0
	fi
}

detect_vnstat () {
	VNSTAT_MODE="none"
	DEFAULT_NIC=""
	if ! command_exists vnstat; then
		return
	fi
	local probe
	probe=$(vnstat --dumpdb 2> /dev/null || true)
	if [[ -z $probe ]]; then
		return
	elif [[ $probe == *"Unknown parameter"* ]]; then
		VNSTAT_MODE="json"
		DEFAULT_NIC=$(ip -o -4 route show to default 2> /dev/null | head -n 1 | awk '{ for (i = 1; i <= NF; i++) if ($i == "dev") print $(i + 1) }')
	else
		VNSTAT_MODE="dumpdb"
	fi
}

vnstat_json_traffic () {
	local today month year last_day rst_day prev_month prev_year prev_last prev_rst m d rx tx
	NET_IN=0
	NET_OUT=0
	if ! command_exists jq || [[ -z $DEFAULT_NIC ]]; then
		return
	fi
	today=$(( 10#$(date +%d) ))
	month=$(( 10#$(date +%m) ))
	year=$(( 10#$(date +%Y) ))
	last_day=$(days_in_month "$year" "$month")
	if (( TRAFFIC_RST_DAY < last_day )); then
		rst_day=$TRAFFIC_RST_DAY
	else
		rst_day=$last_day
	fi
	if (( month > 1 )); then
		prev_month=$(( month - 1 ))
		prev_year=$year
	else
		prev_month=12
		prev_year=$(( year - 1 ))
	fi
	prev_last=$(days_in_month "$prev_year" "$prev_month")
	if (( TRAFFIC_RST_DAY < prev_last )); then
		prev_rst=$TRAFFIC_RST_DAY
	else
		prev_rst=$prev_last
	fi
	while read -r m d rx tx; do
		[[ -n $m && -n $d && -n $rx && -n $tx ]] || continue
		if (( today < rst_day )) && { (( m == month )) || { (( m == prev_month )) && (( d >= prev_rst )); }; }; then
			NET_IN=$(( NET_IN + rx ))
			NET_OUT=$(( NET_OUT + tx ))
		elif (( today >= rst_day )) && (( m == month && d >= rst_day )); then
			NET_IN=$(( NET_IN + rx ))
			NET_OUT=$(( NET_OUT + tx ))
		fi
	done < <(vnstat --json 2> /dev/null | jq -r --arg nic "$DEFAULT_NIC" '.interfaces[] | select(.name == $nic) | .traffic.day[] | "\(.date.month) \(.date.day) \(.rx) \(.tx)"' 2> /dev/null)
}

get_traffic () {
	NET_IN=0
	NET_OUT=0
	case $VNSTAT_MODE in
		dumpdb)
			local line rx_mb tx_mb
			line=$(vnstat --dumpdb 2> /dev/null | awk -F';' '$1 == "m" && $2 == "0" { print $4, $5; exit }')
			read -r rx_mb tx_mb <<< "$line"
			if [[ $rx_mb =~ ^[0-9]+$ && $tx_mb =~ ^[0-9]+$ ]]; then
				NET_IN=$(( rx_mb * 1024 * 1024 ))
				NET_OUT=$(( tx_mb * 1024 * 1024 ))
			fi
			;;
		json)
			vnstat_json_traffic
			;;
	esac
}

meminfo_value () {
	awk -v key="$1" '$1 == key { print $2; exit }' /proc/meminfo 2> /dev/null
}

if (( SSLENABLED )); then
	if command_exists ncat; then
		NETCMD=(ncat --ssl --ssl-verify)
		if [[ -n $SSLCERTPATH && -f $SSLCERTPATH ]]; then
			NETCMD+=(--ssl-trustfile "$SSLCERTPATH")
		fi
		if [[ -n $SSLHOSTNAME ]]; then
			NETCMD+=(--ssl-servername "$SSLHOSTNAME")
		fi
	else
		echo "SSL enabled but ncat not found, install ncat." >&2
		exit 1
	fi
elif command_exists netcat; then
	NETCMD=(netcat)
elif command_exists nc; then
	NETCMD=(nc)
elif command_exists nc.openbsd; then
	NETCMD=(nc.openbsd)
else
	echo "netcat not found, install it." >&2
	exit 1
fi

CHECK_IP_FILE="$(mktemp -t serverstatus-check-ip.XXXXXX 2> /dev/null || echo "/tmp/serverstatus-check-ip-$$-$RANDOM")"
RUNNING=true
trap 'RUNNING=false' SIGINT SIGTERM

while $RUNNING; do
	rm -f "$CHECK_IP_FILE"
	PREV_TOTAL=0
	PREV_IDLE=0
	AUTH=true
	TIMER=0
	RX_HIST=()
	TX_HIST=()
	detect_vnstat
	network_speed

	while $RUNNING; do
		if $AUTH; then
			echo "${USER}:${PASSWORD}"
			AUTH=false
		fi
		sleep "$INTERVAL"
		if ! $RUNNING; then
			exit 0
		fi

		Online=""
		if (( TIMER <= 0 )); then
			if [[ -f $CHECK_IP_FILE ]]; then
				CHECK_IP=$(<"$CHECK_IP_FILE")
				if [[ $CHECK_IP == 4 ]]; then
					if check_network 4; then
						Online='"online4": true, '
					else
						Online='"online4": false, '
					fi
				elif [[ $CHECK_IP == 6 ]]; then
					if check_network 6; then
						Online='"online6": true, '
					else
						Online='"online6": false, '
					fi
				fi
				TIMER=120
			fi
		else
			(( TIMER -= INTERVAL ))
		fi

		Uptime=$(awk '{ print int($1) }' /proc/uptime 2> /dev/null)
		Uptime=${Uptime:-0}
		Load=$(awk '{ print $1 }' /proc/loadavg 2> /dev/null)
		Load=${Load:-0}

		MemTotal=$(meminfo_value "MemTotal:"); MemTotal=${MemTotal:-0}
		MemFree=$(meminfo_value "MemFree:"); MemFree=${MemFree:-0}
		Cached=$(meminfo_value "Cached:"); Cached=${Cached:-0}
		MemUsed=$(( MemTotal - Cached - MemFree ))
		SwapTotal=$(meminfo_value "SwapTotal:"); SwapTotal=${SwapTotal:-0}
		SwapFree=$(meminfo_value "SwapFree:"); SwapFree=${SwapFree:-0}
		SwapUsed=$(( SwapTotal - SwapFree ))

		HDD_TOTAL=0
		HDD_USED=0
		HDD_LINE=$(df -Tlm --total -t ext4 -t ext3 -t ext2 -t reiserfs -t jfs -t ntfs -t fat32 -t btrfs -t fuseblk -t zfs -t simfs -t xfs 2> /dev/null | tail -n 1)
		if [[ -n $HDD_LINE ]]; then
			HDD_TOTAL=$(awk '{ print $3 }' <<< "$HDD_LINE"); HDD_TOTAL=${HDD_TOTAL:-0}
			HDD_USED=$(awk '{ print $4 }' <<< "$HDD_LINE"); HDD_USED=${HDD_USED:-0}
		fi

		CPU=($(sed -n 's/^cpu\s//p' /proc/stat 2> /dev/null))
		IDLE=${CPU[3]:-0}
		TOTAL=0
		for VALUE in "${CPU[@]}"; do
			TOTAL=$(( TOTAL + VALUE ))
		done
		DIFF_IDLE=$(( IDLE - PREV_IDLE ))
		DIFF_TOTAL=$(( TOTAL - PREV_TOTAL ))
		if (( DIFF_TOTAL > 0 )); then
			DIFF_USAGE=$(( (1000 * (DIFF_TOTAL - DIFF_IDLE) / DIFF_TOTAL + 5) / 10 ))
		else
			DIFF_USAGE=0
		fi
		PREV_TOTAL="$TOTAL"
		PREV_IDLE="$IDLE"

		network_speed
		get_traffic

		SENT=$(date +%s%3N 2>/dev/null)
		[[ $SENT == *N* || -z $SENT ]] && SENT=$(( $(date +%s) * 1000 )) # epoch ms for the server's one-way delay; fallback on BSD date
		printf 'update {%s"uptime": %s, "load": %s, "memory_total": %s, "memory_used": %s, "swap_total": %s, "swap_used": %s, "hdd_total": %s, "hdd_used": %s, "cpu": %s.0, "network_rx": %s, "network_tx": %s, "network_in": %s, "network_out": %s, "traffic_rst_day": %s, "sent": %s }\n' "$Online" "$Uptime" "$Load" "$MemTotal" "$MemUsed" "$SwapTotal" "$SwapUsed" "$HDD_TOTAL" "$HDD_USED" "$DIFF_USAGE" "$SpeedRx" "$SpeedTx" "$NET_IN" "$NET_OUT" "$TRAFFIC_RST_DAY" "$SENT"
	done | "${NETCMD[@]}" "$SERVER" "$PORT" | while IFS= read -r line; do
		if [[ ! -f $CHECK_IP_FILE ]]; then
			if [[ $line == *"IPv6"* ]]; then
				echo 4 > "$CHECK_IP_FILE"
			elif [[ $line == *"IPv4"* ]]; then
				echo 6 > "$CHECK_IP_FILE"
			fi
		fi
	done

	wait
	if ! $RUNNING; then
		rm -f "$CHECK_IP_FILE"
		exit 0
	fi

	echo "Disconnected." >&2
	sleep 3
	echo "Reconnecting..." >&2
done
