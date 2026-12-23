"""the models the measured tables are read against (L1, L3, L8; hw3): Amdahl's and Gustafson's
serial fractions, COST's crossing, the uplink bound, declustered repair, and the repair window
against the guild's MTBF with independent exponential failures"""

from __future__ import annotations

import math
from collections.abc import Sequence

HOUR_S = 3600.0


def amdahl_fraction(speedup: float, p: int) -> float:
    """the serial fraction f that Amdahl's law, S = 1 / (f + (1 - f) / p), gives for S at p"""
    if p <= 1:
        return math.nan
    return (1 / speedup - 1 / p) / (1 - 1 / p)


def gustafson_fraction(scaled_speedup: float, p: int) -> float:
    """the serial fraction f that Gustafson's law, S = p - f (p - 1), gives for S at p"""
    if p <= 1:
        return math.nan
    return (p - scaled_speedup) / (p - 1)


def crossing(rates: Sequence[tuple[int, float]], reference: float) -> int | None:
    """COST: the fewest clients whose rate reaches `reference`, or None in the measured range"""
    for p, rate in sorted(rates):
        if rate >= reference:
            return p
    return None


def shared_uplink(rate_bps: float, clients: int) -> float:
    """each client's share, in bytes per second, of one uplink all clients send through"""
    return rate_bps / 8 / clients


def declustered_s(lost_bytes: float, rate_bps: float, senders: int) -> float:
    """the time to send `lost_bytes` again when `senders` uplinks of `rate_bps` share the work
    evenly (hw3: every survivor sends at once)"""
    return lost_bytes * 8 / (rate_bps * senders)


def loss_after_failure(n: int, k: int, q: float) -> float:
    """the probability that data in n units, any k of which rebuild it, is lost once a holder
    failed: at least n - k of the other n - 1 holders fail too, each with probability q; replication
    with r copies is n = r, k = 1"""
    others = n - 1
    return sum(math.comb(others, j) * q**j * (1 - q) ** (others - j) for j in range(n - k, n))


def window_failure(window_s: float, mtbf_h: float) -> float:
    """the probability that one peer with an exponential lifetime of mean `mtbf_h` fails inside
    a window of `window_s`"""
    return 1 - math.exp(-window_s / (mtbf_h * HOUR_S))
