# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""load_case: .json.zst with gtopt's precedence; .json.xz still works."""

from __future__ import annotations

import json
import lzma

from gtopt_reduce_network._io import load_case
from gtopt_shared.committed_csv import zstd_compress

_DOC = {"system": {"name": "r", "bus_array": [{"uid": 1, "name": "b1"}]}}


def test_load_case_variants(tmp_path):
    raw = json.dumps(_DOC).encode()
    (tmp_path / "a.json.zst").write_bytes(zstd_compress(raw))
    (tmp_path / "b.json.xz").write_bytes(lzma.compress(raw))
    a = load_case(tmp_path / "a.json")
    b = load_case(tmp_path / "b.json.xz")
    assert a.raw == b.raw
