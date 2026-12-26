# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Operation tables written into the expanded agreements (PLP mode)."""

from __future__ import annotations

import json
import re
from functools import partial
from typing import Any

import pytest

from gtopt_shared.agreement_files import month_ends

from ..laja_agreement import LajaAgreement
from ..maule_agreement import MauleAgreement
from ..operation_table import evaluate_tables, maule_plp_tables
from .test_laja_plp_fidelity import _PLPLAJAM, LajaParser
from .test_maule_plp_fidelity import _by_name, _cfg, _pampl, _stages

_SEGMENTS = [
    {"volume": 0.0, "slope": 0.0, "constant": 0.0},
    {"volume": 13.0, "slope": 0.04, "constant": 10.0},
]
_MONTHS = [4, 5, 6, 12, 1, 2]


def _maule(**overrides: Any) -> MauleAgreement:
    cfg = _cfg(
        irrigation_model="plp",
        method="cascade",
        hoya_flow_refs=["B_LaMina", "COLBUN"],
        inflow_ref_maule="LMAULE",
        inflow_ref_invernada="CIPRESES",
        filtration_segments_invernada=_SEGMENTS,
        q_hoya_inter_maule=[50.0] * len(_MONTHS),
        q_afl_invernada=[20.0] * len(_MONTHS),
        vol_acum_riego_temp=[1.0] * 12,
        dias_acum_temp=[61] * 12,
        anchor_gen_ref_invernada="turbine('CIPRESES').flow",
        v_ini_maule=353.0,
        **overrides,
    )
    return MauleAgreement(cfg, stage_parser=_stages(_MONTHS))


def _reference(tables: list[dict[str, Any]]) -> list[dict[str, Any]]:
    """The emitted entries in the form the reference evaluator reads."""
    return [
        {
            **table,
            "inputs": {
                spec["name"]: {k: v for k, v in spec.items() if k != "name"}
                for spec in table.get("inputs", [])
            },
        }
        for table in tables
    ]


def _values(
    tables: list[dict[str, Any]], stage: int, state: dict[str, float]
) -> dict[str, float]:
    def read(spec: Any) -> float:
        if "inflow" in spec:
            return sum(state["Q " + name] for name in spec["inflow"])
        return state[spec.get("volume") or spec["right_in"]]

    month = _MONTHS[stage]
    builtins = {
        "month": float(month),
        "first_stage": float(stage == 0),
        "month_start": float(stage > 0),
        "hours": 744.0,
        "prev_hours": 744.0,
    }
    reference = _reference(tables)
    previous = (
        None
        if stage == 0
        else {"maule_regimen.normal": 0.0, "maule_regimen.elec_dada": 1.0}
    )
    return evaluate_tables(reference, stage, builtins, read, previous)


_STATE = {
    "LMAULE": 353.0,
    "CIPRESES": 50.0,
    "COLBUN": 1200.0,
    "Q B_LaMina": 30.0,
    "Q COLBUN": 10.0,
    "Q LMAULE": 5.0,
    "Q CIPRESES": 20.0,
    "maule_vol_reserva_ord_riego": 100.0,
    "maule_vol_compensacion_elec": 10.0,
    "maule_vol_gasto_elec_anual": 80.0,
}


