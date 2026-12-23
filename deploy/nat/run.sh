#!/bin/bash
# P5 gate (Roadmap, Architecture §12.7): two peers behind emulated NATs, a's endpoint-independent, b's
# symmetric-like (--random-fully), exchange a file through a relay; unprivileged (unshare -Urnm),
# host network untouched, scratch data on /dev/shm; GFS_NAT_MODE=join names no relay (README),
# =direct has no NAT, GFS_NAT_RATE caps each uplink, GFS_NAT_BYTES the file size; last line JSON timing
# =upgrade (N2): as relayed, then a file a alone holds is read while a direct path to a opens
# usage: [GFS_PYTHON=python3] [GFS_IPTABLES=iptables] deploy/nat/run.sh <guildfsd binary>
set -euo pipefail
MODE=${GFS_NAT_MODE:-relayed}
RATE=${GFS_NAT_RATE:+rate $GFS_NAT_RATE}
BYTES=${GFS_NAT_BYTES:-3000000}
if [ "${GFS_NAT_INSIDE:-}" != 1 ]; then
	exec env GFS_NAT_INSIDE=1 unshare -Urnm bash "$0" "$(realpath "$1")"
fi
BIN=$1
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
PY=${GFS_PYTHON:-python3}
IPT=${GFS_IPTABLES:-$(command -v iptables || echo /usr/sbin/iptables)}
DIR=$(mktemp -d /dev/shm/gfs-nat.XXXXXX)
PIDS=()
client(){  # the guildfs command, behind b's NAT
	ip netns exec b env PYTHONPATH="$ROOT/cli" GUILDFSD="$BIN" \
		"$PY" -m guildfs --setup "$DIR/guildfs.ini" --state "$DIR/client" --json "$@"
}
cleanup(){
	client stop > /dev/null 2>&1 || true
	for p in "${PIDS[@]}"; do kill "$p" 2>/dev/null || true; done
	wait 2>/dev/null || true
	rm -rf "$DIR"
}
trap cleanup EXIT

# the internet: 10.9.0.0/24 between pub (the relay) and the routers' WAN sides
mount -t tmpfs none /run
mkdir -p /run/netns
for ns in pub ra rb a b; do ip netns add $ns; ip -n $ns link set lo up; done
link(){  # link <ns1> <if1> <addr1 or -> <ns2> <if2> <addr2>
	ip link add "$2" type veth peer name "$5"
	ip link set "$2" netns "$1"
	ip link set "$5" netns "$4"
	[ "$3" = - ] || ip -n "$1" addr add "$3" dev "$2"
	ip -n "$4" addr add "$6" dev "$5"
	ip -n "$1" link set "$2" up
	ip -n "$4" link set "$5" up
}
ip -n pub link add name inet0 type bridge
ip -n pub addr add 10.9.0.1/24 dev inet0
ip -n pub link set inet0 up
for n in a b; do
	i=$([ $n = a ] && echo 2 || echo 3)
	link pub "w$n" - "r$n" "wan$n" "10.9.0.$i/24"
	ip -n pub link set "w$n" master inet0
	ip -n "r$n" route add default via 10.9.0.1
	link "r$n" "lan$n" "192.168.$i.1/24" $n eth0 "192.168.$i.2/24"
	ip -n $n route add default via "192.168.$i.1"
	ip netns exec "r$n" sysctl -qw net.ipv4.ip_forward=1
	ip netns exec "r$n" tc qdisc add dev "wan$n" root netem delay 10ms $RATE
done
if [ -n "$RATE" ]; then  # the relay's uplink too, towards each router
	for n in a b; do ip netns exec pub tc qdisc add dev "w$n" root netem $RATE; done
fi
if [ "$MODE" = direct ]; then  # routed both ways: nothing but the links between the peers
	ip netns exec pub sysctl -qw net.ipv4.ip_forward=1
	ip -n pub route add 192.168.2.0/24 via 10.9.0.2
	ip -n pub route add 192.168.3.0/24 via 10.9.0.3
