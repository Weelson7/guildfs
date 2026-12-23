"""runs the certification suite on one configuration and writes each property's outcome.

The outcome of a property is "pass", "fail", "xfail: <what>" (a known defect: a test marked
expectedFailure, or a check run under defects.known_defect) or "skip: <reason>" (what the
configuration cannot offer by nature). A test certifies the properties its name starts with
(test_f1_f2_... is F1 and F2). Writes {property: outcome} as JSON to OUT; exits 1 if a test failed
or if no test passed.

Usage: GFS_MATRIX='{...}' python -m tools.matrix.record OUT [-k PATTERN ...]
"""

from __future__ import annotations

import argparse
import json
import re
import sys
import time
import unittest
from collections.abc import Iterator
from pathlib import Path
from types import TracebackType
from typing import Any

from tools.matrix.defects import FixedDefectError, KnownDefectError

PROPERTY = re.compile(r"[a-z]\d+")
Failure = tuple[type[BaseException], BaseException, TracebackType] | tuple[None, None, None]


def properties(test_id: str) -> list[str]:
    """the property ids a test certifies, from its name"""
    words = test_id.rsplit(".", 1)[-1].removeprefix("test_").split("_")
    ids = []
    for word in words:
        if not PROPERTY.fullmatch(word):
            break
        ids.append(word.upper())
    return ids


SEVERITY = ("fail", "xfail", "pass", "skip")  # the worst first


def merged(before: str, outcome: str) -> str:
    """one outcome for a property several tests certify: the worst; a pass with a skipped part
    keeps the part's reason"""
    if not before:
        return outcome
    if sorted((kind(before), kind(outcome))) == ["pass", "skip"]:
        return "pass, part " + (before if kind(before) == "skip" else outcome)
    worse = SEVERITY.index(kind(before)) <= SEVERITY.index(kind(outcome))
    return before if worse else outcome


def kind(outcome: str) -> str:
    """pass, fail, xfail or skip"""
    return outcome.split(":", 1)[0].split(",", 1)[0]


def certified(outcomes: dict[str, str]) -> bool:
    """whether a run certifies anything: no property failed and at least one passed"""
    kinds = [kind(o) for o in outcomes.values()]
    return "fail" not in kinds and "pass" in kinds


class Recording(unittest.TextTestResult):
    """a result that also keeps each property's outcome"""

    def __init__(self, stream: Any, descriptions: bool, verbosity: int) -> None:
        super().__init__(stream, descriptions, verbosity)
        self.outcomes: dict[str, str] = {}
        self.seconds: dict[str, float] = {}  # each test's, to choose the quick properties
        self._started = 0.0

    def startTest(self, test: unittest.TestCase) -> None:  # noqa: N802
        super().startTest(test)
        self._started = time.monotonic()

    def stopTest(self, test: unittest.TestCase) -> None:  # noqa: N802
        super().stopTest(test)
        self.seconds[test.id()] = round(time.monotonic() - self._started, 1)

    def _mark(self, test: unittest.TestCase, outcome: str) -> None:
        for p in properties(test.id()):
            self.outcomes[p] = merged(self.outcomes.get(p, ""), outcome)

    def addSuccess(self, test: unittest.TestCase) -> None:  # noqa: N802
        super().addSuccess(test)
        self._mark(test, "pass")

    def addFailure(self, test: unittest.TestCase, err: Failure) -> None:  # noqa: N802
        if isinstance(err[1], KnownDefectError):
            self.addExpectedFailure(test, err)
            return
        super().addFailure(test, err)
        fixed = isinstance(err[1], FixedDefectError)
        self._mark(test, "fail: passed, though marked a known defect" if fixed else "fail")

    def addError(self, test: unittest.TestCase, err: Failure) -> None:  # noqa: N802
        super().addError(test, err)
        self._mark(test, "fail")

    def addSkip(self, test: unittest.TestCase, reason: str) -> None:  # noqa: N802
        super().addSkip(test, reason)
        self._mark(test, f"skip: {reason}")

    def addExpectedFailure(self, test: unittest.TestCase, err: Failure) -> None:  # noqa: N802
        super().addExpectedFailure(test, err)
        what = str(err[1]).splitlines()[0] if isinstance(err[1], KnownDefectError) else ""
        self._mark(test, f"xfail: {what}" if what else "xfail")

    def addUnexpectedSuccess(self, test: unittest.TestCase) -> None:  # noqa: N802
        super().addUnexpectedSuccess(test)
        self._mark(test, "fail: passed, though marked a known defect")


def tests(suite: unittest.TestSuite) -> Iterator[unittest.TestCase]:
    for t in suite:
        if isinstance(t, unittest.TestSuite):
            yield from tests(t)
        else:
            yield t


def record(out: Path, patterns: list[str]) -> bool:
    """runs the suite, or the tests matching `patterns`; whether no test failed and one passed"""
    loader = unittest.TestLoader()
    loader.testNamePatterns = [f"*{p}*" for p in patterns] or None
    suite = loader.loadTestsFromName("tools.matrix.suite")
    ids = [t.id() for t in tests(suite)]  # a run empties the suite
    runner = unittest.TextTestRunner(stream=sys.stderr, verbosity=2, resultclass=Recording)
    result = runner.run(suite)
    assert isinstance(result, Recording)
    outcomes = result.outcomes
    for p in (p for i in ids for p in properties(i)):  # a test its class could not set up for
        outcomes.setdefault(p, "fail: not run")
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(outcomes, indent=1, sort_keys=True) + "\n", "utf-8")
    times = out.with_suffix(".seconds.json")
    times.write_text(json.dumps(result.seconds, indent=1, sort_keys=True) + "\n", "utf-8")
    if not any(kind(o) == "pass" for o in outcomes.values()):
        print("no test passed: this run certifies nothing", file=sys.stderr)
    return result.wasSuccessful() and certified(outcomes)


def main() -> None:
    parser = argparse.ArgumentParser(prog="tools.matrix.record")
    parser.add_argument("out", type=Path)
    parser.add_argument("-k", dest="patterns", action="append", default=[])
    args = parser.parse_args()
    sys.exit(0 if record(args.out, args.patterns) else 1)


if __name__ == "__main__":
    main()