def test_maule_rights_take_every_stage_value_from_the_tables(tmp_path):
    """No calendar reset, bound rule or per-stage cap is left on them."""
    maule = _maule()
    names = [table["name"] for table in maule.operation_tables]
    assert names == [
        "maule_regimen",
        "maule_riego",
        "maule_compensacion",
        "maule_invernada",
    ]
    flows, ledgers = _by_name(maule.flow_rights), _by_name(maule.volume_rights)
    for name, output in (
        ("maule_gasto_normal_elec", "maule_regimen.max_normal"),
        ("maule_gasto_ordinario_riego", "maule_regimen.max_ordinario_riego"),
        ("maule_compensacion_elec", "maule_regimen.max_normal"),
        ("maule_qdef_riego", "maule_riego.q_def"),
        ("maule_aporte_reserva", "maule_riego.q_reserva"),
        ("invernada_deficit", "maule_invernada.max_deficit"),
        ("invernada_sin_deficit", "maule_invernada.max_sin_deficit"),
    ):
        assert flows[name]["fmax_table"] == output
        assert not {"fmax", "fmin", "bound_rule", "fmin_rule"} & set(flows[name])
    reserve = ledgers["maule_vol_reserva_ord_riego"]
    assert reserve["start_set_if"] == "maule_regimen.reserva_set"
    assert reserve["start_set"] == "maule_regimen.reserva_riego"
    assert not {"reset_month", "bound_rule", "emax"} & set(reserve)
    compensation = ledgers["maule_vol_compensacion_elec"]
    assert compensation["start_add"] == "maule_compensacion.deposito"
    assert "reset_credit_right" not in compensation
    # PLP's rights accrue the inflow only; the normal regime refills nothing.
    text = _pampl(maule, tmp_path)
    assert "saving = 0.8 * flow_right('maule_aporte_reserva').flow;" in text
    assert "maule_deficit_cubierto_2" not in text


@pytest.mark.parametrize(
    ("rows", "floor"),
    [("stage_end", "129.0"), ("month_end", "operation_table('maule_regimen').piso")],
)
def test_maule_reserve_rows_are_stage_rows_as_in_plp(tmp_path, rows, floor):
    """PLP: one end-of-stage volume and one ledger row per stage."""
    maule = _maule(irrigation_options={"maule_reserve_rows": rows})
    text = " ".join(_pampl(maule, tmp_path).split())
    assert f"reservoir('LMAULE').efin >= {floor}" in text
    assert "reservoir('LMAULE').energy >= " not in text
    for use in ("elec", "riego"):
        assert (
            f"sum{{b in stage}} dur[b] * volume_right('maule_vol_reserva_ord_{use}')"
            f".extraction = sum{{b in stage}} dur[b] *"
            f" flow_right('maule_gasto_ordinario_{use}').flow;"
        ) in text


def test_maule_floor_holds_when_the_month_closes():
    """Weekly stages: the reserve is required in the last week of the month."""
    assert month_ends([5, 5, 6, 7]) == [0.0, 1.0, 1.0, 1.0]
    assert not month_ends([])
    maule = _maule(irrigation_options={"maule_reserve_rows": "month_end"})
    table = _by_name(maule.operation_tables)["maule_regimen"]
    assert table["per_stage"]["cierra_mes"] == month_ends(list(_MONTHS))
    params = table["params"]
    probe = {
        "name": "probe",
        "params": {k: params[k] for k in ("v_util_min", "v_extraord")},
        "per_stage": {"cierra_mes": [0.0, 1.0]},
        "inputs": {},
        "outputs": [next(o for o in table["outputs"] if o["name"] == "piso")],
    }

    def floor(stage: int) -> float:
        out = evaluate_tables([probe], stage, {"month": 5.0}, lambda _: 0.0, None)
        return out["probe.piso"]

    assert floor(0) == pytest.approx(params["v_util_min"])
    assert floor(1) == pytest.approx(129.0)


def test_maule_reserve_rows_per_block(tmp_path):
    """``per_block`` keeps the volume and the ledgers in every block."""
    maule = _maule(irrigation_options={"maule_reserve_rows": "per_block"})
    text = _pampl(maule, tmp_path)
    assert "reservoir('LMAULE').energy >= " in text
    assert "saving <= 0.8 * flow_right('maule_aporte_reserva').flow;" in text


@pytest.mark.parametrize(("mode", "disposal"), [("keep", False), ("forfeit", True)])
def test_priced_economies_follow_unused_rights(mode, disposal):
    """PLP cannot drop a stored Invernada economy (genpdmaule.f:317-321)."""
    maule = _maule(irrigation_options={"unused_rights": mode}, econ_inver_costo=0.1)
    economies = _by_name(maule.volume_rights)["invernada_vol_econ"]
    assert economies["ecost"] == pytest.approx(100.0)
    assert ("forfeit" in economies) is disposal


