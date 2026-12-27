# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""PLEXOS-semantics fixes: fuel day caps, duration weighting, profile pad,
hard ``Max Flow Penalty -1``, start-up ramp scaling, ``= 0`` shutoff rule,
Max Starts scopes and the small P2 fixes.

Three tiers, synthetic data only:

* unit tests of each fix (and its legacy switch);
* Hypothesis properties of ``_aggregate_to_blocks`` and the weekly
  ``Fuel_MaxOfftakeWeek`` fold;
* small end-to-end solves with analytic objectives (skipped without a
  compiled ``gtopt``; LP only, HiGHS).
"""

from __future__ import annotations

import csv
import json
import logging
import math
import subprocess
import tempfile
from datetime import datetime
from pathlib import Path
from typing import Any

import pytest
from hypothesis import HealthCheck, given, settings
from hypothesis import strategies as st

from gtopt_shared.battery_loss import LITHIUM_ANNUAL_STANDING_LOSS
from gtopt_shared.output_reader import read_stream_pandas
from gtopt_shared.pampl_ident import pampl_ident_collisions, unique_pampl_idents
from gtopt_shared.testing.roundtrip import gtopt_binary, solve_cost
from plexos2gtopt import gtopt_writer as W
from plexos2gtopt import parsers as P
from plexos2gtopt import plexos_block_layout as pbl
from plexos2gtopt.compare_with_plexos import objective_gap_exit_code
from plexos2gtopt.entities import (
    CommitmentSpec,
    FuelSpec,
    GeneratorSpec,
    UserConstraintSpec,
    WaterwaySpec,
)
from plexos2gtopt.main import make_parser
from plexos2gtopt.plexos_csv import read_long, read_wide
from plexos2gtopt.plexos_loader import PlexosBundle
from plexos2gtopt.plexos_model import timeslice_matcher
from plexos2gtopt.tests import horizon_fixture as fx
from plexos2gtopt.tests.cov_parsers_kit import DbKit, bundle

# ---------------------------------------------------------------------------
# fake solution tables
# ---------------------------------------------------------------------------


def _fuel_tables(
    name: str,
    fuel: str,
    rhs: list[float],
    layout: list[list[int]],
) -> dict[str, list[dict[str, str]]]:
    """One ``FueMaxOff*`` constraint on ``fuel``; period ``p`` = ``layout[p-1]``."""
    n_iv = max(max(b) for b in layout)
    return {
        "t_class": [
            {"class_id": "8", "name": "Constraint"},
            {"class_id": "9", "name": "Fuel"},
        ],
        "t_object": [
            {"object_id": "1", "class_id": "8", "name": name},
            {"object_id": "2", "class_id": "9", "name": fuel},
        ],
        "t_membership": [
            {"membership_id": "10", "parent_object_id": "2", "child_object_id": "1"},
        ],
        "t_property": [{"property_id": "3073", "name": "RHS"}],
        "t_key": [{"key_id": "k", "membership_id": "10", "property_id": "3073"}],
        "t_data_0": [
            {"key_id": "k", "period_id": str(p), "value": str(v)}
            for p, v in enumerate(rhs, start=1)
        ],
        "t_phase_3": [
            {"interval_id": str(iv), "period_id": str(p)}
            for p, ivs in enumerate(layout, start=1)
            for iv in ivs
        ],
        "t_period_0": [
            {
                "interval_id": str(iv),
                "day_id": str((iv - 1) // 24 + 1),
                "datetime": f"11/{(iv - 1) // 24 + 1:02d}/26 {(iv - 1) % 24:02d}:00:00",
            }
            for iv in range(1, n_iv + 1)
        ],
    }


def _one(seq: Any) -> Any:
    """The single element of ``seq`` (asserting there is exactly one)."""
    items = list(seq)
    assert len(items) == 1, items
    return items[0]


def _serve(
    monkeypatch: pytest.MonkeyPatch, tables: dict[str, list[dict[str, str]]]
) -> None:
    monkeypatch.setattr(pbl, "_read_cached_csv", lambda _d, t: tables.get(t))


def _gen(name: str, fuel: str, hr: float = 10.0, pmax: float = 100.0) -> GeneratorSpec:
    return GeneratorSpec(
        object_id=1,
        name=name,
        bus_name="B",
        pmax=pmax,
        heat_rate=hr,
        fuel_names=(fuel,),
    )


# ---------------------------------------------------------------------------
# P0-3 / P1-5: fuel day caps, duration weighting
# ---------------------------------------------------------------------------


def test_day_cap_becomes_two_daily_rows(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """RHS 10 GJ/h × 48 h → two daily caps of 240, not max_offtake 480."""
    _serve(
        monkeypatch,
        _fuel_tables("FueMaxOffDay_FX", "FX", [10.0] * 48, [[h] for h in range(1, 49)]),
    )
    rec = _one(pbl.extract_fuel_offtake_constraints(tmp_path) or [])
    assert rec.day_totals == pytest.approx((240.0, 240.0))
    assert rec.total == pytest.approx(480.0)

    fuels = (FuelSpec(object_id=1, name="FX"),)
    b = bundle(tmp_path, accdb_cache_dir=tmp_path)
    daily = P._apply_native_fuel_offtake_caps(b, fuels, mode="daily")
    assert daily[0].max_offtake is None
    legacy = P._apply_native_fuel_offtake_caps(b, fuels, mode="legacy")
    assert legacy[0].max_offtake == pytest.approx(480.0)

    uc = _one(
        P.build_fuel_day_cap_ucs(
            [rec],
            [_gen("G1", "FX", hr=10.0), _gen("G2", "OTHER")],
            block_layout=(),
            horizon_hours=48,
            penalty=1000.0,
        )
    )
    assert uc.daily_sum is True
    assert uc.constraint_type == "energy"
    assert uc.rhs_profile == pytest.approx((240.0,) * 48)
    assert 'generator("G1").generation' in uc.expression
    assert "G2" not in uc.expression
    assert uc.penalty == pytest.approx(1000.0)


def test_day_and_week_caps_both_kept(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """A fuel with Day and Week caps keeps both (week → max_offtake)."""
    rhs_day = _fuel_tables(
        "FueMaxOffDay_FX", "FX", [10.0] * 24, [[h] for h in range(1, 25)]
    )
    tables = {k: list(v) for k, v in rhs_day.items()}
    tables["t_object"].append(
        {"object_id": "3", "class_id": "8", "name": "FueMaxOffWeek_FX"}
    )
    tables["t_membership"].append(
        {"membership_id": "11", "parent_object_id": "2", "child_object_id": "3"}
    )
    tables["t_key"].append(
        {"key_id": "w", "membership_id": "11", "property_id": "3073"}
    )
    tables["t_data_0"] += [
        {"key_id": "w", "period_id": str(p), "value": "4"} for p in range(1, 25)
    ]
    _serve(monkeypatch, tables)
    fuels = (FuelSpec(object_id=1, name="FX"),)
    b = bundle(tmp_path, accdb_cache_dir=tmp_path)
    out = P._apply_native_fuel_offtake_caps(b, fuels, mode="daily")
    assert out[0].max_offtake == pytest.approx(96.0)
    ucs = P._fuel_day_cap_ucs_for_case(b, [_gen("G1", "FX")], 24)
    assert [u.name for u in ucs] == ["FueMaxOffDay_FX"]
    # legacy: only the tighter per-hour rate (week 4/h < day 10/h).
    assert P._apply_native_fuel_offtake_caps(b, fuels, mode="legacy")[
        0
    ].max_offtake == pytest.approx(96.0)


def test_offtake_cap_is_duration_weighted(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """3 periods of [1, 2, 3] h with RHS 1 → cap 6, not 3."""
    _serve(
        monkeypatch,
        _fuel_tables(
            "FueMaxOffWeek_FX", "FX", [1.0, 1.0, 1.0], [[1], [2, 3], [4, 5, 6]]
        ),
    )
    assert pbl.extract_fuel_offtake_caps(tmp_path) == {"FX": (6.0, 168.0)}
    assert pbl.extract_fuel_offtake_caps(tmp_path, weighted=False) == {
        "FX": (3.0, 168.0)
    }
    assert not hasattr(pbl.extract_fuel_offtake_caps, "rhs_per_period")


def test_day_cap_spanning_blocks_maps_to_ending_day() -> None:
    """A block ending on day 2 carries day 2's cap; beyond the data, no limit."""
    rec = pbl.FuelOfftakeConstraint(
        name="FueMaxOffDay_FX",
        fuel="FX",
        scope_hours=24.0,
        total=30.0,
        unweighted_total=3.0,
        day_totals=(10.0, 20.0),
    )
    layout = (tuple(range(1, 13)), tuple(range(13, 37)), tuple(range(37, 73)))
    uc = _one(
        P.build_fuel_day_cap_ucs(
            [rec],
            [_gen("G1", "FX")],
            block_layout=layout,
            horizon_hours=72,
            penalty=1.0,
        )
    )
    assert uc.rhs_profile == pytest.approx((10.0, 20.0, P._FUEL_DAY_CAP_NO_LIMIT))


