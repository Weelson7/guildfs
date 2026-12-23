#!/bin/bash
# A guild across the job's compute nodes (Roadmap P4): writes its guild.toml and guildfs.ini from
# the allocated nodes, starts one peer per task with srun (task i on node i mod nodes), each a
# guildfsd backend, starts a client backend on this node, waits until every peer answers, runs the
# smoke check from this node, and keeps the guild up until the job's time runs out or it is
# cancelled. Results go to $GUILD_DIR/report.json.
# Submitted by launch_guild.sh, which sets GUILD_PEERS, GUILD_NON_KEEPERS, GUILD_REPO and GUILDFSD
# (the backend binary). The guildfs command is the Python CLI, which needs only the standard
# library with --json.
#SBATCH --job-name=guildfs
#SBATCH --output=guildfs-%j.log
set -euo pipefail

repo=${GUILD_REPO:?set by launch_guild.sh}
peers=${GUILD_PEERS:?}
non_keepers=${GUILD_NON_KEEPERS:-1}
export GUILDFSD=${GUILDFSD:-$repo/build/gcc/deploy/native/guildfsd}
export GUILDFS="python3 -m guildfs"
export GUILD_DIR=$HOME/guildfs-run/$SLURM_JOB_ID
export PYTHONPATH=$repo/cli
# Node-local, and named with random digits so no other user of a shared node can create it
# first; each peer removes its own part when it stops.
data=/tmp/guildfs-$USER-$SLURM_JOB_ID-$(od -An -N8 -tx8 /dev/urandom | tr -d ' ')
mkdir -p "$GUILD_DIR"
cd "$repo"

mapfile -t hosts < <(scontrol show hostnames "$SLURM_JOB_NODELIST")
# A block of PORT_BLOCK ports per job, chosen by its id, so jobs sharing a node (back-to-back
# ones included) never take the same port.
PORT_BLOCK=64
(( peers <= PORT_BLOCK )) || { echo "at most $PORT_BLOCK peers per job" >&2; exit 1; }
python3 -m tools.make_guild --hosts "${hosts[@]}" --peers "$peers" --out "$GUILD_DIR" \
  --non-keepers "$non_keepers" --base-port $((20000 + (SLURM_JOB_ID % 600) * PORT_BLOCK))
guildfs() { python3 -m guildfs --setup "$GUILD_DIR/guildfs.ini" --state "$GUILD_DIR/state" "$@"; }

# Task i serves peer i+1, its backend's state beside its data; each removes only its own part
# when it stops, since peers on one node share the parent directory.
cat > "$GUILD_DIR/serve.sh" <<EOF
#!/bin/bash
me=p\$((SLURM_PROCID + 1))
trap "rm -rf '$data'/\$me '$data'/\$me-state" EXIT
"$GUILDFSD" --setup "$GUILD_DIR/guildfs.ini" --data "$data/\$me" --state "$data/\$me-state" \
  serve "\$me"
EOF
srun --ntasks="$peers" --distribution=cyclic --kill-on-bad-exit=0 bash "$GUILD_DIR/serve.sh" &
peers_pid=$!

# On any end, the time limit or a cancellation included (Slurm sends TERM first): the client
# stopped, and each node's data cleared, since a peer killed before its trap ran (past Slurm's
# KillWait) leaves its own. The job ends with the smoke check's status.
smoke=0
finish() {
  guildfs --json stop > /dev/null 2>&1 || true
  srun --ntasks="${#hosts[@]}" --ntasks-per-node=1 rm -rf "$data" || true
}
trap finish EXIT
trap 'exit "$smoke"' TERM
guildfs --json start > /dev/null
for _ in $(seq 60); do
  if guildfs --json status | python3 -c \
    'import json, sys; sys.exit(not all(p["reachable"] for p in json.load(sys.stdin)))'; then
    break
  fi
  sleep 2
done

# A failed check is in the report; the guild stays up for inspection either way.
bash "$repo/deploy/slurm/smoke.sh" "$GUILD_DIR" | tee "$GUILD_DIR/report.json" || smoke=$?
wait "$peers_pid" || true
exit "$smoke"
