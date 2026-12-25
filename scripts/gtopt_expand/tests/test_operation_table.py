# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Operation tables against PLP: every value FijaMaule / FijaLajaM sets.

``data/plp_agreements_3y.parquet`` holds, per simulation and stage, PLP's
solved agreement columns and the state it read (CEN 3-year case, 15
hydrologies x 36 monthly stages; volumes in hm3, flows in m3/s).  The tables
are evaluated from that state only and must return PLP's values.
"""

from __future__ import annotations

import calendar
from pathlib import Path
from typing import Any

import pandas as pd
import pytest

from ..operation_table import (
    HM3_PER_M3S_H,
    OperationTableError,
    evaluate_expression,
    evaluate_tables,
    laja_plp_tables,
    maule_plp_tables,
    seepage_value,
)

DATA = Path(__file__).parent / "data" / "plp_agreements_3y.parquet"
STAGES = 36
#: hydrological month (April = 1) -> calendar month
MONTHS = [(3 + s) % 12 + 1 for s in range(STAGES)]
#: plpeta.dat has the leap February (696 h) in the third year, stage 35
YEARS = [2025 + (s + 3) // 12 for s in range(STAGES)]
HOURS = [
    24.0 * calendar.monthrange(y, m)[1] for y, m in zip(YEARS, MONTHS, strict=True)
]


def _segments(*rows: tuple[float, float, float]) -> list[dict[str, float]]:
    return [{"volume": v, "slope": s, "constant": c} for v, s, c in rows]


def _yearly(first: str, rest: str, scale: float = 1.0) -> list[float]:
    """36 stage values: plpmaulen's manual first year, then the default year."""
    years = [first, rest, rest]
    return [scale * float(x) for year in years for x in year.split()]


def _monthly(row: str, scale: float = 1.0) -> list[float]:
    return _yearly(row, row, scale)


MAULE: dict[str, Any] = {
    "maule": "LMAULE",
    "invernada": "CIPRESES",
    "colbun": "COLBUN",
    "maule_spill": "maule_spill",
    "invernada_inflow_sol": "afl",
    "invernada_seepage_sol": "filt",
    "inflow_maule": "LMAULE",
    "inflow_invernada": "CIPRESES",
    "inflow_hoya": ["HOYA"],
    "invernada_segments": _segments(
        (0, 0, 0),
        (4.716, 1.337199, -6.30623048),
        (13, 0.037851, 10.58481),
        (98, 0.074571, 6.98653),
    ),
    "has_initial_rights": False,
    "v_util_min": 0.0,
    "v_reserva_extraord": 129.0,
    "v_reserva_ordinaria": 452.0,
    "p_elec": 0.2,
    "p_riego": 0.8,
    "v_comp_max": 350.0,
    "gasto_riego_max": 200.0,
    "gasto_maule_min": 250.0,
    "ano_mod": 0.0,
    "ano_vigente": [1.0] * STAGES,
    "factor_caudales_futuros": 1.0,
    "mod_res105": False,
    "econ_acum_anual": False,
    "vol_425": 1047.9,
    "extr_max_425": 1000.0,
    "friego": _yearly(
        "30 20 0 0 0 30 70 90 100 65 60 50",
        "30 20 0 0 0 30 70 90 100 100 80 55",
        0.01,
    ),
    "q_res105": _yearly(
        "60 40 40 40 40 60 140 180 200 130 120 100",
        "80 40 40 40 40 60 140 180 200 200 180 120",
    ),
    "vol_acum": _monthly(
        "262.656 107.136 1 1 1 3012.768 2857.248 2482.272 2015.712 1480.032 "
        "944.352 557.28"
    ),
    "dias_acum": _monthly("61 31 0 0 0 273 243 212 182 151 120 92"),
}

