"""the repair window against the guild's MTBF (L3, hw3 part 2), a model with no measurement: one
peer is lost, its bytes are sent again over `senders` uplinks, and the data is lost if enough
other holders of the same units fail inside that window
failures are taken as independent and exponential, which owners leaving are not, hence owner is a
failure domain and placement never puts two units of a segment under one owner"""

from __future__ import annotations

from tools.eval.models import HOUR_S, declustered_s, loss_after_failure, window_failure
from tools.eval.stats import Row

TB = 1e12
MBIT = 1e6
MTBF_H = 10_000  # hw3's per-server value, assumed for every scenario
SCHEMES = {"p_loss_2_copies": (2, 1), "p_loss_3_copies": (3, 1), "p_loss_erasure_4_2": (6, 4)}
# name: peers, bytes per peer, uplink, senders of the repair
SCENARIOS = {
    "§14 home, one uplink": (10, 4 * TB, 20 * MBIT, 1),
    "§14 home, declustered": (10, 4 * TB, 20 * MBIT, 9),
    "home, 100 peers, declustered": (100, 4 * TB, 20 * MBIT, 99),
    "data center (hw3 Q1)": (1000, 100 * TB, 1000 * MBIT, 999),
    "data center, throttled (hw3 Q2)": (1000, 100 * TB, 100 * MBIT, 999),
}


def _g(x: float) -> float:
    return float(f"{x:.3g}")


def _row(name: str, shape: tuple[int, float, float, int]) -> Row:
    peers, stored, uplink, senders = shape
    window = declustered_s(stored, uplink, senders)
    q = window_failure(window, MTBF_H)
    row: Row = {"scenario": name, "peers": peers, "TB_per_peer": stored / TB}
    row |= {"uplink_Mbps": uplink / MBIT, "senders": senders, "repair_h": _g(window / HOUR_S)}
    row |= {"guild_mtbf_h": _g(MTBF_H / peers), "q_one_peer": _g(q)}
    row |= {k: _g(loss_after_failure(n, k_, q)) for k, (n, k_) in SCHEMES.items()}
    row["p_any_second_failure"] = _g(1 - (1 - q) ** (peers - 1))
    return row


def repair_window(runs: int) -> list[Row]:
    """the table; `runs` is ignored, nothing is measured"""
    del runs
    return [_row(name, shape) for name, shape in SCENARIOS.items()]
