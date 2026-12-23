"""The code style, applied or checked (docs/Instructions.md section 3).

clang-format lays the C++ out (.clang-format: tabs, 110 columns); then every brace that opens a
block is attached to what it follows, `f(){`, `if (x){`, `} else{`, which clang-format cannot do.
Shell functions get the same brace. Python is ruff's.

  python -m tools.style [paths...]            rewrite the sources (default: every tracked one)
  python -m tools.style --check [paths...]    name the files out of style; exit status 1 if any
"""

from __future__ import annotations

import re
import subprocess
import sys
from pathlib import Path

CPP = (".cpp", ".hpp")
# a line that ends in ` {`, with a comment after it or not
OPENS = re.compile(r"^(?P<head>.*\S) \{(?P<tail>\s*(//.*)?)$")
# what a block's brace follows: a closing bracket, a name or keyword, a string (extern "C"), the
# & of a function on references
BEFORE_BLOCK = re.compile(r'[\w)\]>}&"]$')
SHELL_FUNCTION = re.compile(r"^(\w+)\(\) \{(\s*#.*)?$")
HEREDOC = re.compile(r"(?<!<)<<(?!<)-?\s*['\"]?(\w+)['\"]?")
SHELL_INDENT = re.compile(r"^(?:  )+")


# whether the ` {` ending a line whose text before it is `head` opens a block
def opens_block(head: str) -> bool:
    text = head.lstrip()
    if text.startswith(("//", "*", "#")) or text.split()[-1] == "return":
        return False
    return BEFORE_BLOCK.search(head) is not None


# `source` with every block's brace attached
def attach(source: str) -> str:
    out = []
    for line in source.split("\n"):
        m = OPENS.match(line)
        out.append(m["head"] + "{" + m["tail"] if m and opens_block(m["head"]) else line)
    return "\n".join(out)


def styled_cpp(path: Path) -> str:
    done = subprocess.run(
        ["clang-format", "--style=file", f"--assume-filename={path}"],
        input=path.read_bytes(),
        capture_output=True,
        check=True,
    )
    return attach(done.stdout.decode("utf-8"))


# tabs for each two spaces of indentation and `name(){`; a here-document is left as it is
def styled_shell(path: Path) -> str:
    out = []
    until = None
    for line in path.read_text(encoding="utf-8").split("\n"):
        if until is not None:
            out.append(line)
            until = None if line.strip() == until else until
            continue
        tabbed = SHELL_INDENT.sub(lambda m: "\t" * (len(m[0]) // 2), line)
        out.append(SHELL_FUNCTION.sub(r"\1(){\2", tabbed))
        started = HEREDOC.search(line)
        until = started[1] if started else None
    return "\n".join(out)


def tracked() -> list[Path]:
    listed = subprocess.run(
        ["git", "ls-files", "*.cpp", "*.hpp", "*.sh"], capture_output=True, text=True, check=True
    )
    return [Path(p) for p in listed.stdout.split("\n") if p and not p.startswith("third_party/")]


def main(argv: list[str]) -> int:
    check = "--check" in argv
    paths = [Path(a) for a in argv if a != "--check"] or tracked()
    off = []
    for path in paths:
        styled = styled_cpp(path) if path.suffix in CPP else styled_shell(path)
        if styled.encode("utf-8") == path.read_bytes():
            continue
        off.append(path)
        if not check:
            path.write_bytes(styled.encode("utf-8"))
    for path in off if check else []:
        print(f"not in style: {path}")
    return 1 if check and off else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
