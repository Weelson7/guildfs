"""a guild with a charter, end to end (Architecture 0.1, §6.3 to §6.5): three founders seal its rules,
any of them invites and revokes, the charter holds whatever a machine's guildfs.ini says, a keeper
is retired without losing a file, and only a quorum of founders changes the charter"""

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
SETTINGS = {
    "redundancy": {"critical_replicas": 3},
    "deletion": {"critical_approvals": 2},
    "repair": {"scan_seconds": 1},
}


class CharteredGuild(unittest.TestCase):
    def setUp(self) -> None:
        if not built():
            self.skipTest("the gcc preset has not been built")
        self.g = Guild(self, Shape(peers=PEERS, users=USERS, keyed=True, founders=3, setup=SETTINGS))

    def test_any_founder_invites_and_revokes_and_no_file_is_lost(self) -> None:
        g = self.g
        g.put(b"from carol", "shared/plan.txt", member="carol", state="carol")
        # a member the second founder invited reads what a member of the first wrote
        g.add_user("dan", "user", by="founder2")
        self.assertEqual(g.get("shared/plan.txt", member="dan", state="dan"), b"from carol")
        # the third founder revokes carol, whom the root invited
        revoked = g.cli("revoke", "carol", member="founder3", state="f3")
        self.assertEqual(revoked, {"revoked": "carol"})
        g.wait_until(
            lambda: g.run("ls", member="carol", state="carol-later").returncode != 0,
            "every keeper to refuse carol",
        )
        self.assertIn("revoked", g.error("ls", member="carol", state="carol-later"))
        self.assertEqual(g.get("shared/plan.txt", member="dan", state="dan"), b"from carol")
        # a member revokes nobody, and no founder is revoked: a new charter leaves one out
        self.assertIn("only a founder", g.error("revoke", "bob", member="alice", state="alice"))
        gone = g.error("revoke", g.keys["founder2"], member="founder3", state="f3")
        self.assertIn("cannot be revoked", gone)

    def test_a_machine_that_asks_for_other_rules_than_the_charters_is_refused(self) -> None:
        g = self.g
        # carol's machine asks for one copy of an Archive file: the charter says three
        own = g.setup_with("own", redundancy={"archive_replicas": 1})
        _, said = g.start_on(own, "carol", "state-own")
        self.assertIn(
            "charter 1 rules [redundancy] replicas otherwise than this machine's guildfs.ini", said["error"]
        )
        fewer = g.setup_with("fewer", deletion={"critical_approvals": 1})
        _, said = g.start_on(fewer, "alice", "state-fewer")
        self.assertIn("charter 1 rules [deletion] critical_approvals otherwise", said["error"])
        # a setup that says nothing of the guild's rules runs on the charter's
        (g.dir / "bare.ini").write_text("[repair]\nscan_seconds = 1\n")
        base, started = g.start_on(g.dir / "bare.ini", "carol", "state-bare")
        self.assertNotIn("error", started)
        local = g.local("ruled", payload(20_000, seed=5))
        for storage_class in ("archive", "critical"):
            put = g.raw(*base, "put", str(local), f"docs/{storage_class}.bin", "--class", storage_class)
            self.assertEqual(put.returncode, 0, put.stdout)
            self.assertEqual(len(g.holders(f"docs/{storage_class}.bin")), 3, storage_class)
        mine, started = g.start_on(g.dir / "bare.ini", "alice", "state-bare-alice")
        self.assertNotIn("error", started)
        first = g.loads(g.raw(*mine, "rm", "docs/critical.bin"))
        self.assertEqual((first["deleted"], first["approvals"], first["required"]), (False, 1, 2))

    def test_a_charter_needs_a_quorum_of_seals_and_a_change_needs_new_ones(self) -> None:
        g = self.g
        sealed = (g.dir / "guild.toml").read_text()
        # one seal of the two it needs
        (g.dir / "one.toml").write_text(sealed[: sealed.rindex("[[seal]]")])
        _, said = g.start_on(g.setup_with("one", g.dir / "one.toml"), "alice", "state-one")
        self.assertIn("charter 1 is sealed by 1 of the 2 founders it needs", said["error"])
        # a rule changed after the founders sealed: their seals are over another charter
        self.assertIn("critical_approvals = 2", sealed)
        (g.dir / "edited.toml").write_text(sealed.replace("critical_approvals = 2", "critical_approvals = 1"))
        edited = g.setup_with("edited", g.dir / "edited.toml", deletion={"critical_approvals": 1})
        _, said = g.start_on(edited, "alice", "state-edited")
        self.assertIn("charter 1 is sealed by 0 of the 2 founders it needs", said["error"])
        # a charter that promises more units of a segment than there are keepers of distinct owners
        self.assertIn("erasure_parity = 1", sealed)
        (g.dir / "unsound.toml").write_text(sealed.replace("erasure_parity = 1", "erasure_parity = 3"))
        unsound = g.setup_with("unsound", g.dir / "unsound.toml", redundancy={"erasure_parity": 3})
        _, said = g.start_on(unsound, "alice", "state-unsound")
        self.assertIn("charter 1 ", said["error"])
        self.assertNotIn("sealed by", said["error"])

    def test_only_a_quorum_of_founders_changes_the_charter(self) -> None:
        g = self.g
        g.put(b"kept", "docs/kept.txt", member="alice", state="alice")
        # charter 2 asks one approval for a Critical deletion, not two; one founder seals it alone
        second = g.dir / "second.toml"
        second.write_text(g.guild_toml(2, critical_approvals=1))
        g.seal("founder2", second)
        setup = g.setup_with("second", second, deletion={"critical_approvals": 1})
        _, said = g.start_on(setup, "bob", "state-bob-early")
        self.assertIn("charter 2 is sealed by 1 of the 2 founders it needs", said["error"])
        # a second founder seals it: a member that held charter 1 takes it at its restart
        g.seal("founder3", second)
        base, started = g.start_on(setup, "bob", "state-bob")
        self.assertNotIn("error", started)
        listed = g.raw(*base, "ls", "docs/")
        self.assertEqual(listed.returncode, 0, listed.stdout)
        # and never goes back: charter 1 is older than the one it accepted
        self.assertEqual(g.raw(*base, "stop").returncode, 0)
        back = ["--setup", str(g.dir / "guildfs.ini"), "--state", str(g.dir / "state-bob")]
        again = g.raw(*back, "--identity", str(g.identity("bob")), "start")
        self.addCleanup(g.raw, *back, "stop")
        self.assertIn("charter 1 is older than the charter 2 this member accepted", g.loads(again)["error"])
        # a charter that skips a version follows nothing, for a member that accepted charter 1
        third = g.dir / "third.toml"
        third.write_text(g.guild_toml(3, critical_approvals=1))
        for founder in ("root", "founder2"):
            g.seal(founder, third)
        first, started = g.start_on(g.dir / "guildfs.ini", "alice", "state-alice-own")
        self.assertNotIn("error", started)
        self.assertEqual(g.raw(*first, "stop").returncode, 0)
        newest = g.setup_with("third", third, deletion={"critical_approvals": 1})
        _, said = g.start_on(newest, "alice", "state-alice-own")
        self.assertIn("charter 3 does not follow charter 1", said["error"])
        # a member that joins now holds no charter yet, and takes the one its guild file is sealed with
        _, joined = g.start_on(newest, "alice", "state-alice-new")
        self.assertNotIn("error", joined)

    def test_members_learn_from_the_keepers_that_a_charter_was_sealed(self) -> None:
        g = self.g
        g.cli("ls", member="alice", state="alice")  # alice's backend runs charter 1
        second = g.dir / "second.toml"
        second.write_text(g.guild_toml(2, critical_approvals=1))
        for founder in ("root", "founder3"):
            g.seal(founder, second)
        # a keeper restarts with charter 2 and publishes it; the others go on with charter 1
        g.stop("vps")
        with_second = g.setup_with("second", second, deletion={"critical_approvals": 1})
        g.start_with("vps", with_second)
        g.wait_until(g.all_reachable, "vps to answer again")
        log = g.dir / "state-alice-alice" / "backend.log"
        told = "the guild sealed charter 2; this member runs charter 1 until it is restarted with it"
        g.wait_until(
            lambda: g.run("ls", member="alice", state="alice").returncode == 0 and told in log.read_text(),
            "alice's backend to say a charter was sealed",
        )
        # until it is restarted alice's backend keeps charter 1 and writes the records on both
        # charters' keepers: a member started on charter 2 reads what she writes, and she reads it
        g.put(b"written under charter 1", "docs/during.txt", member="alice", state="alice")
        bob, started = g.start_on(with_second, "bob", "state-bob-second")
        self.assertNotIn("error", started)
        out = g.local("during-out")
        self.assertEqual(g.raw(*bob, "get", "docs/during.txt", str(out)).returncode, 0)
        self.assertEqual(out.read_bytes(), b"written under charter 1")
        put = g.raw(*bob, "put", str(g.local("after", b"written under charter 2")), "docs/after.txt")
        self.assertEqual(put.returncode, 0, put.stdout)
        self.assertEqual(g.get("docs/after.txt", member="alice", state="alice"), b"written under charter 2")
        self.assertEqual(log.read_text().count(told), 1)
        # the guild still works while its members run two charters that agree on the formats
        g.put(b"between charters", "docs/between.txt", member="alice", state="alice")
        self.assertEqual(g.get("docs/between.txt", member="bob", state="bob-new"), b"between charters")

    def test_approvals_count_only_from_the_deciders_the_charter_names(self) -> None:
        g = self.g
        will = payload(30_000, seed=9)
        g.put(will, "family/will.pdf", "critical", member="carol", state="carol")
        # eve holds an approver's certificate from a founder, but the charter does not name her
        g.add_user("eve", "approver", by="founder2")
        self.assertIn(
            "not a decider the guild names", g.error("rm", "family/will.pdf", member="eve", state="eve")
        )
        first = g.cli("rm", "family/will.pdf", member="alice", state="alice")
        self.assertEqual((first["deleted"], first["approvals"], first["required"]), (False, 1, 2))
        self.assertEqual(g.get("family/will.pdf", member="carol", state="carol"), will)
        # a founder is a decider
        self.assertTrue(g.cli("rm", "family/will.pdf", member="founder3", state="f3")["deleted"])
        self.assertNotEqual(
            g.run("get", "family/will.pdf", str(g.local("gone")), member="carol", state="carol").returncode, 0
        )

    def test_a_keeper_is_retired_without_losing_a_file_then_shut_out(self) -> None:
        g = self.g
        files = {f"vault/{i}.bin": payload(60_000 + i, seed=20 + i) for i in range(4)}
        for path, data in files.items():
            g.put(data, path, "critical", member="alice", state="alice")
        # the keeper that holds the most of them: placement does not promise one holds them all
        leaving = max(PEERS, key=lambda p: sum(p.name in g.holders(path) for path in files)).name
        retired = g.cli("revoke", leaving, "--at", "+1h")
        self.assertEqual(retired["revoked"], leaving)
        # the keepers store its units again elsewhere, at once, while it still answers
        g.wait_until(
            lambda: not any(leaving in g.holders(path) for path in files),
            f"the files to leave {leaving}",
        )
        status = {p["name"]: p["reachable"] for p in g.cli("status")}
        self.assertTrue(status[leaving])
        for path, data in files.items():
            self.assertEqual(len(g.holders(path)), 3)
            self.assertEqual(g.get(path, member="bob", state="bob"), data)
        # no new unit goes to it
        g.put(b"after", "vault/after.bin", "critical", member="alice", state="alice")
        self.assertNotIn(leaving, g.holders("vault/after.bin"))
        # nothing counts on it any more: the founder ends the wait, and it is refused
        # the others refuse its calls from then on; what it still holds is not asked of it
        self.assertNotIn("revoked", g.said(leaving))
        g.cli("revoke", leaving)
        g.wait_until(lambda: "revoked" in g.said(leaving), f"the keepers to refuse {leaving}")
        for path, data in files.items():
            self.assertEqual(g.get(path, member="bob", state="bob"), data)
        self.assertEqual(
            g.health("vault/", member="bob", state="bob"),
            dict.fromkeys([*files, "vault/after.bin"], "protected"),
        )


if __name__ == "__main__":
    unittest.main()