_SEGUNDOS = _monthly(".2 0 0 0 0 .3 .65 .85 1 1 .8 .5", 53.0)
_SALTOS = _monthly("0 0 0 0 0 0 0 0 .5 1 1 0", 7.0)
LAJA: dict[str, Any] = {
    "laja": "ELTORO",
    "inflow_hoya": ["HOYA_LAJA"],
    "laja_segments": _segments(
        (0, 0.058532, 0), (280, 0.00552, 14.843218), (2700, 0.007149, 10.44411)
    ),
    "zone_widths": [1200.0, 170.0, 530.0, 3682.0],
    "riego_base": 570.0,
    "f_riego": [0.0, 0.4, 0.4, 0.25],
    "elec_base": 0.0,
    "f_elec": [0.05, 0.05, 0.4, 0.65],
    "mixto_base": 30.0,
    "f_mixto": [1.0, 0.0, 0.0, 0.0],
    "riego_max": 5000.0,
    "elec_max": 1200.0,
    "mixto_max": 30.0,
    "v_muerto": 0.0,
    "q_filt_hist": 47.0,
    "mes_riego": 12,
    "mes_anticipo": 9,
    "q_prim": _monthly("1 0 0 0 0 1 1 1 1 1 1 1", 90.0),
    "q_resto": [a + b for a, b in zip(_SEGUNDOS, _SALTOS, strict=True)],
}
#: plpmaulen.dat / plplajam.dat initial balances, as PLP carries them
INITIAL = {"vmgeaf": 49.183, "vmdcef": 10.5893, "laja_vdrf": 266.0, "laja_vdef": 67.0}


def _builtins(stage: int) -> dict[str, float]:
    return {
        "month": MONTHS[stage],
        "first_stage": float(stage == 0),
        "month_start": float(stage > 0),
        "hours": HOURS[stage],
        "prev_hours": HOURS[stage - 1] if stage else 0.0,
    }


def _seepage(stage: Any, end_volume: float) -> float:
    active = [
        seg
        for seg in MAULE["invernada_segments"]
        if seg["volume"] <= stage["v0_CIPRESES"]
    ][-1]
    return float(active["constant"] + active["slope"] * end_volume)


def _state(row: Any, prev: Any | None) -> dict[str, float]:
    """The reads of one stage, keyed by the input's reference."""

    def before(column: str) -> float:
        return INITIAL.get(column, 0.0) if prev is None else float(prev[column])

    return {
        "LMAULE": row["v0_LMAULE"],
        "CIPRESES": row["v0_CIPRESES"],
        "COLBUN": row["v0_COLBUN"],
        "ELTORO": row["v0_ELTORO"],
        "afl:LMAULE": row["afl_LMAULE"],
        "afl:CIPRESES": row["afl_CIPRESES"],
        "afl:HOYA": row["qhi"],
        "afl:HOYA_LAJA": row["laja_qhi"],
        "maule_vol_reserva_ord_riego": before("vmdorf") - before("vmgorf"),
        "maule_vol_compensacion_elec": before("vmdcef"),
        "maule_vol_gasto_elec_anual": 250.0 - before("vmgeaf"),
        "maule_spill": before("vmreb"),
        "flow_right('invernada_deficit').flow": before("qidnh"),
        "afl": before("afl_CIPRESES"),
        # PLP's seepage: the segment of the start volume at the end volume
        "filt": 0.0 if prev is None else _seepage(prev, row["v0_CIPRESES"]),
    }


def _reader(state: dict[str, float]) -> Any:
    def read(spec: Any) -> float:
        if "inflow" in spec:
            return sum(state[f"afl:{name}"] for name in spec["inflow"])
        return state[
            next(spec[k] for k in ("volume", "right_in", "prev_sol") if k in spec)
        ]

    return read


@pytest.fixture(name="runs", scope="module")
def _runs() -> pd.DataFrame:
    """Table outputs next to PLP's columns, one row per (sim, stage)."""
    tables = [*maule_plp_tables(MAULE), *laja_plp_tables(LAJA)]
    rows = []
    for _, sim in pd.read_parquet(DATA).groupby("sim"):
        prev, outputs = None, None
        for stage, row in enumerate(sim.to_dict("records")):
            outputs = evaluate_tables(
                tables, stage, _builtins(stage), _reader(_state(row, prev)), outputs
            )
            before = {
                f"in_{k}": INITIAL.get(k, 0.0) if prev is None else prev[k] for k in row
            }
            rows.append(
                {
                    **row,
                    **before,
                    **outputs,
                    "volume_factor": HM3_PER_M3S_H * HOURS[stage],
                }
            )
            prev = row
    return pd.DataFrame(rows)


def _close(actual: pd.Series, expected: pd.Series, tol: float) -> None:
    worst = (actual - expected).abs().max()
    assert worst <= tol, f"max error {worst}"


def test_fixture_covers_both_regimes(runs: pd.DataFrame) -> None:
    assert len(runs) == 15 * STAGES
    assert runs["maule_regimen.normal"].sum() == 150
    # 15 first stages (no initial rights) + 9 normal -> ordinary crossings
    assert runs["maule_regimen.entering"].sum() == 24


