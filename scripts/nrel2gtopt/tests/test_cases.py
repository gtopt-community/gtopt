"""``--case`` selects the NREL dataset; nrel118 is the default."""

from __future__ import annotations

from pathlib import Path

import pytest

import nrel2gtopt.__main__ as cli
from nrel2gtopt import _data
from nrel2gtopt._cases import CASES, DEFAULT_CASE, get_case
from nrel2gtopt._converter import YEAR_HOURS


def test_registry_holds_only_validated_cases():
    assert DEFAULT_CASE == "nrel118"
    assert sorted(CASES) == ["nrel118"]
    case = get_case("nrel118")
    assert case.default_cache_dir == _data.DEFAULT_CACHE_DIR
    assert case.default_ref == _data.DEFAULT_REF
    assert case.default_output == Path("nrel118.json")
    assert case.year_hours == YEAR_HOURS


def test_get_case_unknown():
    with pytest.raises(ValueError, match="unknown NREL case 'nrel999'"):
        get_case("nrel999")


def test_parser_case_default_and_choices(capsys):
    parser = cli.make_parser()
    args = parser.parse_args([])
    assert args.case == "nrel118"
    # dataset-dependent defaults are resolved in main() from the case
    assert args.output is None
    assert args.cache_dir is None
    assert args.ref is None
    with pytest.raises(SystemExit):
        parser.parse_args(["--case", "nrel999"])
    assert "invalid choice" in capsys.readouterr().err


def test_hour_window_uses_case_year():
    args = cli.make_parser().parse_args(["--hours", "8000:"])
    assert cli._hour_window(args) == (8000, YEAR_HOURS)


def test_main_fills_case_defaults(monkeypatch, tmp_path):
    seen: dict[str, object] = {}

    def fake_populate(cache_dir: Path, ref: str) -> int:
        seen["cache_dir"] = cache_dir
        seen["ref"] = ref
        raise OSError("offline")

    monkeypatch.setattr(cli, "populate_cache", fake_populate)
    monkeypatch.chdir(tmp_path)
    assert cli.main(["--case", "nrel118"]) == 2
    assert seen == {
        "cache_dir": _data.DEFAULT_CACHE_DIR,
        "ref": _data.DEFAULT_REF,
    }
