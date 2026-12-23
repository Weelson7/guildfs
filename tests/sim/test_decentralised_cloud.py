"""a decentralised cloud of friends (Tahoe, Storj): an administrator makes the guild's keys, each
member runs with its own identity file, keepers sit in different regions, Critical files need
two approvers to delete, and a member who leaves is revoked (Architecture §6, §11.3)"""

from __future__ import annotations

import unittest

from tests.sim.harness import Guild, Peer, Shape, built, payload

PEERS = [
    Peer("home-nas", region=0),
    Peer("office", region=1),
    Peer("parents", region=2),
    Peer("vps", region=3),
]
USERS = [("alice", "approver"), ("bob", "approver"), ("carol", "user")]
SETTINGS = {"redundancy": {"critical_replicas": 3}, "repair": {"scan_seconds": 1}}


class DecentralisedCloud(unittest.TestCase):
    def setUp(self) -> None:
        if not built():
            self.skipTest("the gcc preset has not been built")
        self.g = Guild(self, Shape(peers=PEERS, users=USERS, keyed=True, setup=SETTINGS))

    def test_a_critical_file_needs_two_approvers_to_go_and_can_come_back(self) -> None:
        g = self.g
        will = payload(40_000, seed=4)
        g.put(will, "family/will.pdf", "critical", member="carol", state="carol")
        self.assertIn("only an approver", g.error("rm", "family/will.pdf", member="carol"))
        first = g.cli("rm", "family/will.pdf", member="alice", state="alice")
        self.assertEqual((first["deleted"], first["approvals"], first["required"]), (False, 1, 2))
        self.assertEqual(g.get("family/will.pdf", member="carol", state="carol"), will)
        self.assertTrue(g.cli("rm", "family/will.pdf", member="bob", state="bob")["deleted"])
        self.assertIn(
            "deleted",
            g.error("get", "family/will.pdf", str(g.local("x")), member="carol", state="carol"),
        )
        g.cli("restore", "family/will.pdf", member="alice", state="alice")
        self.assertEqual(g.get("family/will.pdf", member="carol", state="carol"), will)
        self.assertEqual(g.health("family/", member="bob", state="bob"), {"family/will.pdf": "protected"})

    def test_a_revoked_member_is_shut_out_and_what_it_wrote_before_stays(self) -> None:
        g = self.g
        g.put(b"from carol", "shared/plan.txt", member="carol", state="carol")
        self.assertEqual(g.cli("revoke", "carol")["revoked"], "carol")
        g.wait_until(
            lambda: g.run("ls", member="carol", state="carol-later").returncode != 0,
            "every keeper to refuse carol",
        )
        self.assertIn("revoked", g.error("ls", member="carol", state="carol-later"))
        # a keeper that restarts still refuses her: it keeps the revocations on disk
        g.stop("home-nas")
        g.restart("home-nas")
        self.assertIn("revoked", g.error("ls", member="carol", state="carol-elsewhere"))
        # what she wrote before the revocation still counts: revoking a member loses no file
        self.assertEqual(g.get("shared/plan.txt", member="alice", state="alice"), b"from carol")
        # her key turns out to have been stolen from the start: nothing it signed is trusted
        self.assertEqual(g.cli("revoke", "carol", "--at", "start")["at_us"], 0)
        plan = ("get", "shared/plan.txt", str(g.local("y")))
        g.wait_until(
            lambda: g.run(*plan, member="alice", state="alice").returncode != 0,
            "alice's backend to read the earlier revocation",
        )
        self.assertIn("none decodes", g.error(*plan, member="alice", state="alice"))
        g.put(b"from alice", "shared/plan.txt", member="alice", state="alice")
        self.assertEqual(g.get("shared/plan.txt", member="bob", state="bob"), b"from alice")

    def test_only_listed_members_and_the_root_get_in(self) -> None:
        g = self.g
        g.invite("stranger", "user")  # issued by the root, but not in guild.toml
        self.assertIn("no member", g.error("ls", member="stranger"))
        refused = g.error("revoke", "carol", member="alice", state="alice")
        self.assertIn("only a founder revokes", refused)


if __name__ == "__main__":
    unittest.main()
