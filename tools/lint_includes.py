"""Module-boundary linter (Instructions.md §1, Architecture.md §3).

Checks every #include "..." in core/ against the module graph:
- a pluggable module's public surface is its api.hpp; nothing else sits at its top level, and
  its implementations live one directory down, in core/<module>/<implementation>/; an OS module
  (file/, net/: one implementation per OS, chosen by the build) follows the same rules;
- a module never includes another: an implementation includes its own directory, its own
  api.hpp, and what lies below every module: common/, wire/ and manifest/ (shared formats) and
  the OS modules' api.hpp; what it needs from another module, engine/ or app/ hands it as
  functions whose types it declares itself, or as values whose types are in common/;
- an implementation never includes another implementation, even of its own module;
- an api.hpp includes only common/ and the shared formats wire/ and manifest/;
- a fixed module includes only the fixed modules listed for it in FIXED, and only engine/
  may use interfaces;
- a header of the project is included with quotes, never <...>, which would hide it from these
  checks;
- a system header (a C header, .h, that no whitelisted dependency ships, or <cerrno>, whose
  values are the OS's) is included only by an OS module's implementation, so nothing above
  file/ and net/ depends on one OS.
- engine/ holds only its public headers at its top, api.hpp and roles.hpp; the implementation
  sits one level down (engine/standard/).
- registry/ is the one place in core/ that names implementations: it may include any file of
  core/ but the engine's implementation, and nothing in core/ includes it.
- app/ talks to the engine and the registry: of core/ it includes the engine's public headers,
  registry/registry.hpp, guild/, charter/, common/ and file/api.hpp, net/api.hpp, nothing else.
tests/ and fuzz/ are not checked.

Usage: python -m tools.lint_includes [ROOT]
"""

from __future__ import annotations

import re
import sys
from pathlib import Path, PurePosixPath

ROOT = Path(__file__).resolve().parents[1]
API = "api.hpp"
SUFFIXES = {".hpp", ".cpp"}
INCLUDE = re.compile(r'^\s*#\s*include\s*"([^"]+)"', re.MULTILINE)
ANGLED = re.compile(r"^\s*#\s*include\s*<([^>]+)>", re.MULTILINE)

PLUGGABLE = frozenset(
    {
        "chunking",
        "identity",
        "liveness",
        "placement",
        "routing",
        "redundancy",
        "repair",
        "codec",
        "cipher",
        "fetch",
        "storage",
        "control",
        "transport",
        "discovery",
        "write",
    }
)
OS_MODULES = frozenset({"file", "net"})
WITH_API = PLUGGABLE | OS_MODULES
DEPENDENCY_HEADERS = frozenset({"lz4.h", "sodium.h"})
OS_ONLY_HEADERS = frozenset({"cerrno", "csignal"})
FIXED: dict[str, frozenset[str]] = {
    "common": frozenset(),
    "wire": frozenset({"common"}),
    "manifest": frozenset({"common", "wire"}),
    "charter": frozenset({"common", "wire"}),
    "guild": frozenset({"common", "wire", "charter"}),
    "engine": frozenset({"common", "wire", "manifest", "guild"}),
}
INTERFACE_USERS = frozenset({"engine"})
REGISTRY = "registry"
ENGINE_HEADERS = frozenset({API, "roles.hpp"})
APP_SEES = frozenset({"guild", "charter", "common"})
APP_HEADERS = frozenset(
    {f"engine/{h}" for h in ENGINE_HEADERS}
    | {f"{REGISTRY}/registry.hpp"}
    | {f"{m}/{API}" for m in OS_MODULES}
)
IMPLEMENTATION_FIXED = frozenset({"common", "wire", "manifest"})
# an interface may speak the shared formats, as an implementation may
API_FIXED = frozenset({"common", "wire", "manifest"})
BELOW_EVERY_MODULE = OS_MODULES


def _is_api(parts: tuple[str, ...]) -> bool:
    return len(parts) == 2 and parts[0] in WITH_API and parts[1] == API


def _into_pluggable(src: tuple[str, ...], dst: tuple[str, ...]) -> str | None:
    """an include of a file inside a pluggable or OS module"""
    if not _is_api(dst):
        same_implementation = len(src) > 2 and len(dst) > 2 and src[:2] == dst[:2]
        return None if same_implementation else f"only {dst[0]}/{API} is public"
    if _is_api(src):
        return "an interface may include only common/, wire/ and manifest/"
    if src[0] in FIXED:
        return None if src[0] in INTERFACE_USERS else f"{src[0]}/ may not use interfaces"
    if src[0] == dst[0] or dst[0] in BELOW_EVERY_MODULE:
        return None
    return f"a module never includes another: {src[0]}/ is handed what it needs from {dst[0]}/"


