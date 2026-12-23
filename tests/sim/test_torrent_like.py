"""torrent-like sharing: one member publishes a file and many fetch it at once, each from a device
of its own. Default (swarm) files promise no durability (Architecture §8): one unit, alive only
while its holder is."""

from __future__ import annotations

import unittest
from concurrent.futures import ThreadPoolExecutor

from tests.sim.harness import Guild, MiB, Peer, Shape, built, payload

DOWNLOADERS = 6


class TorrentLike(unittest.TestCase):
    def setUp(self) -> None:
        if not built():
            self.skipTest("the gcc preset has not been built")

    def test_many_devices_download_one_published_file_at_once(self) -> None:
        g = Guild(self, Shape(peers=[Peer(f"p{i}") for i in range(1, 6)]))
        data = payload(3 * MiB, seed=1)
        self.assertEqual(g.put(data, "releases/distro.iso", "swarm", state="seed")["version"], 1)
        with ThreadPoolExecutor(DOWNLOADERS) as pool:
            copies = list(
                pool.map(
                    lambda i: g.get("releases/distro.iso", state=f"leecher-{i}"),
                    range(DOWNLOADERS),
                )
            )
        self.assertTrue(all(c == data for c in copies))
        self.assertEqual(g.health("releases/"), {"releases/distro.iso": "swarm"})

    def test_a_swarm_file_lives_while_its_holder_does(self) -> None:
        g = Guild(self, Shape(peers=[Peer(f"p{i}") for i in range(1, 4)]))
        data = payload(256 * 1024, seed=2)
        g.put(data, "clips/demo.mp4", "swarm")
        missing_when_down = []
        for p in g.shape.peers:
            g.stop(p.name)
            done = g.run("get", "clips/demo.mp4", str(g.local("probe")))
            if done.returncode != 0:
                missing_when_down.append(p.name)
                self.assertIn("error", done.stdout)
            g.restart(p.name)
        # one unit, on exactly one peer: only that peer's absence makes the file unreadable
        self.assertEqual(len(missing_when_down), 1)
        g.wait_until(
            lambda: g.run("get", "clips/demo.mp4", str(g.local("back"))).returncode == 0,
            "the holder to serve again",
        )
        self.assertEqual(g.local("back").read_bytes(), data)

    def test_a_cached_copy_keeps_a_swarm_file_alive_when_its_holder_leaves(self) -> None:
        g = Guild(self, Shape(peers=[Peer(f"p{i}") for i in range(1, 4)]))
        data = payload(700 * 1024, seed=3)
        g.put(data, "clips/talk.mp4", "swarm", state="seed")
        (holder,) = g.holders("clips/talk.mp4")
        other = next(p.name for p in g.shape.peers if p.name != holder)
        # another member keeps a copy too, as a peer that seeds a torrent it downloaded
        cached = g.cli("cache", "clips/talk.mp4", other, state="seed")
        self.assertEqual((cached["peer"], cached["segments"]), (other, 1))
        self.assertTrue(g.units(other))
        self.assertIn("no peer", g.error("cache", "clips/talk.mp4", "nobody", state="seed"))
        self.assertIn("no such file", g.error("cache", "clips/none.mp4", other, state="seed"))
        g.stop(holder)
        self.assertEqual(g.get("clips/talk.mp4", state="late"), data)
        # with both gone the file is unreachable, and says so; it is back with either
        g.stop(other)
        self.assertNotEqual(g.run("get", "clips/talk.mp4", str(g.local("gone")), state="late").returncode, 0)
        g.start(other)
        g.wait_until(
            lambda: g.run("get", "clips/talk.mp4", str(g.local("again")), state="late").returncode == 0,
            "the cached copy to be served again",
        )
        self.assertEqual(g.local("again").read_bytes(), data)

    def test_a_swarm_put_goes_to_another_peer_when_the_chosen_one_is_down(self) -> None:
        g = Guild(self, Shape(peers=[Peer(f"p{i}") for i in range(1, 4)]))
        g.stop("p2")
        # one copy each: some of these would have gone to p2, and take the next peer placement gives
        files = {f"clips/{i}.bin": payload(50_000 + i, seed=70 + i) for i in range(8)}
        for path, data in files.items():
            g.put(data, path, "swarm", state="seed")
        for path, data in files.items():
            self.assertEqual(g.get(path, state="late"), data, path)
            self.assertNotIn("p2", g.holders(path, state="late"))


if __name__ == "__main__":
    unittest.main()
