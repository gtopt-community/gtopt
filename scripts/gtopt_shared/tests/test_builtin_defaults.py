# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests of the Python reader of gtopt-defaults.conf."""

from __future__ import annotations

import hashlib
from pathlib import Path

import pytest

from gtopt_shared import builtin_defaults as bd

VALID = (
    "# comment\n"
    "[defaults]\n"
    "schema-version = 1\n"
    "\n"
    "[model]\n"
    "demand-fail-cost = 1000\n"
    "theta-max = 6.283185307179586\n"
    "use-kirchhoff = true\n"
    "ramp-formula = backward\n"
    "[sddp]\n"
    "; another comment\n"
    "max-iterations = 100\n"
    "use-x = false\n"
)


def _write(tmp_path: Path, text: str) -> Path:
    path = tmp_path / "defaults.conf"
    path.write_text(text, encoding="utf-8")
    return path


def test_parse_valid_file(tmp_path: Path) -> None:
    path = _write(tmp_path, VALID)
    d = bd.load_defaults(path)
    assert d.schema_version == 1
    assert d.sha256 == hashlib.sha256(path.read_bytes()).hexdigest()
    assert d.get("model", "demand-fail-cost") == 1000
    assert d.get("model", "theta-max") == pytest.approx(6.283185307179586)
    assert d.get("model", "use-kirchhoff") is True
    assert d.get("sddp", "use-x") is False
    assert d.get("model", "ramp-formula") == "backward"
    assert d.texts["model"]["theta-max"] == "6.283185307179586"
    assert d.section("sddp") == {"max-iterations": 100, "use-x": False}
    assert not d.section("cascade")
    assert ("sddp", "max-iterations", 100) in d.entries()
    assert d.option_default("sddp_options", "max_iterations") == 100
    assert d.option_default("model_options", "use_kirchhoff") is True


def test_missing_key_names_section_and_key(tmp_path: Path) -> None:
    d = bd.load_defaults(_write(tmp_path, VALID))
    with pytest.raises(KeyError, match=r"\[sddp\] nope"):
        d.get("sddp", "nope")


@pytest.mark.parametrize(
    ("text", "message"),
    [
        ("[a]\nnot a pair\n", r":2: expected 'key = value'"),
        ("[a\n", r":1: malformed section header"),
        ("[ ]\n", r"empty section name"),
        ("x = 1\n", r"outside of any \[section\]"),
        ("[a]\n = 1\n", r"empty key"),
        ("[a]\nx = 1\nx = 2\n", r":3: duplicate key 'x' in \[a\]"),
        ("[a]\nx = 1\n", r"missing \[defaults\] schema-version"),
        ("[defaults]\nschema-version = one\n", r"\[defaults\] schema-version: invalid"),
        ("[defaults]\nauthor = me\n", r"\[defaults\] author: invalid"),
    ],
)
def test_invalid_files(tmp_path: Path, text: str, message: str) -> None:
    with pytest.raises(bd.DefaultsFileError, match=message):
        bd.load_defaults(_write(tmp_path, text))


def test_missing_file(tmp_path: Path) -> None:
    with pytest.raises(bd.DefaultsFileError, match="cannot read"):
        bd.load_defaults(tmp_path / "gone.conf")


@pytest.mark.parametrize(
    ("text", "value"),
    [
        ("true", True),
        ("false", False),
        ("42", 42),
        ("-3", -3),
        ("1e-08", 1e-08),
        ("0.5", 0.5),
        ("per_scene", "per_scene"),
        ("", ""),
    ],
)
def test_parse_value(text: str, value: object) -> None:
    assert bd.parse_value(text) == value
    assert type(bd.parse_value(text)) is type(value)


def test_key_spelling_round_trip() -> None:
    assert bd.kebab("max_iterations") == "max-iterations"
    assert bd.snake("max-iterations") == "max_iterations"


def test_bundled_copy_loads() -> None:
    bd.builtin_defaults.cache_clear()
    d = bd.builtin_defaults()
    assert d.path == bd.bundled_defaults_path()
    assert d.schema_version == 1
    assert bd.builtin_default("model_options", "demand_fail_cost") == d.get(
        "model", "demand-fail-cost"
    )


def test_source_defaults_path_finds_checkout(tmp_path: Path) -> None:
    root = tmp_path / "repo"
    (root / "include" / "gtopt").mkdir(parents=True)
    conf = root / "share" / "gtopt" / bd.DEFAULTS_FILE_NAME
    conf.parent.mkdir(parents=True)
    conf.write_text(VALID, encoding="utf-8")
    start = root / "scripts" / "gtopt_shared" / "x.py"
    assert bd.source_defaults_path(start) == conf
    assert bd.source_defaults_path(tmp_path / "elsewhere" / "x.py") is None


def test_main_print(capsys: pytest.CaptureFixture[str]) -> None:
    assert bd.main([]) == 0
    out = capsys.readouterr().out
    assert "schema 1" in out
    assert "[sddp] max-iterations = " in out


def _fake_checkout(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, text: str
) -> tuple[Path, Path]:
    bundled = tmp_path / "bundled.conf"
    bundled.write_text(VALID, encoding="utf-8")
    source = tmp_path / "source.conf"
    source.write_text(text, encoding="utf-8")
    monkeypatch.setattr(bd, "bundled_defaults_path", lambda: bundled)
    monkeypatch.setattr(bd, "source_defaults_path", lambda start=None: source)
    return bundled, source


def test_main_check_and_update(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    bundled, source = _fake_checkout(tmp_path, monkeypatch, VALID + "# new\n")
    assert bd.main(["--check"]) == 1
    assert "STALE" in capsys.readouterr().out
    assert bd.main(["--update"]) == 0
    assert "updated" in capsys.readouterr().out
    assert bundled.read_bytes() == source.read_bytes()
    assert bd.main(["--check"]) == 0
    assert "up to date" in capsys.readouterr().out
    assert bd.main(["--update"]) == 0
    assert "unchanged" in capsys.readouterr().out


def test_main_without_checkout(
    monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    monkeypatch.setattr(bd, "source_defaults_path", lambda start=None: None)
    assert bd.main(["--check"]) == 2
    assert "no source checkout" in capsys.readouterr().err