@pytest.mark.parametrize(
    ("spent", "assigned", "used", "output", "share"),
    [
        ("vmgoef", "vmdoef", "qmoeh", "reserva_elec", 0.2),
        ("vmgorf", "vmdorf", "qmorh", "reserva_riego", 0.8),
    ],
)
def test_ordinary_reserve_balance(
    runs: pd.DataFrame, spent: str, assigned: str, used: str, output: str, share: float
) -> None:
    """Remaining right after PLP's zero / entry / January rules."""
    carried = runs[f"in_{assigned}"] - runs[f"in_{spent}"]
    start = carried.where(
        runs["maule_regimen.reserva_set"] == 0, runs[f"maule_regimen.{output}"]
    )
    accrual = share * runs["afl_LMAULE"] * (1 - runs["maule_regimen.normal"])
    end = start + (accrual - runs[used]) * runs["volume_factor"]
    _close(end, runs[assigned] - runs[spent], 0.02)


def test_exhausted_rights_do_not_reprovision(runs: pd.DataFrame) -> None:
    """Both balances at 0 with rights assigned is not an entry (9 stages)."""
    exhausted = (
        (runs["maule_regimen.normal"] == 0)
        & (runs["in_vmdoef"] > 1e-3)
        & (runs["in_vmdoef"] - runs["in_vmgoef"] < 2e-3)
        & (runs["in_vmdorf"] - runs["in_vmgorf"] < 2e-3)
    )
    assert exhausted.sum() == 9
    assert runs.loc[exhausted, "maule_regimen.entering"].sum() == 0


def test_compensation_and_economies(runs: pd.DataFrame) -> None:
    _close(runs["maule_compensacion.saldo"] - runs["in_vmdcef"], runs["vmdcen"], 1e-3)
    # At the cap the balance is set, below it the deposit is added.
    at_cap = runs["maule_compensacion.tope"] == 1
    assert 0 < at_cap.sum() < len(runs)
    _close(runs.loc[at_cap, "maule_compensacion.deposito"], 0.0 * at_cap[at_cap], 1e-9)
    _close(
        runs.loc[~at_cap, "maule_compensacion.deposito"],
        runs.loc[~at_cap, "vmdcen"],
        1e-3,
    )
    _close(runs["maule_invernada.econ_deposito"], runs["vmdein"], 0.01)
    start = runs["in_vmdeif"].where(runs["maule_invernada.econ_set"] == 0, 0.0)
    end = start + runs["vmdein"] - runs["qmeih"] * runs["volume_factor"]
    _close(end, runs["vmdeif"], 0.01)


def test_irrigation_deficit_and_res105(runs: pd.DataFrame) -> None:
    _close(runs["maule_riego.q_def"], runs["qdrmh"], 1e-6)
    _close(runs["maule_riego.q_res105"], runs["qr105"], 1e-6)


def test_invernada_deficit_flag_matches_the_open_side(runs: pd.DataFrame) -> None:
    """PLP opens QIDN in a deficit stage and QISD otherwise."""
    deficit = runs["maule_invernada.deficit"] == 1
    assert deficit.sum() == 135
    assert runs.loc[deficit, "qisdh"].max() < 1e-3
    assert runs.loc[~deficit, "qidnh"].max() < 1e-3


def test_laja_rights_and_requirement(runs: pd.DataFrame) -> None:
    _close(runs["laja_eltoro.q_primeros"], runs["laja_qpr"], 1e-3)
    _close(runs["laja_eltoro.q_defm"], runs["laja_qdefm"], 1e-3)
    for plp, used, output in (
        ("laja_vdrf", "laja_qdrh", "der_riego"),
        ("laja_vdef", "laja_qdeh", "der_electrico"),
        ("laja_vdmf", "laja_qdmh", "der_mixto"),
    ):
        start = runs[f"in_{plp}"].where(
            runs["laja_eltoro.derechos_set"] == 0, runs[f"laja_eltoro.{output}"]
        )
        _close(start - runs[used] * runs["volume_factor"], runs[plp], 0.05)


# --- rules this PLP run does not exercise: values worked out from the Fortran


def _maule_outputs(stage: int, cfg: dict[str, Any], **state: float) -> dict[str, float]:
    base = {
        "LMAULE": 400.0,
        "CIPRESES": 50.0,
        "COLBUN": 1000.0,
        "afl:LMAULE": 10.0,
        "afl:CIPRESES": 20.0,
        "afl:HOYA": 50.0,
        "maule_vol_reserva_ord_riego": 100.0,
        "maule_vol_compensacion_elec": 40.0,
        "maule_vol_gasto_elec_anual": 30.0,
        "maule_spill": 0.0,
        "flow_right('invernada_deficit').flow": 0.0,
        "afl": 0.0,
        "filt": 0.0,
    }
    previous = {
        "maule_regimen.normal": 0.0,
        "maule_regimen.elec_dada": 1.0,
        "maule_invernada.q_def": 0.0,
    }
    return evaluate_tables(
        maule_plp_tables({**MAULE, **cfg}),
        stage,
        _builtins(stage),
        _reader({**base, **state}),
        previous,
    )


