"""tests for tools/check_budget.py"""

from __future__ import annotations

import unittest

from tools.check_budget import ROOT, _budgets, check, code_lines, configurations


class Budget(unittest.TestCase):
    def test_table_parses(self) -> None:
        text = "| Module | Budget |\n|---|---|\n| common | 500 |\n| app | 1,200 |\n"
        text += "stays under **7,800 lines** total"
        self.assertEqual(_budgets(text), ({"common": 500, "app": 1200}, 7800))

    def test_comments_and_blank_lines_are_not_code(self) -> None:
        text = "// header\n#pragma once\n\n  // note\nint x = 0;  // trailing\n"
        self.assertEqual(code_lines(text), 2)

    def test_an_os_module_counts_its_larger_implementation_only(self) -> None:
        report, _ = check()
        for module in ("file", "net"):
            base = ROOT / "core" / module
            counts = [
                sum(code_lines(p.read_text("utf-8")) for p in (base / impl).rglob("*.?pp"))
                for impl in ("posix", "windows")
            ]
            api = code_lines((base / "api.hpp").read_text("utf-8"))
            self.assertEqual(report[module]["used"], api + max(counts))

    def test_a_configuration_counts_one_implementation_and_what_it_needs(self) -> None:
        shared = {"common": 100, "placement": 10, "control": 20, "app": 999}
        impls = {
            "placement": {"gcrush": 50, "round_robin": 5},
            "control": {"quorum_store": 70, "local_store": 30},
        }
        sizes = configurations(shared, impls)
        self.assertEqual(sizes["largest"], 100 + 10 + 20 + 50 + 70 + 30)
        self.assertEqual(sizes["submitted"], sizes["largest"])  # guildfs.ini picks these two

    def test_repository_is_within_budget(self) -> None:
        _, errors = check()
        self.assertEqual(errors, [])


if __name__ == "__main__":
    unittest.main()
