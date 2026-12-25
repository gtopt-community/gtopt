# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""--topology-override: re-routing, unit conversion, inflow edits, balance."""

from __future__ import annotations

import copy
import csv
import json
from pathlib import Path
from types import SimpleNamespace
from typing import Any

import pandas as pd
import pytest

from plp2gtopt.topology_override import (
    REPORT_NAME,
    apply_topology_override,
    convert_pond_pasadas,
    load_own_inflow_ratio,
    load_topology_override,
)

_COLS = [
    "kind",
    "plant",
    "downstream",
    "waterway",
    "canal_from",
    "canal_to",
    "subtract_inflow",
    "own_inflow",
    "apply",
    "plant_pf",
    "downstream_pf",
    "verdict",
]
# hours of each block, probability of each scenario
_DUR = {1: 2.0, 2: 3.0}
_PROB = {1: 0.5, 2: 0.5}
_HM3 = 3600.0 / 1e6


def _table(path: Path, rows: list[dict[str, str]]) -> Path:
    with open(path, "w", newline="", encoding="utf-8") as fh:
        writer = csv.DictWriter(fh, fieldnames=_COLS)
        writer.writeheader()
        for row in rows:
            writer.writerow(row)
    return path


def _central(name: str, ctype: str, eff: float) -> dict[str, Any]:
    return {"name": name, "type": ctype, "efficiency": eff}


def _parser(*centrals: dict[str, Any]) -> Any:
    return SimpleNamespace(centrals=list(centrals))


def _write_discharge(out: Path, series: dict[int, dict[int, list[float]]]) -> None:
    """``series[uid][scenario] = [value per block]`` -> long parquet."""
    rows = [
        {"scenario": s, "stage": 1, "block": b, "uid": uid, "value": v}
        for uid, by_scen in series.items()
        for s, values in by_scen.items()
        for b, v in zip(_DUR, values)
    ]
    df = pd.DataFrame(rows).astype(
        {"scenario": "int32", "stage": "int32", "block": "int32", "uid": "int32"}
    )
    (out / "Flow").mkdir(parents=True, exist_ok=True)
    df.to_parquet(out / "Flow" / "discharge.parquet", index=False)


def _read_discharge(out: Path) -> dict[int, dict[int, list[float]]]:
    df = pd.read_parquet(out / "Flow" / "discharge.parquet")
    result: dict[int, dict[int, list[float]]] = {}
    for (uid, scen), grp in df.sort_values("block").groupby(["uid", "scenario"]):
        result.setdefault(int(uid), {})[int(scen)] = grp["value"].tolist()
    return result


def _write_aperture(out: Path, name: str, values: list[float]) -> None:
    df = pd.DataFrame(
        {
            "stage": [1, 1],
            "block": [1, 2],
            "uid": [7, 7],
            "value": values,
        }
    ).astype({"stage": "int32", "block": "int32", "uid": "int32"})
    (out / "apertures" / "Flow").mkdir(parents=True, exist_ok=True)
    df.to_parquet(out / "apertures" / "Flow" / f"{name}.parquet", index=False)


def _planning() -> dict[str, Any]:
    """Pasada U (flow-turbine, Rendi 1) and serie D (junction, pond)."""
    return {
        "options": {"sddp_options": {"aperture_directory": "apertures"}},
        "simulation": {
            "scenario_array": [
                {"uid": s, "probability_factor": p} for s, p in _PROB.items()
            ],
            "block_array": [{"uid": b, "duration": d} for b, d in _DUR.items()],
        },
        "system": {
            "junction_array": [{"uid": 10, "name": "D", "drain": True}],
            "waterway_array": [],
            "turbine_array": [
                {
                    "uid": 1,
                    "name": "U",
                    "flow": "U",
                    "generator": "U",
                    "production_factor": 1.0,
                },
                {
                    "uid": 2,
                    "name": "D",
                    "junction_a": "D",
                    "generator": "D",
                    "production_factor": 3.0,
                },
            ],
            "flow_array": [
                {"uid": 1, "name": "U", "discharge": "discharge"},
                {"uid": 2, "name": "D", "junction": "D", "discharge": "discharge"},
            ],
            "reservoir_array": [
                {"uid": 2, "name": "D", "junction": "D", "daily_cycle": True}
            ],
        },
    }


def _vol(by_scen: dict[int, list[float]]) -> float:
    return sum(
        _PROB[s] * v * d * _HM3
        for s, vals in by_scen.items()
        for v, d in zip(vals, _DUR.values())
    )


