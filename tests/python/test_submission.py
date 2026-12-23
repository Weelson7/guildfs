"""tests for tools/submission.py: what the profile selects"""

from __future__ import annotations

import tempfile
import unittest
from pathlib import Path

from tools.check_budget import modules_of
from tools.submission import held, profile

FILES = (
    "core/CMakeLists.txt",
    "core/common/types.hpp",
    "core/placement/api.hpp",
    "core/placement/gcrush/gcrush.cpp",
    "core/placement/round_robin/round_robin.cpp",
    "core/discovery/rendezvous/rendezvous.cpp",
    "core/discovery/static_address_book/static_address_book.cpp",
    "core/cipher/aead/aead.cpp",
    "core/cipher/plain/plain.cpp",
    "core/file/posix/file.cpp",
    "core/file/windows/file.cpp",
    "core/engine/standard/client.cpp",
    "app/backend.cpp",
    "cli/guildfs/__main__.py",
    "cli/guildfs/__pycache__/__main__.cpython-310.pyc",
    "tests/sim/harness.py",
    "bench/bench.cpp",
    "tools/check_budget.py",
    "tools/requirements.txt",
    "guildfs.ini",
)


class Profile(unittest.TestCase):
    def setUp(self) -> None:
        self.dir = tempfile.TemporaryDirectory()
        self.root = Path(self.dir.name)
        for f in FILES:
            (self.root / f).parent.mkdir(parents=True, exist_ok=True)
            (self.root / f).write_text("x\n")

    def tearDown(self) -> None:
        self.dir.cleanup()

    def selected(self, chosen: dict[str, str]) -> set[str]:
        return {p.as_posix() for p in profile(self.root, chosen)}

    def test_the_named_implementations_and_the_shared_core(self) -> None:
        got = self.selected({"placement": "gcrush", "discovery": "static_address_book"})
        self.assertIn("core/placement/gcrush/gcrush.cpp", got)
        self.assertNotIn("core/placement/round_robin/round_robin.cpp", got)
        self.assertNotIn("core/discovery/rendezvous/rendezvous.cpp", got)
        for shared in ("core/CMakeLists.txt", "core/common/types.hpp", "core/placement/api.hpp"):
            self.assertIn(shared, got)
        # a module guildfs.ini does not name keeps every implementation: the OS modules, engine
        self.assertIn("core/file/windows/file.cpp", got)
        self.assertIn("core/engine/standard/client.cpp", got)

    def test_an_implementation_brings_the_one_it_is_built_over(self) -> None:
        got = self.selected({"discovery": "rendezvous"})
        self.assertIn("core/discovery/static_address_book/static_address_book.cpp", got)

    def test_a_cipher_name_maps_to_its_implementation(self) -> None:
        self.assertEqual(held(self.root, {"cipher": "aegis"})["cipher"], ["aead"])

    def test_tests_tools_and_caches_stay_out(self) -> None:
        got = self.selected({})
        self.assertIn("app/backend.cpp", got)
        self.assertIn("cli/guildfs/__main__.py", got)
        self.assertIn("tools/requirements.txt", got)
        for out in ("tests/sim/harness.py", "bench/bench.cpp", "tools/check_budget.py"):
            self.assertNotIn(out, got)
        self.assertFalse(any("__pycache__" in p for p in got))

    def test_an_unknown_implementation_is_refused(self) -> None:
        with self.assertRaisesRegex(ValueError, "unknown placement implementation 'nope'"):
            profile(self.root, {"placement": "nope"})
        with self.assertRaisesRegex(ValueError, "unknown modules: sharding"):
            profile(self.root, {"sharding": "any"})

    def test_modules_are_read_from_their_section(self) -> None:
        ini = "[machine]\nguild = g.toml\n\n[modules]\n# a comment\nplacement = gcrush\n[x]\na = b\n"
        self.assertEqual(modules_of(ini), {"placement": "gcrush"})


if __name__ == "__main__":
    unittest.main()
