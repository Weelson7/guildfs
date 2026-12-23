"""known defects in the certification suite: a check that fails because of a defect already found
and written down is recorded as xfail, and the same check passing is a failure, so the mark goes.

A module of its own so the suite and the recorder (run as __main__) share one class of each.
"""

from __future__ import annotations

from collections.abc import Iterator
from contextlib import contextmanager


class KnownDefectError(AssertionError):
    """a check that fails because of a defect already found and written down"""


class FixedDefectError(AssertionError):
    """a check under known_defect that passed: the defect is gone, or the test misses it"""


@contextmanager
def known_defect(applies: bool, what: str, numbers: str = "") -> Iterator[None]:
    """runs the checks in the block; where `applies`, their failure is the known defect `what`
    (recorded as xfail with the failure's message) and their success is a failure. `numbers`
    goes into both messages."""
    if not applies:
        yield
        return
    measured = f" ({numbers})" if numbers else ""
    try:
        yield
    except AssertionError as e:
        raise KnownDefectError(f"{what}{measured}: {e}") from e
    raise FixedDefectError(f"passed, though marked a known defect: {what}{measured}")