def _run(
    tmp_path: Path,
    planning: dict[str, Any],
    rows: list[dict[str, str]],
    parser: Any,
    **opts: Any,
) -> dict[str, Any]:
    table = _table(tmp_path / "override.csv", rows)
    options = {"output_dir": tmp_path, **opts}
    return apply_topology_override(planning, table, options, parser)


_UD = _parser(_central("U", "pasada", 1.0), _central("D", "serie", 3.0))
_SERIES_UD = {
    "kind": "series",
    "plant": "U",
    "downstream": "D",
    "subtract_inflow": "true",
    "apply": "true",
    "plant_pf": "2.0",
}


def test_series_pasada_into_serie_water_balance(tmp_path: Path) -> None:
    """U (MW-eq) -> junction form, routed into D, subtracted from D."""
    u_raw = {1: [10.0, 20.0], 2: [4.0, 8.0]}
    d_raw = {1: [8.0, 9.0], 2: [1.0, 5.0]}
    _write_discharge(tmp_path, {1: u_raw, 2: d_raw})
    _write_aperture(tmp_path, "U", [6.0, 6.0])
    _write_aperture(tmp_path, "D", [10.0, 2.0])
    planning = _planning()
    # D >= U_phys in 2 of 4 periods: force the subtraction (share 0) to
    # exercise the clipping.
    report = _run(
        tmp_path, planning, [_SERIES_UD], _UD, topology_subtract_min_share=0.0
    )

    system = planning["system"]
    tur = {t["name"]: t for t in system["turbine_array"]}
    assert "flow" not in tur["U"]
    assert tur["U"]["junction_a"] == "U"
    assert tur["U"]["junction_b"] == "D"
    assert tur["U"]["production_factor"] == pytest.approx(2.0)
    junction = {j["name"]: j for j in system["junction_array"]}
    assert junction["U"]["drain"] is False
    spill = [w for w in system["waterway_array"] if w["name"] == "U_ver_override"]
    assert spill and spill[0]["junction_a"] == "U" and spill[0]["junction_b"] == "D"
    assert "fmax" not in spill[0] and spill[0]["fmin"] == 0.0
    flows = {f["name"]: f for f in system["flow_array"]}
    assert flows["U"]["junction"] == "U"

    # U physical = U_raw / 2; D_new = max(D - U_phys, 0)
    disc = _read_discharge(tmp_path)
    assert disc[1] == {1: [5.0, 10.0], 2: [2.0, 4.0]}
    assert disc[2] == {1: [3.0, 0.0], 2: [0.0, 1.0]}
    # apertures: U halved, D minus U_phys clipped at 0
    ap_u = pd.read_parquet(tmp_path / "apertures" / "Flow" / "U.parquet")
    ap_d = pd.read_parquet(tmp_path / "apertures" / "Flow" / "D.parquet")
    assert ap_u["value"].tolist() == [3.0, 3.0]
    assert ap_d["value"].tolist() == [7.0, 0.0]

    bal = report["water_balance"]
    before = _vol(u_raw) + _vol(d_raw)
    assert bal["before_hm3"] == pytest.approx(before)
    assert bal["conversion_hm3"] == pytest.approx(-_vol(u_raw) / 2)
    assert bal["subtracted_hm3"] == pytest.approx(_vol(u_raw) / 2)
    # clipped: scenario 1 block 2 (10 - 9 = 1), scenario 2 block 1 (2 - 1 = 1)
    clipped = 0.5 * 1.0 * 3.0 * _HM3 + 0.5 * 1.0 * 2.0 * _HM3
    assert bal["clipped_hm3"] == pytest.approx(clipped)
    assert bal["after_hm3"] == pytest.approx(
        before + bal["conversion_hm3"] - bal["subtracted_hm3"] + clipped
    )
    assert bal["residual_hm3"] == pytest.approx(0.0, abs=1e-12)
    assert report["applied"][0]["row"] == "series:U->D"
    written = json.loads((tmp_path / REPORT_NAME).read_text(encoding="utf-8"))
    assert written["water_balance"]["after_hm3"] == pytest.approx(bal["after_hm3"])
    assert written["pasada_conversions"][0]["pf_source"] == "table row"


