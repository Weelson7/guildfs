#!/bin/bash
# eight keepers and a client on this machine: put, list, read back, lose a keeper, read, repair
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
export PYTHONPATH=$here/cli
export GUILDFSD=${GUILDFSD:-$here/bin/guildfsd}
dir=$(mktemp -d /tmp/guildfs-quickstart.XXXXXX)
pids=()
stop(){
	python3 -m guildfs --setup "$dir/guildfs.ini" --state "$dir/client" stop --json > /dev/null 2>&1 || true
	for p in "${pids[@]}"; do kill "$p" 2>/dev/null || true; done
	rm -rf "$dir"
}
trap stop EXIT
printf '[identity]\nseed = 7\n[repair]\nscan_seconds = 1\narchive_delay_seconds = 2\n' > "$dir/guildfs.ini"
for i in 1 2 3 4 5 6 7 8; do
	printf '[[peer]]\nname = "p%s"\nhost = "127.0.0.1"\nport = %s\nregion = %s\nowner = %s\n' $i $((7200 + i)) $i $i
	printf 'capacity = 1073741824\nkeeper = true\n'
done > "$dir/guild.toml"
for i in 1 2 3 4 5 6 7 8; do
	"$GUILDFSD" --setup "$dir/guildfs.ini" --data "$dir/p$i" --state "$dir/p$i-state" serve "p$i" \
		> "$dir/p$i.log" 2>&1 &
	pids+=($!)
done
guildfs(){ python3 -m guildfs --setup "$dir/guildfs.ini" --state "$dir/client" "$@" --json; }
guildfs start > /dev/null
until guildfs status | python3 -c 'import json, sys; sys.exit(not all(p["reachable"] for p in json.load(sys.stdin)))'; do
	sleep 0.5
done
head -c 50000000 /dev/urandom > "$dir/in"
echo "put 50 MB as an Archive file (4 data and 2 parity units on six of the eight keepers)"
guildfs put "$dir/in" demo/file --class archive
guildfs ls demo/
guildfs get demo/file "$dir/out" > /dev/null && cmp "$dir/in" "$dir/out" && echo "read back: identical"
echo "kill keeper p8, read again"
kill "${pids[7]}"
guildfs get demo/file "$dir/out" > /dev/null && cmp "$dir/in" "$dir/out" && echo "read with a keeper down: identical"
echo "wait for the survivors to rebuild what p8 held"
until guildfs ls demo/ | grep -q '"health": "at risk"'; do sleep 0.5; done
echo "the survivors have seen the loss: the file is at risk"
for _ in $(seq 1 120); do
	guildfs ls demo/ | grep -q '"health": "protected"' && break
	sleep 0.5
done
guildfs ls demo/
