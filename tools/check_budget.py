"""Size rules of Instructions.md §2 that no linter enforces. Ported from Scavenger.

Line budgets are parsed from docs/Instructions.md, which stays the single source. Counts code lines,
those neither blank nor only a // comment, of C++ sources in core/<module>/ (a module's api.hpp and
every implementation together) and in app/. An OS module (file, net) has one implementation per OS
and a build compiles one, so only the larger of them counts. A source file outside every budgeted
module fails the check. The course's limit is on a configuration, not on the tree: the code every
configuration shares plus one implementation of each module (with the ones it is built over, NEEDS).
Two are counted and both must stay under it: the submitted one, which guildfs.ini at the root names
in [modules], and the largest any guildfs.ini can pick. app/ has its budget apart, and the TUI's
Python, without comments or docstrings, has a limit of its own. Python functions in tools/ are held
to MAX_FUNCTION_LINES (ruff covers the parameter limit).

Usage: python -m tools.check_budget [--json]
"""

from __future__ import annotations

import ast
import json
import re
import sys
from collections import defaultdict
from collections.abc import Iterable
from pathlib import Path

from tools.lint_includes import OS_MODULES

ROOT = Path(__file__).resolve().parents[1]
SUFFIXES = {".hpp", ".cpp"}
ROW = re.compile(r"^\s*\|\s*([a-z]+)\s*\|\s*([\d,]+)\s*\|\s*$")
TOTAL = re.compile(r"under \*\*([\d,]+) lines\*\*")
TUI_LIMIT = re.compile(r"\*\*([\d,]+) TUI lines\*\*")
TUI_DIR = Path("cli") / "guildfs" / "tui"
# an implementation that works only over another of its module, which a build then holds too
NEEDS = {
    "erasure": "replication",  # Default (swarm) files stay replicated
    "rendezvous": "static_address_book",  # the guild file's addresses come first
    "quorum_store": "local_store",  # each keeper's replica is a local store
    "full": "standard",  # the scan's order is one part of the repair, which every build holds
    "selective": "standard",
}
# names guildfs.ini may give that are not a directory: the implementation that serves them
SERVED_BY = {"aegis": "aead", "xchacha": "aead"}
SUBMITTED = re.compile(r"^(\w+)\s*=\s*(\w+)\s*$", re.M)
MAX_FUNCTION_LINES = 40
PYTHON_DIRS = ("tools",)
SOURCE_DIRS = ("core", "app")


def _budgets(text: str) -> tuple[dict[str, int], int]:
    budgets = {m[1]: int(m[2].replace(",", "")) for m in map(ROW.match, text.splitlines()) if m}
    total = TOTAL.search(text)
    if not budgets or total is None:
        raise ValueError("docs/Instructions.md: line budget table not found")
    return budgets, int(total[1].replace(",", ""))


def code_lines(text: str) -> int:
    stripped = (line.strip() for line in text.splitlines())
    return sum(1 for line in stripped if line and not line.startswith("//"))


def python_code_lines(text: str) -> int:
    """lines neither blank, nor only a # comment, nor part of a docstring"""
    doc: set[int] = set()
    for node in ast.walk(ast.parse(text)):
        body = getattr(node, "body", None)
        if isinstance(body, list) and body and isinstance(body[0], ast.Expr):
            value = body[0].value
            if isinstance(value, ast.Constant) and isinstance(value.value, str):
                doc.update(range(body[0].lineno, (body[0].end_lineno or body[0].lineno) + 1))
    lines = enumerate(text.splitlines(), start=1)
    return sum(1 for n, line in lines if line.strip() and not line.strip().startswith("#") and n not in doc)


def _tui(text: str, report: dict[str, dict[str, int]]) -> list[str]:
    """the TUI against its own limit, in the report once it exists; its Python only, since the
    Textual CSS is in a .tcss file, which is not counted"""
    limit = TUI_LIMIT.search(text)
    if limit is None:
        return ["docs/Instructions.md: the TUI limit is not stated"]
    used = sum(python_code_lines(p.read_text("utf-8")) for p in (ROOT / TUI_DIR).rglob("*.py"))
    allowed = int(limit[1].replace(",", ""))
    if used:
        report["(tui)"] = {"used": used, "budget": allowed}
    return [f"tui: {used} lines > limit {allowed}"] if used > allowed else []


