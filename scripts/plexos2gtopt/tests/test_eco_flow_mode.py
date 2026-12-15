# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--eco-flow-mode`` on a PLEXOS planning dict (``_eco_flow``)."""

from __future__ import annotations

import copy
from pathlib import Path
from typing import Any

import pytest

from plexos2gtopt._eco_flow import (
    EcoFlowApplier,
    apply_eco_flow_mode,
    eco_arc_names,
)


def _planning() -> dict[str, Any]:
    """RALCO (reservoir) -eco-> PALMUCHO; B_Maule river arc; ANGOSTURAeco."""
    return {
        "simulation": {"block_array": [{"uid": 1, "duration": 1.0}] * 4},
        "system": {
            "generator_array": [
                {"name": "RALCO_U1", "pmax": 380.0},
                {"name": "ANG_U1", "pmax": 140.0},
            ],
            "reservoir_array": [
                {
                    "name": "RALCO",
                    "junction": "RALCO",
                    "emin": 1000.0,
                    "emax": 11000.0,
                    "eini": 2000.0,
                }
            ],
            "turbine_array": [
                {
                    "name": "turbine_RALCO_U1",
                    "generator": "RALCO_U1",
                    "junction_a": "RALCO",
                    "junction_b": "PANGUE",
                    "production_factor": 1.5,
                },
                {
                    "name": "turbine_ANG_U1",
                    "generator": "ANG_U1",
                    "junction_a": "ANGOSTURA",
                    "production_factor": 0.43,
                },
            ],
            "waterway_array": [
                {
                    "name": "Caudal_Eco_Ralco",
                    "junction_a": "RALCO",
                    "junction_b": "PALMUCHO",
                    "fmin": [[27.1, 27.1, 27.1, 27.1]],
                    "fmax": [[27.1, 27.1, 27.1, 27.1]],
                    "fmin_fcost": 10.0,
                },
                {
                    "name": "B_Maule",
                    "junction_a": "B_Maule",
                    "junction_b": "PEHUENCHE",
                    "fmin": [[5.0, 6.0, 6.0, 5.0]],
                    "fmin_fcost": 10.0,
                },
                {
                    "name": "Filt_Laja",
                    "junction_a": "ELTORO",
                    "junction_b": "ABANICO",
                    "fmin": 20.8,
                    "fmax": 20.8,
                },
                {
                    "name": "Post_Pangue",
                    "junction_a": "PANGUE",
                    "junction_b": "ANGOSTURA",
                },
                {
                    "name": "Vert_ANGOSTURA",
                    "junction_a": "ANGOSTURA",
                    "fmin": 0.0,
                    "fmax": 0.0,
                },
            ],
            "flow_array": [
                {
                    "name": "inflow_RALCO",
                    "junction": "RALCO",
                    "discharge": [[[40.0, 40.0, 40.0, 40.0]]],
                },
                {
                    "name": "inflow_B_Maule",
                    "junction": "B_Maule",
                    "discharge": [[[3.0, 3.0, 3.0, 3.0]]],
                },
                {
                    "name": "inflow_ANGOSTURA",
                    "junction": "ANGOSTURA",
                    "discharge": [[[10.0, 10.0, 10.0, 10.0]]],
                },
            ],
            "user_constraint_array": [
                {
                    "uid": 1,
                    "name": "ANGOSTURAeco",
                    "expression": (
                        'generator("ANG_U1").generation + '
                        '0.43 * waterway("Vert_ANGOSTURA").flow >= 38.5'
                    ),
                    "penalty": 5.0,
                },
                {"uid": 2, "name": "COLBUNmax", "expression": "x <= 3"},
            ],
        },
    }


def _ww(p: dict[str, Any], name: str) -> dict[str, Any]:
    return next(w for w in p["system"]["waterway_array"] if w["name"] == name)


def test_eco_arcs_selected() -> None:
    assert list(eco_arc_names(_planning()["system"])) == ["Caudal_Eco_Ralco", "B_Maule"]