fi
ip netns exec ra "$IPT" -t nat -A POSTROUTING -o wana -j MASQUERADE
ip netns exec rb "$IPT" -t nat -A POSTROUTING -o wanb -j MASQUERADE --random-fully
# nothing from the internet starts a connection into a private network
for n in a b; do
	[ "$MODE" = direct ] ||
		ip netns exec "r$n" "$IPT" -A FORWARD -i "wan$n" -m conntrack --ctstate NEW -j DROP
done
case $MODE in
	relayed | upgrade) via='relay = "relay"\n' ;;
	join) via='reachable = false\n' ;;
	*) via= ;;
esac

GiB=1073741824
peer(){  # peer <name> <host> <port> <owner> <extra lines>
	printf '[[peer]]\nname = "%s"\nhost = "%s"\nport = %s\nregion = 0\nowner = %s\n' "$1" "$2" "$3" "$4"
	printf 'capacity = %s\nkeeper = true\n%b' "$GiB" "$5"
}
# GFS_NAT_MODULES: the lines of [modules], for the matrix, cipher = xchacha by default; three
# copies, or two data and one parity unit under erasure: a unit on each of the three keepers
MODULES=${GFS_NAT_MODULES:-cipher = xchacha}
printf '[identity]\nseed = 7\n[redundancy]\narchive_replicas = 3\nerasure_data = 2\n' \
	> "$DIR/guildfs.ini"
printf 'erasure_parity = 1\n[modules]\n%s\n' "$MODULES" >> "$DIR/guildfs.ini"
# a relayed session tries the direct path every 2 s, so the upgrade shows within the scenario
[ "$MODE" != upgrade ] || printf '[tuning]\nrelay_upgrade_seconds = 2\n' >> "$DIR/guildfs.ini"
{
	peer relay 10.9.0.1 7101 0 'relays = true\n'
	peer a 192.168.2.2 7102 1 "$via"
	peer b 192.168.3.2 7103 2 "$via"
} > "$DIR/guild.toml"

for n in relay a b; do
	ns=$([ $n = relay ] && echo pub || echo $n)
	ip netns exec $ns "$BIN" --setup "$DIR/guildfs.ini" --guild "$DIR/guild.toml" --data "$DIR/$n" \
		--state "$DIR/$n-state" serve $n > "$DIR/$n.log" 2>&1 &
	PIDS+=($!)
	# joining peers read the members from the keeper, which announces itself at its first round
	[ "$MODE" != join ] || [ $n != relay ] || sleep 2
done
now() { cut -d' ' -f1 /proc/uptime; }  # monotonic, unlike date, which WSL steps
since() { awk -v a="$1" -v b="$2" 'BEGIN { printf "%.2f", b - a }'; }
started_at=$(now)

# a client behind b's NAT stores a file on all three keepers, a and b through the relay, and
# reads it back; a connection from the internet to a private address must fail
head -c "$BYTES" /dev/urandom > "$DIR/file"
# GFS_NAT_CLIENTS=N (P6): N-1 more puts and gets of files of their own, at once, through the client
MORE=$(seq 2 "${GFS_NAT_CLIENTS:-1}")
for i in $MORE; do head -c "$BYTES" /dev/urandom > "$DIR/file$i"; done
# waits until the peers listen and a and b park at the relay; a client reads the member records
# only when it starts, so it is restarted until it finds every peer in them
waited() { since "$started_at" "$(now)" | cut -d. -f1; }
while true; do
	started=$(client --guild "$DIR/guild.toml" start)
	if [ "$(waited)" -ge 60 ] || ! client status 2> /dev/null | grep -q '"reachable": false'; then
		break
	fi
	client stop > /dev/null
	sleep 1
done
PIDS+=("$(echo "$started" | "$PY" -c 'import json, sys; print(json.load(sys.stdin)["pid"])')")
t0=$(now)
bg=()
for i in $MORE; do client put "$DIR/file$i" "doc$i" --class archive > "$DIR/put$i.out" & bg+=($!); done
if ! client put "$DIR/file" doc --class archive > "$DIR/put.out"; then
	echo "nat: the put failed: $(cat "$DIR/put.out")" >&2
	exit 1
