# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Hard irrigation requirement = min(right, water available for it).

The two tables are evaluated on PLP's own states (CEN 3-year case, 15
hydrologies x 36 stages) and on made-up low lakes: never above the right,
never above the water that is there, and the whole right when there is water.
"""

from __future__ import annotations

from typing import Any

import pandas as pd
import pytest

from gtopt_shared.agreement_files import MONTH_END_LIST

from ..available_requirement import LAJA_TABLE, MAULE_TABLE, laja_table, maule_table
from ..operation_table import (
    HM3_PER_M3S_H,
    evaluate_tables,
    laja_plp_tables,
    maule_plp_tables,
    seepage_value,
)
from .test_operation_table import (
    DATA,
    HOURS,
    LAJA,
    MAULE,
    STAGES,
    _builtins,
    _monthly,
    _reader,
    _SALTOS,
    _SEGUNDOS,
    _state,
)

_TUNNEL = 37.77
_OUTLET = 100.0
#: Melado: 12.65 % of the curve from its own river, canal of 19 m3/s.
_SHARE = 0.1265
_RIVER = [min(_SHARE * q, 19.0) for q in MAULE["q_res105"]]
_MAULE_CFG = {
    "gasto_riego_max": 200.0,
    "pct_riego_reserva": 80.0,
    "factor_caudales_futuros": 1.0,
    "invernada_tunnel_cap": _TUNNEL,
    "maule_outlet_cap": _OUTLET,
    "v_util_min": 0.0,
    "v_reserva_extraord": 129.0,
    "central_maule": "LMAULE",
    "central_invernada": "CIPRESES",
    "filtration_segments_invernada": MAULE["invernada_segments"],
    "hoya_flow_refs": ["HOYA"],
    "river_offtake_flows": ["MELADO"],
    "river_offtake_rest": 1.0 - _SHARE,
    "inflow_ref_maule": "LMAULE",
    "inflow_ref_invernada": "CIPRESES",
}
#: Minimum volume of the lake that the later stages need [hm3].
_LAJA_FLOOR = 100.0
_DEMAND = {
    "1o_reg": LAJA["q_prim"],
    "emergencia": [0.0] * STAGES,
    "2o_reg": _SEGUNDOS,
    "saltos": _SALTOS,
}
_OFFTAKES = [
    {
        "name": "RIEGZACO_1o_reg",
        "category": "1o_reg",
        "pct": 0.372,
        "inflows": ["ARRIBA"],
        "capacity": 70.0,
    },
    {"name": "RieTucapel_1o_reg", "category": "1o_reg", "pct": 0.628},
    {"name": "RieTucapel_2o_reg", "category": "2o_reg", "pct": 1.0},
    {"name": "RieSaltos_saltos", "category": "saltos", "pct": 1.0},
]


def _tables(*, covers: bool = True) -> list[dict[str, Any]]:
    regimen, *others = maule_plp_tables(MAULE)
    # Season counter, as apply_maule_tables adds it (never reset here).
    regimen["outputs"] = [
        *regimen["outputs"],
        {"name": "temporada_set", "expr": "month < 6 and month > 5"},
        {"name": "temporada_saldo", "expr": "800"},
    ]
    return [
        regimen,
        *others,
        maule_table(
            {**_MAULE_CFG, "lake_covers_res105": covers},
            {
                **{k: MAULE[k] for k in ("q_res105", "friego", "vol_acum")},
                "dias_acum": MAULE["dias_acum"],
                "q_ahorro": [0.0] * STAGES,
                "d_rio": _RIVER,
                MONTH_END_LIST: [True] * STAGES,
            },
        ),
        *laja_plp_tables(LAJA),
        laja_table(
            {
                "hoya_flow_refs": ["HOYA_LAJA"],
                "central_laja": "ELTORO",
                "filtration_segments": LAJA["laja_segments"],
                "vol_muerto": 0.0,
                "max_anticipated": 5000.0,
            },
            _DEMAND,
            _OFFTAKES,
            season_open=[float(v > 0.0) for v in _monthly("1 0 0 0 0 0 0 0 1 1 1 1")],
            remaining_allowance=False,
            floor=[_LAJA_FLOOR] * STAGES,
        ),
    ]


def _plp_reader(row: Any, prev: Any | None) -> Any:
    state = _state(row, prev)

    def before(column: str, first: float) -> float:
        return first if prev is None else float(prev[column])

    state.update(
        {
            "afl:ARRIBA": 0.6 * row["laja_qhi"],
            "afl:MELADO": _MELADO * row["qhi"],
            # PLP's season counter is not in the file: the full right
            "maule_vol_gasto_riego_temp": 800.0,
            "laja_vol_der_riego": before("laja_vdrf", 266.0),
            "laja_vol_der_mixto": before("laja_vdmf", 0.0),
            "laja_vol_gasto_anticipado": before("laja_vgaf", 0.0),
        }
    )
    return _reader(state)


@pytest.fixture(name="runs", scope="module")
def _runs() -> pd.DataFrame:
    """The requirement on PLP's trajectories, one row per (sim, stage)."""
    tables = _tables()
    rows = []
    for _, sim in pd.read_parquet(DATA).groupby("sim"):
        prev, outputs = None, None
        for stage, row in enumerate(sim.to_dict("records")):
            outputs = evaluate_tables(
                tables, stage, _builtins(stage), _plp_reader(row, prev), outputs
            )
            rows.append(
                {
                    **row,
                    **outputs,
                    "stage": stage,
                    "curve": MAULE["q_res105"][stage],
                    "k": HM3_PER_M3S_H * HOURS[stage],
                }
            )
            prev = row
    return pd.DataFrame(rows)


