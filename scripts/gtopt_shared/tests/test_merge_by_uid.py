# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt_shared.merge_by_uid: the C++ rule through ``gtopt --dump-case``.

The fixture is the one the C++ test runs (test/fixtures/merge_by_uid):
C++ and Python pass the same cases.
"""

from __future__ import annotations

import json
import subprocess
from pathlib import Path
from typing import Any

import pytest

from gtopt_shared import merge_by_uid
from gtopt_shared.gtopt_binary import find_gtopt_binary
from gtopt_shared.merge_by_uid import (
    MergeError,
    MergeReport,
    merge_documents,
    merge_files,
)

_FIXTURE = (
    Path(__file__).resolve().parents[3]
    / "test"
    / "fixtures"
    / "merge_by_uid"
    / "cases.json"
)


def _at_path(doc: dict[str, Any], path: str) -> Any:
    node: Any = doc
    for part in path.split("."):
        node = node[part]
    return node


def _cases() -> list[dict[str, Any]]:
    return list(json.loads(_FIXTURE.read_text(encoding="utf-8"))["cases"])


_needs_gtopt = pytest.mark.skipif(find_gtopt_binary() is None, reason="no built gtopt")


@_needs_gtopt
@pytest.mark.parametrize("case", _cases(), ids=lambda c: str(c["name"]))
def test_fixture(case: dict[str, Any]) -> None:
    layers = [(f"f{i}", doc) for i, doc in enumerate(case["files"])]
    report = merge_documents(layers)
    assert report.ok is case["ok"]
    if "count" in case:
        assert len(_at_path(report.merged, case["array"])) == case["count"]
    if "kinds" in case:
        assert report.kinds == case["kinds"]
    if "merged" in case:
        assert report.merged == json.loads(case["merged"])


@_needs_gtopt
def test_conflict_names_both_layers(tmp_path: Path) -> None:
    a = tmp_path / "a.json"
    b = tmp_path / "b.json"
    a.write_text(
        json.dumps({"bus_array": [{"uid": 1, "name": "b1"}]}), encoding="utf-8"
    )
    b.write_text(
        json.dumps({"bus_array": [{"uid": 1, "name": "b2"}]}), encoding="utf-8"
    )
    report = merge_files([a, b])
    assert not report.ok
    assert report.kinds == ["uid_conflict"]
    issue = report.issues[0]
    assert issue["first_file"].endswith("a.json")
    assert issue["second_file"].endswith("b.json")
    assert report.elements[0]["uid"] == "1"  # the uid's JSON text


@_needs_gtopt
def test_unreadable_file_is_merge_error(tmp_path: Path) -> None:
    with pytest.raises(MergeError):
        merge_files([tmp_path / "missing.json"])


def test_no_files() -> None:
    with pytest.raises(ValueError, match="at least one file"):
        merge_files([])


def _fake_run(stdout: str, returncode: int = 0, stderr: str = "") -> Any:
    def run(argv: list[str], **_kw: Any) -> subprocess.CompletedProcess[str]:
        assert argv[0] == "/fake/gtopt"
        assert argv[1] == "--dump-case"
        return subprocess.CompletedProcess(argv, returncode, stdout, stderr)

    return run


def test_report_parsing(monkeypatch: pytest.MonkeyPatch) -> None:
    out = json.dumps(
        {
            "ok": False,
            "merged": {"bus_array": []},
            "issues": [{"kind": "name_conflict"}],
            "elements": [],
        }
    )
    monkeypatch.setattr(merge_by_uid.subprocess, "run", _fake_run(out, 2))
    report = merge_documents(
        [("a.json", "{}"), ("b", {"x": 1}), ("", {})], gtopt="/fake/gtopt"
    )
    assert isinstance(report, MergeReport)
    assert not report.ok
    assert report.kinds == ["name_conflict"]


def test_report_defaults(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(
        merge_by_uid.subprocess, "run", _fake_run('{"ok": true, "merged": null}')
    )
    report = merge_files(["x.json"], gtopt="/fake/gtopt")
    assert report.ok
    assert not report.merged
    assert not report.issues
    assert not report.elements


@pytest.mark.parametrize("stdout", ["", "not json", "[1]", '{"merged": {}}'])
def test_bad_output(monkeypatch: pytest.MonkeyPatch, stdout: str) -> None:
    monkeypatch.setattr(merge_by_uid.subprocess, "run", _fake_run(stdout, 2, "boom"))
    with pytest.raises(MergeError):
        merge_files(["x.json"], gtopt="/fake/gtopt")


def test_bad_output_without_stderr(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(merge_by_uid.subprocess, "run", _fake_run("nope", 1))
    with pytest.raises(MergeError, match="exit 1"):
        merge_files(["x.json"], gtopt="/fake/gtopt")
