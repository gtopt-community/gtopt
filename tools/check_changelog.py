#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Lint CHANGELOG.md and the version references of the docs and code.

Checks (each one a defect that reached a release candidate):

* **truncated bullet** -- a CHANGELOG list item whose text stops
  mid-sentence (ends in a word such as "an", "the", "with", or without
  any closing punctuation) right before the next item or heading;
* **link to an unpublished file** -- a relative Markdown link of the
  CHANGELOG to a path that ``tools/public_exclude.txt`` keeps out of the
  public repository (the public changelog would link to nothing);
* **internal wording** -- phrases that only make sense inside the
  development repository ("on master's ...");
* **duplicate link definition** -- a ``[label]: url`` reference defined
  twice (Markdown silently keeps the first, so the other target is lost);
* **duplicate section heading** -- the same ``###`` heading twice under
  one ``## [version]`` (two ``### Fixed`` split one list in two);
* **phantom version** -- in the given files (default: CHANGELOG.md),
  a gtopt version that was never released and is not the version being
  prepared: with 1.4.0 released and ``project(gtopt VERSION 1.5.0)``,
  "1.4.1" names a release that will not exist.  The released sections of
  the CHANGELOG are history and are not checked for this; the section of
  the version being prepared (``## [1.5.0]`` while CMake says 1.5.0) is
  not history and is checked like ``[Unreleased]``.

    python3 tools/check_changelog.py [--warn-versions] [FILES...]
                                        # rc 1 on a finding; with
                                        # --warn-versions a phantom version
                                        # is reported but does not fail
"""

from __future__ import annotations

import fnmatch
import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent

_HEADING = re.compile(r"^## \[([^\]]+)\]")
_RELEASED = re.compile(r"^## \[(\d+)\.(\d+)\.(\d+)\]")
_ITEM = re.compile(r"^(\s*)[-*] ")
_LINK = re.compile(r"\]\(([^)\s#]+)(?:#[^)]*)?\)")
_LINK_DEF = re.compile(r"^\[([^\]]+)\]:\s*(\S+)")
_SUBHEADING = re.compile(r"^### +(.+?)\s*$")
#: Words a sentence does not end with: the item was cut.
_DANGLING = frozenset(
    {
        "a",
        "an",
        "the",
        "and",
        "or",
        "of",
        "to",
        "in",
        "on",
        "with",
        "for",
        "from",
        "by",
        "as",
        "at",
        "its",
        "their",
        "is",
        "are",
        "was",
        "were",
        "be",
        "that",
        "which",
        "than",
        "when",
        "while",
        "if",
        "into",
        "onto",
    }
)
_CLOSERS = tuple(".:;!?)]`*\"'>")
_INTERNAL = (re.compile(r"\bon master's\b", re.IGNORECASE),)


def project_version(repo: Path = REPO) -> tuple[int, int, int] | None:
    text = (repo / "CMakeLists.txt").read_text(encoding="utf-8")
    m = re.search(r"project\(\s*gtopt\s+VERSION\s+(\d+)\.(\d+)\.(\d+)", text)
    return (int(m.group(1)), int(m.group(2)), int(m.group(3))) if m else None


def released_versions(
    changelog: str, current: tuple[int, int, int] | None = None
) -> list[tuple[int, int, int]]:
    """The versions of the ``## [x.y.z]`` sections, except *current* (the
    version being prepared has its section before it is released)."""
    out = []
    for line in changelog.splitlines():
        m = _RELEASED.match(line)
        if m:
            v = (int(m.group(1)), int(m.group(2)), int(m.group(3)))
            if v != current:
                out.append(v)
    return out


def phantom_regex(
    released: list[tuple[int, int, int]], current: tuple[int, int, int] | None
) -> re.Pattern[str] | None:
    """Versions after the last release that are not the one in preparation.

    Only the patch releases of the last released minor are phantoms (the
    next minor / major is what the CMake version says): 1.4.0 released and
    1.5.0 in preparation make 1.4.1, 1.4.2, ... phantoms.
    """
    if not released or current is None:
        return None
    last = max(released)
    if current[:2] == last[:2]:
        return None  # a patch release is being prepared: nothing skipped
    alts = rf"{last[0]}\.{last[1]}\.(?:[{last[2] + 1}-9]|[1-9]\d+)"
    if last[2] >= 9:
        alts = rf"{last[0]}\.{last[1]}\.(?:[1-9]\d+)"
    return re.compile(rf"(?<![\w.-])v?{alts}(?!\w|\.\d)")


def load_excludes(repo: Path = REPO) -> list[str]:
    path = repo / "tools" / "public_exclude.txt"
    if not path.is_file():
        return []
    out = []
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if line and not line.startswith("#"):
            out.append(line)
    return out


def is_excluded(path: str, patterns: list[str]) -> bool:
    """Same matching as tools/port_to_public.py (dir/, file, glob, !re-include)."""
    hit = False
    for pat in patterns:
        neg = pat.startswith("!")
        p = pat[1:] if neg else pat
        if p.endswith("/"):
            match = path.startswith(p)
        elif any(c in p for c in "*?["):
            match = fnmatch.fnmatchcase(path, p)
        else:
            match = path == p
        if match:
            hit = not neg
    return hit


def _items(lines: list[str]) -> list[tuple[int, list[str]]]:
    """(first line number, text lines) of every top-level list item."""
    items: list[tuple[int, list[str]]] = []
    cur: list[str] | None = None
    for num, line in enumerate(lines, start=1):
        m = _ITEM.match(line)
        if m and not m.group(1):
            cur = [line]
            items.append((num, cur))
        elif cur is not None and line.strip() and (line.startswith(" ") or m):
            cur.append(line)
        else:
            cur = None
    return items


def truncated(text_lines: list[str]) -> bool:
    last = text_lines[-1].rstrip()
    if last.endswith(_CLOSERS) or last.endswith("```"):
        return False
    word = re.findall(r"[A-Za-z]+$", last)
    if word and word[0].lower() in _DANGLING:
        return True
    # A one-line item without closing punctuation: a short entry like
    # "- `foo` renamed to `bar`" is fine; one ending in a bare word after a
    # long text is a cut sentence.
    return len(" ".join(text_lines)) > 200 and bool(word)


def check_changelog(path: Path, repo: Path = REPO) -> list[str]:
    text = path.read_text(encoding="utf-8")
    lines = text.splitlines()
    rel = path.name
    out: list[str] = []
    for num, item in _items(lines):
        if truncated(item):
            out.append(f"{rel}:{num}: truncated bullet: ...{item[-1].strip()[-60:]}")
    excludes = load_excludes(repo)
    for num, line in enumerate(lines, start=1):
        for target in _LINK.findall(line):
            if "://" in target or target.startswith("mailto:"):
                continue
            norm = target.lstrip("./")
            if excludes and is_excluded(norm, excludes):
                out.append(f"{rel}:{num}: link to unpublished {target}")
        for rx in _INTERNAL:
            if rx.search(line):
                out.append(f"{rel}:{num}: internal wording: {line.strip()[:80]}")
    out += _duplicates(lines, rel)
    return out


def _duplicates(lines: list[str], rel: str) -> list[str]:
    """Link definitions defined twice; ``###`` headings repeated under one
    ``## [version]``."""
    out: list[str] = []
    links: dict[str, int] = {}
    headings: dict[str, int] = {}
    section = ""
    fence = False
    for num, line in enumerate(lines, start=1):
        if line.lstrip().startswith("```"):
            fence = not fence
        if fence:
            continue
        m = _HEADING.match(line)
        if m:
            section, headings = m.group(1), {}
            continue
        m = _SUBHEADING.match(line)
        if m:
            key = m.group(1).lower()
            if key in headings:
                out.append(
                    f"{rel}:{num}: duplicate heading '### {m.group(1)}' in "
                    f"[{section}] (first at line {headings[key]})"
                )
            else:
                headings[key] = num
            continue
        m = _LINK_DEF.match(line)
        if m:
            key = m.group(1).lower()
            if key in links:
                out.append(
                    f"{rel}:{num}: duplicate link definition [{m.group(1)}] "
                    f"(first at line {links[key]})"
                )
            else:
                links[key] = num
    return out


