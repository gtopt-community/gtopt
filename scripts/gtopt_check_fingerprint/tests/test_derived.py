# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Derived copies of certified cases: run_gtopt --export-json +
``gtopt-case verify`` / ``inspect`` of the ``.derived.json`` chain."""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

import pytest

from gtopt_check_fingerprint import _case
from gtopt_check_fingerprint._derived import (
    is_derived,
    resolve_derived_path,
    verify_derived,
)
from gtopt_cuts.signing import generate_keypair, write_keypair
from gtopt_shared import case_credential as cc
from gtopt_shared.derived_input import derived_path_for
from gtopt_shared.json_planning import write_planning
from run_gtopt._export import export_provenance
from run_gtopt._sanitize import sanitize_json

CASE: dict[str, Any] = {
    "options": {
        "output_compression": "uncompressed",
        "input_format": "csv",
        "input_directory": "input",
    },
    "simulation": {
        "block_array": [{"uid": 1, "duration": 1}],
        "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
        "scenario_array": [{"uid": 1}],
    },
    "system": {
        "name": "derived_case",
        "bus_array": [{"uid": 1, "name": "b1"}],
        "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "lmax": "lmax"}],
    },
}


@pytest.fixture(autouse=True)
def _reset() -> Any:
    cc.reset_settings()
    yield
    cc.reset_settings()


def _signed_case(tmp_path: Path) -> tuple[Path, Path]:
    """A converter-signed case in tmp_path/case; returns (json, trust dir)."""
    key = generate_keypair()
    trust = tmp_path / "trust"
    trust.mkdir()
    secret = tmp_path / "k.key"
    write_keypair(key, secret, trust / "k.pub")
    case = tmp_path / "case"
    table = case / "input" / "Demand" / "lmax.csv"
    table.parent.mkdir(parents=True)
    table.write_text("stage,block,uid,value\n1,1,1,50\n", encoding="utf-8")
    cc.configure(
        None, tool="unit", version="9.9", author="tester", sign_key=str(secret)
    )
    return write_planning(CASE, case / "case.json"), trust


def _export(js: Path, export: Path, **kw: Any) -> Path | None:
    out = sanitize_json(js, export_path=export, **kw)
    assert out is not None
    return export_provenance(
        js, export, compression=kw.get("compression"), threads=kw.get("threads")
    )


def _verify(target: Path, trust: Path, *extra: str) -> int:
    return _case.main(["verify", str(target), "--trust-dir", str(trust), *extra])


def test_certified_export_verifies_as_derived(tmp_path: Path, capsys: Any) -> None:
    js, trust = _signed_case(tmp_path)
    export = tmp_path / "elsewhere" / "run.json"
    export.parent.mkdir()
    stmt = _export(js, export, compression="zstd", threads=4)
    assert stmt == derived_path_for(export)
    assert stmt is not None and stmt.name == "run.derived.json"
    pred = json.loads(stmt.read_text(encoding="utf-8"))["predicate"]
    assert pred["certified"] is True, pred["reason"]
    assert pred["source"]["planning_json"]["path"] == "../case/case.json"
    # input_directory became absolute; compression and threads were set.
    assert pred["transformation"]["changed_members"] == [
        "options.input_directory",
        "options.output_compression",
        "options.solver_options.threads",
    ]
    assert pred["transformation"]["parameters"] == {
        "output_compression": "zstd",
        "threads": 4,
    }

    r = verify_derived(export, _case.load_trust_dir(trust))
    assert r.integrity_ok, r.all_problems
    assert r.trusted
    assert r.source is not None and r.source.files_verified == 2
    assert _case.detect_kind(export) == "derived"
    assert _case.detect_kind(stmt) == "derived"
    assert is_derived(export) and is_derived(stmt)
    assert not is_derived(tmp_path)
    assert resolve_derived_path(stmt) == stmt

    assert _verify(export, trust, "--strict") == 0
    out = capsys.readouterr().out
    assert out.startswith("OK: derived copy run.json: 3 run-environment member(s)")
    assert _verify(stmt, trust, "--json") == 0
    rep = json.loads(capsys.readouterr().out)
    assert rep["kind"] == "derived" and rep["certified"] and not rep["uncertified"]
    assert rep["signature"] == "verified"
    assert _case.main(["inspect", str(export)]) == 0
    out = capsys.readouterr().out
    assert "certified  : True" in out and "options.input_directory" in out
    assert _case.main(["inspect", str(export), "--json"]) == 0
    assert json.loads(capsys.readouterr().out)["predicate"]["certified"] is True


def test_strict_needs_trusted_source_key(tmp_path: Path, capsys: Any) -> None:
    js, _ = _signed_case(tmp_path)
    export = tmp_path / "case" / "export.json"
    _export(js, export, threads=2)
    empty = tmp_path / "empty_trust"
    empty.mkdir()
    assert _verify(export, empty) == 0
    assert _verify(export, empty, "--strict") == 1
    assert "hint: --strict needs a signature" in capsys.readouterr().out


def test_tampered_copy_fails(tmp_path: Path, capsys: Any) -> None:
    js, trust = _signed_case(tmp_path)
    export = tmp_path / "case" / "export.json"
    _export(js, export, threads=2)
    data = json.loads(export.read_text(encoding="utf-8"))
    data["options"]["demand_fail_cost"] = 1.0
    export.write_text(json.dumps(data), encoding="utf-8")
    assert _verify(export, trust) == 1
    out = capsys.readouterr().out
    assert out.startswith("FAIL:")
    assert "modified after the export" in out
    assert "model data or options: options.demand_fail_cost" in out


def test_model_change_is_uncertified_not_tampered(tmp_path: Path, capsys: Any) -> None:
    js, trust = _signed_case(tmp_path)
    # A sanitizer FIX (a model option, not a run-environment member).
    data = json.loads(js.read_text(encoding="utf-8"))
    data["options"]["scale_objective"] = 0
    js.write_text(json.dumps(data), encoding="utf-8")
    export = tmp_path / "case" / "export.json"
    stmt = _export(js, export)
    assert stmt is not None
    pred = json.loads(stmt.read_text(encoding="utf-8"))["predicate"]
    assert pred["certified"] is False
    assert "model data or options: options.scale_objective" in pred["reason"]
    assert _verify(export, trust) == 1
    out = capsys.readouterr().out
    assert out.startswith("UNCERTIFIED: derived copy export.json: NOT certified")
    assert _verify(export, trust, "--json") == 1
    rep = json.loads(capsys.readouterr().out)
    assert rep["verdict"] == "UNCERTIFIED" and rep["problems"] == []
    assert _case.main(["inspect", str(stmt)]) == 0
    assert "reason     :" in capsys.readouterr().out


def test_other_inputs_are_uncertified(tmp_path: Path) -> None:
    """A copy elsewhere with a relative input_directory reaches other data."""
    js, trust = _signed_case(tmp_path)
    other = tmp_path / "other"
    (other / "input").mkdir(parents=True)
    (other / "input" / "x.csv").write_text("a\n1\n", encoding="utf-8")
    export = other / "copy.json"
    export.write_text(js.read_text(encoding="utf-8"), encoding="utf-8")
    stmt = export_provenance(js, export, compression=None, threads=None)
    assert stmt is not None
    pred = json.loads(stmt.read_text(encoding="utf-8"))["predicate"]
    assert pred["certified"] is False
    assert "other input files" in pred["reason"]
    assert "1 certified input(s) not reached" in pred["reason"]
    assert "1 other input(s) reached" in pred["reason"]
    r = verify_derived(export, _case.load_trust_dir(trust))
    assert r.uncertified and not r.integrity_ok


def test_chain_breaks_fail(tmp_path: Path) -> None:
    js, trust = _signed_case(tmp_path)
    export = tmp_path / "case" / "export.json"
    stmt = _export(js, export, threads=2)
    assert stmt is not None
    keys = _case.load_trust_dir(trust)
    good = stmt.read_text(encoding="utf-8")

    # 1. a certified input table changed after the export
    table = tmp_path / "case" / "input" / "Demand" / "lmax.csv"
    table.write_text("stage,block,uid,value\n1,1,1,99\n", encoding="utf-8")
    r = verify_derived(export, keys)
    assert not r.integrity_ok
    assert any("source credential:" in p for p in r.all_problems)
    table.write_text("stage,block,uid,value\n1,1,1,50\n", encoding="utf-8")
    assert verify_derived(export, keys).integrity_ok

    # 2. recorded changed members do not match
    doc = json.loads(good)
    doc["predicate"]["transformation"]["changed_members"] = []
    stmt.write_text(json.dumps(doc), encoding="utf-8")
    r = verify_derived(export, keys)
    assert any("changed_members does not match" in p for p in r.problems)

    # 3. source JSON / credential digests recorded wrong
    doc = json.loads(good)
    doc["predicate"]["source"]["planning_json"]["digest"]["sha256"] = "0" * 64
    doc["predicate"]["source"]["case_credential"]["digest"]["sha256"] = "0" * 64
    stmt.write_text(json.dumps(doc), encoding="utf-8")
    r = verify_derived(export, keys)
    assert any("planning JSON" in p and "changed" in p for p in r.problems)
    assert any("source credential" in p and "changed" in p for p in r.problems)

    # 4. source JSON or credential missing
    doc = json.loads(good)
    doc["predicate"]["source"]["planning_json"]["path"] = "nope.json"
    stmt.write_text(json.dumps(doc), encoding="utf-8")
    assert "missing" in verify_derived(export, keys).problems[0]
    doc = json.loads(good)
    doc["predicate"]["source"]["case_credential"]["path"] = "nope.cred.json"
    stmt.write_text(json.dumps(doc), encoding="utf-8")
    assert "missing" in verify_derived(export, keys).problems[-1]

    # 5. the source JSON is not the one the credential certifies
    doc = json.loads(good)
    alt = tmp_path / "case" / "alt.json"
    alt.write_text(js.read_text(encoding="utf-8"), encoding="utf-8")
    doc["predicate"]["source"]["planning_json"]["path"] = "alt.json"
    stmt.write_text(json.dumps(doc), encoding="utf-8")
    r = verify_derived(export, keys)
    assert any("does not certify alt.json" in p for p in r.problems)

    # 6. the exported copy is gone
    stmt.write_text(good, encoding="utf-8")
    export.unlink()
    r = verify_derived(stmt, keys)
    assert "is missing" in r.problems[0]
    assert "source case not verified" in _case_summary(stmt, trust)


def _case_summary(stmt: Path, trust: Path) -> str:
    args = _case.argparse.Namespace(
        target=str(stmt), trust_dir=str(trust), light=False, case=None
    )
    return str(_case._verify_any(args)["summary"])  # pylint: disable=protected-access


def test_malformed_statements(tmp_path: Path) -> None:
    js, trust = _signed_case(tmp_path)
    export = tmp_path / "case" / "export.json"
    stmt = _export(js, export, threads=2)
    assert stmt is not None
    keys = _case.load_trust_dir(trust)
    doc = json.loads(stmt.read_text(encoding="utf-8"))

    bad = dict(doc, subject=[])
    stmt.write_text(json.dumps(bad), encoding="utf-8")
    with pytest.raises(_case.CredentialError, match="exactly one file"):
        verify_derived(export, keys)

    bad = json.loads(json.dumps(doc))
    bad["predicate"]["source"]["planning_json"]["path"] = ""
    stmt.write_text(json.dumps(bad), encoding="utf-8")
    with pytest.raises(_case.CredentialError, match="path missing"):
        verify_derived(export, keys)

    bad = dict(doc, predicateType="x")
    stmt.write_text(json.dumps(bad), encoding="utf-8")
    assert _verify(export, trust) == 2

    # unreadable copy JSON after a certified claim
    stmt.write_text(json.dumps(doc), encoding="utf-8")
    export.write_text("{", encoding="utf-8")
    doc["subject"][0]["digest"]["sha256"] = cc.sha256_file(export)
    stmt.write_text(json.dumps(doc), encoding="utf-8")
    r = verify_derived(export, keys)
    assert any("cannot read the planning JSON" in p for p in r.problems)
