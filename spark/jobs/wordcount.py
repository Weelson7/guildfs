"""WordCount for spark-submit: each word of INPUT and how often it occurs, saved under OUTPUT as
lines of `word<TAB>count`; INPUT and OUTPUT are any Hadoop URIs (file://, gfs://)

Usage: spark-submit [options] wordcount.py INPUT OUTPUT
"""

import sys
from operator import add

from pyspark import SparkContext


def main() -> None:
    source, target = sys.argv[1:3]
    sc = SparkContext(appName="guildfs-wordcount")
    counts = sc.textFile(source).flatMap(str.split).map(lambda w: (w, 1)).reduceByKey(add)
    counts.map(lambda wc: f"{wc[0]}\t{wc[1]}").saveAsTextFile(target)
    sc.stop()


if __name__ == "__main__":
    main()
