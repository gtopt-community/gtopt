"""Tests for tools/check_hydro_head_map.py (no gtopt binary needed).

Run:  cd tools && python -m pytest test_check_hydro_head_map.py -q
"""

from __future__ import annotations

import json
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import check_hydro_head_map as chm  # pylint: disable=wrong-import-position


def _case() -> dict:
    return json.loads(chm.CASE.read_text(encoding="utf-8"))


def test_segments_reproduce_the_table() -> None:
    """The RPF segments of the concave table are exact at every point."""
    points = _case()["system"]["operating_map_array"][0]["points"]
    segs = chm._segments(points)  # pylint: disable=protected-access
    assert len(segs) == len(points) - 1
    for v, pf in points:
        val = min(s["constant"] + s["slope"] * (v - s["volume"]) for s in segs)
        assert val == pytest.approx(pf)
    slopes = [s["slope"] for s in segs]
    assert slopes == sorted(slopes, reverse=True)  # concave


def test_case_turbine_factor_is_the_curve_at_eini() -> None:
    """RPF parity needs the turbine production_factor = pf(eini)."""
    system = _case()["system"]
    eini = system["reservoir_array"][0]["eini"]
    segs = chm._segments(  # pylint: disable=protected-access
        system["operating_map_array"][0]["points"]
    )
    pf = min(s["constant"] + s["slope"] * (eini - s["volume"]) for s in segs)
    assert system["turbine_array"][0]["production_factor"] == pytest.approx(pf)


def test_variants() -> None:
    """Five variants; the RPF ones drop the map and set the mode."""
    v = chm.variants(_case())
    assert set(v) == {
        "map_taylor",
        "rpf_taylor",
        "map_iterative",
        "rpf_iterative",
        "map_fixed",
    }
    assert v["map_iterative"]["system"]["operating_map_array"][0]["formulation"] == (
        "iterative"
    )
    fixed_axis = v["map_fixed"]["system"]["operating_map_array"][0]["axes"][0]
    assert fixed_axis["reference"] == pytest.approx(20.0)
    rpf = v["rpf_taylor"]
    assert "operating_map_array" not in rpf["system"]
    assert rpf["options"]["model_options"]["production_factor_mode"] == "taylor"
    assert rpf["system"]["reservoir_production_factor_array"][0]["turbine"] == "tur1"


def test_repeat_phases() -> None:
    """--phases repeats the stages and the demand rows."""
    big = chm._repeat_phases(_case(), 9)  # pylint: disable=protected-access
    sim = big["simulation"]
    assert len(sim["phase_array"]) == 9
    assert len(sim["stage_array"]) == 9
    assert len(sim["block_array"]) == 9 * 6
    assert sim["stage_array"][8]["first_block"] == 48
    assert len(big["system"]["demand_array"][0]["lmax"]) == 9


def _results(**over: tuple[float, bool, list[float]]) -> dict:
    base = {
        "map_taylor": (100.0, True, [12.0, 8.0, 0.0]),
        "rpf_taylor": (100.0, True, [12.0, 8.0, 0.0]),
        "map_iterative": (101.0, True, [10.0, 6.0, 0.0]),
        "rpf_iterative": (101.0, True, [10.0, 6.0, 0.0]),
        "map_fixed": (102.0, True, [9.0, 5.0, 0.0]),
    }
    base.update(over)
    return base


def test_check_pass_and_failures() -> None:
    """The relations of the checker."""
    assert not chm.check(_results())
    errs = chm.check(_results(rpf_taylor=(99.0, True, [12.0, 8.0, 0.0])))
    assert any("taylor: objective" in e for e in errs)
    errs = chm.check(_results(rpf_iterative=(101.0, True, [10.0, 7.0, 0.0])))
    assert any("iterative: end volumes" in e for e in errs)
    errs = chm.check(_results(map_fixed=(102.0, False, [9.0, 5.0, 0.0])))
    assert errs == ["map_fixed: not optimal"]
    # Less water held under taylor is a different operating point, not an error.
    assert not chm.check(
        _results(
            map_taylor=(100.0, True, [9.0, 5.0, 0.0]),
            rpf_taylor=(100.0, True, [9.0, 5.0, 0.0]),
        )
    )


def test_ratio_errors(tmp_path: Path) -> None:
    """The reported ratio must be the curve at the reported volume."""
    points = _case()["system"]["operating_map_array"][0]["points"]
    assert chm.curve(points, 40.0) == pytest.approx(1.4)
    omap = tmp_path / "OperatingMap"
    omap.mkdir()
    assert "no OperatingMap" in chm.ratio_errors(tmp_path, points, "m")[0]
    header = '"scenario","stage","block","uid","value","phase"\n'
    (omap / "state_1_sol_s0.csv").write_text(
        header + "1,1,1,1,40.0,1\n", encoding="utf-8"
    )
    # Block 2 has no state row: an empty reservoir (zeros are not written).
    ratio = omap / "ratio_1_sol_s0.csv"
    ratio.write_text(header + "1,1,1,1,1.4,1\n1,1,2,1,1.0,1\n", encoding="utf-8")
    assert not chm.ratio_errors(tmp_path, points, "m")
    ratio.write_text(header + "1,1,1,1,1.4,1\n1,1,2,1,1.1,1\n", encoding="utf-8")
    errs = chm.ratio_errors(tmp_path, points, "m")
    assert len(errs) == 1
    assert "1.100000 != curve 1.000000" in errs[0]


def test_main_reports_a_missing_binary(tmp_path: Path) -> None:
    """A gtopt that cannot run is an input error (2)."""
    rc = chm.main(["--gtopt", str(tmp_path / "no-gtopt"), "--work-dir", str(tmp_path)])
    assert rc == 2


def test_readers(tmp_path: Path) -> None:
    """solution.csv and the long-form efin_sol.csv readers."""
    (tmp_path / "Reservoir").mkdir()
    (tmp_path / "solution.csv").write_text(
        "scene,phase,status,obj_value\n0,1,0,10.5\n0,2,0,4.5\n", encoding="utf-8"
    )
    (tmp_path / "Reservoir" / "efin_sol.csv").write_text(
        '"scenario","stage","block","uid","value","phase"\n'
        "1,2,,1,7.0,2\n1,1,,1,9.0,1\n1,1,,2,3.0,1\n",
        encoding="utf-8",
    )
    assert chm.objective(tmp_path) == (pytest.approx(15.0), True)
    assert chm.end_volumes(tmp_path) == [9.0, 7.0]


def test_end_volumes_per_scene_layout(tmp_path: Path) -> None:
    """An SDDP run writes efin_sol_s<k>[_p<j>].csv: every file is read."""
    (tmp_path / "Reservoir").mkdir()
    header = '"scenario","stage","block","uid","value","phase"\n'
    (tmp_path / "Reservoir" / "efin_sol_s0_p0.csv").write_text(
        header + "1,1,0,1,9.0,1\n", encoding="utf-8"
    )
    (tmp_path / "Reservoir" / "efin_sol_s0_p1.csv").write_text(
        header + "1,2,0,1,7.0,2\n", encoding="utf-8"
    )
    assert chm.end_volumes(tmp_path) == [9.0, 7.0]


def test_end_volumes_missing(tmp_path: Path) -> None:
    """No efin_sol file at all is an error naming the directory."""
    (tmp_path / "Reservoir").mkdir()
    with pytest.raises(FileNotFoundError, match="efin_sol"):
        chm.end_volumes(tmp_path)
