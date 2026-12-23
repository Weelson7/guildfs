"""tests for tools/lint_includes.py: every rule of Instructions.md §1, each way"""

from __future__ import annotations

import tempfile
import unittest
from pathlib import Path, PurePosixPath

from tools.lint_includes import (
    check_angled,
    check_app_include,
    check_include,
    check_location,
    violations,
)

P = PurePosixPath


class IncludeRules(unittest.TestCase):
    def test_allowed(self) -> None:
        allowed = [
            ("placement/round_robin/round_robin.cpp", "placement/round_robin/round_robin.hpp"),
            ("placement/round_robin/round_robin.hpp", "placement/api.hpp"),
            ("placement/gcrush/gcrush.cpp", "common/types.hpp"),
            ("transport/tcp_framed/tcp.cpp", "wire/unit_ref.hpp"),
            ("transport/tcp_framed/tcp.cpp", "transport/api.hpp"),
            ("control/quorum_store/records.hpp", "manifest/version_vector.hpp"),
            ("placement/api.hpp", "common/result.hpp"),
            ("placement/api.hpp", "wire/unit_ref.hpp"),
            ("net/api.hpp", "wire/bytes.hpp"),
            ("repair/api.hpp", "manifest/manifest.hpp"),
            ("storage/api.hpp", "manifest/manifest.hpp"),
            ("engine/node.cpp", "storage/api.hpp"),
            ("engine/node.cpp", "wire/unit_ref.hpp"),
            ("engine/node.cpp", "engine/node.hpp"),
            ("wire/unit_ref.cpp", "common/config.hpp"),
            ("transport/tcp_direct/tcp_direct.hpp", "net/api.hpp"),
            ("storage/local_disk/local_disk.hpp", "file/api.hpp"),
            ("net/posix/net.cpp", "net/api.hpp"),
            ("control/local_store/local_store.cpp", "file/api.hpp"),
        ]
        for src, target in allowed:
            with self.subTest(src=src, target=target):
                self.assertIsNone(check_include(P(src), target))

    def test_refused(self) -> None:
        refused = [
            ("placement/gcrush/gcrush.cpp", "placement/round_robin/round_robin.hpp"),
            ("engine/node.cpp", "storage/in_memory/in_memory.hpp"),
            ("routing/por/por.cpp", "placement/round_robin/round_robin.hpp"),
            ("placement/api.hpp", "routing/api.hpp"),
            ("placement/api.hpp", "charter/charter.hpp"),
            ("placement/gcrush/gcrush.cpp", "engine/node.hpp"),
            ("common/types.hpp", "placement/api.hpp"),
            ("wire/unit_ref.cpp", "engine/node.hpp"),
            ("engine/node.cpp", "nowhere/thing.hpp"),
            ("common/types.hpp", "file/api.hpp"),
            ("transport/tcp_direct/tcp_direct.cpp", "net/posix/socket.hpp"),
            ("net/api.hpp", "engine/api.hpp"),
            ("transport/tcp_framed/tcp.cpp", "identity/api.hpp"),
            ("control/quorum_store/quorum_store.hpp", "transport/api.hpp"),
            ("control/quorum_store/replica.hpp", "identity/api.hpp"),
            ("discovery/rendezvous/rendezvous.cpp", "control/api.hpp"),
            ("transport/tcp_direct/tcp_direct.hpp", "discovery/api.hpp"),
            ("file/posix/file.cpp", "placement/api.hpp"),
            ("storage/api.hpp", "file/api.hpp"),
        ]
        for src, target in refused:
            with self.subTest(src=src, target=target):
                self.assertIsNotNone(check_include(P(src), target))

    def test_locations(self) -> None:
        self.assertIsNone(check_location(P("placement/api.hpp")))
        self.assertIsNone(check_location(P("placement/gcrush/gcrush.cpp")))
        self.assertIsNone(check_location(P("engine/api.hpp")))
        self.assertIsNone(check_location(P("engine/standard/segment_io.cpp")))
        self.assertIsNotNone(check_location(P("engine/segment_io.cpp")))
        self.assertIsNotNone(check_location(P("placement/helpers.hpp")))
        self.assertIsNotNone(check_location(P("scratch/thing.cpp")))
        self.assertIsNone(check_location(P("net/api.hpp")))
        self.assertIsNone(check_location(P("file/posix/file.cpp")))
        self.assertIsNotNone(check_location(P("net/socket.hpp")))


