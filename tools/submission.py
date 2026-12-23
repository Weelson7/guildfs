"""Builds the submission tree and checks that it works on its own.

What is submitted is one configuration (docs/Instructions.md, "Line budget"): the code every
configuration shares, the implementation the root guildfs.ini names for each module with the one
it is built over (tools/check_budget.py decides which), app/, the clients, the deployment files,
the build files, the benchmark and the two pages of docs/submission/. The script copies them to
build/submission/guildfs/, trims the comments to one line a function (tools/trim_comments.py),
lays the sources out again in the project's style, builds that tree with gcc and GFS_BASELINES
off, puts the stripped backend in its bin/, runs the tree's own benchmark and quickstart, then the
repository's scenarios and the NAT scenario's relayed mode against the backend it built, writes
the counts and results to eval/submission.md and packs build/submission/guildfs-submission.zip.
The tree ships no C++ tests: they are written against the baselines.

Usage: python -m tools.submission
"""

from __future__ import annotations

import datetime
import os
import shutil
import subprocess
import sys
import time
from collections import defaultdict
from dataclasses import dataclass
from pathlib import Path

from tools import trim_comments
from tools.check_budget import (
    SUFFIXES,
    TUI_DIR,
    chosen_implementations,
    code_lines,
    python_code_lines,
    submitted_modules,
)
from tools.lint_includes import OS_MODULES

ROOT = Path(__file__).resolve().parents[1]
OUT = Path("build") / "submission"
TREE = OUT / "guildfs"
BUILD = OUT / "build"
REPORT = Path("eval") / "submission.md"
JOBS = 6
# copied whole, besides core/, which the profile picks from
DIRS = ("app", "cli", "deploy/native", "deploy/systemd", "cmake", "spark")
FILES = (
    "bench/CMakeLists.txt",
    "bench/bench_routing.cpp",
    "bench/sim/sim.cpp",
    "bench/sim/sim.hpp",
    "tests/support/fixtures.hpp",
    "deploy/nat/run.sh",
    "tools/eval/hdfs.py",
    "tools/eval/HdfsBench.java",
    "deploy/slurm/hdfs.sbatch",
    "CMakeLists.txt",
    "CMakePresets.json",
    "pyproject.toml",
    ".clang-format",
    "guildfs.ini",
    "tools/install_third_party.sh",
    "tools/requirements.txt",
    "tools/__init__.py",
    "tools/eval/__init__.py",
    "tools/eval/lan.py",
    "deploy/slurm/lan.sbatch",
    "deploy/slurm/confine.sh",
)
# the submission's own short documentation and its one-command demo, at the tree's root
DOCS = {
    "docs/submission/README.md": "README.md",
    "docs/submission/DESIGN.md": "DESIGN.md",
    "docs/submission/quickstart.sh": "quickstart.sh",
}
LEFT_OUT = (
    "tests/ (C++ and Python tests, the scenarios)",
    "bench/, fuzz/, gates/, eval/",
    "tools/ but the benchmarks (eval/lan.py, eval/hdfs.py), install_third_party.sh, requirements.txt",
    "bench/ but the routing simulator and its benchmark; tests/ but the fixtures that benchmark uses",
    "docs/ but the two pages written for the submission (docs/submission/)",
    "deploy/demo, deploy/mixed, and of deploy/slurm all but the benchmarks' jobs",
    "comments, but one line above each function that is not trivial (tools/trim_comments.py)",
)
JUNK = {"__pycache__", ".mypy_cache", ".ruff_cache"}
ARCHIVE = OUT / "guildfs-submission"


def _files(directory: Path) -> list[Path]:
    return sorted(
        p
        for p in directory.rglob("*")
        if p.is_file() and not JUNK.intersection(p.parts) and p.suffix != ".pyc"
    )


def implementations(root: Path) -> dict[str, set[str]]:
    """every implementation directory of each module of core/"""
    found: dict[str, set[str]] = defaultdict(set)
    for d in (root / "core").glob("*/*"):
        if d.is_dir():
            found[d.parent.name].add(d.name)
    return found


