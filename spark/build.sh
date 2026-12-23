#!/usr/bin/env bash
# builds spark/build/guildfs-spark.jar against the Hadoop client jars of a Spark distribution
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
spark="${SPARK_HOME:-$HOME/spark-4.2.0-bin-hadoop3}"
api="$(ls "$spark"/jars/hadoop-client-api-*.jar | head -n 1)"
rm -rf "$here/build/classes"
mkdir -p "$here/build/classes"
javac --release 17 -Xlint:all -Xlint:-options -cp "$api" -d "$here/build/classes" "$here"/src/guildfs/spark/*.java
jar --create --file "$here/build/guildfs-spark.jar" -C "$here/build/classes" .
echo "$here/build/guildfs-spark.jar"