def test_chain_subtracts_original_series(tmp_path: Path) -> None:
    """A -> B -> C: B_new = B - A, C_new = C - B_orig (serie plants)."""
    planning = _planning()
    system = planning["system"]
    system["junction_array"] = [
        {"uid": i, "name": n, "drain": True} for i, n in enumerate("ABC", start=1)
    ]
    system["turbine_array"] = [
        {"uid": i, "name": n, "junction_a": n, "generator": n, "production_factor": 1.0}
        for i, n in enumerate("ABC", start=1)
    ]
    system["flow_array"] = [
        {"uid": i, "name": n, "junction": n, "discharge": "discharge"}
        for i, n in enumerate("ABC", start=1)
    ]
    system["reservoir_array"] = []
    _write_discharge(
        tmp_path,
        {
            1: {1: [1.0, 1.0], 2: [1.0, 1.0]},
            2: {1: [3.0, 3.0], 2: [3.0, 3.0]},
            3: {1: [10.0, 10.0], 2: [10.0, 10.0]},
        },
    )
    parser = _parser(*(_central(n, "serie", 1.0) for n in "ABC"))
    rows = [
        {"kind": "series", "plant": "A", "downstream": "B", "subtract_inflow": "true"},
        {"kind": "series", "plant": "B", "downstream": "C", "subtract_inflow": "true"},
    ]
    report = _run(tmp_path, planning, rows, parser)
    disc = _read_discharge(tmp_path)
    assert disc[2][1] == [2.0, 2.0]
    assert disc[3][1] == [7.0, 7.0]  # 10 - B_orig (3), not 10 - 2
    assert report["water_balance"]["residual_hm3"] == pytest.approx(0.0, abs=1e-12)
    assert not report["pasada_conversions"]


def test_insert_on_canal(tmp_path: Path) -> None:
    """P inserted on canal X -> Y: W ends at P, P goes to Y, P inflow -> 0."""
    planning = _planning()
    system = planning["system"]
    system["junction_array"] = [
        {"uid": 1, "name": "X", "drain": False},
        {"uid": 2, "name": "Y", "drain": True},
    ]
    system["waterway_array"] = [
        {"uid": 5, "name": "X_gen_1_2", "junction_a": "X", "junction_b": "Y"},
    ]
    system["turbine_array"] = [
        {"uid": 3, "name": "P", "flow": "P", "generator": "P", "production_factor": 4.0}
    ]
    system["flow_array"] = [{"uid": 3, "name": "P", "discharge": 8.0}]
    system["reservoir_array"] = []
    parser = _parser(_central("P", "pasada", 4.0))  # real Rendi: pf from PLP
    rows = [
        {
            "kind": "insert",
            "plant": "P",
            "canal_from": "X",
            "canal_to": "Y",
            "apply": "true",
        }
    ]
    report = _run(tmp_path, planning, rows, parser)
    canal = system["waterway_array"][0]
    assert canal["junction_b"] == "P"
    tur = system["turbine_array"][0]
    assert tur["junction_a"] == "P" and tur["junction_b"] == "Y"
    assert tur["production_factor"] == pytest.approx(4.0)
    assert system["flow_array"][0]["discharge"] == 0.0
    assert any(w["name"] == "P_ver_override" for w in system["waterway_array"])
    conv = report["pasada_conversions"][0]
    assert conv["factor"] == pytest.approx(1.0)
    assert conv["pf_source"].startswith("PLP Rendi")
    bal = report["water_balance"]
    zeroed = 8.0 * sum(_DUR.values()) * _HM3
    assert bal["zeroed_hm3"] == pytest.approx(zeroed)
    assert bal["after_hm3"] == pytest.approx(0.0)
    assert bal["residual_hm3"] == pytest.approx(0.0, abs=1e-12)


