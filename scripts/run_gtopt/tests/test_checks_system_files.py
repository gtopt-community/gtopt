# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""run_gtopt pre-flight: a missing system_files fragment fails the check."""

from __future__ import annotations

import json

from run_gtopt._checks import check_input_files


def _write(path, data):
    path.write_text(json.dumps(data), encoding="utf-8")


def test_missing_fragment_fails(tmp_path):
    case = tmp_path / "case.json"
    _write(case, {"options": {}, "system": {"system_files": ["gone.json"]}})
    result = check_input_files(case)
    assert not result.passed
    assert any("gone.json" in e for e in result.errors)


def test_fragment_present_passes(tmp_path):
    case = tmp_path / "case.json"
    _write(case, {"options": {}, "system": {"system_files": ["frag.json"]}})
    _write(tmp_path / "frag.json", {"system": {}})
    result = check_input_files(case)
    assert result.passed, result.errors
