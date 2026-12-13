# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt_shared case readers accept <name>.json.zst / .json.gz planning files."""

from __future__ import annotations

import gzip
import json
from pathlib import Path

import pytest

from gtopt_shared import case_credential as cc
from gtopt_shared import results_writer, status
from gtopt_shared.case_reader import GtoptCase
from gtopt_shared.committed_csv import zstd_compress
from gtopt_shared.sanity_report import _constraint_texts
from gtopt_shared.testing import planning_json as tpj

_PLANNING = {
    "options": {"input_directory": "input", "output_directory": "out"},
    "simulation": {
        "block_array": [{"uid": 1, "duration": 1}],
        "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
        "scenario_array": [{"uid": 1}],
    },
    "system": {"name": "z", "bus_array": [{"uid": 1, "name": "b1"}]},
}


def _zst(path: Path, doc: object = None) -> Path:
    raw = json.dumps(_PLANNING if doc is None else doc).encode()
    path.write_bytes(zstd_compress(raw))
    return path


def test_gtopt_case_load_zst(tmp_path):
    p = _zst(tmp_path / "case.json.zst")
    case = GtoptCase.load(p)
    assert case.planning["system"]["name"] == "z"
    assert GtoptCase.load(tmp_path / "case.json").planning == case.planning


def test_results_writer_find_and_load(tmp_path):
    d = tmp_path / "mycase"
    d.mkdir()
    own = _zst(d / "mycase.json.zst")
    assert results_writer.find_planning_json(d) == own
    assert results_writer.load_planning(d / "mycase.json")["system"]["name"] == "z"
    own.unlink()
    other = d / "other.json.gz"
    other.write_bytes(gzip.compress(json.dumps(_PLANNING).encode()))
    (d / "notes.json").write_text('{"a": 1}', encoding="utf-8")
    (d / "broken.json.zst").write_bytes(b"junk")
    assert results_writer.find_planning_json(d) == other


def test_status_find_planning_json_and_output_dir(tmp_path):
    d = tmp_path / "c"
    d.mkdir()
    z = _zst(d / "c.json.zst")
    assert status.find_planning_json(d) == z
    assert status.find_planning_json(z) == z
    assert status.planning_output_dir(z) == d / "out"
    z.unlink()
    s = _zst(d / "c_sanitized.json.zst")
    _zst(d / "a.json.zst")
    assert status.find_planning_json(d) == s
    assert status.find_planning_json(d, prefer_sanitized=False) == d / "a.json.zst"
    assert status.find_planning_json(tmp_path / "missing") is None


def test_testing_find_planning_json(tmp_path):
    z = _zst(tmp_path / "case.json.zst")
    _zst(tmp_path / "case_state.json.zst")
    assert tpj.find_planning_json(tmp_path) == z


def test_credential_certifies_compressed_planning(tmp_path):
    (tmp_path / "input").mkdir()
    doc = dict(_PLANNING)
    doc["system"] = dict(_PLANNING["system"], system_file="sys.json")
    z = _zst(tmp_path / "case.json.zst", doc)
    sysz = _zst(tmp_path / "sys.json.zst", {"system": {}})
    files = dict((p, role) for role, p in cc.collect_case_files(z))
    assert files[z.resolve()] == "planning_json"
    # x.json named, x.json.zst stored: the stored file is certified.
    assert files[sysz.resolve()] == "system_file"
    cred = cc.build_credential(z, tool="t", version="1", author="a")
    by_path = {s["name"]: s for s in cred["subject"]}
    # Hash of the bytes on disk (the compressed bytes).
    assert by_path["case.json.zst"]["digest"]["sha256"] == cc.sha256_file(z)


def test_constraint_texts_compressed_json_file(tmp_path):
    ucs = [{"name": "uc1", "expression": "x <= 1"}]
    (tmp_path / "uc.json.zst").write_bytes(zstd_compress(json.dumps(ucs).encode()))
    (tmp_path / "c.pampl").write_text("constraint c2: y <= 2;", encoding="utf-8")
    system = {"user_constraint_files": ["uc.json"], "user_constraint_file": "c.pampl"}
    out = _constraint_texts(system, tmp_path, None)
    assert ("uc1", "x <= 1") in out
    assert any(name == "c2" for name, _ in out)


@pytest.mark.parametrize("name", ["case.json", "case.json.zst"])
def test_role_for(name):
    assert cc._role_for(Path(name)) == "system_file"  # pylint: disable=protected-access
