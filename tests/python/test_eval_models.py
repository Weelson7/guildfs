"""the models of tools/eval: Amdahl's and Gustafson's serial fractions, COST's crossing,
declustered repair and the repair window against MTBF, on values worked by hand"""

from __future__ import annotations

import math
import unittest

from tools.eval.durability import repair_window
from tools.eval.models import (
    amdahl_fraction,
    crossing,
    declustered_s,
    gustafson_fraction,
    loss_after_failure,
    shared_uplink,
    window_failure,
)


class Scaling(unittest.TestCase):
    def test_amdahl_ideal_and_serial(self) -> None:
        self.assertAlmostEqual(amdahl_fraction(4.0, 4), 0.0)
        self.assertAlmostEqual(amdahl_fraction(1.0, 4), 1.0)

    def test_amdahl_inverts_the_law(self) -> None:
        f, p = 0.1, 8
        self.assertAlmostEqual(amdahl_fraction(1 / (f + (1 - f) / p), p), f)

    def test_gustafson_inverts_the_law(self) -> None:
        f, p = 0.25, 16
        self.assertAlmostEqual(gustafson_fraction(p - f * (p - 1), p), f)

    def test_one_client_has_no_fraction(self) -> None:
        self.assertTrue(math.isnan(amdahl_fraction(1.0, 1)))
        self.assertTrue(math.isnan(gustafson_fraction(1.0, 1)))


class Cost(unittest.TestCase):
    RATES = ((4, 300.0), (1, 80.0), (2, 150.0))

    def test_fewest_clients_that_reach(self) -> None:
        self.assertEqual(crossing(self.RATES, 150.0), 2)
        self.assertEqual(crossing(self.RATES, 200.0), 4)
        self.assertEqual(crossing(self.RATES, 10.0), 1)

    def test_never_in_range(self) -> None:
        self.assertIsNone(crossing(self.RATES, 1000.0))
        self.assertIsNone(crossing([], 1.0))


class Network(unittest.TestCase):
    def test_uplink_share(self) -> None:
        self.assertAlmostEqual(shared_uplink(20e6, 4), 625_000)

    def test_hw3_declustered_recovery(self) -> None:
        # hw3 part 2 Q1: 100 TB over 999 uplinks of 1 Gbps, about 801 s
        self.assertAlmostEqual(declustered_s(100e12, 1e9, 999), 800.8, places=1)

    def test_section_14_one_uplink(self) -> None:
        days = declustered_s(4e12, 20e6, 1) / 86_400
        self.assertAlmostEqual(days, 18.5, places=1)


class Durability(unittest.TestCase):
    def test_replication_needs_every_other_copy(self) -> None:
        q = 0.1
        self.assertAlmostEqual(loss_after_failure(2, 1, q), q)
        self.assertAlmostEqual(loss_after_failure(3, 1, q), q * q)

    def test_erasure_4_2_loses_two_of_five(self) -> None:
        q = 0.1
        expected = 1 - (1 - q) ** 5 - 5 * q * (1 - q) ** 4
        self.assertAlmostEqual(loss_after_failure(6, 4, q), expected)

    def test_window_failure(self) -> None:
        self.assertAlmostEqual(window_failure(0.0, 10.0), 0.0)
        self.assertAlmostEqual(window_failure(36_000.0, 10.0), 1 - math.exp(-1))

    def test_table_orders_the_schemes(self) -> None:
        for row in repair_window(1):
            self.assertGreaterEqual(row["p_loss_2_copies"], row["p_loss_3_copies"])
            self.assertGreaterEqual(row["p_loss_2_copies"], row["p_loss_erasure_4_2"])
        home = repair_window(1)[0]
        self.assertEqual(home["repair_h"], 444.0)  # 4 TB over 20 Mbps: 18.5 days


if __name__ == "__main__":
    unittest.main()
