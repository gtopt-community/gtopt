# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--contingency-rating pcp|infotecnica-ste`` (post-contingency limit)."""

from __future__ import annotations

import csv
import logging
from pathlib import Path
from typing import Any

import pytest

from plexos2gtopt._contingency import apply_contingency_rating, load_ste_table
from plexos2gtopt.main import make_parser

_HEADER = [
    "gtopt_line",
    "infotecnica_tramo",
    "kv",
    "perm_summer_mva",
    "perm_winter_mva",
    "trans50_summer_mva",
    "trans50_winter_mva",
]


def _table(tmp_path: Path, rows: list[list[Any]]) -> Path:
    p = tmp_path / "ste.csv"
    with p.open("w", encoding="utf-8", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(_HEADER)
        w.writerows(rows)
    return p


def _planning(mode: str = "preventive") -> dict[str, Any]:
    return {
        "options": {"model_options": {"contingency_mode": mode}},
        "system": {
            "line_array": [
                {"name": "A->B", "tmax_ab": 1000.0, "tmax_ba": 1000.0},
                {"name": "B->C", "tmax_ab": 400.0, "tmax_ba": 400.0},
                {"name": "C->D", "tmax_ab": 300.0},
            ]
        },
    }


def test_default_pcp_is_the_normal_limit() -> None:
    """Default: the PCP limit (gtopt rating ``normal``), no STE written."""
    pl = _planning()
    rep = apply_contingency_rating(pl)
    assert rep == {"rating": "pcp"}
    assert pl["options"]["model_options"]["contingency_rating"] == "normal"
    assert all("ste_rating_ab" not in ln for ln in pl["system"]["line_array"])


def test_pcp_with_mode_off_writes_nothing() -> None:
    """No N-1 check: the option leaves the planning alone."""
    pl = _planning("off")
    apply_contingency_rating(pl)
    assert "contingency_rating" not in pl["options"]["model_options"]


def test_infotecnica_ste_on_listed_lines(tmp_path: Path) -> None:
    """Listed lines get the STE (min season); others keep the normal limit."""
    tab = _table(
        tmp_path,
        [
            ["A->B", "t1", 500, 2348.7, 2850.1, 3138.5, 3857.3],
            ["B->C", "t2", 220, 350.6, 411.5, 530.8, 673.7],
            ["B->C", "t3", 220, 350.6, 411.5, 520.0, 600.0],  # tighter section
            ["X->Y", "t4", 220, 1, 1, 9, 9],  # not in the case
        ],
    )
    pl = _planning()
    rep = apply_contingency_rating(pl, rating="infotecnica-ste", ste_table=tab)
    lines = {ln["name"]: ln for ln in pl["system"]["line_array"]}
    assert lines["A->B"]["ste_rating_ab"] == pytest.approx(3138.5)
    assert lines["A->B"]["ste_rating_ba"] == pytest.approx(3138.5)
    assert lines["B->C"]["ste_rating_ab"] == pytest.approx(520.0)
    assert "ste_rating_ab" not in lines["C->D"]
    assert pl["options"]["model_options"]["contingency_rating"] == "ste"
    assert rep["lines_with_ste"] == 2
    assert rep["lines_fallback_normal"] == 1
    assert rep["unmatched_table_lines"] == ["X->Y"]
    assert not rep["ste_below_normal"]


def test_ste_season_columns(tmp_path: Path) -> None:
    """``winter`` / ``summer`` pick one transient column."""
    tab = _table(tmp_path, [["A->B", "t", 500, 1, 1, 3000.0, 3800.0]])
    assert load_ste_table(tab, "winter") == {"A->B": 3800.0}
    assert load_ste_table(tab, "summer") == {"A->B": 3000.0}
    assert load_ste_table(tab) == {"A->B": 3000.0}


def test_ste_below_normal_warns(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    """An STE under the normal limit is kept but reported (never clipped)."""
    tab = _table(tmp_path, [["A->B", "t", 500, 1, 1, 800.0, 900.0]])
    pl = _planning()
    with caplog.at_level(logging.WARNING):
        rep = apply_contingency_rating(pl, rating="infotecnica-ste", ste_table=tab)
    assert rep["ste_below_normal"] == ["A->B"]
    assert pl["system"]["line_array"][0]["ste_rating_ab"] == pytest.approx(800.0)
    assert "below its normal limit" in caplog.text


def test_errors(tmp_path: Path) -> None:
    """Missing table, stray table, bad columns, bad values, bad choice."""
    with pytest.raises(ValueError, match="needs --ste-table"):
        apply_contingency_rating(_planning(), rating="infotecnica-ste")
    tab = _table(tmp_path, [["A->B", "t", 500, 1, 1, 10.0, 10.0]])
    with pytest.raises(ValueError, match="needs --contingency-rating"):
        apply_contingency_rating(_planning(), ste_table=tab)
    with pytest.raises(ValueError, match="--contingency-rating must be"):
        apply_contingency_rating(_planning(), rating="lte")
    bad = tmp_path / "bad.csv"
    bad.write_text("gtopt_line,kv\nA->B,500\n", encoding="utf-8")
    with pytest.raises(ValueError, match="lacks column"):
        load_ste_table(bad)
    neg = _table(tmp_path, [["A->B", "t", 500, 1, 1, -5.0, 10.0]])
    with pytest.raises(ValueError, match="non-positive"):
        load_ste_table(neg)
    with pytest.raises(ValueError, match="--ste-season"):
        load_ste_table(tab, "spring")


def test_mode_off_with_ste_warns(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    """STE without an N-1 check is written but flagged as unused."""
    tab = _table(tmp_path, [["A->B", "t", 500, 1, 1, 3000.0, 3000.0]])
    with caplog.at_level(logging.WARNING):
        apply_contingency_rating(
            _planning("off"), rating="infotecnica-ste", ste_table=tab
        )
    assert "no N-1 check uses them" in caplog.text


def test_cli_flags(tmp_path: Path) -> None:
    """Default pcp; the STE flags parse."""
    default = make_parser().parse_args(["case.xml"])
    assert default.contingency_rating == "pcp"
    assert default.ste_table is None and default.ste_season == "min"
    args = make_parser().parse_args(
        [
            "case.xml",
            "--contingency-rating",
            "infotecnica-ste",
            "--ste-table",
            str(tmp_path / "s.csv"),
            "--ste-season",
            "winter",
        ]
    )
    assert args.contingency_rating == "infotecnica-ste"
    assert args.ste_table == str(tmp_path / "s.csv")
    assert args.ste_season == "winter"


# --- end to end on the synthetic native_reserve fixture ---------------------

_BUNDLE = Path(__file__).resolve().parent / "fixtures" / "native_reserve"


def _convert(tmp_path: Path, tag: str, **extra: Any) -> dict[str, Any]:
    import json  # noqa: PLC0415  # pylint: disable=import-outside-toplevel

    from plexos2gtopt.plexos2gtopt import (  # noqa: PLC0415  # pylint: disable=import-outside-toplevel
        convert_plexos_bundle,
    )

    out_dir = tmp_path / tag
    out_file = out_dir / "case.json"
    options: dict[str, Any] = {
        "input_bundle": _BUNDLE,
        "output_dir": out_dir,
        "output_file": out_file,
        "horizon_mode": "hourly",
        "horizon_days": 1,
        "lp_relax": True,
        "run_check": False,
        "contingency_mode": "report",
    }
    options.update(extra)
    convert_plexos_bundle(options)
    return json.loads(out_file.read_text())


def test_e2e_default_and_ste(tmp_path: Path) -> None:
    """Converter wiring: default pcp -> normal; STE table -> rating ste."""
    pcp = _convert(tmp_path, "pcp")
    assert pcp["options"]["model_options"]["contingency_rating"] == "normal"
    # the fixture is single-area (no lines): the table line is unmatched,
    # the rating switch still reaches model_options
    assert not pcp["system"].get("line_array")
    tab = _table(tmp_path, [["A->B", "t", 220, 1, 1, 5000.0, 6000.0]])
    ste = _convert(tmp_path, "ste", contingency_rating="infotecnica-ste", ste_table=tab)
    assert ste["options"]["model_options"]["contingency_rating"] == "ste"


def test_e2e_preventive_restricted_to_pcp(tmp_path: Path) -> None:
    """Preventive + keep-cuts: no SD_* pair in the fixture -> no native
    contingency is added (the PCP rule: replace, never add)."""
    case = _convert(
        tmp_path,
        "prev",
        contingency_mode="preventive",
        plexos_sd_limits="keep-cuts",
    )
    assert case["options"]["model_options"]["contingency_mode"] == "preventive"
    assert "contingency_auto" not in case["options"]["model_options"]
    assert case["system"]["contingency_array"] == []
    rep = _convert(tmp_path, "rep")
    assert rep["options"]["model_options"]["contingency_auto"] == "lines"