def held(root: Path, chosen: dict[str, str]) -> dict[str, list[str]]:
    """the implementations of each module the submitted build holds"""
    found = implementations(root)
    unknown = sorted(set(chosen) - set(found))
    if unknown:
        raise ValueError(f"guildfs.ini names unknown modules: {', '.join(unknown)}")
    return {m: chosen_implementations(m, names, chosen) for m, names in sorted(found.items())}


def profile(root: Path, chosen: dict[str, str]) -> list[Path]:
    """the files submitted, relative to `root`: the shared core, the implementations `chosen`
    picks with what they are built over, and DIRS and FILES where they exist"""
    keep = {(m, name) for m, names in held(root, chosen).items() for name in names}
    out = []
    for path in _files(root / "core"):
        parts = path.relative_to(root / "core").parts
        if len(parts) < 3 or (parts[0], parts[1]) in keep:
            out.append(path)
    for d in DIRS:  # without what a build left there, as spark/build
        out += [p for p in _files(root / d) if "build" not in p.relative_to(root / d).parts]
    out += [root / f for f in FILES if (root / f).is_file()]
    return sorted(p.relative_to(root) for p in out)


def write_tree(root: Path, files: list[Path]) -> Path:
    tree = root / TREE
    shutil.rmtree(tree, ignore_errors=True)
    for f in files:
        (tree / f).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(root / f, tree / f)
    for source, name in DOCS.items():
        shutil.copy2(root / source, tree / name)
    shutil.copytree(root / "docs" / "submission" / "proofs", tree / "proofs")
    return tree


def restyle(tree: Path) -> list[Step]:
    """the tree's comments trimmed to one line a function, then the sources laid out again in the
    project's style: clang-format and the attached braces for C++, ruff for Python"""
    start = time.monotonic()
    changed = trim_comments.trim(tree)
    steps = [Step("comments", True, time.monotonic() - start, f"{changed} files trimmed")]
    # not the Windows sources: they need <windows.h> before the headers that use its types, an
    # order a comment between the includes kept and the formatter would undo once it is trimmed
    cpp = [str(p) for p in _files(tree) if p.suffix in (".cpp", ".hpp") and "windows" not in p.parts]
    steps.append(run("style", [sys.executable, "-m", "tools.style", *cpp], ROOT))
    steps.append(run("ruff", [sys.executable, "-m", "ruff", "format", str(tree)], ROOT))
    python = [str(p) for p in _files(tree) if p.suffix == ".py"]
    steps.append(run("python", [sys.executable, "-m", "py_compile", *python], ROOT))
    return steps


def count(tree: Path) -> dict[str, int]:
    """code lines of the tree's core/ per module, as check_budget counts them (an OS module with
    its larger implementation), then app/ and the TUI apart"""
    lines: dict[str, int] = defaultdict(int)
    per_os: dict[str, dict[str, int]] = defaultdict(lambda: defaultdict(int))
    for path in (p for p in _files(tree / "core") if p.suffix in SUFFIXES):
        parts = path.relative_to(tree / "core").parts
        n = code_lines(path.read_text("utf-8"))
        if parts[0] in OS_MODULES and len(parts) > 2:
            per_os[parts[0]][parts[1]] += n
        else:
            lines[parts[0]] += n
    for module, sizes in per_os.items():
        lines[module] += max(sizes.values())
    out = dict(sorted(lines.items()))
    out["(core total)"] = sum(lines.values())
    out["(app)"] = sum(code_lines(p.read_text("utf-8")) for p in _files(tree / "app") if p.suffix in SUFFIXES)
    out["(tui)"] = sum(python_code_lines(p.read_text("utf-8")) for p in (tree / TUI_DIR).rglob("*.py"))
    return out


@dataclass
class Step:
    name: str
    ok: bool
    seconds: float
    note: str = ""


def run(name: str, cmd: list[str], cwd: Path, env: dict[str, str] | None = None) -> Step:
    """runs one proof step, its output in build/submission/<name>.log"""
    print(f"== {name}: {' '.join(cmd)}", flush=True)
    log = ROOT / OUT / f"{name}.log"
    start = time.monotonic()
    with log.open("w", encoding="utf-8") as out:
        done = subprocess.run(cmd, cwd=cwd, env=env, stdout=out, stderr=subprocess.STDOUT, check=False)
    step = Step(name, done.returncode == 0, time.monotonic() - start)
    if not step.ok:
        tail = log.read_text("utf-8", errors="replace").splitlines()[-30:]
        print("\n".join(tail))
        step.note = f"exit {done.returncode}, see {log.relative_to(ROOT)}"
    print(f"== {name}: {'ok' if step.ok else 'FAILED'} in {step.seconds:.0f} s", flush=True)
    return step


