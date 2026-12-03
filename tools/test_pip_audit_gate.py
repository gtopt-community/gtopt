# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for tools/pip_audit_gate.py."""

from __future__ import annotations

import importlib.util
import json
import sys
from pathlib import Path

import pytest

_SPEC = importlib.util.spec_from_file_location(
    "pip_audit_gate", Path(__file__).with_name("pip_audit_gate.py")
)
assert _SPEC is not None and _SPEC.loader is not None
pag = importlib.util.module_from_spec(_SPEC)
sys.modules[_SPEC.name] = pag
_SPEC.loader.exec_module(pag)


def _report(tmp_path: Path, name: str, deps: list[dict]) -> Path:
    path = tmp_path / name
    path.write_text(json.dumps({"dependencies": deps, "fixes": []}), "utf-8")
    return path


_CLEAN = [{"name": "rich", "version": "15.0.0", "vulns": []}]
_FIXABLE = {
    "name": "urllib3",
    "version": "2.7.0",
    "vulns": [{"id": "GHSA-aaaa", "fix_versions": ["2.8.0"], "aliases": ["CVE-1"]}],
}
_UNFIXED = {
    "name": "somepkg",
    "version": "1.0",
    "vulns": [{"id": "PYSEC-1", "fix_versions": [], "aliases": []}],
}
_SKIPPED = {"name": "gtopt-scripts", "skip_reason": "not on PyPI"}


def test_clean_report_passes(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    summary = tmp_path / "summary.md"
    rep = _report(tmp_path, "a.json", [*_CLEAN, _SKIPPED])
    assert pag.main([str(rep), "--summary", str(summary)]) == 0
    assert "0 fixable, 0 without a fix" in capsys.readouterr().out
    assert "No known vulnerabilities" in summary.read_text("utf-8")


def test_unfixed_advisory_only_warns(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    rep = _report(tmp_path, "a.json", [*_CLEAN, _UNFIXED])
    assert pag.gate([rep]) == 0
    out = capsys.readouterr().out
    assert "::warning::pip-audit: somepkg 1.0: PYSEC-1 -- no fixed release yet" in out


def test_fixable_advisory_fails_and_is_tabulated(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
    capsys: pytest.CaptureFixture[str],
) -> None:
    summary = tmp_path / "step_summary.md"
    monkeypatch.setenv("GITHUB_STEP_SUMMARY", str(summary))
    a = _report(tmp_path, "a.json", [_FIXABLE])
    b = _report(tmp_path, "b.json", [_UNFIXED])
    assert pag.main([str(a), str(b)]) == 1
    out = capsys.readouterr().out
    assert (
        "::error::pip-audit: urllib3 2.7.0: GHSA-aaaa (CVE-1) -- fixed in 2.8.0" in out
    )
    assert "1 fixable, 1 without a fix" in out
    text = summary.read_text("utf-8")
    assert "| urllib3 | 2.7.0 | GHSA-aaaa (CVE-1) | 2.8.0 | **upgrade** |" in text
    assert "| somepkg | 1.0 | PYSEC-1 | no fix yet | watch |" in text


@pytest.mark.parametrize(
    ("content", "match"),
    [
        (None, "report not found"),
        ("{not json", "unreadable report"),
        ('{"other": 1}', "not a pip-audit report"),
        ("[1, 2]", "not a pip-audit report"),
    ],
)
def test_bad_reports_fail(
    tmp_path: Path,
    capsys: pytest.CaptureFixture[str],
    content: str | None,
    match: str,
) -> None:
    path = tmp_path / "r.json"
    if content is not None:
        path.write_text(content, "utf-8")
    summary = tmp_path / "s.md"
    ok = _report(tmp_path, "ok.json", _CLEAN)
    assert pag.gate([ok, path], summary) == 2
    assert match in capsys.readouterr().out
    assert match in summary.read_text("utf-8")


def test_main_without_summary_env(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.delenv("GITHUB_STEP_SUMMARY", raising=False)
    rep = _report(tmp_path, "a.json", _CLEAN)
    assert pag.main([str(rep)]) == 0
    assert sorted(p.name for p in tmp_path.iterdir()) == ["a.json"]
