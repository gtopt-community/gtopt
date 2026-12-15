# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt_check_json loads <name>.json.zst / bare stems."""

from __future__ import annotations

import json

import pytest

from gtopt_check_json.gtopt_check_json import _load_planning
from gtopt_shared.committed_csv import zstd_compress


def test_load_planning_zst_and_stem(tmp_path):
    (tmp_path / "c.json.zst").write_bytes(zstd_compress(b'{"system": {"name": "z"}}'))
    for arg in (tmp_path / "c.json.zst", tmp_path / "c.json", tmp_path / "c"):
        planning, case_dir = _load_planning([str(arg)])
        assert planning["system"]["name"] == "z"
        assert case_dir == str(tmp_path.resolve())


@pytest.mark.parametrize("name", ["missing", "missing.json"])
def test_load_planning_missing(tmp_path, capsys, name):
    with pytest.raises(SystemExit):
        _load_planning([str(tmp_path / name)])
    assert "missing.json" in capsys.readouterr().err


def test_merge_plain_and_compressed(tmp_path):
    (tmp_path / "a.json").write_text(
        json.dumps({"options": {"x": 1}}), encoding="utf-8"
    )
    (tmp_path / "b.json.zst").write_bytes(zstd_compress(b'{"options": {"y": 2}}'))
    planning, _ = _load_planning([str(tmp_path / "a"), str(tmp_path / "b.json")])
    assert planning["options"] == {"x": 1, "y": 2}
