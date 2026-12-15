# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of ``--controllable-pst`` (plp2gtopt.pst_table + LineWriter)."""

import logging
import sys
from pathlib import Path

import pytest

from ..line_parser import LineParser
from ..line_writer import LineWriter
from ..main import build_options, make_parser
from ..pst_table import BUILTIN_PST_TABLE, PstRange, load_pst_table
from .conftest import get_example_file


def _write(path: Path, text: str) -> Path:
    path.write_text(text, encoding="utf-8")
    return path


def test_builtin_table_cerro_navia() -> None:
    """The bundled table carries the cited Cerro Navia nameplate range."""
    table = load_pst_table(BUILTIN_PST_TABLE)
    # blank reactance: PLP's X (the nameplate value is in the source note)
    assert table["CNavia220->CNavia220_Aux_D"] == PstRange(-18.5, 18.5, None)


def test_user_table(tmp_path: Path) -> None:
    csv_path = _write(
        tmp_path / "pst.csv",
        "name,phase_shift_min_deg,phase_shift_max_deg,reactance,source\n"
        "L1,-10,5,,test\nL2,-1,1,5.4,parallel\n\n,1,2,,blank name skipped\n",
    )
    assert load_pst_table(str(csv_path)) == {
        "L1": PstRange(-10.0, 5.0),
        "L2": PstRange(-1.0, 1.0, 5.4),
    }


@pytest.mark.parametrize(
    ("body", "match"),
    [
        ("name,phase_shift_min_deg\nL1,-1\n", "missing column"),
        ("name,phase_shift_min_deg,phase_shift_max_deg\nL1,x,1\n", "L1"),
        ("name,phase_shift_min_deg,phase_shift_max_deg\nL1,3,1\n", "min_deg <="),
        ("name,phase_shift_min_deg,phase_shift_max_deg\nL1,nan,1\n", "finite"),
        (
            "name,phase_shift_min_deg,phase_shift_max_deg\nL1,-1,1\nL1,-2,2\n",
            "duplicate",
        ),
        ("name,phase_shift_min_deg,phase_shift_max_deg,reactance\nL1,-1,1,0\n", "> 0"),
        ("name,phase_shift_min_deg,phase_shift_max_deg,reactance\nL1,-1,1,z\n", "L1"),
    ],
)
def test_bad_tables(tmp_path: Path, body: str, match: str) -> None:
    csv_path = _write(tmp_path / "bad.csv", body)
    with pytest.raises(ValueError, match=match):
        load_pst_table(str(csv_path))


def _cli_opts(argv: list[str], monkeypatch: pytest.MonkeyPatch) -> dict:
    monkeypatch.setattr(sys, "argv", ["plp2gtopt", *argv])
    return build_options(make_parser().parse_args(argv))


