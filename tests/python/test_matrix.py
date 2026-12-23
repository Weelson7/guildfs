"""tests for tools/matrix/configurations.py: the matrix covers what it says it covers"""

from __future__ import annotations

import io
import itertools
import unittest

from tools.matrix.configurations import DIMENSIONS, SUBMITTED, configurations, pairwise
from tools.matrix.defects import known_defect
from tools.matrix.record import Recording, certified, kind, merged


class Matrix(unittest.TestCase):
    def test_every_pair_of_choices_of_two_modules_is_in_some_configuration(self) -> None:
        chosen = [modules for _, modules in configurations()]
        for (a, choices_a), (b, choices_b) in itertools.combinations(DIMENSIONS.items(), 2):
            for va, vb in itertools.product(choices_a, choices_b):
                self.assertTrue(any(c[a] == va and c[b] == vb for c in chosen), f"{a}={va} with {b}={vb}")

    def test_the_edges_come_first_and_no_configuration_twice(self) -> None:
        named = configurations()
        self.assertEqual([name for name, _ in named[:3]], ["submitted", "advanced", "baselines"])
        submitted = named[0][1]
        self.assertEqual({m: submitted[m] for m in SUBMITTED}, SUBMITTED)
        self.assertTrue(all(c[m] == DIMENSIONS[m][1] for m, c in ((m, named[2][1]) for m in DIMENSIONS)))
        distinct = {tuple(sorted(c.items())) for _, c in named}
        self.assertEqual(len(distinct), len(named))
        # pairwise needs far fewer than every combination
        self.assertLess(len(named), 2 ** len(DIMENSIONS) // 16)

    def test_pairwise_on_small_and_empty_inputs(self) -> None:
        self.assertEqual(pairwise({}), [])
        self.assertEqual(len(pairwise({"a": ("x", "y")})), 0)  # no pair with one module
        two = pairwise({"a": ("x", "y"), "b": ("p", "q")})
        self.assertEqual(len(two), 4)


class Outcomes(unittest.TestCase):
    """a property several tests certify keeps the worst outcome, and a skipped part's reason"""

    def test_the_worst_outcome_wins(self) -> None:
        self.assertEqual(merged("", "pass"), "pass")
        self.assertEqual(merged("pass", "fail"), "fail")
        self.assertEqual(merged("fail", "pass"), "fail")
        self.assertEqual(merged("xfail", "pass"), "xfail")
        self.assertEqual(merged("skip: a", "skip: b"), "skip: a")

    def test_a_pass_with_a_skipped_part_keeps_the_reason(self) -> None:
        self.assertEqual(merged("pass", "skip: why"), "pass, part skip: why")
        self.assertEqual(merged("skip: why", "pass"), "pass, part skip: why")
        self.assertEqual(kind("pass, part skip: why"), "pass")
        self.assertEqual(merged("pass, part skip: why", "fail"), "fail")

    def test_a_run_certifies_only_if_one_passed_and_none_failed(self) -> None:
        self.assertFalse(certified({}))
        self.assertFalse(certified({"D1": "skip: a", "D2": "skip: b"}))
        self.assertFalse(certified({"D1": "xfail: slow"}))
        self.assertFalse(certified({"D1": "pass", "D2": "fail"}))
        self.assertTrue(certified({"D1": "pass, part skip: a", "D2": "skip: b", "N4": "xfail: c"}))


class Recorded(unittest.TestCase):
    """what Recording writes for each kind of end of a test"""

    class Sample(unittest.TestCase):
        """tests the recording runs: a skip, a known defect, and a known defect that passed"""

        def test_x1_skipped(self) -> None:
            self.skipTest("not offered here")

        def test_x2_slow(self) -> None:
            with known_defect(True, "slow"):
                self.assertLess(30, 20)

        def test_x3_fixed(self) -> None:
            with known_defect(True, "slow"):
                self.assertLess(10, 20)

        def test_x4_strict(self) -> None:
            with known_defect(False, "slow"):
                self.assertLess(10, 20)

    def outcomes(self, *names: str) -> tuple[dict[str, str], bool]:
        suite = unittest.TestSuite(self.Sample(n) for n in names)
        result = Recording(io.StringIO(), False, 0)
        suite.run(result)
        return result.outcomes, result.wasSuccessful()

    def test_a_known_defect_is_an_xfail_with_its_numbers(self) -> None:
        outcomes, ok = self.outcomes("test_x2_slow")
        self.assertEqual(kind(outcomes["X2"]), "xfail")
        self.assertIn("slow: 30 not less than 20", outcomes["X2"])
        self.assertTrue(ok)

    def test_a_known_defect_that_passes_fails(self) -> None:
        outcomes, ok = self.outcomes("test_x3_fixed")
        self.assertEqual(outcomes["X3"], "fail: passed, though marked a known defect")
        self.assertFalse(ok)

    def test_skips_keep_their_reason_and_a_strict_check_passes(self) -> None:
        outcomes, ok = self.outcomes("test_x1_skipped", "test_x4_strict")
        self.assertEqual(outcomes, {"X1": "skip: not offered here", "X4": "pass"})
        self.assertTrue(ok)
        self.assertFalse(certified(self.outcomes("test_x1_skipped")[0]))


if __name__ == "__main__":
    unittest.main()