def test_every_referenced_output_exists_and_json_is_plain():
    """A right never points at an output the tables do not compute."""
    maule = _maule()
    outputs = {
        f"{table['name']}.{out['name']}"
        for table in maule.operation_tables
        for out in table["outputs"]
    }
    used = {
        entity[key]
        for entity in maule.flow_rights + maule.volume_rights
        for key in (
            "fmin_table",
            "fmax_table",
            "start_set_if",
            "start_set",
            "start_add",
        )
        if key in entity
    }
    assert used and used <= outputs
    uids = [table["uid"] for table in maule.operation_tables]
    assert len(set(uids)) == len(uids)
    result = maule.to_json_dict()
    assert json.loads(json.dumps(result))["operation_table_array"] == (
        maule.operation_tables
    )


@pytest.mark.parametrize(
    ("volume", "normal", "riego"), [(353.0, 0.0, 10000.0), (581.0, 10000.0, 0.0)]
)
def test_maule_regime_opens_one_family_of_rights(volume, normal, riego):
    """The regime follows the stage-start volume (581 hm3 = 129 + 452)."""
    values = _values(_maule().operation_tables, 0, {**_STATE, "LMAULE": volume})
    assert values["maule_regimen.max_normal"] == normal
    assert values["maule_regimen.max_ordinario_riego"] == riego


@pytest.mark.parametrize(("volume", "accrual"), [(353.0, 5.0), (581.0, 0.0)])
def test_reserve_rights_accrue_only_in_the_reserve(volume, accrual):
    """PLP: IQMNIH = QAflMaule if ReservaOrdinariaActiva, else 0."""
    values = _values(_maule().operation_tables, 0, {**_STATE, "LMAULE": volume})
    assert values["maule_riego.q_reserva"] == accrual


def test_refill_of_the_extraordinary_reserve_accrues_no_rights():
    """PLP opens the accounts at p x (V - 129) < 0 below the reserve.

    The accrual of the entry stage, net of the hm3 missing up to 129, gives
    the same balance at the end of the stage.
    """
    hours = 744.0  # of the stage, as in _values
    missing = 5.0  # hm3
    values = _values(_maule().operation_tables, 0, {**_STATE, "LMAULE": 124.0})
    assert values["maule_regimen.reserva_set"] == 1.0
    assert values["maule_regimen.bajo_reserva"] == pytest.approx(missing)
    accrued = values["maule_riego.q_reserva"] * 0.0036 * hours
    assert accrued == pytest.approx(max(5.0 * 0.0036 * hours - missing, 0.0))


def test_maule_january_values():
    """January sets the reserve rights and recomputes the compensation."""
    january = _MONTHS.index(1)
    values = _values(_maule().operation_tables, january, _STATE)
    assert values["maule_regimen.reserva_set"] == 1.0
    assert values["maule_regimen.reserva_riego"] == pytest.approx(0.8 * 224.0)
    assert values["maule_compensacion.deposito"] == pytest.approx(80.0)
    # 100 % x 200 m3/s less the intermediate inflow of this hydrology.
    assert values["maule_riego.q_def"] == pytest.approx(160.0)
    assert values["maule_invernada.max_deficit"] == 200.0
    assert values["maule_invernada.max_sin_deficit"] == 0.0


def test_out_of_season_closes_the_irrigation_rights():
    """June: no irrigation share, so neither family opens for irrigation."""
    values = _values(_maule().operation_tables, _MONTHS.index(6), _STATE)
    assert values["maule_regimen.max_ordinario"] == 10000.0
    assert values["maule_regimen.max_ordinario_riego"] == 0.0


def test_maule_season_counter_restarts_out_of_season():
    """PLP zeroes the seasonal irrigation use while EnRiego is false."""
    maule = _maule()
    season = _by_name(maule.volume_rights)["maule_vol_gasto_riego_temp"]
    assert season["start_set_if"] == "maule_regimen.temporada_set"
    assert season["start_set"] == "maule_regimen.temporada_saldo"
    assert "reset_month" not in season
    for month, restart in ((4, 0.0), (5, 0.0), (6, 1.0), (12, 0.0), (1, 0.0)):
        values = _values(maule.operation_tables, _MONTHS.index(month), _STATE)
        assert values["maule_regimen.temporada_set"] == restart, month
        assert values["maule_regimen.temporada_saldo"] == 800.0


