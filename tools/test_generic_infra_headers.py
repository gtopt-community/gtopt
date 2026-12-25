# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Generic infrastructure headers stay free of planning headers.

Programs built on gtopt's sources without its planning model (e.g.
gtopt-stability) include these headers.  Their transitive
``#include <gtopt/...>`` closure must not reach a planning header: the
moment one of them pulls ``planning_enums.hpp``, ``planning_options*.hpp``
or a scene / stage / phase type, the reuse breaks again.
"""

from __future__ import annotations

import re
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parent.parent
INCLUDE = ROOT / "include"

_INCLUDE_RE = re.compile(r'^\s*#\s*include\s*[<"](gtopt/[^>"]+)[>"]', re.MULTILINE)

#: header -> headers its closure must not contain (by name prefix)
GENERIC_HEADERS = (
    "gtopt/signal_handling.hpp",
    "gtopt/signal_manager.hpp",
    "gtopt/solver_status_document.hpp",
    "gtopt/table_access.hpp",
    "gtopt/table_file_writer.hpp",
)

FORBIDDEN_PREFIXES = (
    "gtopt/planning",
    "gtopt/scene",
    "gtopt/stage",
    "gtopt/phase",
    "gtopt/scenario",
    "gtopt/system",
    "gtopt/simulation",
    "gtopt/sddp",
    "gtopt/output_context",
    "gtopt/output_plan",
)


def include_closure(header: str) -> set[str]:
    """All ``gtopt/...`` headers reachable from *header* (itself included)."""
    seen: set[str] = set()
    todo = [header]
    while todo:
        name = todo.pop()
        if name in seen:
            continue
        seen.add(name)
        path = INCLUDE / name
        if not path.is_file():
            continue  # generated header (build tree) or not ours
        todo.extend(_INCLUDE_RE.findall(path.read_text(encoding="utf-8")))
    return seen


def test_include_regex_finds_both_spellings() -> None:
    text = '#include <gtopt/a.hpp>\n  #  include "gtopt/b.hpp"\n#include <vector>\n'
    assert _INCLUDE_RE.findall(text) == ["gtopt/a.hpp", "gtopt/b.hpp"]


def test_closure_follows_includes() -> None:
    closure = include_closure("gtopt/signal_manager.hpp")
    assert "gtopt/signal_manager.hpp" in closure
    assert "gtopt/signal_handling.hpp" in closure
    assert "gtopt/enum_option.hpp" in closure


@pytest.mark.parametrize("header", GENERIC_HEADERS)
def test_generic_header_has_no_planning_dependency(header: str) -> None:
    assert (INCLUDE / header).is_file(), header
    bad = sorted(
        h
        for h in include_closure(header)
        if any(h.startswith(prefix) for prefix in FORBIDDEN_PREFIXES)
    )
    assert not bad, f"{header} reaches planning headers: {bad}"


def test_planning_enums_still_exports_signal_handling() -> None:
    """Every former user of planning_enums.hpp keeps seeing the enum."""
    assert "gtopt/signal_handling.hpp" in include_closure("gtopt/planning_enums.hpp")
    text = (INCLUDE / "gtopt/planning_enums.hpp").read_text(encoding="utf-8")
    assert "enum class SignalHandling" not in text
    moved = (INCLUDE / "gtopt/signal_handling.hpp").read_text(encoding="utf-8")
    assert "enum class SignalHandling" in moved
    assert '{.name = "graceful", .value = SignalHandling::graceful}' in moved
    assert '{.name = "os", .value = SignalHandling::os}' in moved
