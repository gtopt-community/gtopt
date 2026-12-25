# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""PCP inflows on PLP rivers that the two models name differently."""

from __future__ import annotations

from pathlib import Path
from typing import Any

import pandas as pd
import pytest

from gtopt_shared.json_contracts import contract_fields

from gtopt_daily.main import build_parser
from gtopt_daily.pcp_overlay import (
    OverlayReport,
    load_inflow_map,
    overlay_forced_flows,
    overlay_inflows,
)


def _flow(uid: int, name: str, junction: str | None) -> dict[str, Any]:
    out: dict[str, Any] = {"uid": uid, "name": name, "discharge": "discharge"}
    if junction:
        out["junction"] = junction
    return out


def _run(
    tmp_path: Path, pcp_flows: list[dict[str, Any]], base_value: float = 100.0
) -> tuple[dict, OverlayReport]:
    base = {
        "junction_array": [],
        "flow_array": [
            _flow(1, "RAPEL", "RAPEL"),
            _flow(2, "B_Maule", "B_Maule"),
            _flow(3, "RIO_TENO", "RIO_TENO"),
            _flow(4, "SAUZAL", None),
            _flow(5, "TUCAPEL", "TUCAPEL"),
        ],
    }
    (tmp_path / "Flow").mkdir()
    pd.DataFrame(
        [(1, 1, b, u, base_value) for u in range(1, 6) for b in (1, 2)],
        columns=["scenario", "stage", "block", "uid", "value"],
    ).to_parquet(tmp_path / "Flow" / "discharge.parquet")
    rep = OverlayReport()
    overlay_inflows({"system": {"flow_array": pcp_flows}}, base, tmp_path, 2, rep)
    q = pd.read_parquet(tmp_path / "Flow" / "discharge.parquet")
    return q.groupby("uid")["value"].apply(list).to_dict(), rep


def _pcp(junction: str, value: Any) -> dict[str, Any]:
    return {"name": f"inflow_{junction}", "junction": junction, "discharge": value}


def test_mapped_reaches_are_summed_and_absorbed_ones_zeroed(tmp_path: Path) -> None:
    got, rep = _run(
        tmp_path,
        [
            _pcp("RAPEL", 41.0),
            _pcp("B_Maule", [5.0, 6.0]),
            _pcp("PEHUENCHE", 9.0),
            _pcp("LOMAALTA", 1.0),
            _pcp("SAUZAL", 15.0),
            _pcp("NOWHERE", 3.0),
            _pcp("DRY", 0.0),
            _pcp("FILED", "x"),
        ],
    )
    # 100 / 100 in the base: the PCP water is split evenly, not duplicated
    assert got[1] == [20.5, 20.5]
    assert got[2] == [15.0, 16.0]
    assert got[3] == [20.5, 20.5]
    assert got[4] == [100.0, 100.0]  # MW of a run-of-river plant
    assert got[5] == [100.0, 100.0]  # the base has no LAJA_I flow: no reach
    notes = "\n".join(rep.notes)
    assert "inflow at NOWHERE: no base flow" in notes and "3.0 m3/s" in notes
    assert "FILED" in notes
    assert "SAUZAL" not in notes and "DRY" not in notes
    assert rep.counts["phase0_inflows_overlaid"] == 3  # base flows


def test_reach_with_a_file_inflow_is_skipped_and_reported(tmp_path: Path) -> None:
    got, rep = _run(tmp_path, [_pcp("RAPEL", "file"), _pcp("B_Maule", 5.0)])
    assert got[2] == [5.0, 5.0]
    assert got[1] == got[3] == [100.0, 100.0]
    assert any("inflow reach rapel" in n for n in rep.notes)


def test_dry_base_reach_is_split_evenly(tmp_path: Path) -> None:
    got, _ = _run(tmp_path, [_pcp("RAPEL", 10.0)], base_value=0.0)
    assert got[1] == got[3] == [5.0, 5.0]


def test_inflow_map_names_every_base_flow_once() -> None:
    reaches = load_inflow_map()
    flows = [b for r in reaches for b in r.base_flows]
    assert len(flows) == len(set(flows))
    assert len({r.name for r in reaches}) == len(reaches)
    assert all(r.pcp_junctions and all(r.pcp_junctions) for r in reaches)


def test_cli_default_is_the_pcp_inflow() -> None:
    args = build_parser().parse_args(
        ["build", "--date", "2026-05-25", "--plp-case", "p", "-o", "o"]
    )
    assert args.phase0_inflows == "pcp"


