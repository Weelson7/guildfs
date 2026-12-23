#!/bin/bash
# S14 smoke test of guildfs_mount: a one-peer guild on loopback mounted with FUSE, a file written,
# read back, listed in a folder and removed through the mount
# scratch data on /dev/shm; the mount is undone and both processes stopped on every exit
# usage: deploy/native/mount_test.sh <build dir holding deploy/native/guildfsd and guildfs_mount>
set -euo pipefail
BUILD=$(realpath "$1")
DIR=$(mktemp -d /dev/shm/gfs-mount.XXXXXX)
PEER=
MOUNT=
# stops one process: TERM, then KILL if it is still there after 5 s
stop(){
	[ -n "$1" ] || return 0
	kill "$1" 2>/dev/null || return 0
	for _ in $(seq 50); do
		kill -0 "$1" 2>/dev/null || break
		sleep 0.1
	done
	kill -9 "$1" 2>/dev/null || true
	wait "$1" 2>/dev/null || true
}
cleanup(){
	local status=$?
	if mountpoint -q "$DIR/mnt" 2>/dev/null; then
		fusermount3 -u "$DIR/mnt" 2>/dev/null || fusermount3 -uz "$DIR/mnt" 2>/dev/null || true
	fi
	stop "$MOUNT"
	stop "$PEER"
	if [ "$status" != 0 ]; then
		echo "mount test: failed (exit $status)" >&2
		for f in peer.log mount.log; do
			[ -s "$DIR/$f" ] && { echo "--- $f" >&2; tail -20 "$DIR/$f" >&2; }
		done
	fi
	mountpoint -q "$DIR/mnt" 2>/dev/null || rm -rf --one-file-system "$DIR"
}
trap cleanup EXIT
fail(){
	echo "mount test: $*" >&2
	exit 1
}
# waits up to 10 s for a command to succeed while process $1 lives
wait_until(){
	local pid=$1 what=$2
	shift 2
	for _ in $(seq 100); do
		kill -0 "$pid" 2>/dev/null || fail "$what: the process exited"
		"$@" && return 0
		sleep 0.1
	done
	fail "$what: not ready after 10 s"
}
listening() { ss -ltnH "sport = :$PORT" | grep -q .; }
PORT=$((20000 + RANDOM % 20000))
cat > "$DIR/guildfs.ini" <<EOF
[machine]
peer = p1
state = state
[modules]
storage = in_memory
control = local_store
discovery = static_address_book
[identity]
seed = 9
EOF
cat > "$DIR/guild.toml" <<EOF
[[peer]]
name = "p1"
host = "127.0.0.1"
port = $PORT
capacity = 1073741824
keeper = true
EOF
# the mount is a client of the peer's backend, through the port and token of its state directory
"$BUILD/deploy/native/guildfsd" --setup "$DIR/guildfs.ini" --state "$DIR/peer-state" serve \
	> "$DIR/peer.log" 2>&1 &
PEER=$!
wait_until "$PEER" "peer on port $PORT" listening
wait_until "$PEER" "backend of $DIR/peer-state" test -s "$DIR/peer-state/backend.port"
mkdir "$DIR/mnt"
"$BUILD/deploy/native/guildfs_mount" --state "$DIR/peer-state" "$DIR/mnt" 2> "$DIR/mount.log" &
MOUNT=$!
wait_until "$MOUNT" "mount at $DIR/mnt" mountpoint -q "$DIR/mnt"
[ "$(stat -c %d "$DIR/mnt")" != "$(stat -c %d "$DIR")" ] || fail "$DIR/mnt is still on /dev/shm"
mkdir -p "$DIR/mnt/docs"
head -c 2500000 /dev/urandom > "$DIR/file"
cp "$DIR/file" "$DIR/mnt/docs/a.bin"
cmp "$DIR/file" "$DIR/mnt/docs/a.bin"
range(){ dd if="$1" bs=1000 skip=1200 count=3 status=none; }  # three kilobytes from the middle
range "$DIR/mnt/docs/a.bin" | cmp - <(range "$DIR/file")
[ "$(ls "$DIR/mnt/docs")" = "a.bin" ] || fail "listing of docs is not a.bin"
[ "$(stat -c %s "$DIR/mnt/docs/a.bin")" = 2500000 ] || fail "a.bin has the wrong size"
mv "$DIR/mnt/docs/a.bin" "$DIR/mnt/docs/b.bin"
cmp "$DIR/file" "$DIR/mnt/docs/b.bin"
echo appended >> "$DIR/mnt/docs/b.bin"
[ "$(stat -c %s "$DIR/mnt/docs/b.bin")" = 2500009 ] || fail "b.bin has the wrong size after the append"
# a file open for reading is read to its end after it is removed, as POSIX has it
exec 3< "$DIR/mnt/docs/b.bin"
rm "$DIR/mnt/docs/b.bin"
[ -z "$(ls "$DIR/mnt/docs" 2>/dev/null)" ] || fail "docs is not empty after the remove"
[ "$(head -c 2500009 <&3 | wc -c)" = 2500009 ] || fail "a removed file could not be read through its open handle"
exec 3<&-
# a folder with files moves with them, and a copy that keeps modes and times does not fail
mkdir -p "$DIR/mnt/old/sub"
echo one > "$DIR/mnt/old/a.txt"
echo two > "$DIR/mnt/old/sub/b.txt"
mv "$DIR/mnt/old" "$DIR/mnt/new" || fail "a folder with files could not be moved"
[ "$(cat "$DIR/mnt/new/a.txt" "$DIR/mnt/new/sub/b.txt" 2>/dev/null | tr '\n' ' ')" = "one two " ] ||
	fail "the files of a moved folder are not under its new name"
[ -z "$(ls "$DIR/mnt/old" 2>/dev/null)" ] || fail "a moved folder still holds files"
cp -p "$DIR/mnt/new/a.txt" "$DIR/mnt/new/kept.txt" || fail "cp -p failed on the mount"
rm -r "$DIR/mnt/new"
mountpoint -q "$DIR/mnt" || fail "the mount went away during the test"
kill -0 "$MOUNT" 2>/dev/null || fail "guildfs_mount exited during the test"
echo "mount: a file of 2500000 bytes written, read whole and by range, renamed, appended to, removed"