def _low_lake(
    stage: int, volume: float, inflow: float, right: float, *, covers: bool = True
) -> dict[str, Any]:
    row = {
        **dict.fromkeys(pd.read_parquet(DATA).columns, 0.0),
        "v0_LMAULE": volume,
        "v0_ELTORO": volume,
        "v0_CIPRESES": 5.0,
        "v0_COLBUN": 420.0,
        "afl_LMAULE": 0.1 * inflow,
        "afl_CIPRESES": 0.1 * inflow,
        "qhi": inflow,
        "laja_qhi": inflow,
    }
    prev = {**row, "vmdorf": right, "laja_vdrf": right}
    out = evaluate_tables(
        _tables(covers=covers),
        stage,
        _builtins(stage),
        _plp_reader(row, prev),
        {
            "maule_regimen.normal": 0.0,
            "maule_regimen.elec_dada": 1.0,
            "maule_invernada.q_def": 0.0,
        },
    )
    return {**row, **out, "k": HM3_PER_M3S_H * HOURS[stage]}


#: Part of the hoya that comes down the Melado, as in the CEN case.
_MELADO = 0.5


def _check_maule(row: Any, stage: int) -> None:
    need = row[f"{MAULE_TABLE}.q_res105"]
    lake = row[f"{MAULE_TABLE}.q_lago"]
    natural = row["qhi"] + min(row["afl_CIPRESES"], _TUNNEL)
    assert 0.0 <= need <= MAULE["q_res105"][stage] + 1e-9
    assert need <= natural + lake + 1e-9
    assert lake <= _OUTLET + 1e-9
    # The lake part is above the reserve floor (129 hm3).
    room = row["v0_LMAULE"] + row["afl_LMAULE"] * row["k"] - 129.0
    assert lake * row["k"] <= max(room, 0.0) + 1e-9
    # All districts together never take more than what arrives, also with the
    # Melado offtake taking its own river first.
    melado = min(_MELADO * row["qhi"], _RIVER[stage])
    assert (1.0 - _SHARE) * need + melado <= natural + lake + 1e-9
    # Whatever the lakes hold, the natural flow is served up to the curve.
    shared = (row["qhi"] - melado) / (1.0 - _SHARE)
    assert need >= min(MAULE["q_res105"][stage], row["qhi"], shared) - 1e-9


