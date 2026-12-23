"""rates of the live views over a sliding window (lecture 9, stream processing): a transfer is a
stream of samples (time, bytes moved so far), taken at a fixed interval into a bounded deque, and its
rate is what moved in the last `width` seconds, so a stalled transfer drops to 0 within one window
instead of keeping its average
"""

from __future__ import annotations

from collections.abc import Sequence

Sample = tuple[float, int]


# bytes per second over the samples taken in the last `width` seconds before `now`
def window_rate(samples: Sequence[Sample], now: float, width: float) -> float:
    inside = [s for s in samples if now - width <= s[0] <= now]
    if len(inside) < 2 or inside[-1][0] <= inside[0][0]:
        return 0.0
    return (inside[-1][1] - inside[0][1]) / (inside[-1][0] - inside[0][0])


# seconds left at `rate`, None when nothing moves or the size is unknown
def time_left(size: int | None, done: int, rate: float) -> float | None:
    if size is None or rate <= 0:
        return None
    return max(size - done, 0) / rate


# a byte count for people: 1.5 MiB
def human(n: float) -> str:
    if abs(n) < 1024:
        return f"{n:.0f} B"
    for unit in ("KiB", "MiB", "GiB"):
        n /= 1024
        if abs(n) < 1024:
            return f"{n:.1f} {unit}"
    return f"{n / 1024:.1f} TiB"


# a duration for people: 42 s, 3 min 5 s, 2 h 10 min
def duration(s: float | None) -> str:
    if s is None:
        return "unknown"
    if s < 60:
        return f"{s:.0f} s"
    if s < 3600:
        return f"{s // 60:.0f} min {s % 60:.0f} s"
    return f"{s // 3600:.0f} h {s % 3600 // 60:.0f} min"