def test_plexos_default_is_noop() -> None:
    p = _planning()
    ref = copy.deepcopy(p)
    apply_eco_flow_mode(p, {})
    assert p == ref


def test_hard_drops_slack() -> None:
    p = _planning()
    rep = apply_eco_flow_mode(p, {"eco_flow_mode": "hard"})
    assert "fmin_fcost" not in _ww(p, "Caudal_Eco_Ralco")
    assert "fmin_fcost" not in _ww(p, "B_Maule")
    assert "fmin_rule" not in _ww(p, "B_Maule")
    uc = p["system"]["user_constraint_array"][0]
    assert "penalty" not in uc and uc["expression"].endswith(">= 38.5")
    assert set(rep["arcs"]) == {"Caudal_Eco_Ralco", "B_Maule"}


def test_cap_inflow_rule() -> None:
    p = _planning()
    apply_eco_flow_mode(p, {"eco_flow_mode": "cap"})
    rule = _ww(p, "B_Maule")["fmin_rule"]
    assert rule["axis"] == "inflow" and rule["aggregate"] == "stage_mean"
    assert rule["flows"] == ["inflow_B_Maule"]
    assert rule["cap"] == pytest.approx(6.0)
    assert "fmin_fcost" not in _ww(p, "B_Maule")
    # ANGOSTURA eco: 0.43 MW/(m3/s) x upstream inflow (RALCO 40 + ANG 10)
    # = 21.5 MW < 38.5 -> capped in the expression.
    uc = p["system"]["user_constraint_array"][0]
    assert uc["expression"].endswith(">= 21.5")


def test_volume_folds_initial_volume() -> None:
    p = _planning()
    apply_eco_flow_mode(p, {"eco_flow_mode": "volume", "eco_flow_vol_threshold": 0.2})
    # Vthr = 1000 + 0.2 * 10000 = 3000; B = (2000 - 1000) / 2000 = 0.5.
    assert _ww(p, "Caudal_Eco_Ralco")["fmin_rule"]["cap"] == pytest.approx(13.55)
    # B_Maule has no reservoir upstream: plain cap.
    assert _ww(p, "B_Maule")["fmin_rule"]["cap"] == pytest.approx(6.0)


def test_reach_mode() -> None:
    p = _planning()
    rep = EcoFlowApplier(p, {"eco_flow_mode": "reach"}).apply()
    # RALCO reservoir reaches its own arc: no extra cap.
    assert _ww(p, "Caudal_Eco_Ralco")["fmin_rule"]["cap"] == pytest.approx(27.1)
    assert rep["arcs"]["Caudal_Eco_Ralco"].get("extra_cap") is None
    # B_Maule: only its own inflow (3) reaches it.
    assert _ww(p, "B_Maule")["fmin_rule"]["cap"] == pytest.approx(3.0)


def test_bad_mode() -> None:
    with pytest.raises(ValueError, match="eco_flow_mode"):
        apply_eco_flow_mode(_planning(), {"eco_flow_mode": "nope"})


def test_eco_source_manqeco(tmp_path: Path) -> None:
    (tmp_path / "plpmanqeco.dat").write_text(
        "# n\n1\n# c\n'ANG'\n# up\n1 2\n'Q_ANG'\n# st\n1 50.0\n2 60.0\n",
        encoding="ascii",
    )
    p = _planning()
    p["system"]["user_constraint_array"] = []
    apply_eco_flow_mode(p, {"eco_flow_source": str(tmp_path)})
    rows = p["system"]["user_constraint_array"]
    assert len(rows) == 1
    row = rows[0]
    assert row["name"] == "ANGeco"
    assert row["expression"] == 'generator("ANG_U1").generation >= 21.5'
    # Missing file: no-op.
    q = _planning()
    apply_eco_flow_mode(q, {"eco_flow_source": str(tmp_path / "none")})
    assert len(q["system"]["user_constraint_array"]) == 2