def _into_fixed(src: tuple[str, ...], dst: tuple[str, ...]) -> str | None:
    """an include of a file inside a fixed module"""
    if src[0] == dst[0]:
        return None
    if src[0] in FIXED:
        allowed = FIXED[src[0]]
    elif _is_api(src):
        allowed = API_FIXED
    else:
        allowed = IMPLEMENTATION_FIXED
    return None if dst[0] in allowed else f"{src[0]}/ may not depend on {dst[0]}/"


def check_include(src: PurePosixPath, target: str) -> str | None:
    """the rule `src` (relative to core/) breaks by including `target`, or None"""
    dst = PurePosixPath(target).parts
    if dst[0] == REGISTRY:
        return None if src.parts[0] == REGISTRY else "only the registry includes registry/"
    if src.parts[0] == REGISTRY:
        engine_impl = dst[0] == "engine" and len(dst) > 2
        return "the registry sees the engine through api.hpp only" if engine_impl else None
    if dst[0] in WITH_API:
        return _into_pluggable(src.parts, dst)
    if dst[0] in FIXED:
        return _into_fixed(src.parts, dst)
    return f"unknown module {dst[0]}/"


def check_location(src: PurePosixPath) -> str | None:
    """the rule a file breaks by where it sits in core/, or None"""
    module = src.parts[0]
    if module not in WITH_API and module not in FIXED and module != REGISTRY:
        return f"{module}/ is not a module of Architecture §3"
    top = ENGINE_HEADERS if module == "engine" else {API}
    if (module in WITH_API or module == "engine") and len(src.parts) == 2 and src.name not in top:
        return f"only {API} may sit at the top of {module}/; implementations go one level down"
    return None


def check_app_include(target: str) -> str | None:
    """the rule a file of app/ breaks by including `target`, or None: of core/, app/ sees the
    engine's public headers, the registry's, the guild's description and charter, common/ and
    the OS modules' api.hpp, nothing else"""
    dst = PurePosixPath(target).parts
    if len(dst) < 2 or (dst[0] not in WITH_API and dst[0] not in FIXED and dst[0] != REGISTRY):
        return None
    if dst[0] in APP_SEES or target in APP_HEADERS:
        return None
    return "app/ talks to the engine and the registry only"


def app_violations(root: Path) -> list[str]:
    """app/ includes of core/ only what check_app_include admits"""
    found = []
    for path in sorted(p for p in (root / "app").rglob("*") if p.suffix in SUFFIXES):
        for target in INCLUDE.findall(path.read_text("utf-8")):
            rule = check_app_include(target)
            if rule:
                found.append(f"app/{path.name}: includes {target}: {rule}")
    return found


def check_angled(src: PurePosixPath, target: str) -> str | None:
    """the rule `src` (relative to core/) breaks by including <target>, or None"""
    first = PurePosixPath(target).parts[0]
    if first in WITH_API or first in FIXED:
        return "a project header takes quotes"
    system = target.endswith(".h") and target not in DEPENDENCY_HEADERS
    if (system or target in OS_ONLY_HEADERS) and not (src.parts[0] in OS_MODULES and len(src.parts) > 2):
        return "a system header belongs in an OS module's implementation"
    return None


def violations(root: Path = ROOT) -> list[str]:
    core = root / "core"
    found = []
    for path in sorted(p for p in core.rglob("*") if p.suffix in SUFFIXES):
        src = PurePosixPath(path.relative_to(core).as_posix())
        rule = check_location(src)
        if rule:
            found.append(f"core/{src}: {rule}")
        text = path.read_text("utf-8")
        for target in INCLUDE.findall(text):
            rule = check_include(src, target)
            if rule:
                found.append(f"core/{src}: includes {target}: {rule}")
        for target in ANGLED.findall(text):
            rule = check_angled(src, target)
            if rule:
                found.append(f"core/{src}: includes <{target}>: {rule}")
    return found + app_violations(root)


def main() -> None:
    root = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else ROOT
    found = violations(root)
    for v in found:
        print(f"error: {v}", file=sys.stderr)
    sys.exit(1 if found else 0)


if __name__ == "__main__":
    main()
