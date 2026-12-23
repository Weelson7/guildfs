#!/bin/bash
# keeps a step on as many processors as Slurm allotted it, which this cluster does not enforce
cpus=$(python3 -c "import os; print(','.join(map(str, sorted(os.sched_getaffinity(0))[:int(os.environ.get('SLURM_CPUS_PER_TASK', '2'))])))")
exec taskset -c "$cpus" "$@"
