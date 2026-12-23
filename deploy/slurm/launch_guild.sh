#!/bin/bash
# submits a guild of --peers peers over --nodes nodes of the course cluster (intro-new01..06) and
# prints the job id; the job's log and report.json say how it went
# runs the guildfsd at the repository's root (copied there, as on the cluster) or in the gcc build
# tree; the guildfs command is the Python CLI in cli/, standard library only
# usage: deploy/slurm/launch_guild.sh [--peers 6] [--nodes 3] [--non-keepers 1] [--time 00:20:00]
set -euo pipefail

peers=6
nodes=3
non_keepers=1
time=00:20:00
while [ $# -gt 0 ]; do
	case $1 in
		--peers) peers=$2 ;;
		--nodes) nodes=$2 ;;
		--non-keepers) non_keepers=$2 ;;
		--time) time=$2 ;;
		*) echo "usage: $0 [--peers N] [--nodes M] [--non-keepers K] [--time HH:MM:SS]" >&2; exit 2 ;;
	esac
	shift 2
done

repo=$(cd "$(dirname "$0")/../.." && pwd)
guildfsd=""
for candidate in "$repo/guildfsd" "$repo/build/gcc/deploy/native/guildfsd"; do
	if [ -x "$candidate" ]; then
		guildfsd=$candidate
		break
	fi
done
[ -n "$guildfsd" ] || { echo "no guildfsd: copy it to $repo or build the gcc preset" >&2; exit 1; }
GUILD_REPO=$repo GUILD_PEERS=$peers GUILD_NON_KEEPERS=$non_keepers GUILDFSD=$guildfsd \
	sbatch --parsable --nodes="$nodes" --ntasks="$peers" --time="$time" \
	--export=ALL,GUILD_REPO,GUILD_PEERS,GUILD_NON_KEEPERS,GUILDFSD "$repo/deploy/slurm/guild.sbatch"
