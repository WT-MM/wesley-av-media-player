#!/usr/bin/env python3
"""Counts code the same way for every arm: count_lines.py NAME=SOURCE ...

SOURCE is a file, or FILE@SYMBOL for one definition inside it (from the line
that starts it to the brace that closes it), or @LIST, a file of such lines.

Rules. Comments and blank lines do not count, and neither does a line that
holds only braces, parentheses, ';' or ','. C++ is first laid out by
clang-format in Google style at 80 columns, so that nobody gains by long
lines. Tokens (names, numbers, strings, operators) are counted beside lines
and do not depend on layout at all. Includes, namespaces and license headers
count as written. Tests, the seam and generated code are left out by not
naming them. Blood has no such formatter: it is counted as it is written.
"""
import pathlib
import re
import subprocess
import sys

TOKEN = re.compile(r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])+\'|[A-Za-z_]\w*|\d[\w.\']*|[^\s\w]')


def without_comments(text):
    pattern = re.compile(r'("(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])+\')|//[^\n]*|/\*.*?\*/', re.S)
    return pattern.sub(lambda m: m.group(1) or ("\n" * m.group(0).count("\n")), text)


def definition(text, symbol):
    """From the first line that holds `symbol` and opens a body, to its end."""
    clean = without_comments(text)
    for match in re.finditer(r"^[^\n]*" + re.escape(symbol), clean, re.M):
        brace, end = clean.find("{", match.start()), clean.find(";", match.start())
        if brace < 0 or (0 <= end < brace):
            continue  # a declaration
        depth = 0
        for at in range(brace, len(clean)):
            depth += {"{": 1, "}": -1}.get(clean[at], 0)
            if depth == 0:
                return clean[match.start():at + 1] + "\n"
    sys.exit(f"count_lines: no definition of {symbol!r}")


def sources(argument, base):
    if argument.startswith("@"):
        path = pathlib.Path(argument[1:])
        for line in path.read_text().splitlines():
            if line.strip() and not line.startswith("#"):
                yield from sources(line.strip(), path.parent)
        return
    name, _, symbol = argument.partition("@")
    path = (base / name) if base else pathlib.Path(name)
    text = path.read_text()
    yield path, definition(text, symbol) if symbol else text


def count(path, text):
    if path.suffix in {".cpp", ".hpp", ".h", ".c", ".mm"}:
        text = subprocess.run(["clang-format", "--style={BasedOnStyle: Google, ColumnLimit: 80}"],
                              input=text, capture_output=True, text=True, check=True, timeout=60).stdout
    clean = without_comments(text)
    lines = sum(1 for line in clean.splitlines() if line.strip(" \t{}();,"))
    return lines, len(TOKEN.findall(clean))


print(f"{'':28}{'lines':>8}{'tokens':>9}")
for argument in sys.argv[1:]:
    name, _, rest = argument.partition("=")
    totals = [0, 0]
    for item in rest.split(","):
        for path, text in sources(item, None):
            for i, value in enumerate(count(path, text)):
                totals[i] += value
    print(f"{name:28}{totals[0]:8,}{totals[1]:9,}")
