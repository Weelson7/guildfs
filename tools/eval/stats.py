"""summaries shared by every experiment"""

from __future__ import annotations

import os
import statistics
from collections.abc import Iterable
from typing import Any

RUNS = 5

Row = dict[str, Any]


def summary(values: Iterable[float]) -> dict[str, float]:
    """the median, the range and the number of runs of one measure"""
    s = sorted(values)
    return {"median": statistics.median(s), "min": s[0], "max": s[-1], "runs": len(s)}


def summarise(samples: list[Row], keys: tuple[str, ...]) -> list[Row]:
    """rows grouped by `keys`; every other numeric field becomes its summary over the group"""
    groups: dict[tuple[Any, ...], list[Row]] = {}
    for s in samples:
        groups.setdefault(tuple(s.get(k) for k in keys), []).append(s)
    out: list[Row] = []
    for key, rows in groups.items():
        row: Row = dict(zip(keys, key, strict=True))
        numeric = {f for r in rows for f, v in r.items() if f not in keys and _number(v)}
        for f in sorted(numeric):
            row[f] = summary(float(r[f]) for r in rows if f in r)
        out.append(row)
    return out


def _number(v: object) -> bool:
    return isinstance(v, int | float) and not isinstance(v, bool)


def small() -> bool:
    """whether run_all was given --small: sizes that only prove an experiment works"""
    return os.environ.get("GFS_EVAL_SMALL") == "1"


def sized(full: int, quick: int) -> int:
    """`full`, or `quick` under --small"""
    return quick if small() else full
