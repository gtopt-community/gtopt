# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Summarise mini.cpp results: in-order vs out-of-order per policy.

Expects per/<case>.out files (one ``./mini cases/<case>`` run each).
Prints one row per (member, value) where some policy accepted the value:
``in/first`` results for master(str) | branch(view) | default(str) |
bounded(view).
"""

from __future__ import annotations

import glob
import os
import re
from pathlib import Path

CONFIGS = ["master(str)", "branch(view)", "default(str)", "bounded(view)"]


def parse(path: str) -> tuple[str, dict[str, str], bool]:
    """Document, result line per config, ASan report seen."""
    txt = Path(path).read_text(encoding="utf-8", errors="replace")
    head = re.search(r"^== [^:]+: (.*)$", txt, re.MULTILINE)
    doc = head.group(1) if head else ""
    res = dict(re.findall(r"^  (\w+\(\w+\))\s*: (.*)$", txt, re.MULTILINE))
    return doc, res, "AddressSanitizer" in txt


def field(result: str, member: str) -> str:
    """The parsed value of one member, or ERR."""
    if result.startswith("ERR"):
        return "ERR"
    match = re.search(rf"\b{member}=(\[[^\]]*\]|\S+)", result)
    return match.group(1) if match else "?"


def main() -> None:
    """Print the acceptance table."""
    for path in sorted(glob.glob("per/*-in.json.out")):
        key = os.path.basename(path)[: -len("-in.json.out")]
        member = key.rsplit("-", 1)[0]
        doc_in, r_in, a_in = parse(path)
        _, r_first, a_first = parse(path.replace("-in.json", "-first.json"))
        val_match = re.search(rf'"{member}": (.*?)(, "|\}}$)', doc_in)
        val = val_match.group(1) if val_match else "?"
        cells = [
            (field(r_in.get(c, ""), member), field(r_first.get(c, ""), member))
            for c in CONFIGS
        ]
        asan = a_in or a_first
        if asan or any(v != "ERR" for pair in cells for v in pair):
            row = " | ".join(f"{a}/{b}" for a, b in cells)
            print(f"{member:5} {val:28} {row} {'ASAN' if asan else ''}")


if __name__ == "__main__":
    main()
