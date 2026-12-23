# Spark on GuildFS

`guildfs.spark.GuildFileSystem` is a Hadoop `FileSystem` for `gfs://` paths (`gfs:///dir/file` is
the guild's `dir/file`). It is a client of the backend's local interface (`docs/LocalInterface.md`)
and nothing else, so it works with any `guildfs.ini`. One file of Java 17 against Spark's Hadoop jars.

Build (writes `spark/build/guildfs-spark.jar`; `SPARK_HOME` defaults to `~/spark-4.2.0-bin-hadoop3`):

    SPARK_HOME=/opt/spark-4.2.0-bin-hadoop3 spark/build.sh

Run a job against the backend of a state directory (one that `guildfs start` runs):

    spark-submit --jars spark/build/guildfs-spark.jar \
      --conf spark.hadoop.fs.gfs.impl=guildfs.spark.GuildFileSystem \
      --conf spark.hadoop.fs.gfs.state=$HOME/.guildfs \
      spark/jobs/wordcount.py gfs:///books/all.txt gfs:///books/counts

- `fs.gfs.state`: the backend's state directory (`backend.port`, `backend.token`); else `$GUILDFS_STATE`.
- `fs.gfs.class`: the storage class of files Spark writes, `swarm` (default), `archive` or `critical`.

Through the mount instead, no jar: `guildfs_mount ... /mnt/guild`, then `file:///mnt/guild/...` paths.

What works: open with seek (ranged `read`s of 4 MiB read ahead, one connection per open file),
status, listing (a folder is a path prefix: it exists while a file lies under it), create (spooled
under `java.io.tmpdir`, put whole at close), delete, rename, and so Spark's output committer.
Matrix S4 runs WordCount on local files, the connector and the mount and compares the outputs;
`python -m tools.eval.spark` times WordCount and PageRank (`spark/jobs/`) the same three ways.

What does not, yet:
- rename copies each file through the client and deletes the old one: not atomic, and its cost is
  the bytes moved. A task that fails halfway through a commit can leave both copies.
- no append, no permissions, owners or times (all 0); an empty folder made by `mkdirs` does not exist.
- each open file holds a connection, and a backend takes 32 at once: past about 30 files open
  together (many executors on one machine) a connection is refused.
- a reader sees the version current at each 4 MiB read: a file replaced while it is read fails
  the read, it never mixes versions. A file is spooled whole on local disk before it is put.
- block locations are one block per segment, its hosts the peers holding a unit of it (the
  backend's `blocks`), but every peer of a guild on one machine has the same host: locality shows
  only on a cluster.