def test_rules_option_keeps_the_earlier_form():
    """``operation_tables = rules`` goes back to bound rules and resets."""
    maule = _maule(irrigation_options={"operation_tables": "rules"})
    assert not maule.operation_tables
    assert "operation_table_array" not in maule.to_json_dict()
    ledgers = _by_name(maule.volume_rights)
    assert ledgers["maule_vol_reserva_ord_elec"]["reset_month"] == "january"


def test_missing_references_fall_back_with_a_warning(caplog):
    """A case without the Invernada seepage curve keeps the rules."""
    maule = _maule(irrigation_options={})
    assert maule.operation_tables
    cfg = _cfg(irrigation_model="plp", q_hoya_inter_maule=[50.0] * len(_MONTHS))
    fallback = MauleAgreement(cfg, stage_parser=_stages(_MONTHS))
    assert not fallback.operation_tables
    assert "operation tables need" in caplog.text


def test_previous_solution_inputs(tmp_path):
    """Lake spill and Invernada releases of the previous stage, as in PLP."""
    maule = _maule(
        drain_ref_maule="reservoir('LMAULE').drain",
        seepage_ref_invernada="CIPRESES_seepage_1",
        econ_inver_activas=True,
    )
    tables = _by_name(maule.operation_tables)
    solved = {
        inp["name"]: (inp["prev_sol"], inp.get("aggregate"))
        for table in tables.values()
        for inp in table["inputs"]
        if "prev_sol" in inp
    }
    assert solved["vertido_prev"] == ("reservoir('LMAULE').drain", "volume")
    assert solved["filt_prev"] == ("seepage('CIPRESES_seepage_1').flow", None)
    economies = _by_name(maule.volume_rights)["invernada_vol_econ"]
    assert economies["start_add"] == "maule_invernada.econ_deposito"
    assert economies["start_set_if"] == "maule_invernada.econ_set"
    assert "reset_month" not in economies


def test_emergency_spill_counts_only_on_request(tmp_path):
    """PLP adds the overflow (qrb) to qmauleh / qinverh and to nothing else."""
    refs = {
        "anchor_gen_ref_maule": "turbine('LMAULE').flow",
        "drain_ref_maule": "reservoir('LMAULE').drain",
        "drain_ref_invernada": "reservoir('CIPRESES').drain",
    }
    text = _pampl(_maule(**refs), tmp_path)
    assert "param cuenta_vertimiento binary, default 0 " in text
    for row in ("invernada_anclaje", "maule_anclaje_particion"):
        body = text[text.index(f"constraint {row} ") :].split(";", 1)[0]
        assert ".drain" not in body, row
    for row in ("maule_deficit_cubierto", "maule_armerillo_105"):
        body = text[text.index(f"constraint {row} ") :].split(";", 1)[0]
        assert "reservoir('CIPRESES').drain" in body, row
        assert body.count(".drain") == body.count("+ cuenta_vertimiento * "), row
    rules = _maule(irrigation_options={"operation_tables": "rules"}, **refs)
    assert ".drain" not in _pampl(rules, tmp_path)


def test_floor_margin_is_an_option_of_the_lake_floor(tmp_path):
    """`margen_piso` raises the floor of the lake; 0 is the exact floor."""
    text = _pampl(_maule(), tmp_path)
    assert "param margen_piso >= 0, default 0.01 " in text
    row = text[text.index("constraint maule_reserva_extraordinaria ") :]
    assert "reservoir('LMAULE').efin >= 129.0 + margen_piso;" in row
    rules = _maule(irrigation_options={"operation_tables": "rules"})
    assert "margen_piso" not in _pampl(rules, tmp_path)