def check_versions(
    path: Path,
    phantom: re.Pattern[str],
    *,
    changelog: bool = False,
    current: tuple[int, int, int] | None = None,
) -> list[str]:
    try:
        text = path.read_text(encoding="utf-8")
    except (OSError, UnicodeDecodeError):
        return []
    out = []
    in_history = False
    for num, line in enumerate(text.splitlines(), start=1):
        if changelog:
            m = _HEADING.match(line)
            if m:
                in_history = m.group(1) not in (
                    "Unreleased",
                    ".".join(map(str, current)) if current else "",
                )
            if in_history:
                continue
        if phantom.search(line):
            out.append(f"{path}:{num}: unreleased version: {line.strip()[:100]}")
    return out


def main(argv: list[str] | None = None) -> int:
    args = list(sys.argv[1:] if argv is None else argv)
    warn_versions = "--warn-versions" in args
    args = [a for a in args if a != "--warn-versions"]
    changelog = REPO / "CHANGELOG.md"
    files = [Path(a) for a in args] or [changelog]
    current = project_version()
    released = released_versions(changelog.read_text(encoding="utf-8"), current)
    phantom = phantom_regex(released, current)
    findings: list[str] = []
    warnings: list[str] = []
    for f in files:
        is_cl = f.resolve() == changelog.resolve()
        if is_cl:
            findings += check_changelog(f)
        if phantom is not None:
            hits = check_versions(f, phantom, changelog=is_cl, current=current)
            (warnings if warn_versions else findings).extend(hits)
    for line in warnings:
        print(f"warning: {line}", file=sys.stderr)
    for line in findings:
        print(line, file=sys.stderr)
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main())
