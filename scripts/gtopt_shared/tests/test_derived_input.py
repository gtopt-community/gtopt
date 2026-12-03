# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Derived-input statement helpers."""

from __future__ import annotations

import json
from pathlib import Path

from gtopt_shared import derived_input as di
from gtopt_shared.case_credential import CREDENTIAL_FILE_NAME, STATEMENT_TYPE


def test_derived_path_for() -> None:
    assert di.derived_path_for(Path("/a/run.json")) == Path("/a/run.derived.json")
    assert di.derived_path_for(Path("x.json")).name == "x.derived.json"


def test_changed_members() -> None:
    a = {"options": {"x": 1, "s": {"threads": 1}}, "system": {"n": [1, 2]}}
    assert not di.changed_members(a, json.loads(json.dumps(a)))
    b = json.loads(json.dumps(a))
    b["options"]["x"] = 2
    b["options"]["s"]["threads"] = 4
    b["system"]["n"] = [2, 1]
    assert di.changed_members(a, b) == [
        "options.s.threads",
        "options.x",
        "system.n",
    ]
    # added / removed objects report their leaves; empty or scalar members
    # are reported themselves
    assert di.changed_members({"o": {}}, {"o": {"s": {"t": 1, "u": {"v": 2}}}}) == [
        "o.s.t",
        "o.s.u.v",
    ]
    assert di.changed_members({"o": {"e": {}, "k": 1}}, {"o": {}}) == ["o.e", "o.k"]
    # bool vs int is a change; the root of non-objects is ""
    assert di.changed_members({"k": 1}, {"k": True}) == ["k"]
    assert di.changed_members([1], [2]) == [""]
    assert not di.changed_members(3, 3)


def test_run_environment_member() -> None:
    for ok in (
        "options.input_directory",
        "options.output_compression",
        "options.integrity_options.input_verify",
        "options.solver_options.threads",
    ):
        assert di.run_environment_member(ok), ok
    for bad in (
        "options.solver_options",
        "options.solver_options.algorithm",
        "options.output_compressionx",
        "system.input_directory",
        "input_directory",
    ):
        assert not di.run_environment_member(bad), bad


def test_credential_of(tmp_path: Path) -> None:
    js = tmp_path / "c.json"
    js.write_text("{}", encoding="utf-8")
    assert di.credential_of(js, {}) is None
    assert di.credential_of(js, {"options": []}) is None
    named = tmp_path / "sub" / "x.cred.json"
    named.parent.mkdir()
    named.write_text("{}", encoding="utf-8")
    opts = {"options": {"integrity_options": {"case_credential": "sub/x.cred.json"}}}
    assert di.credential_of(js, opts) == named
    opts["options"]["integrity_options"]["case_credential"] = str(named)
    assert di.credential_of(js, opts) == named
    opts["options"]["integrity_options"]["case_credential"] = "missing.cred.json"
    assert di.credential_of(js, opts) is None
    opts["options"]["integrity_options"] = {"case_credential": 3}
    assert di.credential_of(js, opts) is None
    sibling = tmp_path / CREDENTIAL_FILE_NAME
    sibling.write_text("{}", encoding="utf-8")
    assert di.credential_of(js, {}) == sibling


def test_classify_and_build(tmp_path: Path) -> None:
    case = tmp_path / "case"
    (case / "input").mkdir(parents=True)
    (case / "input" / "t.csv").write_text("a\n", encoding="utf-8")
    src = case / "case.json"
    source = {"options": {"input_directory": "input"}, "system": {"name": "s"}}
    src.write_text(json.dumps(source), encoding="utf-8")
    cred = case / CREDENTIAL_FILE_NAME
    cred.write_text("{}", encoding="utf-8")

    export = case / "export.json"
    copy = json.loads(json.dumps(source))
    copy["options"]["input_directory"] = str(case / "input")
    copy["options"]["output_compression"] = "zstd"
    export.write_text(json.dumps(copy), encoding="utf-8")
    changed, reason = di.classify(src, source, export, copy)
    assert reason == ""
    assert changed == ["options.input_directory", "options.output_compression"]

    # many non-environment changes are listed (truncated)
    many = json.loads(json.dumps(copy))
    many["system"] = {f"k{i}": i for i in range(8)}
    _, reason = di.classify(src, source, export, many)
    assert reason.startswith("the copy changes model data or options: system.k0")
    assert reason.endswith("and 4 more")
    _, reason = di.classify(src, source, export, [])  # type: ignore[arg-type]
    assert "(root)" in reason

    stmt = di.build_derived(
        src,
        export,
        cred,
        tool="t",
        version="1",
        parameters={"threads": 2},
        created_at="2026-12-01T00:00:00Z",
    )
    assert stmt["_type"] == STATEMENT_TYPE
    assert stmt["predicateType"] == di.DERIVED_PREDICATE_TYPE
    assert stmt["subject"][0]["name"] == "export.json"
    pred = stmt["predicate"]
    assert pred["format"] == di.DERIVED_FORMAT
    assert pred["format_version"] == di.DERIVED_FORMAT_VERSION
    assert pred["certified"] is True and pred["reason"] == ""
    assert pred["source"]["planning_json"]["path"] == "case.json"
    assert pred["source"]["case_credential"]["path"] == CREDENTIAL_FILE_NAME
    assert pred["transformation"]["name"] == di.SANITIZE_TRANSFORMATION
    assert pred["transformation"]["parameters"] == {"threads": 2}
    assert pred["producer"] == {
        "tool": "t",
        "version": "1",
        "created_at": "2026-12-01T00:00:00Z",
    }
    out = di.write_derived(stmt, export)
    assert out == case / "export.derived.json"
    assert json.loads(out.read_text(encoding="utf-8")) == stmt
    assert not (case / "export.derived.json.tmp").exists()

    # defaults: no parameters, created_at now
    stmt = di.build_derived(src, export, cred, tool="t", version="1")
    assert stmt["predicate"]["transformation"]["parameters"] == {}
    assert stmt["predicate"]["producer"]["created_at"].endswith("Z")