def test_tables_leave_no_unused_parameters(tmp_path):
    """The data of the agreements is in the tables, not repeated as params."""
    params = re.findall(r"^param (\w+)", _pampl(_maule(), tmp_path), re.M)
    assert params == ["descuenta_elec", "margen_piso"]
    laja = _laja()
    text = (tmp_path / laja.generate_pampl(tmp_path)).read_text(encoding="utf-8")
    assert "\nparam " not in text


def test_stage_lists_end_with_the_case():
    """The stage file may list more stages than the case keeps."""
    maule = MauleAgreement(
        dict(_maule()._cfg),  # noqa: SLF001
        stage_parser=_stages(_MONTHS),
        options={"case_stages": 5},
    )
    lengths = {
        len(values)
        for table in maule.operation_tables
        for values in table.get("per_stage", {}).values()
    }
    assert lengths == {5}


def test_previous_solution_off_drops_only_what_needs_it():
    """The compensation keeps its January recompute."""
    from .test_operation_table import MAULE  # noqa: PLC0415

    tables = _by_name(maule_plp_tables({**MAULE, "previous_solution": False}))
    text = json.dumps(tables)
    assert "prev_sol" not in text and "econ_deposito" not in text
    outputs = [out["name"] for out in tables["maule_compensacion"]["outputs"]]
    assert outputs == ["anual", "saldo", "tope", "deposito"]


def _laja(**overrides: Any) -> LajaAgreement:
    parser = LajaParser(_PLPLAJAM)
    parser.parse()
    cfg = dict(parser.config)
    cfg.update(
        irrigation_model="plp",
        hoya_flow_refs=["ABANICO", "TUCAPEL"],
        filtration_segments=_SEGMENTS,
        q_hoya_inter=[40.0] * len(_MONTHS),
        **overrides,
    )
    return LajaAgreement(cfg, stage_parser=_stages(_MONTHS))


@pytest.mark.parametrize(
    ("method", "mode"), [("cascade", "remaining"), ("sddp", "spent")]
)
def test_laja_december_rights_net_of_the_advance(method, mode):
    """The irrigation right starts less the water taken in advance.

    ``cascade`` keeps the allowance left, ``sddp`` the amount used.
    """
    riego = _by_name(_laja(method=method).volume_rights)["laja_vol_der_riego"]
    assert riego["reset_debit_right"] == "laja_vol_gasto_anticipado"
    assert riego["reset_debit_mode"] == mode
    assert riego["start_set"] == "laja_eltoro.der_riego"


def test_laja_rights_use_the_table(tmp_path):
    """One requirement carrier net of the seepage; ledgers set in December."""
    laja = _laja()
    flows, ledgers = _by_name(laja.flow_rights), _by_name(laja.volume_rights)
    assert flows["laja_qdefm"]["fmax_table"] == "laja_eltoro.q_defm"
    assert "laja_qfilt" not in flows
    for name in ("riego", "electrico", "mixto"):
        ledger = ledgers[f"laja_vol_der_{name}"]
        assert ledger["start_set_if"] == "laja_eltoro.derechos_set"
        assert not {"reset_month", "bound_rule"} & set(ledger)
        assert ("reset_debit_right" in ledger) == (name == "riego")
    text = (tmp_path / laja.generate_pampl(tmp_path)).read_text(encoding="utf-8")
    assert "flow_right('laja_qfilt')" not in text


def test_laja_rules_option():
    """``operation_tables = rules`` goes back to the inflow rules."""
    laja = _laja(irrigation_options={"operation_tables": "rules"})
    assert not laja.operation_tables
    assert "fmin_rule" in _by_name(laja.flow_rights)["laja_qdefm"]


@pytest.mark.parametrize("agreement", [_maule, partial(_laja, method="cascade")])
def test_balances_read_by_the_tables_cannot_be_thrown_away(agreement):
    """Regression: a free-disposal allowance read as "all used in advance".

    The Laja irrigation right then started every December at 0.  Under
    ``cascade`` the sign form alone would keep every right forfeitable.
    """
    built = agreement()
    assert built.balance_cost
    for ledger in built.volume_rights:
        assert "forfeit" not in ledger or ledger.get("ecost"), ledger["name"]
    rules = agreement(irrigation_options={"operation_tables": "rules"})
    assert any(ledger.get("forfeit") for ledger in rules.volume_rights)