def _check_armerillo(row: Any, stage: int) -> None:
    """The row at Armerillo is never above min(curve, flow, what the Melado
    offtake leaves), for any flow the lakes can add."""
    k = row["k"]
    rest = 1.0 - _SHARE
    melado = min(_MELADO * row["qhi"], _RIVER[stage])
    curve = MAULE["q_res105"][stage]
    largest = row[f"{MAULE_TABLE}.q_max"]
    excess = row[f"{MAULE_TABLE}.q_exceso"]
    # the largest flow: both lakes emptied as far as rules and gates let them
    lake = max(row["v0_LMAULE"] + row["afl_LMAULE"] * k - 129.0, 0.0) / k
    stored = row["v0_CIPRESES"] + row["afl_CIPRESES"] * k
    passed = min(
        stored / k, _TUNNEL + seepage_value(MAULE["invernada_segments"], stored)
    )
    assert largest == pytest.approx(row["qhi"] + min(lake, _OUTLET) + passed, abs=1e-6)
    for part in (0.0, 0.3, 0.7, 1.0):
        flow = row["qhi"] + part * (largest - row["qhi"])
        assert (flow - excess) / rest <= max(
            min(curve, flow, (flow - melado) / rest), 0.0
        ) + 1e-6
    # exact when even the largest flow is below the curve
    if (largest - melado) / rest <= min(curve, largest):
        assert excess == pytest.approx(melado)


def _check_laja(row: Any, stage: int) -> None:
    lake = row[f"{LAJA_TABLE}.q_lago"]
    served = [row[f"{LAJA_TABLE}.entrega_{i}"] for i in range(1, 5)]
    by_category = {
        c: row[f"{LAJA_TABLE}.q_{c}"] for c in ("1o_reg", "2o_reg", "saltos")
    }
    assert min(served) >= 0.0
    assert sum(served) <= sum(by_category.values()) + 1e-6
    assert served[0] <= 70.0
    leak = seepage_value(LAJA["laja_segments"], row["v0_ELTORO"])
    room = row["v0_ELTORO"] - leak * row["k"] - _LAJA_FLOOR
    assert lake * row["k"] <= max(room, 0.0) + 1e-9
    # Feasible with no electric right left: the LP seeps by the volume at the
    # end of the stage and releases at most the attribution cap.
    segment = [s for s in LAJA["laja_segments"] if s["volume"] <= row["v0_ELTORO"]][-1]
    slope, k = segment["slope"], row["k"]
    last = (row["v0_ELTORO"] - (segment["constant"] + lake) * k) / (1.0 + slope * k)
    if last >= 0.0:
        natural = row["laja_qhi"] + segment["constant"] + slope * last
        assert sum(served) <= natural + row["laja_eltoro.q_defm"] + 1e-9
        assert sum(served) <= natural + lake + 1e-9
    for name, flow in by_category.items():
        assert flow <= _DEMAND[name][stage] + 1e-9
    # A category gets water only when the one before it is complete.
    if by_category["2o_reg"] > 1e-9:
        assert by_category["1o_reg"] == pytest.approx(
            row["laja_eltoro.q_primeros"], abs=1e-9
        )
    if by_category["saltos"] > 1e-9:
        assert by_category["2o_reg"] == pytest.approx(_DEMAND["2o_reg"][stage])


def test_never_above_the_right_nor_the_water(runs: pd.DataFrame) -> None:
    for row in runs.to_dict("records"):
        _check_maule(row, int(row["stage"]))
        _check_armerillo(row, int(row["stage"]))
        _check_laja(row, int(row["stage"]))


@pytest.mark.parametrize("stage", range(12))
@pytest.mark.parametrize("volume", [0.0, 129.0, 131.0, 300.0])
@pytest.mark.parametrize("inflow", [0.0, 5.0, 60.0])
@pytest.mark.parametrize("right", [0.0, 40.0])
def test_low_lakes_in_every_month(
    stage: int, volume: float, inflow: float, right: float
) -> None:
    row = _low_lake(stage, volume, inflow, right)
    _check_maule(row, stage)
    _check_armerillo(row, stage)
    _check_laja(row, stage)


