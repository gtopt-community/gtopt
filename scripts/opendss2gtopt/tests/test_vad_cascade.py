# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for opendss2gtopt.vad_cascade (multi-year VAD, lateral pruning)."""

from __future__ import annotations

import copy
import json
from pathlib import Path
from typing import Any

import pytest

from opendss2gtopt import vad_cascade as vc


def _peak_case() -> dict[str, Any]:
    """Radial feeder s - a - b - c with a lateral a - l1 - l2 (24 blocks)."""
    hours = [1.0 + 0.5 * (h % 12 == 0) for h in range(24)]
    return {
        "options": {"model_options": {"network_model": "lindistflow"}},
        "simulation": {
            "annual_discount_rate": 0.06,
            "block_array": [{"uid": i + 1, "duration": 1.0} for i in range(24)],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 24}],
        },
        "system": {
            "name": "t",
            "bus_array": [
                {"uid": i + 1, "name": n, "shunt_q": 0.01 if n == "l2" else 0.0}
                for i, n in enumerate(("s", "a", "b", "c", "l1", "l2"))
            ],
            "generator_array": [{"uid": 1, "name": "src", "bus": "s"}],
            "demand_array": [
                {"uid": 1, "name": "dc", "bus": "c", "lmax": [[10 * v for v in hours]]},
                {
                    "uid": 2,
                    "name": "dl",
                    "bus": "l2",
                    "lmax": [[0.1 * v for v in hours]],
                },
                {"uid": 3, "name": "dk", "bus": "b", "lmax": 2.0},
            ],
            "line_array": [
                {"uid": 1, "name": "sa", "bus_a": "s", "bus_b": "a"},
                {"uid": 2, "name": "ab", "bus_a": "a", "bus_b": "b"},
                {"uid": 3, "name": "bc", "bus_a": "c", "bus_b": "b"},
                {"uid": 4, "name": "al1", "bus_a": "a", "bus_b": "l1"},
                {"uid": 5, "name": "l1l2", "bus_a": "l1", "bus_b": "l2"},
                {
                    "uid": 6,
                    "name": "l1l2_x2",
                    "bus_a": "l1",
                    "bus_b": "l2",
                    "expcap": 1,
                },
                {"uid": 7, "name": "bc_x2", "bus_a": "b", "bus_b": "c", "expcap": 1},
            ],
            "capacitor_array": [{"uid": 1, "name": "cap", "bus": "l2"}],
            "battery_array": [{"uid": 1, "name": "bess", "bus": "l1"}],
            "generator_profile_array": [
                {"uid": 1, "generator": "src", "profile": [[hours]]}
            ],
        },
    }


def test_expand_years_phases_and_growth() -> None:
    pl = vc.expand_years(_peak_case(), years=3, growth_rate=0.1, blocks_per_day=6)
    sim = pl["simulation"]
    assert len(sim["block_array"]) == 3 * 2 * 6
    assert [p["count_stage"] for p in sim["phase_array"]] == [2, 2, 2]
    assert sim["phase_array"][2]["first_stage"] == 4
    # block duration = day weight x 24 / blocks per day
    assert sim["block_array"][0]["duration"] == pytest.approx(30.0 * 4)
    hours = sum(b["duration"] for b in sim["block_array"])
    assert hours == pytest.approx(3 * 8760.0)
    dem = pl["system"]["demand_array"][0]["lmax"]
    assert len(dem) == 6 and len(dem[0]) == 6
    # year 3 peak day = 1.1^2 x year 1 peak day
    assert dem[4][0] == pytest.approx(dem[0][0] * 1.21)
    # normal day: load 0.75 and flattened
    assert max(dem[1]) < max(dem[0])
    # scalar lmax becomes a per-stage row
    scalar = json.loads(json.dumps(pl["system"]["demand_array"][2]["lmax"]))
    assert scalar[1] == [pytest.approx(1.5)] * 6
    assert len(pl["system"]["generator_profile_array"][0]["profile"][0]) == 6


def test_expand_years_discount_factor_is_per_year() -> None:
    pl = vc.expand_years(_peak_case(), years=2)
    rate = 0.06
    t0 = 0.0
    for st in pl["simulation"]["stage_array"]:
        y = int(st["name"][1]) - 1
        eff = (1 + rate) ** (-t0 / 8760.0) * st.get("discount_factor", 1.0)
        assert eff == pytest.approx((1 + rate) ** -y)
        t0 += sum(
            b["duration"]
            for b in pl["simulation"]["block_array"][
                st["first_block"] : st["first_block"] + st["count_block"]
            ]
        )


def test_expand_years_monolithic_has_no_phases() -> None:
    case = _peak_case()
    case["simulation"]["phase_array"] = [{"uid": 1}]
    pl = vc.expand_years(case, years=2, phases=False)
    assert "phase_array" not in pl["simulation"]


@pytest.mark.parametrize(
    ("kwargs", "msg"),
    [
        ({"years": 0}, "years"),
        ({"days": (("d", 300.0, 1.0, 0.0),)}, "365"),
        ({"blocks_per_day": 7}, "split"),
    ],
)
def test_expand_years_rejects(kwargs: dict[str, Any], msg: str) -> None:
    with pytest.raises(ValueError, match=msg):
        vc.expand_years(_peak_case(), **kwargs)


def test_expand_years_needs_one_stage() -> None:
    case = _peak_case()
    case["simulation"]["stage_array"].append({"uid": 2})
    with pytest.raises(ValueError, match="one-stage"):
        vc.expand_years(case)


