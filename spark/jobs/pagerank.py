"""PageRank for spark-submit, as Spark's SparkPageRank example computes it: ROUNDS rounds over the
links of INPUT (lines `page target`), each page's rank saved under OUTPUT as lines `page<TAB>rank`;
INPUT and OUTPUT are any Hadoop URIs (file://, gfs://)

Usage: spark-submit [options] pagerank.py INPUT OUTPUT [ROUNDS]
"""

import sys
from operator import add

from pyspark import SparkContext


def main() -> None:
    source, target = sys.argv[1:3]
    rounds = int(sys.argv[3]) if len(sys.argv) > 3 else 10
    sc = SparkContext(appName="guildfs-pagerank")
    links = sc.textFile(source).map(lambda line: tuple(line.split()[:2])).distinct().groupByKey().cache()
    ranks = links.mapValues(lambda _: 1.0)
    for _ in range(rounds):
        sent = links.join(ranks).flatMap(lambda p: [(t, p[1][1] / len(p[1][0])) for t in p[1][0]])
        ranks = sent.reduceByKey(add).mapValues(lambda r: 0.15 + 0.85 * r)
    ranks.map(lambda pr: f"{pr[0]}\t{pr[1]!r}").saveAsTextFile(target)
    sc.stop()


if __name__ == "__main__":
    main()
