#!/bin/bash
# P6 (Roadmap): repair time with home uplinks: KEEPERS keepers (default 5, k0 to k<KEEPERS - 1>) and a
# client, each in its own namespace on one bridge, keeper uplinks only limited by `tc netem` to RATE
# with 5 ms delay; the client writes FILES archived files of BYTES (3 replicas), k0 is killed, and one
# JSON line gives the time until all are protected again, what k0 held and what each survivor sent
# meanwhile (samples of it on stderr); unprivileged, on /dev/shm
# usage: [GFS_PYTHON=python3] tools/eval/uplinks.sh <guildfsd> <cli/> <rate> <files> <bytes> [keepers]
set -euo pipefail
if [ "${GFS_UPLINKS_INSIDE:-}" != 1 ]; then
	exec env GFS_UPLINKS_INSIDE=1 unshare -Urnm bash "$0" "$(realpath "$1")" "$(realpath "$2")" \
		"${@:3}"
fi
BIN=$1
export PYTHONPATH=$2 GUILDFSD=$1
RATE=$3
FILES=$4
BYTES=$5
KEEPERS=${6:-5}
DELAY_S=2
DIR=$(mktemp -d /dev/shm/gfs-uplinks.XXXXXX)
PIDS=()
PY=${GFS_PYTHON:-python3}
client() { ip netns exec c "$PY" -m guildfs --setup "$DIR/guildfs.ini" --state "$DIR/c" "$@"; }
cleanup(){
	client stop --json > /dev/null 2>&1 || true
	for p in "${PIDS[@]}"; do kill "$p" 2>/dev/null || true; done
	wait 2>/dev/null || true
	rm -rf "$DIR"
}
trap cleanup EXIT

mount -t tmpfs none /run
mkdir -p /run/netns
ip netns add net
ip -n net link add name lan0 type bridge
ip -n net link set lan0 up
NAMES=($(seq -f 'k%g' 0 $((KEEPERS - 1))) c)
for i in "${!NAMES[@]}"; do
	ns=${NAMES[$i]}
	ip netns add "$ns"
	ip -n "$ns" link set lo up
	ip link add "v$i" type veth peer name eth0 netns "$ns"
	ip link set "v$i" netns net
	ip -n net link set "v$i" master lan0
	ip -n net link set "v$i" up
	ip -n "$ns" addr add "10.8.0.$((i + 10))/24" dev eth0
	ip -n "$ns" link set eth0 up
	limit=$([ "$ns" = c ] || echo "rate $RATE")
	ip netns exec "$ns" tc qdisc add dev eth0 root netem delay 5ms $limit
done

# whole copies, as eval/results.md measured: GFS_REDUNDANCY=erasure measures the default instead
printf '[modules]\nredundancy = %s\n[identity]\nseed = 7\n[redundancy]\narchive_replicas = 3\n' \
	"${GFS_REDUNDANCY:-replication}" > "$DIR/guildfs.ini"
printf '[repair]\nscan_seconds = 1\narchive_delay_seconds = %s\n' "$DELAY_S" >> "$DIR/guildfs.ini"
for i in $(seq 0 $((KEEPERS - 1))); do
	printf '[[peer]]\nname = "k%s"\nhost = "10.8.0.%s"\nport = 7100\nregion = 0\n' $i $((i + 10))
	printf 'owner = %s\ncapacity = 1073741824\nkeeper = true\n' $i
done > "$DIR/guild.toml"
for i in $(seq 0 $((KEEPERS - 1))); do
	ip netns exec "k$i" "$BIN" --setup "$DIR/guildfs.ini" --data "$DIR/k$i" --state "$DIR/k$i-state" \
		serve "k$i" > "$DIR/k$i.log" 2>&1 &
	PIDS+=($!)
done
PIDS+=("$(client start --json | "$PY" -c 'import json, sys; print(json.load(sys.stdin)["pid"])')")
protected() { client ls up/ --json | "$PY" -c '
import json, sys
print(all(e["health"] == "protected" for e in json.load(sys.stdin)))'; }
reachable() { client status --json 2>/dev/null | "$PY" -c '
import json, sys
print(all(p["reachable"] for p in json.load(sys.stdin)))' 2>/dev/null || echo False; }
# polls `$1` until it prints `$2`, for at most WAIT_S seconds: with 3 keepers or fewer, or a
# failing ls, it never does
WAIT_S=${GFS_UPLINKS_WAIT_S:-1800}
await(){
	local end=$((SECONDS + WAIT_S))
	until [ "$($1)" = "$2" ]; do
		[ "$SECONDS" -lt "$end" ] || { echo "uplinks: $1 not $2 after $WAIT_S s" >&2; exit 1; }
		sleep 0.5
	done
}
await reachable True
for f in $(seq 1 "$FILES"); do
	head -c "$BYTES" /dev/urandom > "$DIR/in"
	client put "$DIR/in" "up/$f" --class archive --json > /dev/null
done
lost=$(du -sb --apparent-size "$DIR/k0" | cut -f1)
now() { cut -d' ' -f1 /proc/uptime; }  # monotonic, unlike date, which WSL steps
# the bytes each survivor has sent, in the order k1 to k<KEEPERS - 1>
sent() { for i in $(seq 1 $((KEEPERS - 1))); do ip -n "k$i" -s link show eth0 | awk 'f{print $1; exit} /TX:/{f=1}'; done; }
before=($(sent))
t0=$(now)
kill "${PIDS[0]}"
await protected False
# each half second, the seconds since the loss and what each survivor sent since, on stderr
until [ "$(protected)" = True ]; do
	after=($(sent))
	line=$(awk -v a="$t0" -v b="$(now)" 'BEGIN { printf "%.1f", b - a }')
	for i in "${!after[@]}"; do line+=" $((after[i] - before[i]))"; done
	echo "uplinks: $line" >&2
	[ "$SECONDS" -lt $((WAIT_S + 60)) ] || exit 1
	sleep 0.5
done
t1=$(now)
after=($(sent))
by=""
for i in "${!after[@]}"; do by+="${by:+, }$((after[i] - before[i]))"; done
printf '{"rate": "%s", "files": %s, "file_bytes": %s, "lost_bytes": %s, "delay_s": %s, ' \
	"$RATE" "$FILES" "$BYTES" "$lost" "$DELAY_S"
printf '"keepers": %s, "sent_bytes": [%s], ' "$KEEPERS" "$by"
printf '"repair_s": %s}\n' "$(awk -v a="$t0" -v b="$t1" 'BEGIN { printf "%.2f", b - a }')"