def test_skips_and_review_rows(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    """No real pf, a conflict, a missing canal and review rows."""
    _write_discharge(tmp_path, {1: {1: [1.0, 1.0], 2: [1.0, 1.0]}})
    planning = _planning()
    planning["system"]["turbine_array"][1]["junction_b"] = "SEA"
    before = copy.deepcopy(planning)
    rows = [
        {"kind": "series", "plant": "U", "downstream": "D"},  # U: no real pf
        {"kind": "series", "plant": "D", "downstream": "U", "downstream_pf": "1"},
        {"kind": "insert", "plant": "U", "waterway": "NOPE", "plant_pf": "2"},
        {"kind": "series", "plant": "GHOST", "downstream": "D"},
        {"kind": "review", "plant": "D", "verdict": "unverified"},
        {"kind": "series", "plant": "U", "downstream": "D", "apply": "false"},
    ]
    caplog.set_level("INFO")
    report = _run(tmp_path, planning, rows, _UD)
    reasons = [s["reason"] for s in report["skipped"]]
    assert "pasada U has no real production factor" in reasons[0]
    assert reasons[1].startswith("conflict: turbine D already discharges")
    assert "canal waterway NOPE not found" in reasons[2]
    assert "no turbine GHOST" in reasons[3]
    assert [e["row"] for e in report["not_applied_review"]] == [
        "review:D->",
        "series:U->D",
    ]
    assert not report["applied"]
    assert planning == before
    assert "listed for review" in caplog.text


def test_downstream_pasada_scalar_inflow_becomes_series(tmp_path: Path) -> None:
    """D a pasada with a scalar inflow: converted, then a series column."""
    _write_discharge(tmp_path, {1: {1: [2.0, 6.0], 2: [2.0, 6.0]}})
    planning = _planning()
    system = planning["system"]
    system["junction_array"] = []
    system["turbine_array"][1] = {
        "uid": 2,
        "name": "D",
        "flow": "D",
        "generator": "D",
        "production_factor": 1.0,
    }
    system["flow_array"][1] = {"uid": 2, "name": "D", "discharge": 10.0}
    system["reservoir_array"] = []
    parser = _parser(_central("U", "pasada", 1.0), _central("D", "pasada", 1.0))
    row = {**_SERIES_UD, "downstream_pf": "2.0"}
    report = _run(tmp_path, planning, [row], parser)
    disc = _read_discharge(tmp_path)
    # D: 10 / 2 = 5 physical, minus U physical (1, 3)
    assert disc[2][1] == [4.0, 2.0]
    assert system["flow_array"][1]["discharge"] == "discharge"
    assert len(report["pasada_conversions"]) == 2
    assert report["water_balance"]["residual_hm3"] == pytest.approx(0.0, abs=1e-12)


def test_real_pf_from_ponds_table_and_no_inflow(tmp_path: Path) -> None:
    """Real pf from an explicit ponds table; D without own inflow."""
    _write_discharge(tmp_path, {1: {1: [2.0, 2.0], 2: [2.0, 2.0]}})
    planning = _planning()
    planning["system"]["flow_array"].pop()  # D has no own Flow
    ponds = tmp_path / "ponds.csv"
    ponds.write_text(
        "plant,regulation_volume_hm3,real_production_factor\nU,0.1,4\n",
        encoding="utf-8",
    )
    row = {**_SERIES_UD, "plant_pf": ""}
    report = _run(tmp_path, planning, [row], _UD, regulation_ponds_table=str(ponds))
    conv = report["pasada_conversions"][0]
    assert conv["real_pf"] == pytest.approx(4.0)
    assert conv["pf_source"] == "regulation ponds table"
    assert "nothing subtracted" in report["inflow_edits"][0]["note"]


def test_ror_promoted_plant_is_already_physical(tmp_path: Path) -> None:
    """A --ror-as-reservoirs pasada is not rescaled again."""
    _write_discharge(tmp_path, {1: {1: [2.0, 2.0], 2: [2.0, 2.0]}})
    planning = _planning()
    tur = planning["system"]["turbine_array"][0]
    tur.pop("flow")
    tur["junction_a"] = "U"
    planning["system"]["junction_array"].append({"uid": 11, "name": "U", "drain": True})
    row = {**_SERIES_UD, "subtract_inflow": "false", "plant_pf": ""}
    report = _run(tmp_path, planning, [row], _UD, _ror_spec_resolved={"U": object()})
    assert not report["pasada_conversions"]
    assert tur["junction_b"] == "D"


def test_csv_output_and_waterway_outflow_reroute(tmp_path: Path) -> None:
    """CSV inflow tables; a turbine waterway to the sea is re-routed."""
    planning = _planning()
    planning["options"] = {}
    system = planning["system"]
    system["turbine_array"][0] = {
        "uid": 1,
        "name": "U",
        "waterway": "U_gen_1_9",
        "generator": "U",
        "production_factor": 2.0,
    }
    system["junction_array"].append({"uid": 1, "name": "U", "drain": True})
    system["waterway_array"].append({"uid": 4, "name": "U_gen_1_9", "junction_a": "U"})
    system["flow_array"][0]["junction"] = "U"
    df = pd.DataFrame(
        {
            "scenario": [1, 1, 2, 2] * 2,
            "stage": [1] * 8,
            "block": [1, 2, 1, 2] * 2,
            "uid": [1] * 4 + [2] * 4,
            "value": [1.0, 1.0, 1.0, 1.0, 5.0, 5.0, 5.0, 5.0],
        }
    )
    (tmp_path / "Flow").mkdir()
    df.to_csv(tmp_path / "Flow" / "discharge.csv", index=False)
    parser = _parser(_central("U", "serie", 2.0), _central("D", "serie", 3.0))
    row = {**_SERIES_UD, "plant_pf": ""}
    report = _run(tmp_path, planning, [row], parser, output_format="csv")
    assert system["waterway_array"][0]["junction_b"] == "D"
    assert "junction_b" not in system["turbine_array"][0]
    out = pd.read_csv(tmp_path / "Flow" / "discharge.csv")
    assert sorted(out[out["uid"] == 2]["value"].tolist()) == [4.0] * 4
    assert report["water_balance"]["residual_hm3"] == pytest.approx(0.0, abs=1e-12)


def test_no_discharge_table_scalar_only(tmp_path: Path) -> None:
    """Without a discharge table every inflow is scalar."""
    planning = _planning()
    planning["options"] = {}
    planning["system"]["flow_array"] = [
        {"uid": 1, "name": "U", "discharge": 6.0},
        {"uid": 2, "name": "D", "junction": "D", "discharge": 5.0},
    ]
    report = _run(tmp_path, planning, [_SERIES_UD], _UD)
    flows = {f["name"]: f for f in planning["system"]["flow_array"]}
    assert flows["U"]["discharge"] == pytest.approx(3.0)
    assert flows["D"]["discharge"] == pytest.approx(2.0)
    assert report["water_balance"]["residual_hm3"] == pytest.approx(0.0, abs=1e-12)


@pytest.mark.parametrize(
    ("text", "match"),
    [
        ("kind,plant\nbogus,A\n", "bad kind"),
        ("kind,plant\nseries,A\n", "needs downstream"),
        ("kind,plant\ninsert,A\n", "needs waterway"),
        ("plant\nA\n", "missing column"),
    ],
)
def test_load_errors(tmp_path: Path, text: str, match: str) -> None:
    path = tmp_path / "bad.csv"
    path.write_text(text, encoding="utf-8")
    with pytest.raises(ValueError, match=match):
        load_topology_override(path)


def test_load_skips_blank_rows_and_packaged_table() -> None:
    from plp2gtopt.hydro_tables import DEFAULT_TOPOLOGY_OVERRIDE_TABLE

    rows = load_topology_override(DEFAULT_TOPOLOGY_OVERRIDE_TABLE)
    kinds = {r.kind for r in rows}
    # Every topology-review row was decided (2026-12-08); only the meter-scan
    # candidates (2026-12-09) are listed for review.
    assert kinds == {"series", "insert", "review"}
    assert all(not r.apply for r in rows if r.kind == "review")
    inserts = {r.plant: (r.canal_from, r.canal_to) for r in rows if r.kind == "insert"}
    assert inserts == {
        "MARIPOSAS": ("BPasoNevado", "RieCMNA"),
        "LIRCAY": ("BPretilCol", "RieCMNB"),
    }
    # VOLCAN / QUELTEHUES / DOS_VALLES were reviewed: verified, not listed;
    # the validation (e4392fa8f9) keeps two series rows unapplied
    assert {r.plant for r in rows if not r.apply and r.kind != "review"} == {
        "CHACAYES",
        "CARILAFQUEN",
    }
    partial = {r.plant: r.subtract_inflow for r in rows if r.kind == "series"}
    assert partial["LAS_VERTIENTES"] is False
    assert partial["LOS_BAJOS"] is False
    assert inserts and {r.own_inflow for r in rows if r.plant == "LIRCAY"} == {
        "monthly_ratio"
    }
    assert any(
        r.plant == "DOS_VALLES_AMPL2" and r.downstream == "EL_PASO" for r in rows
    )


def test_incremental_series_routed_without_subtraction(tmp_path: Path) -> None:
    """D >= U in only 2 of 4 periods (< 95 %): D's PLP series is
    incremental, so the row is routed but nothing is subtracted; the
    report carries the decision and the ratio statistics."""
    u_raw = {1: [10.0, 20.0], 2: [4.0, 8.0]}
    d_raw = {1: [8.0, 9.0], 2: [1.0, 5.0]}
    _write_discharge(tmp_path, {1: u_raw, 2: d_raw})
    _write_aperture(tmp_path, "U", [6.0, 6.0])
    _write_aperture(tmp_path, "D", [10.0, 2.0])
    planning = _planning()
    report = _run(tmp_path, planning, [_SERIES_UD], _UD)
    tur = {t["name"]: t for t in planning["system"]["turbine_array"]}
    assert tur["U"]["junction_b"] == "D"  # still routed
    disc = _read_discharge(tmp_path)
    assert disc[2] == d_raw  # D untouched
    ap_d = pd.read_parquet(tmp_path / "apertures" / "Flow" / "D.parquet")
    assert ap_d["value"].tolist() == [10.0, 2.0]
    pair = report["inflow_edits"][0]
    assert pair["decision"] == "route_only"
    assert pair["share_d_ge_u"] == pytest.approx(0.5)
    # U_phys = [5, 10, 2, 4]; D/U = [1.6, 0.9, 0.5, 1.25]
    assert pair["ratio_median"] == pytest.approx(1.075)
    assert pair["subtracted_hm3"] == 0.0 and pair["clipped_hm3"] == 0.0
    assert report["subtract_decisions"] == {
        "min_share": 0.95,
        "subtract": [],
        "route_only": ["D"],
    }
    assert report["water_balance"]["residual_hm3"] == pytest.approx(0.0, abs=1e-12)
    # share 0.5 is enough with a 0.5 threshold
    planning = _planning()
    _write_discharge(tmp_path, {1: u_raw, 2: d_raw})
    report = _run(
        tmp_path, planning, [_SERIES_UD], _UD, topology_subtract_min_share=0.5
    )
    assert report["inflow_edits"][0]["decision"] == "subtract"


def test_subtract_min_share_out_of_range(tmp_path: Path) -> None:
    _write_discharge(tmp_path, {1: {1: [1.0, 1.0]}, 2: {1: [1.0, 1.0]}})
    with pytest.raises(ValueError, match="outside"):
        _run(tmp_path, _planning(), [_SERIES_UD], _UD, topology_subtract_min_share=2)


def test_insert_keeps_own_inflow(tmp_path: Path) -> None:
    """``own_inflow = keep`` (LIRCAY, owner option a): P is inserted on the
    canal but its PLP series stays, the canal water comes on top; a bad
    own_inflow value is rejected."""
    planning = _planning()
    system = planning["system"]
    system["junction_array"] = [
        {"uid": 1, "name": "X", "drain": False},
        {"uid": 2, "name": "Y", "drain": True},
    ]
    system["waterway_array"] = [
        {"uid": 5, "name": "X_gen_1_2", "junction_a": "X", "junction_b": "Y"},
    ]
    system["turbine_array"] = [
        {"uid": 3, "name": "P", "flow": "P", "generator": "P", "production_factor": 4.0}
    ]
    system["flow_array"] = [{"uid": 3, "name": "P", "discharge": 8.0}]
    system["reservoir_array"] = []
    parser = _parser(_central("P", "pasada", 4.0))
    row = {
        "kind": "insert",
        "plant": "P",
        "canal_from": "X",
        "canal_to": "Y",
        "own_inflow": "keep",
        "apply": "true",
    }
    report = _run(tmp_path, planning, [row], parser)
    assert system["waterway_array"][0]["junction_b"] == "P"
    assert system["flow_array"][0]["discharge"] == pytest.approx(8.0)
    edit = report["inflow_edits"][0]
    assert edit["own_inflow"] == "keep" and edit["zeroed_hm3"] == 0.0
    assert edit["kept_hm3"] == pytest.approx(8.0 * sum(_DUR.values()) * _HM3)
    assert report["water_balance"]["zeroed_hm3"] == 0.0
    assert report["water_balance"]["residual_hm3"] == pytest.approx(0.0, abs=1e-12)
    with pytest.raises(ValueError, match="own_inflow 'drop'"):
        _run(tmp_path, _planning(), [{**row, "own_inflow": "drop"}], parser)


def _canal_planning(fmin: float, fmax: float, discharge: float) -> dict[str, Any]:
    planning = _planning()
    system = planning["system"]
    system["junction_array"] = [
        {"uid": 1, "name": "X", "drain": False},
        {"uid": 2, "name": "Y", "drain": True},
    ]
    system["waterway_array"] = [
        {
            "uid": 5,
            "name": "X_gen_1_2",
            "junction_a": "X",
            "junction_b": "Y",
            "fmin": fmin,
            "fmax": fmax,
        },
    ]
    system["turbine_array"] = [
        {"uid": 3, "name": "P", "flow": "P", "generator": "P", "production_factor": 1.0}
    ]
    system["flow_array"] = [{"uid": 3, "name": "P", "discharge": discharge}]
    system["reservoir_array"] = []
    return planning


_SUB_CANAL = {
    "kind": "insert",
    "plant": "P",
    "canal_from": "X",
    "canal_to": "Y",
    "own_inflow": "subtract_canal",
    "apply": "true",
    "plant_pf": "1.0",
}


def test_insert_subtract_canal_fixed_flow(tmp_path: Path) -> None:
    """A fixed canal flow (fmin = fmax) is removed from P's generation-derived
    inflow, capped at P's Qmax (pmax 4 MW / pf 1 = 4 m3/s)."""
    planning = _canal_planning(6.0, 6.0, 8.0)
    parser = _parser({**_central("P", "pasada", 1.0), "pmax": 4.0})
    report = _run(tmp_path, planning, [_SUB_CANAL], parser)
    system = planning["system"]
    assert system["waterway_array"][0]["junction_b"] == "P"
    canal = 4.0  # the canal (6 m3/s) capped at Qmax = pmax / pf = 4
    assert system["flow_array"][0]["discharge"] == pytest.approx(8.0 - canal)
    edit = report["inflow_edits"][0]
    assert edit["own_inflow"] == "subtract_canal"
    assert edit["decision"] == "subtract" and edit["share_d_ge_u"] == 1.0
    assert edit["canal_m3s"] == pytest.approx(canal)
    assert edit["subtracted_hm3"] == pytest.approx(canal * sum(_DUR.values()) * _HM3)
    assert report["water_balance"]["residual_hm3"] == pytest.approx(0.0, abs=1e-12)


def test_insert_subtract_canal_small_own_inflow_routes_only(tmp_path: Path) -> None:
    """Own inflow below the canal flow in every period: route only."""
    planning = _canal_planning(3.0, 3.0, 1.0)
    report = _run(
        tmp_path, planning, [_SUB_CANAL], _parser(_central("P", "pasada", 1.0))
    )
    edit = report["inflow_edits"][0]
    assert edit["decision"] == "route_only" and edit["share_d_ge_u"] == 0.0
    assert planning["system"]["flow_array"][0]["discharge"] == pytest.approx(1.0)


def test_insert_subtract_canal_decision_variable_keeps_status_quo(
    tmp_path: Path,
) -> None:
    """A canal whose flow is an LP variable (fmin != fmax): the row is
    skipped, nothing is re-routed (PLP status quo)."""
    planning = _canal_planning(0.0, 30.0, 8.0)
    report = _run(
        tmp_path, planning, [_SUB_CANAL], _parser(_central("P", "pasada", 1.0))
    )
    assert not report["applied"]
    assert "LP decision variable" in report["skipped"][0]["reason"]
    system = planning["system"]
    assert system["waterway_array"][0]["junction_b"] == "Y"
    assert system["turbine_array"][0]["flow"] == "P"
    assert system["flow_array"][0]["discharge"] == pytest.approx(8.0)


_RATIO_ROW = {**_SUB_CANAL, "own_inflow": "monthly_ratio"}


def _ratio_table(path: Path, plant: str, ratios: list[float]) -> Path:
    with open(path, "w", newline="", encoding="utf-8") as fh:
        writer = csv.writer(fh)
        writer.writerow(["plant", "month", "ratio", "source"])
        for month, ratio in enumerate(ratios, start=1):
            writer.writerow([plant, month, ratio, "test"])
    return path


def _monthly_planning(tmp_path: Path) -> dict[str, Any]:
    """P (pasada, own inflow 8 then 6 m3/s) inserted on canal X -> Y; one
    stage in May (ratio 0.5), block 1 and 2."""
    planning = _canal_planning(0.0, 30.0, 0.0)
    system = planning["system"]
    system["flow_array"] = [{"uid": 3, "name": "P", "discharge": "discharge"}]
    planning["simulation"]["stage_array"] = [{"uid": 1, "month": "may"}]
    _write_discharge(tmp_path, {3: {1: [8.0, 6.0], 2: [8.0, 6.0]}})
    _write_aperture(tmp_path, "P", [4.0, 2.0])
    return planning


def test_insert_monthly_ratio_keeps_the_river_share(tmp_path: Path) -> None:
    """own = PLP series x ratio of the stage month (May 0.5); the canal,
    an LP variable, is routed in; removed water is reported as zeroed and
    the balance closes; apertures scaled the same way."""
    planning = _monthly_planning(tmp_path)
    ratios = [0.0] * 12
    ratios[4] = 0.5
    table = _ratio_table(tmp_path / "ratio.csv", "P", ratios)
    report = _run(
        tmp_path,
        planning,
        [_RATIO_ROW],
        _parser({**_central("P", "pasada", 1.0), "pmax": 30.0}),
        own_inflow_ratio_table=table,
    )
    assert report["applied"], report["skipped"]
    assert planning["system"]["waterway_array"][0]["junction_b"] == "P"
    assert _read_discharge(tmp_path)[3] == {1: [4.0, 3.0], 2: [4.0, 3.0]}
    edit = report["inflow_edits"][0]
    assert edit["own_inflow"] == "monthly_ratio"
    removed = _vol({1: [4.0, 3.0], 2: [4.0, 3.0]})
    assert edit["zeroed_hm3"] == pytest.approx(removed)
    assert edit["kept_hm3"] == pytest.approx(removed)
    assert report["water_balance"]["residual_hm3"] == pytest.approx(0.0, abs=1e-12)
    ap = pd.read_parquet(tmp_path / "apertures" / "Flow" / "P.parquet")
    assert ap["value"].tolist() == pytest.approx([2.0, 1.0])


def test_insert_monthly_ratio_needs_rows_and_months(tmp_path: Path) -> None:
    """No ratio rows for the plant, or stages without a month: skipped
    before anything is changed."""
    planning = _monthly_planning(tmp_path)
    table = _ratio_table(tmp_path / "ratio.csv", "OTHER", [0.5] * 12)
    report = _run(
        tmp_path,
        planning,
        [_RATIO_ROW],
        _parser(_central("P", "pasada", 1.0)),
        own_inflow_ratio_table=table,
    )
    assert "no own_inflow_ratio rows for P" in report["skipped"][0]["reason"]
    assert planning["system"]["waterway_array"][0]["junction_b"] == "Y"
    planning = _monthly_planning(tmp_path)
    planning["simulation"]["stage_array"] = [{"uid": 1}]
    table = _ratio_table(tmp_path / "ratio.csv", "P", [0.5] * 12)
    report = _run(
        tmp_path,
        planning,
        [_RATIO_ROW],
        _parser(_central("P", "pasada", 1.0)),
        own_inflow_ratio_table=table,
    )
    assert "no stage months" in report["skipped"][0]["reason"]


@pytest.mark.parametrize(
    ("text", "match"),
    [
        ("plant,month,ratio\nP,13,0.5\n", "bad row"),
        ("plant,month,ratio\nP,1,1.5\n", "bad row"),
        ("plant,month,ratio\nP,x,0.5\n", "bad month"),
        ("plant,month,ratio\nP,1,0.5\n", "1 months, not 12"),
    ],
)
def test_load_own_inflow_ratio_rejects(tmp_path: Path, text: str, match: str) -> None:
    path = tmp_path / "r.csv"
    path.write_text(text, encoding="utf-8")
    with pytest.raises(ValueError, match=match):
        load_own_inflow_ratio(path)


def test_packaged_own_inflow_ratio_lircay() -> None:
    """The packaged LIRCAY ratio: 0 in Dec-Feb (canal only), DGA source.

    Calendar months: PLP month 1 is April (month 11 has February's hours)."""
    from plp2gtopt.hydro_tables import DEFAULT_OWN_INFLOW_RATIO_TABLE

    ratios = load_own_inflow_ratio(DEFAULT_OWN_INFLOW_RATIO_TABLE)["LIRCAY"]
    assert [ratios[m] for m in (12, 1, 2)] == [0.0] * 3
    assert ratios[7] == pytest.approx(0.47)
    assert ratios[4] == pytest.approx(0.48)


def test_convert_pond_pasadas(tmp_path: Path) -> None:
    """Flow-driven pasada -> junction plant with the real pf; plants
    already in junction form are untouched; no real pf is an error."""
    planning = _planning()
    _write_discharge(tmp_path, {1: {1: [5.0, 5.0], 2: [5.0, 5.0]}})
    conv = convert_pond_pasadas(
        planning,
        ["U", "D"],
        {"output_dir": tmp_path},
        _UD,
        {"U": 2.0},
    )
    assert [c["plant"] for c in conv] == ["U"]
    tur = planning["system"]["turbine_array"][0]
    assert tur["junction_a"] == "U" and "flow" not in tur
    assert tur["production_factor"] == 2.0
    assert _read_discharge(tmp_path)[1][1] == pytest.approx([2.5, 2.5])
    planning = _planning()
    with pytest.raises(ValueError, match="cannot get an intake junction"):
        convert_pond_pasadas(planning, ["U"], {"output_dir": tmp_path}, _UD, {})
