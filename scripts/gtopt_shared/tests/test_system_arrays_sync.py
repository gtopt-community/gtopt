# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Drift gate: ``include/gtopt/system_arrays.hpp`` visits every System array.

``for_each_system_array`` (the element-origin tagging and the cascade
level ``exclude_files`` / ``only_files`` filter) lists the ``*_array``
members of ``System`` by hand.  A System array missing from it would be
neither tagged nor filtered, so the list must equal the JSON contract's.
"""

from __future__ import annotations

import re
from pathlib import Path

import pytest

from gtopt_shared import json_contracts as jc

REPO_ROOT = jc.find_repo_root(Path(__file__))


@pytest.mark.skipif(REPO_ROOT is None, reason="gtopt C++ headers not available")
def test_system_arrays_visitor_matches_contract() -> None:
    """Every contract array is visited once, in contract order, with its key."""
    assert REPO_ROOT is not None
    text = (REPO_ROOT / "include" / "gtopt" / "system_arrays.hpp").read_text(
        encoding="utf-8"
    )
    calls = re.findall(
        r'f\(\s*std::string_view\s*\{\s*"(\w+)"\s*\},\s*sys\.(\w+)\);', text
    )
    keys = [key for key, _ in calls]
    assert all(key == member for key, member in calls)
    assert len(keys) == len(set(keys))
    assert set(keys) == set(jc.array_types("System"))
    count = re.search(r"system_array_count = (\d+);", text)
    assert count is not None
    assert int(count.group(1)) == len(keys)
