"""Trims the comments of a source tree to what the submission keeps: one line above each function
that is not trivial, and nothing more.

C++ and Java: a block of `//` lines right above a function, outside any function's body, is kept
as its first sentence on one line, unless the function's definition fits one line; every other
comment goes (one between two includes leaves an empty line in its place). Python: a function's
docstring keeps its first line, unless the function is one statement long; a module's docstring
stays only where the code reads `__doc__`; every other docstring and every `#` comment goes, but
for the first line of a script.

Usage: python -m tools.trim_comments DIR   (rewrites the files under DIR in place)
"""

from __future__ import annotations

import ast
import io
import re
import sys
import tokenize
from pathlib import Path

WIDTH = 110
CODE = {".cpp", ".hpp", ".java"}
TYPE = re.compile(r"\b(namespace|class|struct|union|enum|interface)\b")
NOT_A_FUNCTION = re.compile(r"^\s*(#|using\b|typedef\b|static_assert\b|namespace\b|class\b|struct\b|enum\b)")
LOOK_AHEAD = 8  # lines a declaration may take before its brace or semicolon


def scan(line: str) -> tuple[str, list[str]]:
    """a line's code without its `//` comment, and its braces in order; what is inside a string
    or a character counts as neither"""
    braces: list[str] = []
    quote, i = "", 0
    while i < len(line):
        c = line[i]
        if quote:
            i += 1 if c == "\\" else 0
            quote = "" if c == quote else quote
        elif c in "\"'":
            quote = c
        elif line.startswith("//", i):
            return line[:i], braces
        elif c in "{}":
            braces.append(c)
        i += 1
    return line, braces


def one_line(block: list[str]) -> str:
    """a comment block as its first sentence, cut at a clause if it is longer than a line"""
    indent = block[0][: len(block[0]) - len(block[0].lstrip())]
    text = " ".join(line.strip()[2:].strip() for line in block)
    text = re.sub(r" ?\(Architecture §[^)]*\)", "", text)
    first = re.split(r"(?<=[^.\d])\. |(?<=\w): (?=[a-z])", text, maxsplit=1)[0].rstrip(".:; ")
    room = WIDTH - len(indent.expandtabs(4)) - 3
    if len(first) > room:
        cut = max(first.rfind(mark, 0, room) for mark in ("; ", ", ", ": ", " ("))
        first = first[: cut if cut > room // 4 else first.rfind(" ", 0, room)].rstrip(",;:( ")
    return f"{indent}// {first}"


def explains_function(following: list[str]) -> bool:
    """whether the code after a comment block declares or defines a function that is not trivial:
    a parenthesis before any `=`, and no definition closed on its own line"""
    declared = ""
    for line in following[:LOOK_AHEAD]:
        code = scan(line)[0]
        declared += " " + code.strip()
        if "{" in code or code.rstrip().endswith(";"):
            break
    declared = re.sub(r"^\s*(template\s*<[^>]*>|\[\[\w+\]\]|@\w+)\s*", "", declared)
    if NOT_A_FUNCTION.match(declared) or "(" not in declared:
        return False
    head = declared.split("(")[0]
    return "=" not in head.replace("operator=", "") and not (
        "{" in declared and declared.rstrip().endswith("}")
    )


def trim_code(text: str) -> str:
    """C++ or Java source with its comments trimmed"""
    lines = text.split("\n")
    out: list[str] = []
    bodies: list[bool] = []  # for each open brace, whether it opened a function's body or the like
    block: list[str] = []
    pending = ""  # code since the last brace or semicolon: what the next brace opens
    for i, line in enumerate(lines):
        code, found = scan(line)
        if not code.strip() and code != line:
            block.append(line)
            continue
        if block and code.strip() and not any(bodies) and explains_function(lines[i:]):
            out.append(one_line(block))
        elif block and code.startswith("#include") and out and out[-1].startswith("#include"):
            out.append("")  # where a comment kept two includes apart
        block.clear()
        out.append(code.rstrip())
        for brace in found:
            if brace == "{":
                opener = pending + " " + code.split("{")[0]
                bodies.append(not TYPE.search(opener) or "(" in opener)
                pending = ""
            elif bodies:
                bodies.pop()
        pending = "" if code.rstrip().endswith((";", "}", "{")) else pending + " " + code.strip()
    return re.sub(r"\n{3,}", "\n\n", "\n".join(out))


def _docstring(node: ast.AST) -> ast.Expr | None:
    if not isinstance(node, ast.Module | ast.ClassDef | ast.FunctionDef | ast.AsyncFunctionDef):
        return None
    first = node.body[0] if node.body else None
    if (
        isinstance(first, ast.Expr)
        and isinstance(first.value, ast.Constant)
        and isinstance(first.value.value, str)
    ):
        return first
    return None


def trim_python(text: str) -> str:
    """Python source with its docstrings shortened and its comments removed"""
    lines = text.split("\n")
    cuts: list[tuple[int, int, list[str]]] = []  # the lines a docstring spans, and what replaces them
    for node in ast.walk(ast.parse(text)):
        doc = _docstring(node)
        if doc is None or doc.end_lineno is None:
            continue
        kept: list[str] = []
        only = len(node.body) == 1  # type: ignore[attr-defined]
        if isinstance(node, ast.Module):
            if "__doc__" in text:
                continue
        elif (isinstance(node, ast.FunctionDef | ast.AsyncFunctionDef) and len(node.body) > 2) or only:
            first = doc.value.value.strip().split("\n")[0].strip()  # type: ignore[attr-defined]
            kept = [" " * doc.col_offset + f'"""{first}"""']
        cuts.append((doc.lineno, doc.end_lineno, kept))
    for start, end, kept in sorted(cuts, reverse=True):
        lines[start - 1 : end] = kept
    text = "\n".join(lines)
    drop: dict[int, int] = {}  # line -> the column a comment starts at
    for token in tokenize.generate_tokens(io.StringIO(text).readline):
        if token.type == tokenize.COMMENT and not token.string.startswith("#!"):
            drop[token.start[0]] = token.start[1]
    out = []
    for number, line in enumerate(text.split("\n"), 1):
        kept_line = line[: drop[number]].rstrip() if number in drop else line
        if kept_line or number not in drop:
            out.append(kept_line)
    return re.sub(r"\n{4,}", "\n\n\n", "\n".join(out))


def trim(root: Path) -> int:
    """trims every source under `root`; how many files changed"""
    changed = 0
    for path in sorted(root.rglob("*")):
        if path.is_file() and path.suffix in CODE | {".py"}:
            before = path.read_text(encoding="utf-8")
            after = trim_python(before) if path.suffix == ".py" else trim_code(before)
            if after != before:
                path.write_text(after, encoding="utf-8", newline="\n")
                changed += 1
    return changed


if __name__ == "__main__":
    print(f"{trim(Path(sys.argv[1]))} files trimmed")
