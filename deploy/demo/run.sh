#!/bin/bash
# P7 demo (Roadmap): peers on one machine, each in its own network namespace: keepers vps (the
# relay), nas and office, a storage peer flaky on a 2 Mbit link that drops every round, and a keeper
# home behind an emulated NAT, reached through vps; a client writes a file of each class (xchacha)
# and reads all back each round; unprivileged (unshare -Urnm), scratch data on /dev/shm
# usage: [GFS_PYTHON=python3 with Rich] GFS_IPTABLES=<iptables> deploy/demo/run.sh <guildfsd> <cli/> [rounds]
set -euo pipefail
if [ "${GFS_DEMO_INSIDE:-}" != 1 ]; then
	exec env GFS_DEMO_INSIDE=1 unshare -Urnm bash "$0" "$(realpath "$1")" "$(realpath "$2")" \
		"${3:-3}"
fi
BIN=$1
export PYTHONPATH=$2 GUILDFSD=$1
ROUNDS=$3
PY=${GFS_PYTHON:-python3}
IPT=${GFS_IPTABLES:-iptables}
DIR=$(mktemp -d /dev/shm/gfs-demo.XXXXXX)
PIDS=()
cli() { ip netns exec client "$PY" -m guildfs --setup "$DIR/guildfs.ini" --state "$DIR/c" "$@"; }
cleanup(){
	cli stop > /dev/null 2>&1 || true
	for p in "${PIDS[@]}"; do kill "$p" 2>/dev/null || true; done
	wait 2>/dev/null || true
	rm -rf "$DIR"
}
trap cleanup EXIT
say() { printf '\033[1m%s\033[0m\n' "$*"; }

# the internet: 10.7.0.0/24 on a bridge; home's private network 192.168.9.0/24 behind its router
mount -t tmpfs none /run
mkdir -p /run/netns
ip netns add inet
ip -n inet link add name inet0 type bridge
ip -n inet link set inet0 up
attach(){  # attach <ns> <address> <netem options>: a namespace with one link to the internet
	ip netns add "$1"
	ip -n "$1" link set lo up
	ip link add "v-$1" type veth peer name eth0 netns "$1"
	ip link set "v-$1" netns inet
	ip -n inet link set "v-$1" master inet0
	ip -n inet link set "v-$1" up
	ip -n "$1" addr add "$2/24" dev eth0
	ip -n "$1" link set eth0 up
	ip netns exec "$1" tc qdisc add dev eth0 root netem $3
}
attach vps 10.7.0.10 "delay 5ms"
attach nas 10.7.0.11 "delay 5ms rate 100mbit"
attach office 10.7.0.12 "delay 15ms rate 50mbit"
attach flaky 10.7.0.13 "delay 40ms rate 2mbit"
attach client 10.7.0.2 "delay 5ms"
attach router 10.7.0.20 "delay 20ms rate 20mbit"
ip netns add home
ip -n home link set lo up
ip link add lan0 type veth peer name eth0 netns home
ip link set lan0 netns router
ip -n router addr add 192.168.9.1/24 dev lan0
ip -n router link set lan0 up
ip -n home addr add 192.168.9.2/24 dev eth0
ip -n home link set eth0 up
ip -n home route add default via 192.168.9.1
ip netns exec router sysctl -qw net.ipv4.ip_forward=1
ip netns exec router "$IPT" -t nat -A POSTROUTING -o eth0 -j MASQUERADE
ip netns exec router "$IPT" -A FORWARD -i eth0 -m conntrack --ctstate NEW -j DROP

GiB=1073741824
peer(){  # peer <name> <host> <owner> <keeper> <extra lines>
	printf '[[peer]]\nname = "%s"\nhost = "%s"\nport = 7100\nregion = %s\nowner = %s\n' \
		"$1" "$2" "$3" "$3"
	printf 'capacity = %s\nkeeper = %s\n%b' "$GiB" "$4" "$5"
}
{  # the setup every machine shares; each peer names its own data directory
	# four keepers: a segment is two data units and one parity unit, on three of them
	printf '[identity]\nseed = 11\n[redundancy]\nswarm_replicas = 2\nerasure_data = 2\n'
	printf 'erasure_parity = 1\n[repair]\nscan_seconds = 1\narchive_delay_seconds = 20\n'
	printf 'critical_delay_seconds = 20\n[modules]\ncipher = xchacha\n'
} > "$DIR/guildfs.ini"
{
	peer vps 10.7.0.10 1 true 'relays = true\n'
	peer nas 10.7.0.11 2 true ''
	peer office 10.7.0.12 3 true ''
	peer flaky 10.7.0.13 4 false ''
	peer home 192.168.9.2 5 true 'relay = "vps"\n'
} > "$DIR/guild.toml"

say "starting vps, nas, office, flaky and home (behind a NAT, through vps)"
for n in vps nas office flaky home; do
	ip netns exec "$n" "$BIN" --setup "$DIR/guildfs.ini" --data "$DIR/$n" --state "$DIR/$n-state" \
		serve "$n" > "$DIR/$n.log" 2>&1 &
	PIDS+=($!)
done
PIDS+=("$(cli start --json | "$PY" -c 'import json, sys; print(json.load(sys.stdin)["pid"])')")
reachable() { cli status --json 2>/dev/null | "$PY" -c '
import json, sys
print(all(p["reachable"] for p in json.load(sys.stdin)))' 2>/dev/null || echo False; }
for _ in $(seq 1 120); do [ "$(reachable)" = True ] && break; sleep 0.5; done
cli status

say "writing a file of each class"
mkdir -p "$DIR/in" "$DIR/out"
head -c 3000000 /dev/urandom > "$DIR/in/photos.tar"
head -c 1500000 /dev/urandom > "$DIR/in/thesis.pdf"
head -c 200000 /dev/urandom > "$DIR/in/keys.age"
cli put "$DIR/in/photos.tar" media/photos.tar --class swarm
cli put "$DIR/in/thesis.pdf" docs/thesis.pdf --class archive
cli put "$DIR/in/keys.age" vault/keys.age --class critical

check(){  # every file read back intact
	for f in media/photos.tar docs/thesis.pdf vault/keys.age; do
		cli get "$f" "$DIR/out/$(basename "$f")" > /dev/null
		cmp -s "$DIR/in/$(basename "$f")" "$DIR/out/$(basename "$f")" ||
			{ echo "demo: $f read back different" >&2; exit 1; }
	done
}
for r in $(seq 1 "$ROUNDS"); do
	say "round $r: flaky drops off the network"
	ip -n flaky link set eth0 down
	check
	sleep 4
	ip -n flaky link set eth0 up
	say "round $r: flaky is back; every file still reads"
	check
	sleep 2
done
cli ls
say "demo: every file read back intact through $ROUNDS rounds of a flaky peer and a NATed one"
