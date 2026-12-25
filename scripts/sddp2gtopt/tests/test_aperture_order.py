# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Per-phase aperture order of SDDP block cases (``--aperture-order``).

``wettest`` (default) sorts each phase's ``Phase.apertures`` by the
stage's inflow energy, wettest first, as ``plp2gtopt`` does, so gtopt's
``num_apertures = N`` keeps the N wettest hydrologies.  Synthetic data
only (the ``sddp_block_case`` fixture and hand-made cascades).
"""

from __future__ import annotations

import dataclasses
import json
from pathlib import Path

import pytest

from sddp2gtopt.main import make_parser
from sddp2gtopt.sddp2gtopt import convert_sddp_case
from sddp2gtopt.sddp_case import SddpBlockCase, SddpHydro, load_sddp_block_case
from sddp2gtopt.sddp_case_writer import (
    APERTURE_ORDERS,
    DEFAULT_APERTURE_ORDER,
    _phase_apertures,
    _phase_wetness,
    _stratified_apertures,
    build_sddp_planning,
)

CASE = Path(__file__).parent / "data" / "sddp_block_case"


@pytest.fixture(name="case")
def fixture_case() -> SddpBlockCase:
    return load_sddp_block_case(CASE)


def _hydro(code: int, station: int, fp: float, downstream: int | None) -> SddpHydro:
    return SddpHydro(
        code=code,
        name=f"h{code}",
        station=station,
        downstream=downstream,
        spill_to=None,
        active=[True, True],
        pot=[10.0, 10.0],
        pmax=[[10.0, 10.0], [10.0, 10.0]],
        fp=[fp, fp],
        qmax=[0.0, 0.0],
    )


def _cascade(
    case: SddpBlockCase, inflows: dict[int, list[list[float]]]
) -> SddpBlockCase:
    """Upstream plant 1 (fp 1, station 11) → plant 2 (fp 2, station 12).

    Cumulative production factor: plant 1 = 3, plant 2 = 2 MW/(m3/s).
    """
    nscn = len(next(iter(inflows.values())))
    return dataclasses.replace(
        case,
        hydros=[_hydro(1, 11, 1.0, 2), _hydro(2, 12, 2.0, None)],
        inflows=inflows,
        scenarios=list(range(1, nscn + 1)),
        hydro_years=[2000 + i for i in range(nscn)],
        hydro_bypass={},
    )


_GEN = {1: "g1", 2: "g2"}


# ─────────────────────────── energy ranking ───────────────────────────


def test_energy_not_volume(case: SddpBlockCase) -> None:
    # s1: 10 m3/s upstream → 10 × 3 = 30 MW; s2: 14 m3/s downstream
    # → 14 × 2 = 28 MW (more water, less energy); s3: dry.
    syn = _cascade(
        case,
        {
            11: [[10.0, 10.0], [0.0, 0.0], [0.0, 0.0]],
            12: [[0.0, 0.0], [14.0, 14.0], [0.0, 0.0]],
        },
    )
    hours = sum(syn.stages[0].durations)
    wet = _phase_wetness(syn, _GEN, 0)
    assert wet[1] == pytest.approx(30.0 * hours)  # MWh
    assert wet[2] == pytest.approx(28.0 * hours)
    assert wet[3] == pytest.approx(0.0)
    assert _phase_apertures(syn, _GEN, 0, "wettest") == [1, 2, 3]


def test_volume_fallback_without_factors(case: SddpBlockCase) -> None:
    syn = _cascade(
        case,
        {
            11: [[10.0, 10.0], [0.0, 0.0], [0.0, 0.0]],
            12: [[0.0, 0.0], [14.0, 14.0], [1.0, 1.0]],
        },
    )
    hours = sum(syn.stages[0].durations)
    # No emitted turbine → no production factor → inflow volume [m3/s·h].
    wet = _phase_wetness(syn, {}, 0)
    assert wet == {
        1: pytest.approx(10.0 * hours),
        2: pytest.approx(14.0 * hours),
        3: pytest.approx(1.0 * hours),
    }
    assert _phase_apertures(syn, {}, 0, "wettest") == [2, 1, 3]


def test_ties_break_on_uid(case: SddpBlockCase) -> None:
    # Scenarios 1, 3 and 4 carry the same energy (3 × 4 = 2 × 6 = 12 MW).
    syn = _cascade(
        case,
        {
            11: [[4.0, 0.0], [0.0, 0.0], [0.0, 0.0], [4.0, 0.0], [9.0, 0.0]],
            12: [[0.0, 0.0], [1.0, 0.0], [6.0, 0.0], [0.0, 0.0], [0.0, 0.0]],
        },
    )
    first = _phase_apertures(syn, _GEN, 0, "wettest")
    assert first == [5, 1, 3, 4, 2]
    # Deterministic: same input, same order; all equal → uid order.
    assert _phase_apertures(syn, _GEN, 0, "wettest") == first
    assert _phase_apertures(syn, _GEN, 1, "wettest") == [1, 2, 3, 4, 5]


def test_fixture_wettest_first_every_phase(case: SddpBlockCase) -> None:
    planning, _ = build_sddp_planning(case, name="t")
    phases = planning["simulation"]["phase_array"]
    assert phases
    hydro_gen = {
        h.code: "x" for h in case.hydros if h.bus is not None and max(h.pot) > 0
    }
    for k, phase in enumerate(phases):
        aps = phase["apertures"]
        assert sorted(aps) == [1, 2, 3]
        wet = _phase_wetness(case, hydro_gen, k)
        values = [wet[u] for u in aps]
        assert values == sorted(values, reverse=True)
        assert wet[aps[0]] == max(wet.values())


# ─────────────────────────── option ───────────────────────────────────


def test_default_is_wettest() -> None:
    assert DEFAULT_APERTURE_ORDER == "wettest"
    assert APERTURE_ORDERS == ("wettest", "stratified", "uid")
    assert make_parser().parse_args(["x"]).aperture_order == "wettest"
    args = make_parser().parse_args(["x", "--aperture-order", "uid"])
    assert args.aperture_order == "uid"


def test_option_turns_sorting_off(case: SddpBlockCase) -> None:
    planning, _ = build_sddp_planning(case, name="t", aperture_order="uid")
    assert all("apertures" not in p for p in planning["simulation"]["phase_array"])
    # aperture_array keeps the scenario (uid) order.
    sim = planning["simulation"]
    assert [a["uid"] for a in sim["aperture_array"]] == [1, 2, 3]

    planning, _ = build_sddp_planning(case, name="t", aperture_order="stratified")
    for k, phase in enumerate(planning["simulation"]["phase_array"]):
        assert phase["apertures"] == _stratified_apertures(case, k)

    with pytest.raises(ValueError, match="aperture_order"):
        build_sddp_planning(case, name="t", aperture_order="driest")


def test_single_scenario_writes_no_list(case: SddpBlockCase) -> None:
    syn = _cascade(case, {11: [[1.0, 1.0]], 12: [[1.0, 1.0]]})
    assert _phase_apertures(syn, _GEN, 0, "wettest") is None
    assert _phase_apertures(syn, _GEN, 0, "stratified") is None


@pytest.mark.parametrize("order", ["wettest", "uid"])
def test_convert_passes_option(tmp_path: Path, order: str) -> None:
    out = tmp_path / "out"
    case_json = out / "case.json"
    convert_sddp_case(
        {
            "input_dir": CASE,
            "output_dir": out,
            "output_file": case_json,
            "aperture_order": order,
        }
    )
    planning = json.loads(case_json.read_text(encoding="utf-8"))
    sim = planning["simulation"]
    assert all(("apertures" in p) == (order == "wettest") for p in sim["phase_array"])
    # gtopt ranks the lists itself (``sddp_options.aperture_order = auto``,
    # the default for every case); the converter never writes the option,
    # so its output still loads in gtopt 1.4.0.
    assert "aperture_order" not in planning["options"].get("sddp_options", {})
