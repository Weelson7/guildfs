#!/bin/bash
# a mixed guild on one machine: p1 on Linux in WSL, p2 on Windows (build/mingw), both on 127.0.0.1,
# two Swarm replicas; a file written through each backend is read through the other, exit 0 if both match
# WSL 2 forwards a Windows connect to 127.0.0.1 into WSL but not back, so p2 parks a connection at
# p1, its relay; run from Git Bash
# usage: deploy/mixed/run.sh <guildfsd built in WSL, as a WSL path> [python.exe]
set -euo pipefail
linux_guildfsd=$1
py=${2:-python}
repo=$(cd "$(dirname "$0")/../.." && pwd)
win=$(mktemp -d "${TEMP:-/tmp}/gfs-mixed-XXXX")
lin=/dev/shm/gfs-mixed-$$
lx() { MSYS_NO_PATHCONV=1 wsl -e bash -c "$*" 2>&1 | tr -d '\0' | { grep -v '^wsl:' || true; }; }
wsl_win=$(lx wslpath -u "'$(cygpath -w "$win")'")
wsl_repo=$(lx wslpath -u "'$(cygpath -w "$repo")'")
export PYTHONPATH=$repo/cli GUILDFSD=$repo/build/mingw/deploy/native/guildfsd.exe
w() { "$py" -m guildfs --setup "$win/guildfs.ini" --state "$win/p2-state" "$@" --json; }
l() { lx "cd $lin && PYTHONPATH=$wsl_repo/cli python3 -m guildfs --state $lin/p1-state $* --json"; }

read -r p1 p2 < <("$py" -c "
import socket
a, b = socket.socket(), socket.socket()
a.bind(('127.0.0.1', 0)); b.bind(('127.0.0.1', 0))
print(a.getsockname()[1], b.getsockname()[1])")
cat > "$win/guild.toml" << EOF
[[peer]]
name = "p1"
host = "127.0.0.1"
port = $p1
capacity = 268435456
keeper = true
relays = true
[[peer]]
name = "p2"
host = "127.0.0.1"
port = $p2
capacity = 268435456
owner = 1
relay = "p1"
EOF
printf '[redundancy]\nswarm_replicas = 2\narchive_replicas = 1\ncritical_replicas = 1\n' > "$win/guildfs.ini"
lx "mkdir -p $lin && cp $wsl_win/guild.toml $wsl_win/guildfs.ini $lin/"
# on any exit: both backends stopped, their directories gone
cleanup(){
	w stop > /dev/null 2>&1 || true
	l stop > /dev/null 2>&1 || true
	wait 2> /dev/null || true
	lx "rm -rf $lin" || true
	rm -rf "$win"
}
trap cleanup EXIT

lx "cd $lin && $linux_guildfsd --data $lin/p1 --state $lin/p1-state serve p1 > $lin/p1.log 2>&1" &
for _ in $(seq 1 50); do
	l status | grep -q '"reachable": true' && break
	sleep 0.2
done
w --data "$win/p2" start p2
head -c 2000000 /dev/urandom > "$win/from-windows.bin"
w put "$win/from-windows.bin" mixed/from-windows.bin
l get mixed/from-windows.bin "$lin/got.bin"
read_on_linux=$(lx "cmp -s $lin/got.bin $wsl_win/from-windows.bin && echo yes || echo no")
lx "head -c 1500000 /dev/urandom > $lin/from-linux.bin"
l put "$lin/from-linux.bin" mixed/from-linux.bin
w get mixed/from-linux.bin "$win/got.bin"
read_on_windows=$(lx "cmp -s $lin/from-linux.bin $wsl_win/got.bin && echo yes || echo no")
w status
echo "{\"read_on_linux\": \"$read_on_linux\", \"read_on_windows\": \"$read_on_windows\"}"
[ $read_on_linux = yes ] && [ $read_on_windows = yes ]