def test_cli_default_on(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    builtin = load_pst_table(BUILTIN_PST_TABLE)
    assert _cli_opts([str(tmp_path)], monkeypatch)["controllable_pst"] == builtin
    for flag in (["--controllable-pst"], ["--controllable-pst", "on"]):
        opts = _cli_opts([str(tmp_path), *flag], monkeypatch)
        assert opts["controllable_pst"] == builtin
    assert load_pst_table("builtin") == builtin


def test_cli_off(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    opts = _cli_opts([str(tmp_path), "--controllable-pst", "off"], monkeypatch)
    assert "controllable_pst" not in opts


def test_cli_legacy_profile_off(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    opts = _cli_opts([str(tmp_path), "--legacy-profile", "cen"], monkeypatch)
    assert "controllable_pst" not in opts


@pytest.mark.parametrize("value", ["on", "csv"])
def test_cli_explicit_overrides_legacy(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, value: str
) -> None:
    spec = value
    expected = load_pst_table(BUILTIN_PST_TABLE)
    if value == "csv":
        spec = str(
            _write(
                tmp_path / "pst.csv",
                "name,phase_shift_min_deg,phase_shift_max_deg\nL1,-3,4\n",
            )
        )
        expected = {"L1": PstRange(-3.0, 4.0)}
    for argv in (
        ["--legacy-profile", "cen", "--controllable-pst", spec],
        ["--legacy-profile", "cen", f"--controllable-pst={spec}"],
    ):
        opts = _cli_opts([str(tmp_path), *argv], monkeypatch)
        assert opts["controllable_pst"] == expected


def test_line_writer_marks_pst(tmp_path: Path, caplog) -> None:
    parser = LineParser(get_example_file("plpcnfli.dat"))
    parser.parse()
    ac = next(ln for ln in parser.items if ln["x"] != 0.0 and not ln.get("hvdc", False))
    options = {
        "output_dir": tmp_path,
        "controllable_pst": {
            ac["name"]: PstRange(-7.5, 7.5),
            "NoSuchLine": PstRange(-1.0, 1.0),
        },
    }
    with caplog.at_level(logging.INFO):
        lines = LineWriter(parser, options=options).to_json_array()
    marked = [ln for ln in lines if ln.get("phase_shift_mode") == "controllable"]
    assert len(marked) == 1
    assert marked[0]["name"] == ac["name"]
    assert marked[0]["phase_shift_min_deg"] == -7.5
    assert marked[0]["phase_shift_max_deg"] == 7.5
    assert marked[0]["type"] == "transformer"
    assert marked[0]["reactance"] == ac["x"]  # PLP's X kept
    assert "NoSuchLine" in caplog.text


def _as_lin_dc(parser: LineParser) -> dict:
    """Turn the first AC line into a PLP ``LinDC = T`` branch (X kept)."""
    line = next(ln for ln in parser.items if ln["x"] != 0.0)
    line["hvdc"] = True
    return line


@pytest.mark.parametrize("override", [None, 5.4])
def test_line_writer_pst_overrides_lin_dc(tmp_path: Path, override) -> None:
    """A ``LinDC = T`` PST (CEN Oct-2026 PLP) becomes a KVL PST line."""
    parser = LineParser(get_example_file("plpcnfli.dat"))
    parser.parse()
    dc = _as_lin_dc(parser)
    options = {
        "output_dir": tmp_path,
        "controllable_pst": {dc["name"]: PstRange(-18.5, 18.5, override)},
    }
    lines = LineWriter(parser, options=options).to_json_array()
    out = next(ln for ln in lines if ln["name"] == dc["name"])
    assert out["phase_shift_mode"] == "controllable"
    assert out["type"] == "transformer"
    assert out["reactance"] == (dc["x"] if override is None else override)


def test_line_writer_lin_dc_kept_without_table(tmp_path: Path) -> None:
    """Legacy / off: a ``LinDC = T`` branch keeps the DC mapping (no X)."""
    parser = LineParser(get_example_file("plpcnfli.dat"))
    parser.parse()
    dc = _as_lin_dc(parser)
    lines = LineWriter(parser, options={"output_dir": tmp_path}).to_json_array()
    out = next(ln for ln in lines if ln["name"] == dc["name"])
    assert "reactance" not in out
    assert "phase_shift_mode" not in out


def test_line_writer_fixed_kept_without_table(tmp_path: Path) -> None:
    """Legacy / off: a ``LinDC = F`` PST keeps PLP's fixed reactance."""
    parser = LineParser(get_example_file("plpcnfli.dat"))
    parser.parse()
    ac = next(ln for ln in parser.items if ln["x"] != 0.0 and not ln.get("hvdc", False))
    lines = LineWriter(parser, options={"output_dir": tmp_path}).to_json_array()
    out = next(ln for ln in lines if ln["name"] == ac["name"])
    assert out["reactance"] == ac["x"]
    assert "phase_shift_mode" not in out


def test_line_writer_default_unchanged(tmp_path: Path) -> None:
    parser = LineParser(get_example_file("plpcnfli.dat"))
    parser.parse()
    lines = LineWriter(parser, options={"output_dir": tmp_path}).to_json_array()
    assert all("phase_shift_mode" not in ln for ln in lines)


def test_cli_pst_adds_and_overrides(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """``--pst NAME:MIN:MAX`` adds a line and replaces a table row."""
    opts = _cli_opts(
        [
            str(tmp_path),
            "--pst",
            "L9:-4:6",
            "--pst",
            "CNavia220->CNavia220_Aux_D:-10:10",
        ],
        monkeypatch,
    )
    table = opts["controllable_pst"]
    assert table["L9"] == PstRange(-4.0, 6.0)
    assert table["CNavia220->CNavia220_Aux_D"] == PstRange(-10.0, 10.0)


def test_cli_pst_with_table_off(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    opts = _cli_opts(
        [str(tmp_path), "--controllable-pst", "off", "--pst", "L9:-4:6"],
        monkeypatch,
    )
    assert opts["controllable_pst"] == {"L9": PstRange(-4.0, 6.0)}


def test_cli_pst_bad_spec(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    with pytest.raises(SystemExit):
        _cli_opts([str(tmp_path), "--pst", "L9:5:-5"], monkeypatch)