def test_forced_flows_of_the_week_and_of_the_horizon(tmp_path: Path) -> None:
    base: dict[str, Any] = {
        "waterway_array": [
            {"uid": 77, "name": "RALCO_extrac_2_65_66", "fmin": 0.0, "fmax": 27.0},
            {"uid": 46, "name": "RUCUE_ver_44_46", "fmin": 0.0},
        ],
        "junction_array": [{"uid": 28, "name": "COLBUN"}],
        "flow_right_array": [{"uid": 9, "name": "x"}],
    }
    pcp = {
        "system": {
            "waterway_array": [{"name": "Caudal_Eco_Ralco", "fmin": [[27.1, 27.1]]}],
            "flow_right_array": [
                {"name": "soft_Riego_RUCUE", "target": 30.0},
                {"name": "soft_Riego_NoGen_Colbun", "target": [15.0, 17.0]},
            ],
        }
    }
    (tmp_path / "Waterway").mkdir()
    pd.DataFrame({"stage": [1], "block": [1], "uid": [3], "value": [5.0]}).to_parquet(
        tmp_path / "Waterway" / "fmin.parquet", index=False
    )
    keys = [(1, 1), (1, 2), (2, 3)]
    rep = overlay_forced_flows(pcp, base, tmp_path, keys, 2)
    assert [r["pcp_flow"] for r in rep] == [
        "Caudal_Eco_Ralco",
        "Riego_RUCUE",
        "Riego_NoGen_Colbun",
    ]
    w = pd.read_parquet(tmp_path / "Waterway" / "fmin.parquet")
    got = w.groupby("uid")["value"].apply(list).to_dict()
    assert got == {3: [5.0], 77: [27.0] * 3, 46: [30.0, 30.0, 0.0]}
    assert [x["fmin"] for x in base["waterway_array"]] == ["fmin", "fmin"]
    right = base["flow_right_array"][-1]
    assert (right["uid"], right["junction_a"], right["consumptive"]) == (
        10,
        "COLBUN",
        True,
    )
    # gtopt rejects a member its JSON contract does not have
    assert set(right) <= set(contract_fields("FlowRight"))
    for name in ("fmin", "fmax"):
        q = pd.read_parquet(tmp_path / "FlowRight" / f"{name}.parquet")
        assert q["value"].tolist() == [15.0, 17.0, 0.0]


def test_forced_flows_need_the_pcp_flow_and_the_base_element(tmp_path: Path) -> None:
    pcp = {
        "system": {"flow_right_array": [{"name": "soft_Riego_RUCUE", "target": 30.0}]}
    }
    assert not overlay_forced_flows(pcp, {}, tmp_path, [(1, 1)], 1)
    assert not overlay_forced_flows({"system": {}}, {}, tmp_path, [(1, 1)], 1)


_MAULE_NAMES = (
    "maule_resolucion_105",
    "retiro_CMNA",
    "retiro_CMNB",
    "retiro_Maitenes",
)


def _colbun_case(**changes: dict[str, Any] | None) -> tuple[dict, dict]:
    """PCP with the Colbun irrigation; base with the Maule rights.

    *changes*: members that replace the ones of a right (None drops it).
    """
    pcp = {
        "system": {
            "flow_right_array": [
                {"name": "soft_Riego_NoGen_Colbun", "target": [15.0, 17.0]}
            ]
        }
    }
    rights = [
        {"uid": i, "name": n, "fmax": 200.0} | (changes.get(n) or {})
        for i, n in enumerate(_MAULE_NAMES, start=1)
        if changes.get(n, {}) is not None
    ]
    base = {
        "junction_array": [{"uid": 28, "name": "COLBUN"}],
        "flow_right_array": rights,
    }
    return pcp, base


_COLBUN_KEYS = [(1, 1), (1, 2), (2, 3)]


@pytest.mark.parametrize(
    "fmax", [200.0, None, [[40.0, 40.0], [0.0]], [[0.0, 40.0], [0.0]]]
)
def test_colbun_irrigation_is_not_added_to_the_maule_agreement(
    tmp_path: Path, fmax: Any
) -> None:
    """The withdrawals of the agreement already take that water."""
    pcp, base = _colbun_case(maule_resolucion_105={"fmax": fmax})
    rep = overlay_forced_flows(pcp, base, tmp_path, _COLBUN_KEYS, 2)
    assert [r["name"] for r in base["flow_right_array"]] == list(_MAULE_NAMES)
    assert rep[0]["target"] is None
    assert rep[0]["covered_by"] == list(_MAULE_NAMES)
    assert rep[0]["week_mean"] == pytest.approx(16.0)
    assert not (tmp_path / "FlowRight").exists()


@pytest.mark.parametrize(
    "changes",
    [
        dict.fromkeys(_MAULE_NAMES),  # a base without the agreements
        {"retiro_CMNB": None},
        {"retiro_CMNA": {"active": 0}},
        {"retiro_CMNA": {"active": [0, 1]}},
        {"maule_resolucion_105": {"fmax": [[0.0, 0.0], [40.0]]}},  # not that week
        {"maule_resolucion_105": {"fmax": "absent_table"}},
        {"maule_resolucion_105": {"fmax": False}},
    ],
)
def test_colbun_irrigation_stays_without_the_maule_agreement(
    tmp_path: Path, changes: dict[str, Any]
) -> None:
    """Otherwise the PCP flow is the only one that takes the water."""
    pcp, base = _colbun_case(**changes)
    rep = overlay_forced_flows(pcp, base, tmp_path, _COLBUN_KEYS, 2)
    assert rep[0]["target"] == "flow_right:Riego_NoGen_Colbun"
    q = pd.read_parquet(tmp_path / "FlowRight" / "fmin.parquet")
    assert q["value"].tolist() == [15.0, 17.0, 0.0]


@pytest.mark.parametrize(("week", "covered"), [(40.0, True), (0.0, False)])
def test_colbun_irrigation_reads_a_tabulated_fmax(
    tmp_path: Path, week: float, covered: bool
) -> None:
    (tmp_path / "FlowRight").mkdir()
    pd.DataFrame(
        {
            "stage": [1, 1, 2, 1],
            "block": [1, 2, 3, 1],
            "uid": [1, 1, 1, 9],
            "value": [week, week, 40.0, 40.0],
        }
    ).to_parquet(tmp_path / "FlowRight" / "delivery.parquet", index=False)
    pcp, base = _colbun_case(maule_resolucion_105={"fmax": "delivery"})
    rep = overlay_forced_flows(pcp, base, tmp_path, _COLBUN_KEYS, 2)
    assert (rep[0]["target"] is None) is covered
