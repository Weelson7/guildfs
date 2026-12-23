"""tests for tools/coverage.py, on synthetic gcov JSON"""

from __future__ import annotations

import unittest
from collections import defaultdict
from typing import Any

from tools.coverage import (
    NEVER_RETURNS,
    ROOT,
    FileCoverage,
    exclude,
    merge,
    passed,
    summarize,
    unmeasured,
)

SOURCE = "core/engine/example.cpp"


def entry(lines: list[tuple[int, int, list[int]]], functions: list[tuple[str, int]]) -> Any:
    """gcov JSON for SOURCE: lines as (number, count, branch counts), functions as (name, count)"""
    return {
        "file": str(ROOT / SOURCE),
        "lines": [
            {
                "line_number": n,
                "count": count,
                "branches": [{"count": b, "throw": False} for b in branches] + [{"count": 0, "throw": True}],
            }
            for n, count, branches in lines
        ],
        "functions": [
            {"demangled_name": name, "execution_count": c, "start_line": 1, "end_line": 3}
            for name, c in functions
        ],
    }


class Merge(unittest.TestCase):
    def test_any_translation_unit_covers_a_line(self) -> None:
        report: dict[str, FileCoverage] = defaultdict(FileCoverage)
        merge(report, entry([(1, 0, [0, 0]), (2, 0, [])], [("f()", 0)]))
        merge(report, entry([(1, 3, [1, 0]), (2, 0, [])], [("f()", 2)]))
        cov = report[SOURCE]
        self.assertEqual(cov.lines, {1: True, 2: False})
        self.assertEqual(cov.branches, {(1, 0): True, (1, 1): False})
        self.assertEqual(cov.functions, {"f()": True})

    def test_only_production_functions_must_run(self) -> None:
        report: dict[str, FileCoverage] = defaultdict(FileCoverage)
        merge(report, entry([(1, 1, [])], [("tests_only<int>()", 0)]), production=False)
        merge(report, entry([(1, 1, [])], [("used()", 0)]), production=True)
        merge(report, entry([(1, 1, [])], [("used()", 3)]), production=False)
        summary = summarize(dict(report))
        self.assertEqual(summary["unrun_functions"], [])
        self.assertEqual(report[SOURCE].required, {"used()"})

    def test_sources_outside_core_and_app_are_ignored(self) -> None:
        report: dict[str, FileCoverage] = defaultdict(FileCoverage)
        outside = entry([(1, 0, [])], [])
        outside["file"] = str(ROOT / "tests" / "main.cpp")
        merge(report, outside)
        outside["file"] = "/usr/include/c++/13/vector"
        merge(report, outside)
        self.assertEqual(dict(report), {})

    def test_functions_that_never_return_are_left_out_with_their_lines(self) -> None:
        report: dict[str, FileCoverage] = defaultdict(FileCoverage)
        (never,) = NEVER_RETURNS
        merge(report, entry([(2, 0, [])], [(never, 0)]))
        cov = report[SOURCE]
        exclude(cov, ["void f() {", "  abort();", "}"])
        self.assertEqual(cov.functions, {})
        self.assertEqual(cov.lines, {})


class Exclude(unittest.TestCase):
    def test_closing_braces_and_assertion_branches(self) -> None:
        cov = FileCoverage(
            lines={1: True, 2: True, 3: False, 4: False},
            branches={(2, 0): True, (2, 1): False, (4, 0): False},
        )
        text = ["int f(bool ok) {", '  GFS_ASSERT(ok, "x");', "}  // end", "  };"]
        exclude(cov, text)
        self.assertEqual(cov.lines, {1: True, 2: True})
        self.assertEqual(cov.branches, {})

    def test_an_early_return_that_never_returned_is_an_uncovered_line(self) -> None:
        cov = FileCoverage(
            lines={1: True, 2: True, 3: True},
            branches={(1, 0): True, (1, 1): False, (2, 0): True, (2, 1): True, (3, 0): False},
        )
        exclude(cov, ["  GFS_TRY(saved);", "  GFS_TRY(read);", "  if (x) {"])
        self.assertEqual(cov.lines, {1: False, 2: True, 3: True})


class Thresholds(unittest.TestCase):
    def test_summary_and_verdict(self) -> None:
        full = FileCoverage(
            lines={1: True},
            branches={(1, 0): True},
            functions={"f()": True},
            required={"f()"},
        )
        self.assertTrue(passed(summarize({SOURCE: full})))
        gap = FileCoverage(lines={1: True, 2: False}, functions={"f()": True}, required={"f()"})
        summary = summarize({SOURCE: gap})
        self.assertEqual(summary["line_percent"], 50.0)
        self.assertEqual(summary["files"][SOURCE]["uncovered_lines"], [2])
        self.assertFalse(passed(summary))
        unrun = FileCoverage(lines={1: True}, functions={"g()": False}, required={"g()"})
        self.assertEqual(summarize({SOURCE: unrun})["unrun_functions"], [f"{SOURCE}: g()"])
        self.assertFalse(passed(summarize({SOURCE: unrun})))

    def test_exact_counts_and_unmeasured_sources(self) -> None:
        # one line in 30,000 missed rounds to 100.0% but still fails
        almost = FileCoverage(lines={n: n > 1 for n in range(1, 30_001)})
        summary = summarize({SOURCE: almost})
        self.assertEqual(summary["line_percent"], 100.0)
        self.assertFalse(passed(summary))
        full = FileCoverage(lines={1: True})
        self.assertFalse(passed(summarize({SOURCE: full}, ["core/engine/unlinked.cpp"])))
        self.assertIn("core/engine/standard/versions.cpp", unmeasured({}))
        self.assertIn("core/file/posix/file.cpp", unmeasured({}))
        self.assertNotIn("core/file/windows/file.cpp", unmeasured({}))
        self.assertNotIn(SOURCE, unmeasured({SOURCE: full}))


if __name__ == "__main__":
    unittest.main()
