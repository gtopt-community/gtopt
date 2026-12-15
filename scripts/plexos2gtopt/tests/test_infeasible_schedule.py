# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--infeasible-schedule``: hard schedule rows the elements cannot meet."""

from __future__ import annotations

import logging

import pytest

from plexos2gtopt._infeasible_schedule import (
    NEVER_BINDING,
    check_infeasible_schedules,
)
from plexos2gtopt.entities import (
    BatterySpec,
    BundleSpec,
    CommitmentSpec,
    GeneratorSpec,
    PlexosCase,
    UserConstraintSpec,
)
from plexos2gtopt.main import make_parser

N = 24


def _prof(hours: dict[int, float], fill: float = 0.0) -> tuple[float, ...]:
    return tuple(hours.get(h, fill) for h in range(N))


def _uc(
    name: str, expr: str, rhs: tuple[float, ...] = (), **kw: object
) -> UserConstraintSpec:
    return UserConstraintSpec(name=name, expression=expr, rhs_profile=rhs, **kw)  # type: ignore[arg-type]


def _case(*ucs: UserConstraintSpec) -> PlexosCase:
    return PlexosCase(
        bundle=BundleSpec(n_days=1),
        generators=(
            GeneratorSpec(
                object_id=1, name="G0", bus_name="b", pmax_profile=(0.0,) * N
            ),
            GeneratorSpec(object_id=2, name="G5", bus_name="b", pmax=5.0),
            GeneratorSpec(
                object_id=3,
                name="GS",
                bus_name="b",
                pmax=5.0,
                pmax_segments=((1.0, 2.0),),
            ),
        ),
        batteries=(
            BatterySpec(object_id=1, name="B0", bus_name="b", out_of_service=True),
            BatterySpec(
                object_id=2,
                name="B2",
                bus_name="b",
                pmax_discharge=2.0,
                pmax_charge=0.0,
                eini=3.0,
                emax=10.0,
            ),
            BatterySpec(
                object_id=3,
                name="B9",
                bus_name="b",
                pmax_discharge=9.0,
                pmax_charge=9.0,
            ),
        ),
        commitments=(CommitmentSpec(generator_name="G5"),),
        user_constraints=ucs,
    )


def test_detects_and_drops_hours(caplog: pytest.LogCaptureFixture) -> None:
    sched = _prof({15: 12.4852, 16: 12.4852}, NEVER_BINDING)
    ucs = (
        # PUNTA_DE_TALCA pattern: discharge forced on a pmax-0 battery
        _uc("GEN_B0_ge", '1 * battery("B0").discharge >= 12.4852', sched),
        # above Max Power (2 MW) in one hour only
        _uc("GEN_B2_ge", '1 * battery("B2").discharge >= 1', _prof({3: 2.5, 4: 1.0})),
        # generator at pmax 0 + commitment: 0 + 3*1 < 4
        _uc(
            "G_mix",
            '1 * generator("G0").generation + 3 * commitment("uc_G5").status >= 4',
        ),
        # equality above pmax
        _uc("G_eq", '1 * generator("G5").generation = 6', _prof({}, 6.0)),
        # feasible / unchecked rows stay untouched
        _uc("ok", '2 * generator("G5").generation - 1 * battery("B9").charge >= 9'),
        _uc("le", '1 * battery("B0").discharge <= 5'),
        _uc("soft", '1 * battery("B0").discharge >= 5', penalty=10.0),
        _uc("line", '1 * line("L").flow >= 5'),
        _uc("seg", '1 * generator("GS").generation >= 50'),
        _uc("unknown", '1 * generator("NOPE").generation >= 50'),
        _uc("unk_bat", '1 * battery("NOPE").discharge >= 50'),
        _uc("dom", '1 * battery("B0").discharge >= 5, for(block in {1})'),
        _uc("daily", '1 * battery("B0").discharge >= 5', daily_sum=True),
        _uc("noop", "x >= 5"),
    )
    with caplog.at_level(logging.WARNING):
        out, hits = check_infeasible_schedules(_case(*ucs))
    assert [h.name for h in hits] == ["GEN_B0_ge", "GEN_B2_ge", "G_mix", "G_eq"]
    assert hits[0].hours == [15, 16] and hits[0].lhs_max == 0.0
    assert hits[1].hours == [3]
    by = {u.name: u for u in out.user_constraints}
    assert by["GEN_B0_ge"].rhs_profile[15] == NEVER_BINDING
    assert by["GEN_B2_ge"].rhs_profile[3:5] == (NEVER_BINDING, 1.0)
    assert "G_mix" not in by and "G_eq" not in by  # scalar / equality: dropped
    assert {"ok", "le", "soft", "line", "seg", "dom", "daily"} <= set(by)
    assert "infeasible schedule GEN_B0_ge (capacity): forces 12.49" in caplog.text


def test_energy_check_soft_and_keep() -> None:
    # 2 MW for 2 h from a battery holding 3 MWh that cannot charge
    uc = _uc("GEN_B2_ge", '1 * battery("B2").discharge >= 0', _prof({5: 2.0, 6: 2.0}))
    out, hits = check_infeasible_schedules(_case(uc), "soft", voll=1000.0)
    assert hits[0].reason == "energy" and hits[0].hours == [5, 6]
    assert out.user_constraints[0].penalty == pytest.approx(1000.0)
    out, _ = check_infeasible_schedules(_case(uc), "soft", voll=None)
    assert out.user_constraints[0].penalty == pytest.approx(1000.0)
    out, hits = check_infeasible_schedules(_case(uc), "keep")
    assert hits and out.user_constraints[0] is uc
    # enough stored energy: fine
    ok = _uc("GEN_B2_ge", '1 * battery("B2").discharge >= 0', _prof({5: 1.0}))
    case = _case(ok)
    assert check_infeasible_schedules(case) == (case, [])
    with pytest.raises(ValueError, match="infeasible-schedule"):
        check_infeasible_schedules(case, "bad")


def test_cli_default_drop() -> None:
    assert make_parser().parse_args(["-i", "x"]).infeasible_schedule == "drop"