def test_day_cap_skips_unburnt_and_piecewise() -> None:
    rec = pbl.FuelOfftakeConstraint("FueMaxOffDay_FX", "FX", 24.0, 1.0, 1.0, (1.0,))
    piecewise = GeneratorSpec(
        object_id=1,
        name="PW",
        bus_name="B",
        pmax=10.0,
        fuel_names=("FX",),
        heat_rate_segments=(1.0, 2.0),
    )
    off = _gen("OFF", "FX", pmax=0.0)
    assert not P.build_fuel_day_cap_ucs(
        [rec], [piecewise, off], block_layout=(), horizon_hours=24, penalty=1.0
    )


def test_fuel_day_caps_mode_validated(tmp_path: Path) -> None:
    with pytest.raises(ValueError, match="fuel day-cap"):
        P._apply_native_fuel_offtake_caps(bundle(tmp_path), (), mode="weekly")


# ---------------------------------------------------------------------------
# P1-6: profile pad
# ---------------------------------------------------------------------------


def test_shape_profile_fills_instead_of_zero_padding() -> None:
    out = W._shape_profile((5.0,) * 168, 192, pad="fill")
    assert len(out) == 192
    assert min(out) == pytest.approx(5.0)
    legacy = W._shape_profile((5.0,) * 168, 192, pad="legacy")
    assert legacy[-1] == 0.0
    with pytest.raises(ValueError, match="does not cover"):
        W._shape_profile((5.0,) * 168, 192, pad="error")


def test_shape_profile_repeats_last_day() -> None:
    day1 = [float(h) for h in range(24)]
    out = W._shape_profile(tuple(day1 * 7), 192, pad="fill")
    assert out[168:] == day1


