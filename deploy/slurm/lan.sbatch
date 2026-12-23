#!/bin/bash
# the improvement loop's cases (tools/eval/lan.py) on the job's machines: two peers a machine,
# clients on the first four. Expects in ~/gfs what the cluster cannot build: guildfsd (built
# elsewhere, it needs only libc), cli/guildfs, tools/eval/lan.py with tools/__init__.py and
# tools/eval/__init__.py, this file and confine.sh. Six machines of 2 processors and 2.6 GB are
# what the course's limit of 16 processors and 16 GB a user gives; files are half the usual size
# so that a machine's data, on its /tmp in memory, fits. Results in ~/gfs-run/<job>.json.
# usage: sbatch --wait gfs/lan.sbatch [lan.py arguments, such as --only write read]
#SBATCH --job-name=gfs-lan
#SBATCH --nodes=6
#SBATCH --ntasks-per-node=1
#SBATCH --cpus-per-task=2
#SBATCH --mem=2600M
#SBATCH --time=00:25:00
#SBATCH --output=gfs-run/lan-%j.log
set -uo pipefail
export GFS_LAN_BIG_MIB=${GFS_LAN_BIG_MIB:-128} GFS_LAN_SHARED_MIB=${GFS_LAN_SHARED_MIB:-64}
kit=${GFS_KIT:-$HOME/gfs}  # another folder of the same layout measures another build
cd "$kit"
run=~/gfs-run/${GFS_TAG:-run}-$SLURM_JOB_ID
reach="srun --nodelist={node} --nodes=1 --ntasks=1 --cpus-per-task=$SLURM_CPUS_PER_TASK --overlap $kit/confine.sh"
srun --nodes=1 --ntasks=1 --overlap "$kit/confine.sh" nproc
python3 -m tools.eval.lan --guildfsd "$kit/guildfsd" --hosts $(scontrol show hostnames "$SLURM_JOB_NODELIST") \
	--peers 12 --port $((20000 + SLURM_JOB_ID % 2000 * 16)) --reach "$reach" --shared "$run" \
	--scratch /tmp/gfs-lan-$USER-$SLURM_JOB_ID --out "$run.json" "$@" > "$run.out" 2> "$run.err"
rc=$?
# whatever happened, no backend and no data stay on the machines
srun --nodes=6 --ntasks=6 --ntasks-per-node=1 --overlap bash -c "pkill -u $USER -x guildfsd; rm -rf /tmp/gfs-lan-$USER-$SLURM_JOB_ID" 2>/dev/null
echo "lan rc $rc"
exit $rc
