# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt_daily finds a converter case stored as <name>.json.zst."""

from __future__ import annotations

import json

import pytest

from gtopt_daily.base import find_case_json
from gtopt_shared.committed_csv import zstd_compress


def test_find_case_json_compressed(tmp_path):
    doc = json.dumps({"simulation": {}, "system": {}}).encode()
    (tmp_path / "case.json.zst").write_bytes(zstd_compress(doc))
    (tmp_path / "case_state.json.zst").write_bytes(zstd_compress(doc))
    (tmp_path / "bad.json.zst").write_bytes(b"junk")
    assert find_case_json(tmp_path) == tmp_path / "case.json.zst"
    (tmp_path / "case2.json").write_bytes(doc)
    with pytest.raises(FileNotFoundError):
        find_case_json(tmp_path)