def test_lake_spill_debits_the_compensation() -> None:
    """genpdmaule.f:960-967: never below minus the balance."""
    assert _maule_outputs(3, {}, maule_spill=15.0)[
        "maule_compensacion.deposito"
    ] == pytest.approx(-15.0)
    assert _maule_outputs(3, {}, maule_spill=90.0)[
        "maule_compensacion.deposito"
    ] == pytest.approx(-40.0)
    # January (stage 9): +30 of unused annual right, then the spill
    assert MONTHS[9] == 1
    assert _maule_outputs(9, {}, maule_spill=15.0)[
        "maule_compensacion.deposito"
    ] == pytest.approx(15.0)


def test_irrigation_modulation_reads_the_balance_before_january() -> None:
    """genpdmaule.f:829-839 runs before the January provision (:977-987)."""
    cfg = {"ano_mod": 2026.0, "mod_res105": True}
    out = _maule_outputs(9, cfg, **{"afl:HOYA": 20.0})
    q_filt = 0.037851 * 50.0 + 10.58481
    available = 100.0 + 24 * 0.0036 * 151 * (0.8 * 10.0 + 20.0 + q_filt)
    corr = available / 1480.032
    assert out["maule_regimen.january"] == 1
    assert out["maule_riego.friego_corr"] == pytest.approx(corr)
    assert out["maule_riego.q_def"] == pytest.approx(corr * 0.65 * 200.0 - 20.0)
    assert out["maule_riego.q_res105"] == pytest.approx(corr * 130.0)
    # off in the normal regime
    normal = _maule_outputs(9, cfg, LMAULE=600.0)
    assert normal["maule_riego.friego_corr"] == 1


def test_colbun_425_gate() -> None:
    assert _maule_outputs(1, {})["maule_colbun_425.extraccion_max"] == 0
    out = _maule_outputs(1, {}, COLBUN=1047.9)
    assert out["maule_colbun_425.extraccion_max"] == pytest.approx(1000.0)


# --- expression grammar


@pytest.mark.parametrize(
    ("text", "value"),
    [
        ("1 + 2 * 3 - 4 / 2", 5.0),
        ("-a + b", 1.0),
        ("if(a < b, 10, 20)", 10.0),
        ("if(a == b or not a != 1, 1, 2)", 1.0),
        ("clamp(5, 0, b) + min(a, b) + max(a, b) + abs(-3)", 8.0),
        ("t.x and a", 0.0),
        ("a <= 1", 1.0),
    ],
)
def test_expression_values(text: str, value: float) -> None:
    names = {"a": 1.0, "b": 2.0, "t.x": 0.0}
    assert evaluate_expression(text, names) == pytest.approx(value)


@pytest.mark.parametrize(
    ("text", "message"),
    [
        ("missing + 1", "unknown name 'missing'"),
        ("1 / 0", "division by zero"),
        ("1 +", "bad expression"),
        ("sqrt(2)", "unknown function"),
        ("clamp(1, 2)", "wrong arity"),
        ("[1, 2]", "unsupported expression"),
        ("1 < 2 < 3", "unsupported expression"),
        ("+1", "unsupported expression"),
        ("1 in 2", "unsupported expression"),
        ("1e308 * 1e10", "non-finite"),
    ],
)
def test_expression_errors(text: str, message: str) -> None:
    with pytest.raises(OperationTableError, match=message):
        evaluate_expression(text, {})


def test_table_error_names_table_output_and_stage() -> None:
    table = {"name": "t", "outputs": [{"name": "bad", "expr": "nope"}]}
    with pytest.raises(OperationTableError, match="'t', output 'bad', stage 2"):
        evaluate_tables([table], 2, {}, lambda _: 0.0, None)


def test_seepage_segment_is_picked_at_the_volume() -> None:
    segments = MAULE["invernada_segments"]
    assert seepage_value(segments, 0.0) == 0.0
    assert seepage_value(segments, 13.0) == pytest.approx(11.076873)
    assert seepage_value(segments, 12.999) == pytest.approx(11.076020, abs=1e-5)