@pytest.mark.parametrize("agreement", [_maule, partial(_laja, method="cascade")])
def test_balances_set_by_a_table_have_no_cap(agreement):
    """Regression: a full right with a cap got a negative value in the cuts.

    PLP limits the value it assigns, never the balance.  With the cap, one
    more hm3 of a full right forced its (priced) use.
    """
    ledgers = [
        ledger
        for ledger in agreement().volume_rights
        if "start_set" in ledger or "start_add" in ledger
    ]
    assert len(ledgers) >= 3
    for ledger in ledgers:
        assert "emax" not in ledger, ledger["name"]


@pytest.mark.parametrize("value", ["none", "cut"])
def test_maule_grant_keeps_its_slope_with_the_lake(value):
    """The January grant is p x (V - 129): the cut must see p."""
    maule = _maule(irrigation_options={"grant_volume_slope": value})
    ledgers = _by_name(maule.volume_rights)
    for use, share in (("elec", 0.2), ("riego", 0.8)):
        ledger = ledgers[f"maule_vol_reserva_ord_{use}"]
        if value == "none":
            assert not {"start_set_volume", "start_set_slope"} & set(ledger)
            continue
        assert ledger["start_set_volume"] == "LMAULE"
        assert ledger["start_set_slope"] == f"maule_regimen.reserva_{use}_dv"
        low, high, normal = (
            _values(maule.operation_tables, 4, {**_STATE, "LMAULE": v})
            for v in (300.0, 310.0, 700.0)
        )
        key = f"maule_regimen.reserva_{use}"
        assert low[f"{key}_dv"] == pytest.approx(share)
        assert high[key] - low[key] == pytest.approx(10.0 * low[f"{key}_dv"])
        assert normal[f"{key}_dv"] == 0.0


def test_plp_model_grants_without_slope():
    ledgers = _by_name(_maule().volume_rights)
    assert "start_set_slope" not in ledgers["maule_vol_reserva_ord_riego"]


@pytest.mark.parametrize(
    ("value", "again"), [("each_entry", True), ("once_a_year", False)]
)
def test_electric_reserve_share_once_per_calendar_year(value, again):
    """1947 art. 5 b: a second entry in the year grants the inflow share only."""
    maule = _maule(irrigation_options={"maule_reserve_electric": value})
    reference = _reference(maule.operation_tables)

    def run(volume: float, month: int, before: dict[str, float]) -> dict[str, float]:
        state = {**_STATE, "LMAULE": volume}

        def read(spec: Any) -> float:
            if "inflow" in spec:
                return sum(state["Q " + name] for name in spec["inflow"])
            return state[spec.get("volume") or spec["right_in"]]

        builtins = {
            "month": float(month),
            "first_stage": 0.0,
            "month_start": 1.0,
            "hours": 744.0,
            "prev_hours": 744.0,
        }
        return evaluate_tables(reference, 0, builtins, read, before)

    normal = {"maule_regimen.normal": 1.0, "maule_regimen.elec_dada": 0.0}
    december = run(500.0, 12, normal)
    january = run(500.0, 1, december)
    assert january["maule_regimen.reserva_elec"] == pytest.approx(0.2 * 371.0)
    june = run(700.0, 6, january)
    assert june["maule_regimen.reserva_elec"] == 0.0
    august = run(520.0, 8, june)
    assert august["maule_regimen.entering"] == 1.0
    expected = 0.2 * 391.0 if again else 0.0
    assert august["maule_regimen.reserva_elec"] == pytest.approx(expected)
    # The irrigation share has no such limit, and January starts afresh.
    assert august["maule_regimen.reserva_riego"] == pytest.approx(0.8 * 391.0)
    fresh = run(520.0, 1, august)
    assert fresh["maule_regimen.reserva_elec"] == pytest.approx(0.2 * 391.0)