def build(tree: Path) -> list[Step]:
    """configures and builds the tree with the submission preset (gcc, no tests, no baselines),
    finding the third-party sources where the repository's build does"""
    env = dict(os.environ)
    deps = ROOT / "third_party" / "deps"
    if "GFS_DEPS_DIR" not in env and deps.is_dir():
        env["GFS_DEPS_DIR"] = str(deps)
    binary = ROOT / BUILD
    shutil.rmtree(binary, ignore_errors=True)
    steps = [run("configure", ["cmake", "--preset", "submission", "-B", str(binary)], tree, env)]
    if steps[-1].ok:
        steps.append(run("build", ["cmake", "--build", str(binary), f"-j{JOBS}"], tree, env))
    if steps[-1].ok:
        mount = binary / "deploy" / "native" / "guildfs_mount"
        steps[-1].note = "guildfsd and guildfs_mount" if mount.is_file() else "guildfsd (no FUSE)"
    return steps


def refuses_baseline(guildfsd: Path) -> Step:
    """the backend refuses at start a guildfs.ini that names a baseline it does not hold"""
    ini = ROOT / OUT / "baseline.ini"
    ini.write_text("[modules]\nplacement = round_robin\n", "utf-8")
    start = time.monotonic()
    cmd = [str(guildfsd), "--setup", str(ini), "serve"]
    try:
        done = subprocess.run(cmd, capture_output=True, text=True, timeout=30, check=False)
    except subprocess.TimeoutExpired:
        return Step("refuses a baseline", False, time.monotonic() - start, "it started")
    said = (done.stdout + done.stderr).strip()
    ok = done.returncode != 0 and "this build holds no baseline of placement" in said
    print(f"== refuses a baseline: {'ok' if ok else 'FAILED'}: {said}", flush=True)
    return Step("refuses a baseline", ok, time.monotonic() - start, said.replace("|", "/"))


def prebuilt(tree: Path) -> list[Step]:
    """what the tree's bin/ holds beside the Linux backend: the Spark connector's jar, built here
    from the tree's spark/, and the Windows backend, built from this same tree with MinGW on
    Windows and handed over as $GFS_WINDOWS_EXE (this script runs on Linux)"""
    steps = [run("spark jar", ["bash", "spark/build.sh"], tree)]
    jar = tree / "spark" / "build" / "guildfs-spark.jar"
    if steps[-1].ok and jar.is_file():
        shutil.copy2(jar, tree / "bin" / jar.name)
    shutil.rmtree(tree / "spark" / "build", ignore_errors=True)
    exe = os.environ.get("GFS_WINDOWS_EXE", "")
    given = bool(exe) and Path(exe).is_file()
    if given:
        shutil.copy2(exe, tree / "bin" / "guildfsd.exe")
    steps.append(Step("windows binary", given or not exe, 0.0, "bin/guildfsd.exe" if given else "not given"))
    return steps