fi
for p in "${bg[@]}"; do wait "$p" || { echo "nat: a concurrent put failed" >&2; exit 1; }; done
t1=$(now)
bg=()
for i in $MORE; do client get "doc$i" "$DIR/back$i" > /dev/null & bg+=($!); done
client get doc "$DIR/back" > /dev/null
for p in "${bg[@]}"; do wait "$p"; done
t2=$(now)
cmp "$DIR/file" "$DIR/back"
for i in $MORE; do cmp "$DIR/file$i" "$DIR/back$i"; done
for n in a b; do  # a unit on each keeper, on disk unless the storage is in memory
	[[ "$MODULES" != *"storage = in_memory"* ]] || continue
	if [ -z "$(find "$DIR/$n/units" -type f 2>/dev/null | head -1)" ]; then
		echo "nat: peer $n holds no unit of the file" >&2
		exit 1
	fi
done
timing=$(printf '{"mode": "%s", "rate": "%s", "bytes": %s, "ready_s": %s, "put_s": %s, "get_s": %s}' \
	"$MODE" "${GFS_NAT_RATE:-none}" "$BYTES" "$(since "$started_at" "$t0")" "$(since "$t0" "$t1")" \
	"$(since "$t1" "$t2")")
[ -z "$MORE" ] || timing="${timing%\}}, \"clients\": $GFS_NAT_CLIENTS}"
if [ "$MODE" = direct ]; then
	echo "$timing"
	exit 0
fi
if [ "$MODE" = upgrade ]; then
	in_graph(){  # in_graph <python expression over the graph g and its peers' names n> [path]
		client graph ${2:+"$2"} | "$PY" -c 'import json, sys
g = json.load(sys.stdin)
n = {v["id"]: v.get("name", "") for v in g["vertices"] if v["kind"] == "peer"}
print('"$1"')'
	}
	path_to_a(){ in_graph 'next(v["path"] for v in g["vertices"] if v.get("name") == "a")'; }
	# a Default file has one copy: new contents are tried until a alone holds one
	only_a=
	for i in $(seq 24); do
		head -c "$BYTES" /dev/urandom > "$DIR/n2"
		client put "$DIR/n2" "n2-$i.bin" --class swarm > /dev/null
		held=$(in_graph '",".join(sorted(n[e["to"]] for e in g["edges"] if e["kind"] == "holds"))' "n2-$i.bin")
		if [ "$held" = a ]; then only_a="n2-$i.bin"; break; fi
	done
	[ -n "$only_a" ] || { echo "nat: no Default file landed on a alone in 24 tries" >&2; exit 1; }
	[ "$(path_to_a)" = relayed ] || { echo "nat: the path to a is not relayed at first" >&2; exit 1; }
	client get "$only_a" "$DIR/n2-back" > /dev/null &
	reading=$!
	sleep 1
	# the direct path opens: a route in, and a's NAT lets new connections through
	ip netns exec pub sysctl -qw net.ipv4.ip_forward=1
	ip -n pub route add 192.168.2.0/24 via 10.9.0.2
	ip netns exec ra "$IPT" -D FORWARD -i wana -m conntrack --ctstate NEW -j DROP
	if ! wait "$reading"; then
		echo "nat: the read through the relay failed while a direct path opened" >&2
		exit 1
	fi
	cmp "$DIR/n2" "$DIR/n2-back"
	for _ in $(seq 30); do [ "$(path_to_a)" = direct ] && break; sleep 1; done
	[ "$(path_to_a)" = direct ] || { echo "nat: calls to a still go through the relay" >&2; exit 1; }
	client get "$only_a" "$DIR/n2-again" > /dev/null
	cmp "$DIR/n2" "$DIR/n2-again"
	echo "nat: a read of $BYTES bytes from a went on while a direct path opened; calls to a are direct now"
	echo "$timing"
	exit 0
fi
ip -n pub route add 192.168.2.0/24 via 10.9.0.2  # a route in, so only the NAT keeps it out
if ip netns exec pub timeout 2 bash -c "exec 3<>/dev/tcp/192.168.2.2/7102" 2>/dev/null; then
	echo "nat: peer a accepted a connection from the internet" >&2
	exit 1
fi
known=$([ "$MODE" = join ] && echo ", which were named no relay," || echo ,)
echo "nat: $BYTES bytes went through the relay to peers behind two NATs$known and came back"
echo "$timing"
