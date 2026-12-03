# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--thermal-pmin`` / ``--hydro-pmin``: Generator.pmin by PLP central type."""

from __future__ import annotations

import logging
import typing

import pandas as pd
import pytest

from plp2gtopt.central_writer import CentralWriter
from plp2gtopt.pmin_policy import PminPolicy
from plp2gtopt.tech_detect import is_hydro_plp_type


def _central(name: str, number: int, plp_type: str, pmin: float, pmax: float):
    return {
        "name": name,
        "number": number,
        "bus": 1,
        "type": plp_type,
        "pmax": pmax,
        "pmin": pmin,
        "gcost": 10.0,
    }


class _Parser:
    def __init__(self, items):
        self.centrals = items
        self.num_centrals = len(items)

    def get_all(self):
        return self.centrals


def _write(tmp_path, centrals, **opts) -> dict[str, dict[str, typing.Any]]:
    parser: typing.Any = _Parser(centrals)
    writer = CentralWriter(parser, options={"output_dir": tmp_path, **opts})
    return {g["name"]: g for g in writer.to_json_array()}


def test_hydro_classified_by_plp_type_only() -> None:
    assert is_hydro_plp_type("embalse")
    assert is_hydro_plp_type("serie")
    assert is_hydro_plp_type("PASADA")
    assert not is_hydro_plp_type("termica")
    assert not is_hydro_plp_type("bateria")
    assert not is_hydro_plp_type("")


def test_default_keeps_every_floor(tmp_path) -> None:
    """Default: PLP has no commitment, so every Pmin stays Generator.pmin
    (thermal forced consumption, hydro minimum flow)."""
    centrals = [
        _central("GNL_1", 1, "termica", 120.0, 300.0),
        _central("RAPEL", 2, "embalse", 15.0, 350.0),
        _central("PASADA_1", 3, "pasada", 4.0, 20.0),
        _central("LOAD_X", 5, "termica", -50.0, 0.0),
    ]
    gens = _write(tmp_path, centrals)
    assert gens["GNL_1"]["pmin"] == 120.0
    assert gens["RAPEL"]["pmin"] == 15.0
    assert gens["PASADA_1"]["pmin"] == 4.0
    assert gens["LOAD_X"]["pmin"] == -50.0


def test_thermal_pmin_drop_is_opt_in(tmp_path, caplog) -> None:
    centrals = [
        _central("COAL_1", 1, "termica", 120.0, 300.0),
        _central("RAPEL", 2, "embalse", 15.0, 350.0),
        _central("SERIE_1", 4, "serie", 2.0, 30.0),
        _central("LOAD_X", 5, "termica", -50.0, 0.0),
    ]
    with caplog.at_level(logging.INFO, logger="plp2gtopt.pmin_policy"):
        gens = _write(tmp_path, centrals, thermal_pmin="drop")
    assert "pmin" not in gens["COAL_1"]
    assert gens["RAPEL"]["pmin"] == 15.0
    assert gens["SERIE_1"]["pmin"] == 2.0
    assert gens["LOAD_X"]["pmin"] == -50.0  # not a floor: kept
    assert "COAL_1" in caplog.text and "thermal Generator.pmin dropped" in caplog.text


def test_scalar_pmin_clamped_to_pmax_all_types(tmp_path, caplog) -> None:
    centrals = [
        _central("RAPEL", 2, "embalse", 15.0, 10.0),
        _central("GNL_1", 1, "termica", 120.0, 0.0),
    ]
    with caplog.at_level(logging.WARNING, logger="plp2gtopt.pmin_policy"):
        gens = _write(tmp_path, centrals)
    assert gens["RAPEL"]["pmin"] == 10.0
    assert gens["GNL_1"]["pmin"] == 0.0
    assert "RAPEL (1)" in caplog.text and "GNL_1 (1)" in caplog.text
    raw = _write(tmp_path, centrals, pmin_clamp="raw")
    assert raw["RAPEL"]["pmin"] == 15.0 and raw["GNL_1"]["pmin"] == 120.0


def _frames():
    idx = pd.Index([1, 2, 3], name="block")
    df_pmin = pd.DataFrame(
        {
            "uid:1": [100.0, 100.0, 100.0],  # thermal, maintenance in block 2
            "uid:2": [20.0, 20.0, 20.0],  # hydro
            "uid:3": [-5.0, 30.0, 0.0],  # thermal with a negative part
            "uid:9": [7.0, 7.0, 7.0],  # unknown column: untouched
            "stage": [1, 1, 1],
        },
        index=idx,
    )
    df_pmax = pd.DataFrame(
        {
            "uid:1": [300.0, 0.0, 300.0],
            "uid:2": [50.0, 0.0, 12.0],
            "uid:3": [50.0, 50.0, 50.0],
        },
        index=idx,
    )
    centrals = {
        "uid:1": {"name": "TH", "type": "termica"},
        "uid:2": {"name": "HY", "type": "embalse"},
        "uid:3": {"name": "TL", "type": "termica"},
    }
    return df_pmin, df_pmax, centrals


def test_policy_frames_clamp_every_type() -> None:
    """plpmance per-block floors capped at the block pmax (maintenance
    pmax 0 -> floor 0) for thermal and hydro alike; reported per unit."""
    df_pmin, df_pmax, centrals = _frames()
    pol = PminPolicy()
    out = pol.frames(df_pmin, df_pmax, centrals)
    assert out["uid:1"].tolist() == [100.0, 0.0, 100.0]
    assert out["uid:2"].tolist() == [20.0, 0.0, 12.0]
    assert out["uid:3"].tolist() == [-5.0, 30.0, 0.0]
    assert out["uid:9"].tolist() == [7.0, 7.0, 7.0]
    assert pol.clamped == {"TH": 1, "HY": 2}
    assert not pol.thermal_dropped

    raw = PminPolicy(clamp="raw")
    pd.testing.assert_frame_equal(raw.frames(df_pmin, df_pmax, centrals), df_pmin)
    assert not raw.clamped
    assert PminPolicy().frames(pd.DataFrame(), df_pmax, centrals).empty


def test_policy_frames_thermal_drop() -> None:
    df_pmin, df_pmax, centrals = _frames()
    pol = PminPolicy(thermal="drop")
    out = pol.frames(df_pmin, df_pmax, centrals)
    assert "uid:1" not in out.columns
    assert out["uid:3"].tolist() == [-5.0, 0.0, 0.0]
    assert out["uid:2"].tolist() == [20.0, 0.0, 12.0]
    assert sorted(pol.thermal_dropped) == ["TH", "TL"]
    assert pol.clamped == {"HY": 2}


def test_policy_rejects_unknown_modes() -> None:
    with pytest.raises(ValueError, match="thermal_pmin"):
        PminPolicy(thermal="soft")
    with pytest.raises(ValueError, match="pmin_clamp"):
        PminPolicy(clamp="drop")
    assert PminPolicy.from_options(None).thermal == "keep"
    assert PminPolicy().scalar("X", "termica", "pmin", 1.0) == "pmin"


def test_cli_defaults() -> None:
    from plp2gtopt.main import build_options, make_parser  # noqa: PLC0415

    opts = build_options(make_parser().parse_args(["-i", "plp_case"]))
    assert opts["thermal_pmin"] == "keep" and opts["pmin_clamp"] == "clamp"
    alias = build_options(
        make_parser().parse_args(["-i", "plp_case", "--hydro-pmin", "raw"])
    )
    assert alias["pmin_clamp"] == "raw"
