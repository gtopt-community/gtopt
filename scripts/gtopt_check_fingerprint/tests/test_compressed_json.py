# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt-case treats <name>.json.zst as a planning JSON."""

from __future__ import annotations

from pathlib import Path

from gtopt_check_fingerprint._case import _planning_of, detect_kind


def test_planning_of_and_kind(tmp_path):
    assert _planning_of("d/case.json.zst") == Path("d/case.json.zst")
    assert _planning_of("d/case.json") == Path("d/case.json")
    assert _planning_of("d/gtopt_case.cred.json") is None
    assert _planning_of("d/case.parquet") is None
    z = tmp_path / "case.json.zst"
    z.write_bytes(b"x")
    assert detect_kind(z) == "case"