def prove(tree: Path) -> list[Step]:
    """the build, the tree's own benchmark with the tree's own command and binary, then the
    scenarios and the NAT scenario against the backend it made"""
    steps = build(tree)
    guildfsd = ROOT / BUILD / "deploy" / "native" / "guildfsd"
    if not steps[-1].ok or not guildfsd.is_file():
        return steps
    (tree / "bin").mkdir(exist_ok=True)
    steps.append(run("binary", ["strip", "-o", str(tree / "bin" / "guildfsd"), str(guildfsd)], ROOT))
    mount = ROOT / BUILD / "deploy" / "native" / "guildfs_mount"
    if mount.is_file():
        steps.append(
            run("mount binary", ["strip", "-o", str(tree / "bin" / "guildfs_mount"), str(mount)], ROOT)
        )
    steps.append(run("simulator", [str(ROOT / BUILD / "bench" / "bench_routing")], ROOT))
    steps += prebuilt(tree)
    small = {**os.environ, "GFS_LAN_BIG_MIB": "16", "GFS_LAN_SHARED_MIB": "8"}
    lan = [sys.executable, "-m", "tools.eval.lan", "--guildfsd", "bin/guildfsd"]
    steps.append(run("benchmark", lan, tree, small))
    steps.append(run("quickstart", ["bash", "quickstart.sh"], tree))
    steps.append(refuses_baseline(guildfsd))
    env = {**os.environ, "GUILDFSD": str(guildfsd)}
    sim = [sys.executable, "-m", "unittest", "discover", "-s", "tests/sim", "-t", "."]
    steps.append(run("scenarios", sim, ROOT, env))
    # the submitted cipher: the scenario's own default, xchacha, is not in the submitted build
    nat = {**os.environ, "GFS_NAT_MODE": "relayed", "GFS_PYTHON": sys.executable}
    nat["GFS_NAT_MODULES"] = "cipher = aegis"
    steps.append(run("nat", ["bash", "deploy/nat/run.sh", str(guildfsd)], tree, nat))
    return steps


def commit() -> str:
    done = subprocess.run(
        ["git", "rev-parse", "--short", "HEAD"],
        cwd=ROOT,
        capture_output=True,
        text=True,
        check=False,
    )
    if done.returncode == 0:
        return done.stdout.strip()
    return os.environ.get("GFS_COMMIT", "unknown")


def report(chosen: dict[str, list[str]], lines: dict[str, int], steps: list[Step]) -> str:
    """eval/submission.md"""
    out = [
        "# Submission",
        "",
        f"Written by `python -m tools.submission` on {datetime.date.today()}, commit {commit()}.",
        f"The tree is `{TREE.as_posix()}/`, built with the `submission` preset (gcc, "
        "GFS_BASELINES and GFS_TESTS off). It ships no C++ tests: they are written against the "
        "baselines.",
        "",
        "| Module | Implementations | Code lines |",
        "|---|---|---|",
    ]
    for module, n in lines.items():
        if not module.startswith("("):
            out.append(f"| {module} | {', '.join(chosen.get(module, [])) or '(shared)'} | {n} |")
    out.append(f"| **core/ total** | | **{lines['(core total)']}** |")
    out += ["", f"Apart: app/ {lines['(app)']} lines, the TUI {lines['(tui)']} Python lines.", ""]
    out += ["## Left out", ""] + [f"- {x}" for x in LEFT_OUT]
    found = implementations(ROOT)
    for module, names in sorted(found.items()):
        unused = sorted(set(names) - set(chosen[module]))
        out += [f"- core/{module}/{n}" for n in unused]
    out += ["", "## Proof", "", "| Step | Result | Seconds | Note |", "|---|---|---|---|"]
    out += [f"| {s.name} | {'ok' if s.ok else 'FAILED'} | {s.seconds:.0f} | {s.note} |" for s in steps]
    return "\n".join(out) + "\n"


def main() -> None:
    chosen = held(ROOT, submitted_modules())
    files = profile(ROOT, submitted_modules())
    tree = write_tree(ROOT, files)
    lines = count(tree)
    print(f"{len(files)} files in {TREE.as_posix()}, core/ {lines['(core total)']} code lines")
    print("the tree ships no C++ tests: they are written against the baselines")
    steps = restyle(tree)
    steps += prove(tree) if all(s.ok for s in steps) else []
    for junk in [p for p in tree.rglob("*") if p.is_dir() and p.name in JUNK]:
        shutil.rmtree(junk, ignore_errors=True)  # what the formatter and the proof's runs left
    shutil.make_archive(str(ROOT / ARCHIVE), "zip", root_dir=ROOT / OUT, base_dir=TREE.name)
    print(f"packed {ARCHIVE.as_posix()}.zip")
    (ROOT / REPORT).write_text(report(chosen, lines, steps), "utf-8")
    print(f"wrote {REPORT.as_posix()}")
    sys.exit(0 if all(s.ok for s in steps) else 1)


if __name__ == "__main__":
    main()
