# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt_expand reads planning JSON stored as <name>.json.zst."""

from __future__ import annotations

import json

import pytest

from gtopt_expand.cli import _autodetect_planning_path, _load_reservoir_names
from gtopt_expand.pmin_flowright_expand import expand_pmin_flowright_from_file
from gtopt_shared.committed_csv import zstd_compress

_PLAN = {"system": {"reservoir_array": [{"name": "MACHICURA"}]}}


def test_autodetect_and_load_compressed(tmp_path):
    z = tmp_path / "planning.json.zst"
    z.write_bytes(zstd_compress(json.dumps(_PLAN).encode()))
    inp = tmp_path / "maule.json"
    assert _autodetect_planning_path(inp) == z
    assert _load_reservoir_names(None, inp) == {"MACHICURA"}
    assert _load_reservoir_names(str(tmp_path / "planning.json"), inp) == {"MACHICURA"}


def test_pmin_flowright_reads_zst_and_refuses_compressed_output(tmp_path):
    z = tmp_path / "p.json.zst"
    sysdoc = {"generator_array": [], "turbine_array": [], "waterway_array": []}
    z.write_bytes(zstd_compress(json.dumps({"system": sysdoc}).encode()))
    out = tmp_path / "out.json"
    assert expand_pmin_flowright_from_file(z, out) == 0
    assert (
        json.loads(out.read_text(encoding="utf-8"))["system"]["generator_array"] == []
    )
    with pytest.raises(ValueError, match="written plain"):
        expand_pmin_flowright_from_file(z, z)