def test_aggregate_fills_uncovered_blocks() -> None:
    layout = ((1,), (2,), (3, 4))
    assert W._aggregate_to_blocks([1.0, 2.0], layout, pad="fill") == [1.0, 2.0, 2.0]
    assert W._aggregate_to_blocks([1.0, 2.0], layout, pad="legacy") == [1.0, 2.0, 0.0]


def test_profile_pad_mode_setter() -> None:
    W.set_profile_pad_mode("legacy")
    try:
        assert W._shape_profile((1.0, 2.0, 3.0), 4) == [1.0, 2.0, 3.0, 0.0]
    finally:
        W.set_profile_pad_mode("fill")
    assert W._shape_profile((1.0, 2.0, 3.0), 4) == [1.0, 2.0, 3.0, 3.0]
    with pytest.raises(ValueError, match="pad mode"):
        W.set_profile_pad_mode("zeros")


# ---------------------------------------------------------------------------
# P1-2: Max Flow Penalty -1 is a hard limit
# ---------------------------------------------------------------------------


def _hydro_kit(max_flow: float | None, penalty: float) -> DbKit:
    kit = DbKit()
    res = kit.obj("Storage", "RX")
    kit.sysprop("Storage", res, "Max Volume", 100.0)
    kit.sysprop("Storage", res, "Initial Volume", 50.0)
    vert = kit.obj("Waterway", "Vert_RX")
    if max_flow is not None:
        kit.sysprop("Waterway", vert, "Max Flow", max_flow)
    kit.sysprop("Waterway", vert, "Max Flow Penalty", penalty)
    return kit


def test_zero_max_flow_with_penalty_minus_one_never_drains(tmp_path: Path) -> None:
    kit = _hydro_kit(0.0, -1.0)
    spec = _one(P.extract_reservoirs(kit.db, bundle(tmp_path)))
    assert spec.never_drain is True
    legacy = _one(
        P.extract_reservoirs(kit.db, bundle(tmp_path), hard_flow_penalty="legacy")
    )
    assert legacy.never_drain is False


def test_positive_hard_max_flow_caps_spill(tmp_path: Path) -> None:
    spec = _one(P.extract_reservoirs(_hydro_kit(30.0, -1.0).db, bundle(tmp_path)))
    assert spec.never_drain is False
    assert spec.spillway_capacity == pytest.approx(30.0)
    entry = W.build_reservoir_array((spec,))[0]
    assert entry["spillway_capacity"] == pytest.approx(30.0)


def test_unset_max_flow_or_positive_penalty_not_hard(tmp_path: Path) -> None:
    for kit in (_hydro_kit(None, -1.0), _hydro_kit(0.0, 3.6)):
        spec = _one(P.extract_reservoirs(kit.db, bundle(tmp_path)))
        assert spec.never_drain is False
        assert spec.spillway_capacity is None


def test_never_drain_by_name(tmp_path: Path) -> None:
    spec = _one(
        P.extract_reservoirs(
            _hydro_kit(None, 0.0).db,
            bundle(tmp_path),
            never_drain_reservoirs=frozenset({"RX"}),
        )
    )
    assert spec.never_drain is True
    assert not hasattr(P, "_NEVER_DRAIN_RESERVOIRS")
    # never_drain without a documented reason: no no_spill_reason, so the
    # hydro check still warns about the missing spill route.
    assert spec.no_spill_reason == ""
    entry = W.build_reservoir_array((spec,))[0]
    assert "no_spill_reason" not in entry


def test_explicit_zero_initial_volume_is_data(tmp_path: Path) -> None:
    kit = _hydro_kit(None, 0.0)
    csvs = {
        "Hydro_InitialVolume.csv": "NAME,YEAR,MONTH,DAY,PERIOD,VALUE\nRX,2026,1,1,1,0\n"
    }
    spec = _one(P.extract_reservoirs(kit.db, bundle(tmp_path, csvs)))
    assert spec.eini == 0.0
    legacy = _one(
        P.extract_reservoirs(kit.db, bundle(tmp_path, csvs), zero_values="legacy")
    )
    assert legacy.eini == pytest.approx(50.0)


# ---------------------------------------------------------------------------
# P1-7: start-up ramp scales with the block duration
# ---------------------------------------------------------------------------


def test_startup_ramp_scales_with_block_duration() -> None:
    # gtopt uses ``startup_ramp`` as MW in the start-up block (not × dur).
    layout = ((1,), (2, 3))
    assert W.startup_ramp_field(120.0, layout) == [[120.0, 240.0]]
    assert W.startup_ramp_field(120.0, ((1,), (2,))) == 120.0
    assert W.startup_ramp_field(120.0, layout, mode="legacy") == 120.0
    with pytest.raises(ValueError, match="startup ramp"):
        W.startup_ramp_field(1.0, layout, mode="x")
    entry = W.build_commitment_array(
        (CommitmentSpec(generator_name="G", startup_ramp=120.0),),
        block_layout=layout,
    )[0]
    assert entry["startup_ramp"] == [[120.0, 240.0]]


# ---------------------------------------------------------------------------
# P2: Max Starts scopes, slack dedup, collisions, BAND, timeslices, gap
# ---------------------------------------------------------------------------


def test_max_starts_day_and_week_both_kept() -> None:
    spec = CommitmentSpec(
        generator_name="G",
        max_starts=3,
        starts_scope="week",
        extra_max_starts=(("day", 1), ("hour", 1)),
    )
    arr = W.build_commitment_array((spec,))
    assert arr[0]["max_starts"] == 3
    uc = _one(W.build_extra_max_starts_ucs((spec,), arr, first_uid=7))
    assert uc["uid"] == 7
    assert uc["daily_sum"] is True
    assert uc["expression"] == 'commitment("uc_G").startup <= 1'
    week = CommitmentSpec(
        generator_name="G",
        max_starts=1,
        starts_scope="day",
        extra_max_starts=(("week", 4),),
    )
    uc = _one(
        W.build_extra_max_starts_ucs(
            (week,), W.build_commitment_array((week,)), first_uid=1
        )
    )
    assert uc["scope"] == "stage"
    assert uc["expression"].startswith("sum{b in stage}")


