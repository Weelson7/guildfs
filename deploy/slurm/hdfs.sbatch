#!/bin/bash
# the same cases as lan.sbatch on HDFS (tools/eval/hdfs.py): a name node and six data nodes started
# for this job alone from the cluster's /opt/hadoop-3.5.0, their data on each machine's /tmp, under
# the same limits (2 processors and 2.6 GB a machine, each step pinned by confine.sh) and with the
# same file sizes. Expects the kit of lan.sbatch in ~/gfs, with tools/eval/hdfs.py and HdfsBench.java.
# usage: sbatch --wait gfs/hdfs.sbatch
#SBATCH --job-name=gfs-hdfs
#SBATCH --nodes=6
#SBATCH --ntasks-per-node=1
#SBATCH --cpus-per-task=2
#SBATCH --mem=2600M
#SBATCH --time=00:25:00
#SBATCH --output=gfs-run/hdfs-%j.log
set -uo pipefail
export GFS_LAN_BIG_MIB=${GFS_LAN_BIG_MIB:-128} GFS_LAN_SHARED_MIB=${GFS_LAN_SHARED_MIB:-64}
cd ~/gfs
run=~/gfs-run/hdfs-$SLURM_JOB_ID
scratch=/tmp/gfs-hdfs-$USER-$SLURM_JOB_ID
reach="srun --nodelist={node} --nodes=1 --ntasks=1 --cpus-per-task=$SLURM_CPUS_PER_TASK --overlap $HOME/gfs/confine.sh"
python3 -m tools.eval.hdfs --hosts $(scontrol show hostnames "$SLURM_JOB_NODELIST") --reach "$reach" \
	--shared "$run" --scratch "$scratch" --port $((21000 + SLURM_JOB_ID % 2000 * 16)) \
	--out "$run.json" > "$run.out" 2> "$run.err"
rc=$?
# whatever happened, no daemon and no data of this job stay on the machines
srun --nodes=6 --ntasks=6 --ntasks-per-node=1 --overlap bash -c "pkill -u $USER -f 'hadoop.log.dir=$scratch'; rm -rf $scratch" 2>/dev/null
echo "hdfs rc $rc"
exit $rc
