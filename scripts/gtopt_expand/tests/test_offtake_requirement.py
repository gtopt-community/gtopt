# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``offtake_requirement`` / ``maule_shortage_price``: rights and rows.

``available`` leaves no price on any irrigation delivery; ``priced`` with
``once`` charges one shortage once.
"""

from __future__ import annotations

import random
from pathlib import Path
from typing import Any

import pytest

from ..available_requirement import irrigation_reserve
from ..laja_agreement import LajaAgreement
from ..maule_agreement import MauleAgreement
from .test_laja_plp_fidelity import _PLPLAJAM, LajaParser
from .test_maule_plp_fidelity import _by_name, _cfg, _pampl, _stages
from .test_maule_savings import _agreements

_SEGMENTS = [
    {"volume": 0.0, "slope": 0.0, "constant": 0.0},
    {"volume": 13.0, "slope": 0.04, "constant": 10.0},
]
_MONTHS = [4, 5, 6, 12, 1, 2]
_PRICES = ("fcost", "uvalue")


def _maule(options: dict[str, str] | None = None, **overrides: Any) -> MauleAgreement:
    cfg = _cfg(
        irrigation_sign_form="balance_cost",
        irrigation_options={
            "maule_offtake_slack": "none",
            "invernada_relaxation": "elastic",
            **(options or {}),
        },
        hoya_flow_refs=["B_LaMina", "Rio_Melado"],
        inflow_ref_maule="LMAULE",
        inflow_ref_invernada="CIPRESES",
        filtration_segments_invernada=_SEGMENTS,
        q_hoya_inter_maule=[50.0] * len(_MONTHS),
        q_afl_invernada=[20.0] * len(_MONTHS),
        vol_acum_riego_temp=[1.0] * 12,
        dias_acum_temp=[61] * 12,
        anchor_gen_ref_maule="waterway('LMAULE_gen').flow",
        anchor_gen_ref_invernada="turbine('CIPRESES').flow",
        invernada_tunnel_cap=37.77,
        maule_outlet_cap=100.0,
        v_ini_maule=353.0,
    )
    cfg["districts"] = [
        {"name": "RieCMNA", "percentage": 50.0, "has_slack": False},
        {
            "name": "RieSur",
            "percentage": 37.35,
            "has_slack": False,
            "fed_by_colbun": True,
        },
        {
            "name": "RieMelado",
            "percentage": 12.65,
            "has_slack": True,
            "river_flow_refs": ["Rio_Melado"],
            "canal_fmax": 19.0,
        },
    ]
    cfg.update(overrides)
    return MauleAgreement(cfg, stage_parser=_stages(_MONTHS))


def _laja(options: dict[str, str] | None = None, **overrides: Any) -> LajaAgreement:
    parser = LajaParser(_PLPLAJAM)
    parser.parse()
    cfg = dict(parser.config)
    cfg.update(
        irrigation_sign_form="balance_cost",
        irrigation_options=options or {},
        hoya_flow_refs=["ABANICO", "TUCAPEL"],
        filtration_segments=_SEGMENTS,
        q_hoya_inter=[40.0] * len(_MONTHS),
        **overrides,
    )
    return LajaAgreement(cfg, stage_parser=_stages(_MONTHS))


def _priced(rights: list[dict[str, Any]]) -> set[str]:
    return {fr["name"] for fr in rights if any(k in fr for k in _PRICES)}


def _only_a_tiebreak(agreement: Any) -> None:
    """The one cost is 1 USD/hm3 on the Res. 105 flow not delivered."""
    assert _priced(agreement.flow_rights) == {"maule_resolucion_105"}
    right = _by_name(agreement.flow_rights)["maule_resolucion_105"]
    assert right["fcost"] == pytest.approx(0.0036)
    assert "uvalue" not in right and right["target"] == right["fmax"]


def _table(agreement: Any, name: str) -> dict[str, Any]:
    return _by_name(agreement.operation_tables)[name]


# --- one price for one shortage


def test_1947_deficit_is_inside_the_res105_shortfall() -> None:
    """No electric release: shortfall >= 1947 deficit where C <= D.

    qdrah >= C - hoya - qinv and u = qdrah - qter; qa105 cannot exceed the
    Armerillo flow hoya + qinv + qter.
    """
    rng = random.Random(7)
    seen = 0
    for _ in range(5000):
        curve = rng.uniform(0.0, 200.0)
        convenio = rng.uniform(0.0, curve)
        hoya, qinv = rng.uniform(0.0, 150.0), rng.uniform(0.0, 60.0)
        needed = max(convenio - hoya - qinv, 0.0)
        qter = rng.uniform(0.0, 1.0) * needed
        deficit = needed - qter
        shortfall = max(curve - (hoya + qinv + qter), 0.0)
        assert shortfall >= deficit - 1e-9
        seen += deficit > 1.0
    assert seen > 500


def test_shortage_priced_once(tmp_path: Path) -> None:
    options = {"offtake_requirement": "priced"}
    once = _maule(options)
    rights = _by_name(once.flow_rights)
    assert "uvalue" not in rights["maule_riego_no_cargado"]
    assert rights["maule_resolucion_105"]["fcost"] == pytest.approx(1000.0)
    # The CEN curves: Res. 105 is never below the 1947 one, nothing to add.
    assert "maule_deficit_convenio" not in rights
    assert "maule_deficit_convenio" not in _pampl(once, tmp_path)
    twice = _by_name(_maule({**options, "maule_shortage_price": "twice"}).flow_rights)
    assert twice["maule_riego_no_cargado"]["uvalue"] == pytest.approx(-1000.0)


def test_1947_curve_above_res105_keeps_a_price(tmp_path: Path) -> None:
    """Only the part of the deficit above the Res. 105 shortfall."""
    curve = [80, 40, 40, 40, 40, 60, 140, 180, 150, 200, 180, 120]  # December 150
    agreement = _maule({"offtake_requirement": "priced"}, caudal_res105=curve)
    rights = _by_name(agreement.flow_rights)
    assert rights["maule_deficit_convenio"]["uvalue"] == pytest.approx(-1000.0)
    row = _pampl(agreement, tmp_path).split("constraint maule_deficit_convenio_105")[1]
    row = row.split(";")[0]
    assert "for(stage in {4})" in row
    assert "- flow_right('maule_res105_curva').flow" in row.replace(
        "sum{b in stage} dur[b] * ", ""
    )


# --- available water


def test_maule_delivery_is_hard(tmp_path: Path) -> None:
    agreement = _maule()
    _only_a_tiebreak(agreement)
    off = _maule({"maule_undelivered_price_usd_hm3": "0"})
    assert _priced(off.flow_rights) == set()
    assert _by_name(off.flow_rights)["maule_resolucion_105"]["target"] == 0
    rights = _by_name(agreement.flow_rights)
    carrier = rights["maule_res105_exigible"]
    assert carrier["fmin_table"] == carrier["fmax_table"] == "maule_exigible.q_res105"
    text = _pampl(agreement, tmp_path)
    row = text.split("constraint maule_res105_entrega")[1].split(";")[0]
    assert "scope stage" in row and "maule_res105_exigible" in row
    # What passes Armerillo goes to them too, up to the curve.
    row = text.split("constraint maule_armerillo_entrega")[1].split(";")[0]
    assert "0.8735 * sum{b in stage} dur[b] * flow_right('maule_resolucion_105')" in row
    assert "maule_armerillo_exceso" in row and "drain" not in row
    assert rights["maule_armerillo_exceso"]["fmin_table"] == "maule_exigible.q_exceso"
    table = _table(agreement, "maule_exigible")
    assert [t["name"] for t in agreement.operation_tables][-1] == "maule_exigible"
    # Melado's own river: 12.65 % of the curve, canal of 19 m3/s.
    assert table["params"]["resto"] == pytest.approx(0.8735)
    assert table["per_stage"]["d_rio"] == pytest.approx(
        [10.12, 5.06, 5.06, 19.0, 19.0, 19.0]
    )
    inputs = {i["name"]: i for i in table["inputs"]}
    assert inputs["q_rio"]["inflow"] == ["Rio_Melado"]


def test_price_of_the_undelivered_flow_is_an_option(tmp_path: Path) -> None:
    """The price comes on top of the hard delivery, on Res. 105 only."""
    agreement = _maule({"maule_undelivered": "data"})
    assert _priced(agreement.flow_rights) == {"maule_resolucion_105"}
    right = _by_name(agreement.flow_rights)["maule_resolucion_105"]
    assert right["fcost"] == pytest.approx(1000.0)
    assert right["target"] == right["fmax"]
    assert "constraint maule_res105_entrega" in _pampl(agreement, tmp_path)
    assert _pampl(agreement, tmp_path) == _pampl(_maule(), tmp_path)


def test_default_price_is_the_smallest_that_works() -> None:
    """140 000 USD/hm3 = 504 USD/(m3/s*h), half of the data price."""
    rights = _by_name(_maule({"maule_undelivered": "price"}).flow_rights)
    assert rights["maule_resolucion_105"]["fcost"] == pytest.approx(504.0)


_RESERVE_DATA: dict[str, Any] = {
    "q_hoya_by_hydrology": [[50.0] * 6, [250.0] * 6],
    "q_invernada_by_hydrology": [[20.0] * 6] * 2,
    "q_maule_by_hydrology": [[10.0] * 6] * 2,
    "v_min_invernada": 4.7,
    "v_max_invernada": 176.9,
}


def test_reserve_for_the_season_is_hard(tmp_path: Path) -> None:
    agreement = _maule({"maule_undelivered": "reserve"}, **_RESERVE_DATA)
    _only_a_tiebreak(agreement)
    carrier = _by_name(agreement.flow_rights)["invernada_descarga_libre"]
    assert carrier["fmin_table"] == carrier["fmax_table"] == "maule_exigible.q_libre"
    row = _pampl(agreement, tmp_path).split("constraint invernada_reserva_riego")[1]
    row = row.split(";")[0]
    assert "scope stage" in row and "<=" in row and "turbine('CIPRESES').flow" in row
    table = _table(agreement, "maule_exigible")
    future = table["per_stage"]["riego_futuro"]
    # Nothing is needed after the last month of the horizon.
    assert future[-1] == 0.0 and future[2] > future[3] > future[4] > 0.0
    names = [x["name"] for k in ("inputs", "outputs") for x in table[k]]
    names += [*table["params"], *table["per_stage"]]
    assert len(names) == len(set(names))
    # The other modes do not have the row.
    assert "invernada_reserva_riego" not in _pampl(_maule(), tmp_path)


def test_reserve_without_data_warns(caplog: pytest.LogCaptureFixture) -> None:
    agreement = _maule({"maule_undelivered": "reserve"})
    assert "invernada_descarga_libre" not in _by_name(agreement.flow_rights)
    assert "no water is kept" in caplog.text


def test_reserve_coverage_is_a_number() -> None:
    def future(**options: str) -> list[float]:
        agreement = _maule({"maule_undelivered": "reserve", **options}, **_RESERVE_DATA)
        return _table(agreement, "maule_exigible")["per_stage"]["riego_futuro"]

    # Two hydrologies: 0.8 and 1 take the dry one, 0.5 the wet one.
    assert future() == future(maule_reserve_coverage="1")
    assert max(future(maule_reserve_coverage="0.5")) == 0.0 < max(future())
    with pytest.raises(ValueError, match="maule_reserve_coverage"):
        future(maule_reserve_coverage="1.5")


def test_reserve_looks_to_the_end_of_the_next_season() -> None:
    """1000 h at 1 m3/s are 3.6 hm3."""
    curve = [100.0, 0.0, 0.0, 100.0, 100.0, 0.0, 100.0]
    hours = [1000.0] * 7
    dry = ([90.0] * 7, [0.0] * 7)
    wet = ([200.0] * 7, [0.0] * 7)
    assert irrigation_reserve(curve, hours, [dry]) == pytest.approx(
        [72.0, 72.0, 72.0, 36.0, 36.0, 36.0, 0.0]
    )
    # The driest by default; with 0.8, four of five hydrologies.
    five = [dry, wet, wet, wet, wet]
    assert irrigation_reserve(curve, hours, five)[2] == pytest.approx(72.0)
    assert irrigation_reserve(curve, hours, five, 0.8)[2] == 0.0
    assert irrigation_reserve(curve, hours, [dry, *five[:4]], 0.8)[2] > 0.0
    # The own inflow counts in its month and before the shortage.
    helped = ([90.0] * 7, [0.0, 0.0, 10.0, 5.0, 0.0, 0.0, 0.0])
    assert irrigation_reserve(curve, hours, [helped])[:3] == pytest.approx(
        [18.0, 18.0, 54.0]
    )


@pytest.mark.parametrize("mode", ["none", "data"])
def test_explicit_price_of_the_undelivered_flow(mode: str) -> None:
    """100 000 USD/hm3 = 360 USD/(m3/s*h); 0 is no price."""
    for value, cost in (("100000", 360.0), ("0", None)):
        rights = _maule(
            {
                "maule_undelivered": mode,
                "maule_undelivered_price_usd_hm3": value,
            }
        ).flow_rights
        right = _by_name(rights)["maule_resolucion_105"]
        assert right.get("fcost") == (None if cost is None else pytest.approx(cost))


def test_storing_in_la_invernada_is_closed_in_a_deficit() -> None:
    """1947 art. 8: no price; the inflow above the tunnel stays free."""
    rights = _by_name(_maule(rules_mode="legacy").flow_rights)
    storing = rights["invernada_embalsar"]
    assert storing["fmax_table"] == "maule_invernada.max_sin_deficit"
    assert not {"fmax", "target", "uvalue"} & set(storing)
    assert rights["invernada_exceso"]["fmax_rule"]["flows"] == ["CIPRESES"]
    # Without the tunnel the excess is not known: the priced form stays.
    rights = _by_name(
        _maule(rules_mode="legacy", invernada_tunnel_cap=None).flow_rights
    )
    assert rights["invernada_embalsar"]["uvalue"] < 0.0


def test_no_name_is_input_and_output() -> None:
    """gtopt rejects a table with a repeated name."""
    for agreement in (_maule(), _laja()):
        for table in agreement.operation_tables:
            names = [
                *table.get("params", {}),
                *table.get("per_stage", {}),
                *(i["name"] for i in table.get("inputs", [])),
                *(o["name"] for o in table["outputs"]),
            ]
            assert len(names) == len(set(names)), table["name"]


def test_1947_curve_above_res105_is_required(tmp_path: Path) -> None:
    curve = [80, 40, 40, 40, 40, 60, 140, 180, 150, 200, 180, 120]
    agreement = _maule(caudal_res105=curve)
    _only_a_tiebreak(agreement)
    text = _pampl(agreement, tmp_path)
    assert "constraint maule_deficit_convenio_105" not in text
    row = text.split("constraint maule_convenio_entrega")[1].split(";")[0]
    assert "for(stage in {4})" in row
    outputs = [o["name"] for o in _table(agreement, "maule_exigible")["outputs"]]
    assert outputs[-1] == "q_convenio"


@pytest.mark.parametrize(("spread", "value"), [("season", 1.0), ("none", 0.0)])
def test_spread_of_a_shortage(spread: str, value: float) -> None:
    table = _table(_maule({"maule_shortage_spread": spread}), "maule_exigible")
    assert table["params"]["repartir"] == value


@pytest.mark.parametrize("inflow", ["hydrology", "mean"])
@pytest.mark.parametrize("supply", ["res105", "convenio_1947"])
def test_lake_supply_opens_every_limit(supply: str, inflow: str) -> None:
    """The requirement and the caps of the irrigation release use one curve."""
    agreement = _maule(
        {"maule_lake_supply": supply, "maule_irrigation_cap_inflow": inflow},
        q_hoya_inter_maule=[5.0] * len(_MONTHS),
    )
    curve = agreement._lake_supply_stage()
    table = agreement._riego_curve_stage()
    res105 = agreement._res105_curve_stage()
    if supply == "res105":
        assert curve == [
            max(c, r) if c > 0 else 0.0 for c, r in zip(table, res105, strict=True)
        ]
        assert curve != table
    else:
        assert curve == table
    covers = _table(agreement, "maule_exigible")["params"]["cubre_105"]
    assert covers == float(supply == "res105")
    rights = _by_name(agreement.flow_rights)
    if inflow == "mean":
        if supply == "res105":
            top = [row[0] for row in rights["maule_qdef_tope"]["fmax"]]
            assert top == pytest.approx([max(c - 5.0, 0.0) for c in curve])
        return
    tops = [r for n, r in rights.items() if n.startswith("maule_qdef_tope")]
    found = {seg["constant"] for r in tops for seg in r["fmax_rule"]["segments"]}
    assert found == set(curve)


@pytest.mark.parametrize("supply", ["res105", "convenio_1947"])
def test_lake_supply_without_tables(supply: str) -> None:
    """The monthly caps of the two irrigation accounts follow the option."""
    agreement = _maule({"maule_lake_supply": supply, "operation_tables": "rules"})
    rights = _by_name(agreement.flow_rights)
    curve = agreement._lake_supply_stage()
    for name in ("maule_gasto_normal_riego", "maule_gasto_ordinario_riego"):
        assert [row[0] for row in rights[name]["fmax"]] == pytest.approx(curve)


def test_colbun_out_stops_only_what_it_feeds(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    agreement = _maule(colbun_out_stages=[4])
    assert "No water reaches RieSur there" in caplog.text
    rights = _by_name(agreement.flow_rights)
    assert [row[0] for row in rights["retiro_Sur"]["fmax"]] == [200, 200, 200, 0] + [
        200
    ] * 2
    text = _pampl(agreement, tmp_path)
    row = text.split("constraint dist_retiro_Sur ")[1].split(";")[0]
    assert "for(stage in {1, 2, 3, 5, 6})" in row
    assert "for(" not in text.split("constraint dist_retiro_CMNA ")[1].split(";")[0]


def test_savings_and_deficit_caps_enter_the_requirement(tmp_path: Path) -> None:
    """A25: an agreed saving and the maximum of a deficit season."""
    agreement = _maule(agreements=_agreements(), colbun_vmax=1550.0)
    row = _pampl(agreement, tmp_path).split("constraint maule_armerillo_entrega")[1]
    # Deposit and return take their place in the curve (qa105 + r <= curve).
    left = row.split(";")[0].rsplit(" >= ", 1)[0]
    assert "maule_ahorro_deposito" in left and "maule_ahorro_devolucion" in left
    table = _table(agreement, "maule_exigible")
    assert "tope" in table["per_stage"]
    assert "lmaule_1sep" in {i["name"] for i in table["inputs"]}
    last = table["outputs"][-1]
    assert last["name"] == "q_res105" and "tope_pend * lmaule_1sep" in last["expr"]


@pytest.mark.parametrize(
    "change",
    [
        {"options": {"operation_tables": "rules"}},
        {"anchor_gen_ref_maule": ""},
        {"options": {"offtake_requirement": "priced"}},
        {"irrigation_sign_form": "legacy"},
        {"irrigation_model": "plp"},
    ],
)
def test_priced_form_stays(change: dict[str, Any]) -> None:
    """What the hard form needs is missing, or another form was asked for."""
    rights = _by_name(_maule(**change).flow_rights)
    assert "maule_res105_exigible" not in rights
    assert _priced([rights["maule_resolucion_105"]])


def test_laja_deliveries_are_hard_and_free(tmp_path: Path) -> None:
    agreement = _laja(
        laja_outlet_stages=[90.0], laja_floor_stages=[500.0] * 6, inflow_ref_laja="EL"
    )
    # Two order terms of PLP stay, below 1 USD/(m3/s h).
    priced = {
        fr["name"]: fr["uvalue"]
        for fr in agreement.flow_rights
        if any(k in fr for k in _PRICES)
    }
    assert priced == {"laja_der_mixto": -0.1, "laja_gasto_anticipado": -1.0}
    names = [fr["name"] for fr in agreement.flow_rights]
    assert not [n for n in names if n.endswith("_deficit") or n.startswith("laja_qpr")]
    text = (tmp_path / agreement.generate_pampl(tmp_path)).read_text(encoding="utf-8")
    carriers = [n for n in names if n.endswith("_exigible")]
    assert carriers
    for name in carriers:
        assert f"constraint laja_entrega_{name.removesuffix('_exigible')} " in text
    table = _table(agreement, "laja_exigible")
    assert table["per_stage"]["q_salida"] == [90.0] * 6
    assert table["per_stage"]["piso"] == pytest.approx([500.02] * 6)
    assert {i["name"] for i in table["inputs"]} >= {"q_laja", "q_filt"}


def test_laja_priced_form_stays() -> None:
    agreement = _laja({"offtake_requirement": "priced"})
    assert "laja_exigible" not in _by_name(agreement.operation_tables)
    assert any(n.endswith("_deficit") for n in _priced(agreement.flow_rights))
