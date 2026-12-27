# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""A battery that offers two reserve products, solved with gtopt.

Two zones ask for 8 MW of up reserve each and a 10 MW battery is the only
provider, with one provision per zone as plexos2gtopt writes them.  The sum
of both provisions is limited by the power of the battery and by its stored
energy: through ``reserve_sustain_hours``, or through the PLEXOS energy row
that ``--bess-reserve uc`` keeps.  The missing reserve is paid at the
shortage cost.
"""

from __future__ import annotations

import json
from dataclasses import replace
from pathlib import Path
from typing import Any

import pytest

from plexos2gtopt._bess_reserve import battery_energy_rows
from plexos2gtopt._provision_split import share_battery_headroom
from plexos2gtopt._reserve_ucs import NativeFootprint, apply_reserve_uc_policy
from plexos2gtopt.entities import (
    BatterySpec,
    BundleSpec,
    PlexosCase,
    ReserveProvisionSpec,
    UserConstraintSpec,
)
from plexos2gtopt.gtopt_writer import (
    build_battery_array,
    build_reserve_provision_array,
)
from plexos2gtopt.tests.test_native_reserve_e2e import _gtopt_binary, _solve

_ZONES = ("CPF_RS_BESS", "CSF_RS_BESS")
_DEMAND = 50.0
_COST = 100.0


def _case(*, emax: float, sustain: float | None) -> PlexosCase:
    return PlexosCase(
        bundle=BundleSpec(),
        batteries=(
            BatterySpec(
                object_id=1,
                name="BAT",
                bus_name="b1",
                emax=emax,
                eini=emax,
                pmax_charge=10.0,
                pmax_discharge=10.0,
                reserve_sustain_hours=sustain,
                annual_standing_loss=0.0,
            ),
        ),
        reserve_provisions=tuple(
            ReserveProvisionSpec(
                generator_name="BAT_gen",
                reserve_zones=(zone,),
                urmax=8.0,
                name=f"provision_BAT_gen__{zone}",
            )
            for zone in _ZONES
        ),
    )


def _planning(case: PlexosCase) -> dict[str, Any]:
    batteries = build_battery_array(case.batteries)
    for bat in batteries:
        bat.pop("efin", None)
    return {
        "options": {
            "output_format": "parquet",
            "model_options": {
                "demand_fail_cost": 1000.0,
                "scale_objective": 1.0,
                "use_single_bus": True,
            },
        },
        "simulation": {
            "block_array": [{"uid": 1, "duration": 1.0}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
            "scenario_array": [{"uid": 1}],
        },
        "system": {
            "name": "two_products",
            "bus_array": [{"uid": 1, "name": "b1"}],
            "generator_array": [
                {"uid": 1, "name": "g1", "bus": "b1", "gcost": 1.0, "pmax": 200.0}
            ],
            "demand_array": [{"uid": 1, "name": "d1", "bus": "b1", "lmax": _DEMAND}],
            "battery_array": batteries,
            "reserve_zone_array": [
                {"uid": i, "name": zone, "urreq": 8.0, "urcost": _COST}
                for i, zone in enumerate(_ZONES, start=1)
            ],
            "reserve_provision_array": build_reserve_provision_array(
                case.reserve_provisions
            ),
        },
    }


@pytest.mark.skipif(
    _gtopt_binary() is None,
    reason="gtopt binary not available (set GTOPT_BIN or build standalone)",
)
@pytest.mark.parametrize(
    ("emax", "sustain", "shared", "expected"),
    [
        # The power of the battery limits the sum.
        (40.0, None, True, 10.0),
        # Without the shared row the same 10 MW were sold twice.
        (40.0, None, False, 16.0),
        # gtopt's own battery rows: power, then 1 h of the stored energy.
        (40.0, 1.0, True, 10.0),
        (5.0, 1.0, True, 5.0),
    ],
)
def test_two_products_share_the_battery(
    tmp_path: Path, emax: float, sustain: float | None, shared: bool, expected: float
) -> None:
    pd = pytest.importorskip("pandas")
    binary = _gtopt_binary()
    assert binary is not None
    case = _case(emax=emax, sustain=sustain)
    if shared:
        case = share_battery_headroom(case)
    planning = _planning(case)
    flags = [
        p.get("shared_headroom") for p in planning["system"]["reserve_provision_array"]
    ]
    assert flags == [True if shared and sustain is None else None] * 2
    (tmp_path / "case.json").write_text(json.dumps(planning), encoding="utf-8")
    out = _solve(binary, tmp_path, "case.json", "out")

    def total(pattern: str) -> float:
        (path,) = out.glob(pattern)
        return float(pd.read_parquet(path)["value"].sum())

    assert total("ReserveProvision/uprovision_sol*") == pytest.approx(expected)
    # What is missing is paid once per product.
    thermal = pd.read_parquet(next(iter(out.glob("Generator/generation_sol*"))))
    dispatch = float(thermal[thermal["uid"] == 1]["value"].sum())
    solution = pd.read_csv(out / "solution.csv")
    assert float(solution["obj_value"].iloc[0]) == pytest.approx(
        dispatch + (16.0 - expected) * _COST, abs=1.0
    )


@pytest.mark.skipif(
    _gtopt_binary() is None,
    reason="gtopt binary not available (set GTOPT_BIN or build standalone)",
)
@pytest.mark.parametrize(
    ("mode", "expected"),
    [
        # r_cpf + 2 r_csf <= E = 10 MWh, r <= 8 each: 8 + 1.
        ("auto", 9.0),
        # Without the row only the 10 MW of the battery limit the sum.
        ("drop", 10.0),
    ],
)
def test_energy_row_with_one_sustain_time_per_product(
    tmp_path: Path, mode: str, expected: float
) -> None:
    pd = pytest.importorskip("pandas")
    binary = _gtopt_binary()
    assert binary is not None
    cpf, csf = (f'reserve_provision("provision_BAT_gen__{zone}").up' for zone in _ZONES)
    row = UserConstraintSpec(
        name="UPStorageBound_BAT",
        expression=f'1 * {cpf} + 2 * {csf} - 1 * battery("BAT").energy <= 0',
    )
    case = share_battery_headroom(
        replace(_case(emax=10.0, sustain=None), user_constraints=(row,))
    )
    planning = _planning(case)
    planning["system"]["user_constraint_array"] = apply_reserve_uc_policy(
        [{"uid": 1, "name": row.name, "expression": row.expression}],
        {row.name: "reserve"},
        mode=mode,
        reserve_model="native",
        footprint=NativeFootprint(n_zones=2),
        not_replaced=battery_energy_rows(case),
    )
    (tmp_path / "case.json").write_text(json.dumps(planning), encoding="utf-8")
    out = _solve(binary, tmp_path, "case.json", "out")
    (path,) = out.glob("ReserveProvision/uprovision_sol*")
    assert float(pd.read_parquet(path)["value"].sum()) == pytest.approx(expected)