class SystemHeaders(unittest.TestCase):
    def test_only_an_os_implementation_includes_one(self) -> None:
        allowed = [
            ("net/posix/net.cpp", "sys/socket.h"),
            ("file/posix/file.cpp", "unistd.h"),
            ("file/posix/file.cpp", "cerrno"),
            ("common/crypto.cpp", "sodium.h"),
            ("engine/node.cpp", "vector"),
        ]
        for src, target in allowed:
            with self.subTest(src=src, target=target):
                self.assertIsNone(check_angled(P(src), target))
        refused = [
            ("transport/tcp_direct/tcp_direct.cpp", "sys/socket.h"),
            ("common/clock.cpp", "unistd.h"),
            ("net/api.hpp", "poll.h"),
            ("engine/node.cpp", "cerrno"),
            ("storage/local_disk/local_disk.cpp", "windows.h"),
        ]
        for src, target in refused:
            with self.subTest(src=src, target=target):
                self.assertIsNotNone(check_angled(P(src), target))


class Tree(unittest.TestCase):
    def test_repository_is_clean(self) -> None:
        self.assertEqual(violations(), [])

    def test_planted_violation_is_named(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "core" / "engine" / "standard").mkdir(parents=True)
            bad = root / "core" / "engine" / "standard" / "bad.cpp"
            bad.write_text('#include "codec/raw/raw.hpp"\n', "utf-8")
            found = violations(root)
        self.assertEqual(len(found), 1)
        self.assertIn("core/engine/standard/bad.cpp", found[0])
        self.assertIn("codec/raw/raw.hpp", found[0])

    def test_app_sees_the_engine_through_its_api_only(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "core").mkdir()
            (root / "app").mkdir()
            app = root / "app" / "peer.cpp"
            text = '#include "engine/api.hpp"\n#include "engine/standard/versions.hpp"\n'
            app.write_text(text, "utf-8")
            found = violations(root)
        self.assertEqual(len(found), 1)
        self.assertIn("app/peer.cpp: includes engine/standard/versions.hpp", found[0])

    def test_app_talks_to_the_engine_and_the_registry(self) -> None:
        allowed = [
            "engine/api.hpp",
            "engine/roles.hpp",
            "registry/registry.hpp",
            "guild/guild.hpp",
            "charter/charter.hpp",
            "common/result.hpp",
            "file/api.hpp",
            "net/api.hpp",
            "config.hpp",
            "support/fixtures.hpp",
        ]
        refused = [
            "engine/standard/versions.hpp",
            "transport/tcp_direct/tcp_direct.hpp",
            "control/quorum_store/quorum_store.hpp",
            "control/api.hpp",
            "identity/delegation_chain/identity_file.hpp",
            "wire/bytes.hpp",
            "manifest/manifest.hpp",
            "file/posix/file.hpp",
            "registry/other.hpp",
        ]
        for target in allowed:
            with self.subTest(target=target):
                self.assertIsNone(check_app_include(target))
        for target in refused:
            with self.subTest(target=target):
                self.assertIsNotNone(check_app_include(target))
        self.assertIsNone(check_location(P("engine/roles.hpp")))
        self.assertIsNotNone(check_location(P("engine/peer.hpp")))

    def test_a_module_that_includes_another_is_named(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "core" / "discovery" / "rendezvous").mkdir(parents=True)
            bad = root / "core" / "discovery" / "rendezvous" / "rendezvous.cpp"
            bad.write_text('#include "discovery/api.hpp"\n#include "control/api.hpp"\n', "utf-8")
            found = violations(root)
        self.assertEqual(len(found), 1)
        self.assertIn("includes control/api.hpp: a module never includes another", found[0])

    def test_a_project_header_in_angle_brackets_is_named(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "core" / "engine" / "standard").mkdir(parents=True)
            hidden = root / "core" / "engine" / "standard" / "hidden.cpp"
            hidden.write_text("#include <vector>\n#include <codec/raw/raw.hpp>\n", "utf-8")
            found = violations(root)
        self.assertEqual(len(found), 1)
        self.assertIn("<codec/raw/raw.hpp>: a project header takes quotes", found[0])

    def test_a_system_header_above_the_os_modules_is_named(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "core" / "transport" / "tcp_direct").mkdir(parents=True)
            (root / "core" / "net" / "posix").mkdir(parents=True)
            bad = root / "core" / "transport" / "tcp_direct" / "tcp_direct.cpp"
            bad.write_text("#include <poll.h>\n#include <string>\n", "utf-8")
            good = root / "core" / "net" / "posix" / "net.cpp"
            good.write_text("#include <poll.h>\n", "utf-8")
            found = violations(root)
        self.assertEqual(len(found), 1)
        self.assertIn("core/transport/tcp_direct/tcp_direct.cpp: includes <poll.h>", found[0])


if __name__ == "__main__":
    unittest.main()