def test_whole_right_with_water(runs: pd.DataFrame) -> None:
    """PLP's normal regime: the lake completes the Res. 105 curve in the
    irrigation season, also where it is above the 1947 table."""
    normal = runs[
        (runs["maule_regimen.normal"] == 1) & (runs[f"{MAULE_TABLE}.q_lago"] > 99.0)
    ]
    assert len(normal) > 50
    above = 0
    for row in normal.to_dict("records"):
        stage = int(row["stage"])
        curve, table = MAULE["q_res105"][stage], 200.0 * MAULE["friego"][stage]
        supply = max(curve, table) if table > 0.0 else 0.0
        passes = row[f"{MAULE_TABLE}.q_paso"]
        reach = max(min(passes + _OUTLET, supply), passes)
        reach = min(reach, (reach - _RIVER[stage]) / (1.0 - _SHARE))
        assert row[f"{MAULE_TABLE}.q_res105"] >= min(curve, reach) - 1e-6
        above += 0.0 < table < curve and passes < curve
    assert above > 0


@pytest.mark.parametrize(
    ("covers", "stage", "expected"),
    [
        (True, 12, 80.0),  # second April: Res. 105 80 m3/s, 1947 table 60 m3/s
        (False, 12, 60.0),
        (True, 3, 0.0),  # July: out of the season the lake gives nothing
        (True, 8, 200.0),  # December: both curves are 200 m3/s
        (False, 8, 200.0),
    ],
)
def test_what_the_lake_completes(covers: bool, stage: int, expected: float) -> None:
    row = _low_lake(stage, 400.0, 20.0, 40.0, covers=covers)
    assert row[f"{MAULE_TABLE}.q_regulado"] == pytest.approx(expected)


def test_empty_lake_leaves_only_the_natural_flow() -> None:
    stage = 8  # December, 200 m3/s
    row = _low_lake(stage, 129.0, 60.0, 40.0)
    assert row["maule_invernada.deficit"] == 1
    # 60 of the river + 6 passed by La Invernada + 6 of the lake's inflow, less
    # the 19 of the Melado offtake, shared by 87.35 %
    assert row[f"{MAULE_TABLE}.q_disponible"] == pytest.approx(72.0, abs=0.05)
    assert row[f"{MAULE_TABLE}.q_res105"] == pytest.approx(53.0 / 0.8735, abs=0.05)


def test_shortage_is_spread_with_plp_factor() -> None:
    """genpdmaule.f:612-640: the reserve lasts the season."""
    low = _low_lake(7, 400.0, 20.0, 40.0)
    share = low[f"{MAULE_TABLE}.reparto"]
    assert 0.0 < share < 1.0
    assert low[f"{MAULE_TABLE}.q_deficit"] == pytest.approx(
        max(
            share * low[f"{MAULE_TABLE}.q_regulado"] - low[f"{MAULE_TABLE}.q_paso"], 0.0
        )
    )


def _residues(row: Any) -> dict[str, float]:
    """Required flows [m3/s] that are a rounding difference instead of 0."""
    return {
        name: value
        for name, value in row.items()
        if str(name).startswith((LAJA_TABLE, MAULE_TABLE, "laja_eltoro.q_primeros"))
        and isinstance(value, float)
        and 0.0 < abs(value) < 1e-9
    }


def test_no_rounding_residue_in_the_required_flows(runs: pd.DataFrame) -> None:
    """A right of 0 gives a flow of exactly 0, never 1e-15 m3/s."""
    for row in runs.to_dict("records"):
        assert not _residues(row), row["stage"]
    # Months without a right, and water shared by several categories.
    for stage in range(12):
        for volume in (0.0, 129.0, 131.0, 300.0):
            for inflow in (0.0, 5.3, 33.7, 60.1):
                for right in (0.0, 13.7, 40.0):
                    row = _low_lake(stage, volume, inflow, right)
                    assert not _residues(row), (stage, volume, inflow, right)