def test_json_slack_names_are_deduplicated() -> None:
    specs = (
        UserConstraintSpec(name="L_A+", expression="x <= 1", penalty=5.0),
        UserConstraintSpec(name="L_A-", expression="x <= 1", penalty=5.0),
    )
    arr = W.build_user_constraint_array(specs)
    assert [e["slack_name"] for e in arr] == ["slack_L_A_", "slack_L_A__2"]


def test_ident_collisions_detected_and_disambiguated() -> None:
    names = ["U-T1_D", "U_T1_D", "OTHER"]
    assert pampl_ident_collisions(names) == {"U_T1_D": ["U-T1_D", "U_T1_D"]}
    keyed = unique_pampl_idents(names)
    assert len(set(keyed.values())) == 3


def test_read_long_warns_on_other_bands(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    path = tmp_path / "Gen_X.csv"
    path.write_text(
        "NAME,YEAR,MONTH,DAY,PERIOD,BAND,VALUE\n"
        "G,2026,1,1,1,1,5\nG,2026,1,1,1,2,7\nG,2026,1,1,2,2,7\n"
    )
    with caplog.at_level(logging.WARNING):
        out = read_long(path)
    assert out["G"][0] == 5.0
    assert "ignored 2 row(s) of BAND != 1" in caplog.text
    wide = tmp_path / "W.csv"
    wide.write_text("YEAR,MONTH,DAY,PERIOD,BAND,A\n2026,1,1,1,1,1\n2026,1,1,1,3,9\n")
    caplog.clear()
    with caplog.at_level(logging.WARNING):
        read_wide(wide)
    assert "ignored 1 row(s)" in caplog.text


def test_timeslice_hour_range_wraps_midnight() -> None:
    match = timeslice_matcher("H22-6")
    assert match is not None
    day = datetime(2026, 1, 1)
    assert all(match(day, h) for h in (22, 23, 24, 1, 6))
    assert not match(day, 12)
    assert not match(day, 7)


def test_fail_on_gap_exit_code() -> None:
    plexos = {"Best Integer Solution": 100.0}
    assert objective_gap_exit_code(plexos, {"sum_obj": 101.0}, None) == 0
    assert objective_gap_exit_code(plexos, {"sum_obj": 101.0}, 0.02) == 0
    assert objective_gap_exit_code(plexos, {"sum_obj": 110.0}, 0.02) == 3
    assert objective_gap_exit_code(plexos, None, 0.02) == 3


def test_extract_case_sense_zero_default_matches_cli() -> None:
    import inspect  # pylint: disable=import-outside-toplevel

    sig = inspect.signature(P.extract_case)
    assert sig.parameters["sense_zero_op"].default == "="


def test_solution_constraint_names(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    _serve(monkeypatch, _fuel_tables("C_KEPT", "F", [1.0], [[1]]))
    assert pbl.solution_constraint_names(tmp_path) == frozenset({"C_KEPT"})
    assert pbl.solution_constraint_names(None) is None


def test_cli_semantics_flags_defaults() -> None:
    args = make_parser().parse_args(["in.zip"])
    assert args.plexos_fuel_day_caps == "daily"
    assert args.plexos_hard_flow_penalty == "hard"
    assert args.plexos_profile_pad == "fill"
    assert args.plexos_startup_ramp == "duration"
    assert args.plexos_zero_uc_shutoff == "cause"
    assert args.plexos_max_starts == "all"
    assert args.plexos_zero_values == "explicit"
    assert args.plexos_never_drain == ""


# ---------------------------------------------------------------------------
# Hypothesis properties
# ---------------------------------------------------------------------------

# Deterministic, timing-independent Hypothesis profile: a fixed example
# sequence (derandomize), no wall-clock deadline or too-slow health check
# (xdist workers on a loaded host), and no example database shared between
# workers / runs.
_HYPOTHESIS = settings(
    derandomize=True,
    deadline=None,
    database=None,
    max_examples=60,
    suppress_health_check=[HealthCheck.too_slow],
)

_VALUES = st.floats(
    min_value=-1e3,
    max_value=1e3,
    allow_nan=False,
    allow_infinity=False,
    allow_subnormal=False,
)


def _close(a: float, b: float, scale: float) -> bool:
    """``a == b`` up to rounding of a sum whose terms are at most ``scale``."""
    return math.isclose(a, b, rel_tol=1e-9, abs_tol=1e-9 * max(scale, 1.0))


@st.composite
def _profile_and_partition(
    draw: st.DrawFn,
) -> tuple[list[float], tuple[tuple[int, ...], ...]]:
    hourly = draw(st.lists(_VALUES, min_size=1, max_size=72))
    cuts = sorted(
        draw(st.sets(st.integers(min_value=1, max_value=len(hourly) - 1), max_size=10))
        if len(hourly) > 1
        else set()
    )
    bounds = [0, *cuts, len(hourly)]
    layout = tuple(
        tuple(range(lo + 1, hi + 1)) for lo, hi in zip(bounds, bounds[1:], strict=False)
    )
    return hourly, layout


@_HYPOTHESIS
@given(_profile_and_partition())
def test_aggregate_sum_conserves_total(case: tuple[list[float], Any]) -> None:
    hourly, layout = case
    # The partition covers every hour, so the pad mode never applies; pass
    # it explicitly anyway so no module state can leak in.
    out = W._aggregate_to_blocks(hourly, layout, reducer="sum", pad="fill")
    scale = math.fsum(abs(v) for v in hourly)
    assert _close(math.fsum(out), math.fsum(hourly), scale)


@_HYPOTHESIS
@given(_profile_and_partition())
def test_aggregate_min_le_mean_le_max(case: tuple[list[float], Any]) -> None:
    hourly, layout = case
    lo = W._aggregate_to_blocks(hourly, layout, reducer="min", pad="fill")
    mean = W._aggregate_to_blocks(hourly, layout, reducer="mean", pad="fill")
    hi = W._aggregate_to_blocks(hourly, layout, reducer="max", pad="fill")
    for a, b, c in zip(lo, mean, hi, strict=True):
        tol = 1e-12 * max(abs(a), abs(c), 1.0)
        assert a - tol <= b <= c + tol


@_HYPOTHESIS
@given(_profile_and_partition(), _VALUES)
def test_aggregate_constant_profile_unchanged(
    case: tuple[list[float], Any], value: float
) -> None:
    hourly, layout = case
    const = [value] * len(hourly)
    out = W._aggregate_to_blocks(const, layout, reducer="mean", pad="fill")
    assert all(_close(v, value, abs(value)) for v in out)


_WEEKS = st.lists(
    st.tuples(
        st.integers(min_value=-10, max_value=10),
        st.floats(
            min_value=0.0,
            max_value=100.0,
            allow_nan=False,
            allow_infinity=False,
            allow_subnormal=False,
        ),
    ),
    min_size=1,
    max_size=4,
    unique_by=lambda t: t[0],
)


def _max_offtake_week(rows: list[tuple[int, float]], n_days: int) -> float:
    from datetime import timedelta  # pylint: disable=import-outside-toplevel

    start = datetime(2026, 3, 10)
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        with (root / "Fuel_MaxOfftakeWeek.csv").open(
            "w", newline="", encoding="utf-8"
        ) as fh:
            writer = csv.writer(fh)
            writer.writerow(["NAME", "YEAR", "MONTH", "DAY", "VALUE"])
            for offset, cap in rows:
                d = start + timedelta(days=offset)
                writer.writerow(["F", d.year, d.month, d.day, repr(cap)])
        b = PlexosBundle(root=root, source=root, n_days=n_days)
        return P._extract_fuel_max_offtake_week(b, start).get("F", 0.0)


def _expected_week_fold(rows: list[tuple[int, float]], n_days: int) -> float:
    total = 0.0
    for offset, cap in rows:
        lo = max(offset, 0)
        hi = min(offset + 6, n_days - 1)
        total += cap * 1000.0 * max(hi - lo + 1, 0) / 7.0
    return total


@settings(_HYPOTHESIS, max_examples=40)
@given(_WEEKS, st.integers(min_value=1, max_value=14))
def test_week_fold_is_overlap_weighted(
    rows: list[tuple[int, float]], n_days: int
) -> None:
    scale = 1000.0 * sum(cap for _o, cap in rows)
    assert _close(
        _max_offtake_week(rows, n_days), _expected_week_fold(rows, n_days), scale
    )


@settings(_HYPOTHESIS, max_examples=25)
@given(
    _WEEKS,
    st.floats(
        min_value=0.0,
        max_value=5.0,
        allow_nan=False,
        allow_infinity=False,
        allow_subnormal=False,
    ),
)
def test_week_fold_is_linear(rows: list[tuple[int, float]], k: float) -> None:
    scaled = [(o, c * k) for o, c in rows]
    scale = 1000.0 * k * sum(cap for _o, cap in rows)
    assert _close(_max_offtake_week(scaled, 7), k * _max_offtake_week(rows, 7), scale)


# ---------------------------------------------------------------------------
# end to end: analytic objectives with the compiled gtopt (LP, HiGHS)
# ---------------------------------------------------------------------------

_NEEDS_GTOPT = pytest.mark.skipif(
    gtopt_binary() is None, reason="compiled gtopt not available (set GTOPT_BIN)"
)


def _write_bundle(root: Path, kit: DbKit, days: int, csvs: dict[str, str]) -> Path:
    root.mkdir(parents=True, exist_ok=True)
    xml = root / "DBSEN_PRGDIARIO.xml"
    fx._native_fixture().to_xml(kit.reset_indexes(), xml)
    text = xml.read_text(encoding="utf-8").replace(
        "<name>Horizon</name>", f"<name>Mini_1H_{days}d</name>", 1
    )
    xml.write_text(text, encoding="utf-8")
    for name, body in csvs.items():
        (root / name).write_text(body, encoding="utf-8")
    return root


def _thermal(kit: DbKit, bus: int, name: str, pmax: float, price: float) -> None:
    fuel = kit.obj("Fuel", f"F_{name}")
    kit.sysprop("Fuel", fuel, "Price", price / 10.0)
    gen = kit.obj("Generator", name)
    for pname, val in (("Max Capacity", pmax), ("Units", 1.0), ("Heat Rate", 10.0)):
        kit.sysprop("Generator", gen, pname, val)
    kit.rel("Generator", gen, "Node", bus, coll_name="Nodes")
    kit.rel("Generator", gen, "Fuel", fuel, coll_name="Fuels")


def _merit_kit(load: float) -> tuple[DbKit, int]:
    kit = DbKit()
    kit.obj("Horizon", "Horizon")
    bus = kit.obj("Node", "B1")
    kit.sysprop("Node", bus, "Load", load)
    return kit, bus


def _convert_and_solve(
    tmp_path: Path, root: Path, days: int, **opts: Any
) -> tuple[float, Path, dict[str, Any]]:
    from plexos2gtopt.plexos2gtopt import (  # pylint: disable=import-outside-toplevel
        convert_plexos_bundle,
    )

    out = tmp_path / "out"
    options: dict[str, Any] = {
        "input_bundle": root,
        "output_dir": out,
        "output_file": out / "mini.json",
        "horizon_mode": "hourly",
        "horizon_days": days,
        "lp_relax": True,
        "run_check": False,
    }
    options.update(opts)
    assert convert_plexos_bundle(options) == 0
    binary = gtopt_binary()
    assert binary is not None
    cost = solve_cost(binary, out / "mini.json", out / "output")
    return cost, out / "output", json.loads((out / "mini.json").read_text())


@_NEEDS_GTOPT
def test_e2e_merit_order(tmp_path: Path) -> None:
    """250 MW × 24 h; G1 200 MW @20, G2 300 MW @40 → 144000, LMP 40."""
    pytest.importorskip("pandas")
    kit, bus = _merit_kit(250.0)
    _thermal(kit, bus, "G1", 200.0, 20.0)
    _thermal(kit, bus, "G2", 300.0, 40.0)
    root = _write_bundle(tmp_path / "bundle", kit, 1, {})
    cost, out, _ = _convert_and_solve(tmp_path, root, 1)
    assert cost == pytest.approx(144_000.0, rel=1e-6)
    # Any output_partition / format: the reader adds the scene / phase keys.
    frame = read_stream_pandas(out, "Bus/balance_dual")
    assert frame is not None
    keys = ("scene", "phase", "scenario", "stage", "block", "uid")
    values = frame.select_dtypes("number").drop(
        columns=[c for c in keys if c in frame], errors="ignore"
    )
    assert values.to_numpy() == pytest.approx(40.0, rel=1e-6)


@_NEEDS_GTOPT
@pytest.mark.parametrize(
    ("mode", "limits", "expected"),
    [
        ("daily", "native", 163_200.0),
        ("daily", "constraints", 163_200.0),
        ("legacy", "native", 144_000.0),
    ],
)
def test_e2e_binding_daily_fuel_cap(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
    mode: str,
    limits: str,
    expected: float,
) -> None:
    """100 MW × 48 h; G1 60 MW @20 on fuel F_G1 with a Day cap of 24000 GJ
    on day 1 and 0 on day 2 (10 GJ/MWh); G2 @40.

    daily:  day 1 G1 at 60 MW (1440 MWh), day 2 G1 off →
            1440·20 + 960·40 + 2400·40 = 163200.
    legacy: one 24000 GJ budget over 48 h (2400 MWh of G1) → 144000.
    """
    import plexos2gtopt.plexos2gtopt as conv  # pylint: disable=import-outside-toplevel

    kit, bus = _merit_kit(100.0)
    _thermal(kit, bus, "G1", 60.0, 20.0)
    _thermal(kit, bus, "G2", 300.0, 40.0)
    root = _write_bundle(tmp_path / "bundle", kit, 2, {})
    cache = tmp_path / "cache"
    cache.mkdir()
    _serve(
        monkeypatch,
        _fuel_tables(
            "FueMaxOffDay_G1",
            "F_G1",
            [1000.0] * 24 + [0.0] * 24,
            [[h] for h in range(1, 49)],
        ),
    )
    real = P.extract_case

    def _with_cache(b: PlexosBundle, **kw: Any) -> Any:
        b.accdb_cache_dir = cache
        return real(b, **kw)

    monkeypatch.setattr(conv, "extract_case", _with_cache)
    cost, _out, planning = _convert_and_solve(
        tmp_path, root, 2, plexos_fuel_day_caps=mode, fuel_day_limits=limits
    )
    names = {u["name"] for u in planning["system"].get("user_constraint_array", [])}
    fuels = {f["name"]: f for f in planning["system"]["fuel_array"]}
    daily = mode == "daily"
    assert ("FueMaxOffDay_G1" in names) == (daily and limits == "constraints")
    assert ("max_offtake_day" in fuels["F_G1"]) == (daily and limits == "native")
    assert cost == pytest.approx(expected, rel=1e-6)


@_NEEDS_GTOPT
def test_e2e_battery_arbitrage_asymmetric_efficiencies(tmp_path: Path) -> None:
    """Load 100 MW × 24 h.  G1 (200 MW @20) only in hours 1-12, G2 @40.
    Battery 50 MW / 600 MWh, charge 90 %, discharge 95 %, empty at start.

    Charge 50 MW × 12 h = 600 MWh from G1 → 540 MWh stored → 513 MWh
    delivered in hours 13-24.  Cost = 12·100·20 + 600·20 + (1200 − 513)·40
    = 24000 + 12000 + 27480 = 63480.  Hand value without self-discharge
    (``battery_self_discharge = plexos``).  The lithium default stores less:
    each hour drains ``k = 0.24 / 8760`` of the SoC, so the cost rises by the
    lost energy at 40 USD/MWh.
    """
    kit, bus = _merit_kit(100.0)
    _thermal(kit, bus, "G1", 200.0, 20.0)
    _thermal(kit, bus, "G2", 300.0, 40.0)
    bat = kit.obj("Battery", "BX")
    for pname, val in (
        ("Max Power", 50.0),
        ("Capacity", 600.0),
        ("Charge Efficiency", 90.0),
        ("Discharge Efficiency", 95.0),
    ):
        kit.sysprop("Battery", bat, pname, val)
    kit.rel("Battery", bat, "Node", bus, coll_name="Nodes")
    rating = "NAME,YEAR,MONTH,DAY,PERIOD,BAND,VALUE\n" + "".join(
        f"G1,2026,11,7,{h},1,{200 if h <= 12 else 0}\n" for h in range(1, 25)
    )
    soc = "NAME,YEAR,MONTH,DAY,PERIOD,VALUE\nBX,2026,11,7,1,0\n"
    root = _write_bundle(
        tmp_path / "bundle",
        kit,
        1,
        {"Gen_Rating.csv": rating, "BESS_IniValue.csv": soc},
    )
    cost, _out, _ = _convert_and_solve(
        tmp_path / "lossless", root, 1, battery_self_discharge="plexos"
    )
    assert cost == pytest.approx(63_480.0, rel=1e-6)
    k = LITHIUM_ANNUAL_STANDING_LOSS / 8760.0
    full = sum(45.0 * (1.0 - k) ** (12 - h) for h in range(1, 13))
    # discharged flat out: 12 h at d, or as early as 50 MW allows
    soc, delivered = full, 0.0
    for _ in range(12):
        soc *= 1.0 - k
        d = min(50.0, soc * 0.95)
        soc -= d / 0.95
        delivered += d
    cost, _out, _ = _convert_and_solve(tmp_path / "lithium", root, 1)
    assert delivered < 513.0
    assert cost == pytest.approx(36_000.0 + (1200.0 - delivered) * 40.0, rel=1e-6)


# ---------------------------------------------------------------------------
# fuel caps from the RES by default (--[no-]plexos-fuel-caps-from-res)
# ---------------------------------------------------------------------------


def _coal_records() -> list[pbl.FuelOfftakeConstraint]:
    """A Day and a Week cap on the mini bundle's ``Coal_A`` fuel."""
    return [
        pbl.FuelOfftakeConstraint(
            "FueMaxOffDay_Coal_A", "Coal_A", 24.0, 7000.0, 7000.0, (1000.0,) * 7
        ),
        pbl.FuelOfftakeConstraint(
            "FueMaxOffWeek_Coal_A", "Coal_A", 168.0, 5000.0, 5000.0, (5000.0 / 7,) * 7
        ),
    ]


def _convert_mini(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
    records: list[Any] | None,
    **opts: Any,
) -> dict[str, Any]:
    import plexos2gtopt.plexos2gtopt as conv  # pylint: disable=import-outside-toplevel

    if records is not None:
        real = P.extract_case

        def _with_res(b: PlexosBundle, **kw: Any) -> Any:
            # What the driver does when a RES is present.
            b.fuel_offtake_records = records
            return real(b, **kw)

        monkeypatch.setattr(conv, "extract_case", _with_res)
    root = tmp_path / "bundle"
    if not root.exists():
        fx.write_bundle(root)
    out = tmp_path / "out"
    options: dict[str, Any] = {
        "input_bundle": root,
        "output_dir": out,
        "output_file": out / "mini.json",
        "horizon_mode": "hourly",
        "horizon_days": 7,
        "lp_relax": True,
        "run_check": False,
    }
    options.update(opts)
    assert conv.convert_plexos_bundle(options) == 0
    planning: dict[str, Any] = json.loads((out / "mini.json").read_text())
    return planning


def _coal(planning: dict[str, Any]) -> dict[str, Any]:
    return next(f for f in planning["system"]["fuel_array"] if f["name"] == "Coal_A")


def _uc_names(planning: dict[str, Any]) -> set[str]:
    return {u["name"] for u in planning["system"].get("user_constraint_array", [])}


def test_fuel_caps_from_res_on_by_default(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    rows = _convert_mini(
        tmp_path / "rows", monkeypatch, _coal_records(), fuel_day_limits="constraints"
    )
    assert _coal(rows)["max_offtake"] == pytest.approx(5000.0)
    assert "FueMaxOffDay_Coal_A" in _uc_names(rows)
    assert "max_offtake_day" not in _coal(rows)

    # Default: the daily cap is a field of the fuel, the weekly one stays.
    planning = _convert_mini(tmp_path / "native", monkeypatch, _coal_records())
    assert _coal(planning)["max_offtake"] == pytest.approx(5000.0)
    assert "max_offtake_day" in _coal(planning)
    assert _coal(planning)["max_offtake_day_cost"] == pytest.approx(1000.0)
    assert "FueMaxOffDay_Coal_A" not in _uc_names(planning)


def test_fuel_caps_from_res_off(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    planning = _convert_mini(
        tmp_path, monkeypatch, _coal_records(), plexos_fuel_caps_from_res=False
    )
    # Weekly cap from Fuel_MaxOfftakeWeek.csv (700 TJ/week), no daily rows.
    assert _coal(planning)["max_offtake"] == pytest.approx(700_000.0)
    assert "FueMaxOffDay_Coal_A" not in _uc_names(planning)


def test_fuel_caps_without_res_logs_and_keeps_csv(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
    caplog: pytest.LogCaptureFixture,
) -> None:
    with caplog.at_level(logging.INFO, logger="plexos2gtopt.parsers"):
        planning = _convert_mini(tmp_path, monkeypatch, None)
    assert _coal(planning)["max_offtake"] == pytest.approx(700_000.0)
    assert "daily caps (FueMaxOffDay_*) unavailable" in caplog.text


def test_cli_fuel_caps_from_res_flag() -> None:
    assert make_parser().parse_args(["x"]).plexos_fuel_caps_from_res is True
    args = make_parser().parse_args(["x", "--no-plexos-fuel-caps-from-res"])
    assert args.plexos_fuel_caps_from_res is False


class _FakePopen:
    """``subprocess.Popen`` stand-in streaming a fixed ``t_data_0``."""

    def __init__(self, body: str) -> None:
        import io  # pylint: disable=import-outside-toplevel

        self.stdout = io.StringIO(body)
        self.returncode = 0

    def __enter__(self) -> _FakePopen:
        return self

    def __exit__(self, *_exc: object) -> None:
        return None


def test_read_caps_from_accdb_streams_only_cap_rows(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    tables = _fuel_tables("FueMaxOffDay_FX", "FX", [], [[h] for h in range(1, 25)])
    body = "key_id,period_id,value\n" + "".join(
        f"k,{h},10\nother,{h},999\n" for h in range(1, 25)
    )
    accdb = tmp_path / "r.accdb"
    accdb.write_text("x")
    monkeypatch.setattr(pbl, "_have_mdb_tools", lambda: True)
    monkeypatch.setattr(pbl, "_mdb_table", lambda _p, t: tables.get(t))
    monkeypatch.setattr(subprocess, "Popen", lambda *_a, **_k: _FakePopen(body))
    rec = _one(pbl.read_fuel_offtake_constraints_from_accdb(accdb) or [])
    assert rec.day_totals == pytest.approx((240.0,))
    monkeypatch.setattr(pbl, "_have_mdb_tools", lambda: False)
    assert pbl.read_fuel_offtake_constraints_from_accdb(accdb) is None


# ---------------------------------------------------------------------------
# ELTORO never drains; seepage has no traversal time
# ---------------------------------------------------------------------------


def _eltoro_kit(max_flow: float | None, penalty: float) -> DbKit:
    kit = DbKit()
    res = kit.obj("Storage", "ELTORO")
    kit.sysprop("Storage", res, "Max Volume", 100.0)
    kit.sysprop("Storage", res, "Initial Volume", 50.0)
    vert = kit.obj("Waterway", "Vert_ELTORO")
    if max_flow is not None:
        kit.sysprop("Waterway", vert, "Max Flow", max_flow)
    kit.sysprop("Waterway", vert, "Max Flow Penalty", penalty)
    return kit


@pytest.mark.parametrize(
    ("max_flow", "penalty"), [(None, 0.0), (500.0, -1.0), (0.0, 3.6), (None, 3.6)]
)
def test_eltoro_never_drains_by_default(
    tmp_path: Path, max_flow: float | None, penalty: float
) -> None:
    """ELTORO never spills, whatever the PLEXOS Vert_ELTORO Max Flow says."""
    assert "ELTORO" in P.DEFAULT_NEVER_DRAIN
    kit = _eltoro_kit(max_flow, penalty)
    spec = _one(P.extract_reservoirs(kit.db, bundle(tmp_path)))
    assert spec.never_drain is True
    entry = W.build_reservoir_array((spec,))[0]
    assert entry["spillway_capacity"] == 0.0
    assert "spillway_cost" not in entry
    assert "spill_junction" not in entry
    names = {w.name for w in P.extract_waterways(kit.db, bundle(tmp_path))}
    assert "Vert_ELTORO" not in names
    # No spill route on purpose: the reason of no_spill_by_design.csv.
    assert spec.no_spill_reason == P.NO_SPILL_BY_DESIGN["ELTORO"]
    assert "Lago Laja" in entry["no_spill_reason"]


def test_no_spill_by_design_table_drives_never_drain() -> None:
    """DEFAULT_NEVER_DRAIN is the CEN rows of the shared table."""
    assert frozenset(P.NO_SPILL_BY_DESIGN) == P.DEFAULT_NEVER_DRAIN
    assert P.NO_SPILL_BY_DESIGN["ELTORO"]


def test_hard_zero_cap_reservoir_has_no_reason(tmp_path: Path) -> None:
    """A data-driven never_drain (hard Max Flow 0) is not 'by design'."""
    spec = _one(P.extract_reservoirs(_hydro_kit(0.0, -1.0).db, bundle(tmp_path)))
    assert spec.never_drain is True
    assert spec.no_spill_reason == ""
    assert "no_spill_reason" not in W.build_reservoir_array((spec,))[0]


def test_seepage_never_gets_traversal_time() -> None:
    """PLEXOS Traversal Time is copied to waterways, never to seepage."""
    ways = (
        WaterwaySpec(
            object_id=1,
            name="Filt_Laja",
            storage_from="A",
            storage_to="B",
            travel_time=2.0,
        ),
        WaterwaySpec(
            object_id=2,
            name="filt_X",
            storage_from="A",
            storage_to="B",
            travel_time=1.0,
        ),
        WaterwaySpec(
            object_id=3,
            name="Post_Antuco",
            storage_from="A",
            storage_to="B",
            travel_time=1.5,
        ),
    )
    out = {w["name"]: w for w in W.build_waterway_array(ways)}
    assert "travel_time" not in out["Filt_Laja"]
    assert "travel_time" not in out["filt_X"]
    assert out["Post_Antuco"]["travel_time"] == pytest.approx(1.5)
    assert out["Post_Antuco"]["travel_mode"] == "lag"