def test_prune_laterals_moves_elements_and_keeps_uids() -> None:
    pl = _peak_case()
    merged = vc.prune_laterals(pl, 0.05)
    s = pl["system"]
    # l1 hangs from the source's neighbour a: its load share is < 5 %
    assert merged == {"l1": "a", "l2": "a"}
    assert {b["name"] for b in s["bus_array"]} == {"s", "a", "b", "c"}
    assert [ln["uid"] for ln in s["line_array"]] == [1, 2, 3, 7]
    assert s["demand_array"][1]["bus"] == "a"
    assert s["capacitor_array"][0]["bus"] == "a"
    assert s["battery_array"][0]["bus"] == "a"
    assert next(b for b in s["bus_array"] if b["name"] == "a")["shunt_q"] == 0.01


def test_prune_laterals_zero_keeps_everything() -> None:
    pl = _peak_case()
    before = copy.deepcopy(pl["system"])
    assert not vc.prune_laterals(pl, 0.0)
    assert pl["system"] == before


def test_prune_laterals_keeps_source_neighbours() -> None:
    pl = _peak_case()
    merged = vc.prune_laterals(pl, 1.0)
    names = {b["name"] for b in pl["system"]["bus_array"]}
    assert {"s", "a"} <= names
    assert "c" not in names and merged["c"] == "a"


def test_prune_laterals_rejects() -> None:
    with pytest.raises(ValueError, match="keep_fraction"):
        vc.prune_laterals(_peak_case(), 1.5)
    case = _peak_case()
    case["system"]["generator_array"] = []
    with pytest.raises(ValueError, match="source"):
        vc.prune_laterals(case, 0.1)


def test_cascade_options_presets() -> None:
    co = vc.cascade_options("three", max_iterations=10)
    levels = co["level_array"]
    assert [lv["name"] for lv in levels] == ["transport_lp", "ldf_lossless_lp", "mip"]
    assert "transition" not in levels[0]
    assert levels[2]["transition"] == {"inherit_optimality_cuts": -1}
    assert co["sddp_options"]["max_iterations"] == 30
    # cumulative level options: every option a coarser level changed is
    # restated by the levels after it
    changed = set(levels[0]["model_options"]) | set(levels[1]["model_options"])
    assert changed <= set(levels[2]["model_options"])
    assert levels[2]["model_options"]["line_losses_mode"] == "adaptive"
    red = vc.cascade_options("reduced-mip", reduced_file="r.json")
    assert red["level_array"][0]["system_file"] == "r.json"
    with pytest.raises(ValueError, match="reduced"):
        vc.cascade_options("reduced-mip")
    with pytest.raises(ValueError, match="unknown"):
        vc.cascade_options("nope")


@pytest.mark.parametrize("preset", sorted(vc.CASCADE_PRESETS))
@pytest.mark.parametrize("case_lossless", [False, True])
def test_cascade_levels_state_lossless(preset: str, case_lossless: bool) -> None:
    """Levels inherit model_options cumulatively: each states lossless.

    The lossless relaxation levels (``line_losses_mode = none``) are
    lossless; the levels that keep the line losses follow the case.
    """
    levels = vc.cascade_options(preset, reduced_file="r.json", lossless=case_lossless)[
        "level_array"
    ]
    for lv in levels:
        mo = lv["model_options"]
        relaxation = mo["line_losses_mode"] == "none"
        assert mo["lossless"] is (True if relaxation else case_lossless), lv["name"]
    assert levels[-1]["model_options"]["lossless"] is case_lossless
    default = vc.cascade_options(preset, reduced_file="r.json")["level_array"]
    assert default[-1]["model_options"]["lossless"] is False


def test_main_cascade_follows_case_lossless(tmp_path: Path) -> None:
    src = tmp_path / "peak.json"
    case = _peak_case()
    case["options"]["model_options"]["lossless"] = True
    src.write_text(json.dumps(case), encoding="utf-8")
    out = tmp_path / "case.json"
    assert vc.main([str(src), "-o", str(out), "--cascade", "three"]) == 0
    pl = json.loads(out.read_text(encoding="utf-8"))
    levels = pl["options"]["cascade_options"]["level_array"]
    assert [lv["model_options"]["lossless"] for lv in levels] == [True, True, True]


def test_sddp_options() -> None:
    so = vc.sddp_options(7, 1e-2)
    assert so["max_iterations"] == 7 and so["integer_cuts_mode"] == "strengthened"


@pytest.mark.parametrize("method", ["monolithic", "sddp", "cascade"])
def test_main_writes_case(tmp_path: Path, method: str) -> None:
    src = tmp_path / "peak.json"
    src.write_text(json.dumps(_peak_case()), encoding="utf-8")
    out = tmp_path / "case.json"
    argv = [str(src), "-o", str(out), "--years", "2", "--method", method]
    if method == "cascade":
        argv += ["--cascade", "reduced-mip", "--keep-fraction", "0.05"]
    assert vc.main(argv) == 0
    pl = json.loads(out.read_text(encoding="utf-8"))
    if method == "monolithic":
        assert "phase_array" not in pl["simulation"]
        assert "method" not in pl["options"]
        return
    assert pl["options"]["method"] == method
    assert len(pl["simulation"]["phase_array"]) == 2
    if method == "cascade":
        red = Path(pl["options"]["cascade_options"]["level_array"][0]["system_file"])
        assert red.is_file()
        reduced = json.loads(red.read_text(encoding="utf-8"))
        assert len(reduced["system"]["bus_array"]) == 4


def test_main_cascade_without_reduction(tmp_path: Path) -> None:
    src = tmp_path / "peak.json"
    src.write_text(json.dumps(_peak_case()), encoding="utf-8")
    out = tmp_path / "case.json"
    assert vc.main([str(src), "-o", str(out), "--cascade", "lp-mip"]) == 0
    assert not (tmp_path / "case_reduced.json").exists()