def _long_python_functions() -> list[str]:
    errors = []
    for d in PYTHON_DIRS:
        for path in sorted((ROOT / d).rglob("*.py")):
            for node in ast.walk(ast.parse(path.read_text("utf-8"))):
                if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)):
                    lines = (node.end_lineno or node.lineno) - node.lineno + 1
                    if lines > MAX_FUNCTION_LINES:
                        errors.append(
                            f"{path.relative_to(ROOT)}:{node.lineno} {node.name}: "
                            f"{lines} lines > {MAX_FUNCTION_LINES}"
                        )
    return errors


def _count() -> tuple[dict[str, int], dict[str, dict[str, int]], list[str]]:
    """code lines of core/: each module's shared files, each of its implementations; and of app/"""
    shared: dict[str, int] = defaultdict(int)
    impls: dict[str, dict[str, int]] = defaultdict(lambda: defaultdict(int))
    errors: list[str] = []
    for d in SOURCE_DIRS:
        for path in sorted(p for p in (ROOT / d).rglob("*") if p.suffix in SUFFIXES):
            parts = path.relative_to(ROOT).parts
            lines = code_lines(path.read_text("utf-8"))
            if d == "app":
                shared["app"] += lines
            elif len(parts) < 3:
                errors.append(f"{path.relative_to(ROOT)}: not inside any budgeted module")
            elif len(parts) == 3:
                shared[parts[1]] += lines
            else:
                impls[parts[1]][parts[2]] += lines
    return shared, impls, errors


def _with_needs(module: dict[str, int], name: str) -> int:
    return module[name] + module.get(NEEDS.get(name, ""), 0)


def modules_of(ini: str) -> dict[str, str]:
    """the implementation each module is given in the [modules] section of a guildfs.ini"""
    section = ini.replace("\r\n", "\n").split("\n[modules]\n")[1].split("\n[")[0]
    return dict(SUBMITTED.findall(section))


def submitted_modules() -> dict[str, str]:
    return modules_of((ROOT / "guildfs.ini").read_text("utf-8"))


def chosen_implementations(module: str, names: Iterable[str], chosen: dict[str, str]) -> list[str]:
    """the implementations of `module` a build of `chosen` holds: the one it names with the one
    that is built over, or every one for a module it does not name (engine, the OS modules)"""
    held = sorted(names)
    if module not in chosen:
        return held
    name = SERVED_BY.get(chosen[module], chosen[module])
    if name not in held:
        raise ValueError(f"unknown {module} implementation '{chosen[module]}'")
    return [name, NEEDS[name]] if name in NEEDS else [name]


def configurations(shared: dict[str, int], impls: dict[str, dict[str, int]]) -> dict[str, int]:
    """lines of the submitted configuration and of the largest one a guildfs.ini can pick; a
    module guildfs.ini does not name counts its largest implementation, since a build compiles one"""
    base = sum(n for name, n in shared.items() if name != "app")
    chosen = submitted_modules()
    submitted = largest = base
    for module, sizes in impls.items():
        biggest = max(_with_needs(sizes, name) for name in sizes)
        largest += biggest
        if module in chosen:
            submitted += sum(sizes[n] for n in chosen_implementations(module, sizes, chosen))
        else:
            submitted += biggest
    return {"submitted": submitted, "largest": largest}


def check() -> tuple[dict[str, dict[str, int]], list[str]]:
    text = (ROOT / "docs" / "Instructions.md").read_text("utf-8")
    budgets, total_budget = _budgets(text)
    shared, impls, errors = _count()
    used = {}
    for name in budgets:
        sizes = impls.get(name, {})
        every = max(sizes.values(), default=0) if name in OS_MODULES else sum(sizes.values())
        used[name] = shared.get(name, 0) + every
    errors += [f"core/{m}: not inside any budgeted module" for m in impls if m not in budgets]
    report = {name: {"used": used[name], "budget": budgets[name]} for name in budgets}
    errors += [
        f"{n}: {r['used']} lines > budget {r['budget']}" for n, r in report.items() if r["used"] > r["budget"]
    ]
    for which, lines in configurations(shared, impls).items():
        report[f"({which})"] = {"used": lines, "budget": total_budget}
        if lines >= total_budget:
            errors.append(f"the {which} configuration: {lines} lines >= limit {total_budget}")
    return report, errors + _tui(text, report) + _long_python_functions()


def main() -> None:
    report, errors = check()
    if "--json" in sys.argv[1:]:
        print(json.dumps({"modules": report, "errors": errors}, indent=2))
    else:
        for name, r in report.items():
            print(f"{name:<12} {r['used']:>5} / {r['budget']}")
        for e in errors:
            print(f"error: {e}", file=sys.stderr)
    sys.exit(1 if errors else 0)


if __name__ == "__main__":
    main()
