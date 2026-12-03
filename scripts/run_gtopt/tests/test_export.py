# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--export-json`` provenance of certified cases."""

from __future__ import annotations

import json
import logging
from pathlib import Path
from typing import Any

import pytest

from run_gtopt import _export
from run_gtopt import main as main_mod
from run_gtopt._export import export_provenance


def _case(tmp_path: Path, certified: bool = True) -> Path:
    case = tmp_path / "case"
    case.mkdir()
    js = case / "case.json"
    js.write_text(json.dumps({"options": {}}), encoding="utf-8")
    if certified:
        (case / "gtopt_case.cred.json").write_text("{}", encoding="utf-8")
    return js


def test_uncertified_source_writes_nothing(tmp_path: Path) -> None:
    js = _case(tmp_path, certified=False)
    export = tmp_path / "e.json"
    assert export_provenance(js, export, compression=None, threads=None) is None
    assert not export.exists()


def test_unreadable_source(tmp_path: Path, caplog: Any) -> None:
    js = _case(tmp_path)
    js.write_text("{", encoding="utf-8")
    with caplog.at_level(logging.WARNING):
        assert (
            export_provenance(js, tmp_path / "e.json", compression=None, threads=None)
            is None
        )
    assert "cannot read" in caplog.text


def test_unchanged_copy_is_written_and_certified(tmp_path: Path, caplog: Any) -> None:
    js = _case(tmp_path)
    export = tmp_path / "case" / "e.json"
    with caplog.at_level(logging.INFO):
        stmt = export_provenance(js, export, compression="lz4", threads=None)
    assert stmt is not None and export.read_bytes() == js.read_bytes()
    pred = json.loads(stmt.read_text(encoding="utf-8"))["predicate"]
    assert pred["certified"] is True
    assert pred["transformation"]["changed_members"] == []
    assert pred["producer"]["tool"] == "run_gtopt"
    assert "keeps the case certification" in caplog.text


def test_model_change_warns(tmp_path: Path, caplog: Any) -> None:
    js = _case(tmp_path)
    export = tmp_path / "case" / "e.json"
    export.write_text(json.dumps({"options": {"method": "sddp"}}), encoding="utf-8")
    with caplog.at_level(logging.WARNING):
        stmt = export_provenance(js, export, compression=None, threads=None)
    assert stmt is not None
    assert (
        json.loads(stmt.read_text(encoding="utf-8"))["predicate"]["certified"] is False
    )
    assert "is NOT certified" in caplog.text and "gtopt-case certify" in caplog.text


def test_build_failure_removes_stale_statement(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, caplog: Any
) -> None:
    js = _case(tmp_path)
    export = tmp_path / "case" / "e.json"
    stale = tmp_path / "case" / "e.derived.json"
    stale.write_text("{}", encoding="utf-8")

    def _boom(*_a: Any, **_k: Any) -> Any:
        raise ValueError("bad copy")

    monkeypatch.setattr(_export, "build_derived", _boom)
    with caplog.at_level(logging.WARNING):
        assert export_provenance(js, export, compression=None, threads=None) is None
    assert not stale.exists()
    assert "not written (bad copy)" in caplog.text
    # and without a stale file
    assert export_provenance(js, export, compression=None, threads=None) is None


@pytest.mark.parametrize(("mode", "called"), [("derived", True), ("none", False)])
def test_main_export_provenance_option(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, mode: str, called: bool
) -> None:
    js = _case(tmp_path)
    export = tmp_path / "e.json"
    calls: list[tuple[Any, ...]] = []
    monkeypatch.setattr(main_mod, "find_gtopt_binary", lambda: "/bin/gtopt")
    monkeypatch.setattr(main_mod, "run_gtopt", lambda *a, **k: 0)
    monkeypatch.setattr(main_mod, "report_solution", lambda *a, **k: None)
    monkeypatch.setattr(main_mod, "detect_compression_codec", lambda c: c)
    monkeypatch.setattr(main_mod.signal, "signal", lambda *a: None)
    monkeypatch.setattr(main_mod.logging, "basicConfig", lambda *a, **k: None)
    monkeypatch.setattr(
        main_mod, "export_provenance", lambda *a, **k: calls.append((a, k))
    )
    with pytest.raises(SystemExit) as exc:
        main_mod.main(
            [
                str(js.parent),
                "--no-check",
                "--export-json",
                str(export),
                "--export-provenance",
                mode,
                "-t",
                "2",
            ]
        )
    assert exc.value.code == 0
    assert bool(calls) is called
    if called:
        args, kw = calls[0]
        assert args == (js, export)
        assert kw["threads"] == 2
