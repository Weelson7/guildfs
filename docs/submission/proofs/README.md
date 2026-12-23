# Proofs

Screenshots of every frontend on a mock guild on one machine: six keepers, erasure coding 4 + 2,
run from this package's binaries. Then the course homeworks run on the guild.

| File | What it shows |
|---|---|
| `cli.png` | the command line: peers, files by class, history, get, snapshots |
| `tui-guild.png`, `tui-files.png`, `tui-graph.png`, `tui-keys.png` | the terminal UI: peers, files with their health, who holds what, every key |
| `files-ops.png` | put, delete, restore, rename and sync of a folder |
| `repair.png` | the quickstart: a file written, a keeper killed, the file read, at risk, then protected again |
| `mount.png` | the guild as a folder through `guildfs_mount`, a copy compared byte for byte |
| `spark.png` | Spark WordCount reading and writing `gfs://` through the connector |
| `windows.png` | `guildfsd.exe` and the command on Windows, a file written and read back |

## Course homeworks on GuildFS

The homework programs, unchanged, on small generated inputs, once on the local file system
(`/dev/shm`) and once on the guild; one run each, seconds, the program's start included.

| Homework | Way to GuildFS | Local | GuildFS | Output |
|---|---|---|---|---|
| hw5 WordCount, 25 MB | Spark, `gfs://` connector | 6.8 | 6.8 | identical |
| hw5 PageRank, 8,000 edges, 50 iterations | Spark, `gfs://` connector | 15.5 | 16.6 | identical |
| hw4 OutDegree then TopK | Hadoop MapReduce (local runner), `gfs://` | 4.0 | 3.1 | identical |
| hw1 PageRank in OpenMP, 15 MB graph | C++, FUSE mount | 0.1 | 0.2 | identical |
| hw7 graph partitioning, 24 MB of edges, 16 output files | C++, FUSE mount | 0.4 | 0.9 | identical |

- Jobs bound by computation take the same time on both.
- hw7 reads and writes the most per second of computation, so it pays most: encryption, the
  code and six keepers against memory.
- Differences of about a second, as in hw4, are within one run's noise.
- The homeworks that used HDFS are compared with the local file system: no HDFS is installed on
  this machine. GuildFS and HDFS are compared on the cluster in the report.
- Not run: hw2 and hw11 read no files; hw8 (GridGraph), hw9 (its dataset is on the cluster) and
  hw10 (Spark streaming from HDFS) were not run.
