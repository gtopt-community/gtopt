# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Liu et al. (2023) IEGS-6-7 coupled power-gas system vs its published
dispatch objectives (arXiv:2312.16712, Tables V-IX).

``cases/gas_liu_iegs_6b7n/make_case.py`` holds the transcribed data, the
13 published points and an independent scipy/HiGHS LP of the paper's
dispatch:

* unit tier (no gtopt): the reference LP reproduces every published
  objective within 0.05 $ (the paper prints one decimal), the published
  A1 dispatch (G1/G2/G3 220/100/32 MW, wells 4924/6000 Sm3/h), and the
  committed JSON / expected values are current;
* small e2e tier (gtopt, the CI default solver): every published point
  within 0.05 $ of the published objective and 1e-6 relative of the
  reference LP;
* larger integration tier: CTest ``e2e_gas_liu_iegs_6b7n`` (point A1,
  HiGHS goldens).
"""

from __future__ import annotations

import csv
import importlib.util
import json
import os
import subprocess
import sys
from pathlib import Path
from types import ModuleType

import pytest
from gtopt_shared import output_reader

CASE = Path(__file__).resolve().parents[3] / "cases" / "gas_liu_iegs_6b7n"
GTOPT_BIN = os.environ.get("GTOPT_BIN", "")
needs_gtopt = pytest.mark.skipif(
    not GTOPT_BIN or not Path(GTOPT_BIN).is_file(),
    reason="set GTOPT_BIN to a gtopt build with the gas elements",
)

#: The paper prints objectives to 0.1 $.
PUBLISHED_TOL = 0.05


def _make_case() -> ModuleType:
    name = "gas_liu_iegs_make_case"
    spec = importlib.util.spec_from_file_location(name, CASE / "make_case.py")
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


MC = _make_case()
EXPECTED = json.loads((CASE / "expected.json").read_text(encoding="utf-8"))


@pytest.mark.parametrize("point", sorted(MC.POINTS))
def test_reference_lp_reproduces_published(point: str) -> None:
    ref = MC.reference_lp(MC.POINTS[point])
    assert ref["objective"] == pytest.approx(
        MC.POINTS[point].published, abs=PUBLISHED_TOL
    )


def test_reference_lp_a1_dispatch() -> None:
    ref = MC.reference_lp(MC.POINTS["A1"])
    assert list(ref["generation"].values()) == pytest.approx([220, 100, 32])
    assert list(ref["wells"].values()) == pytest.approx([4924, 6000])
    assert sum(ref["power_shed"].values()) == pytest.approx(0, abs=1e-9)


def test_committed_files_are_current() -> None:
    on_disk = json.loads((CASE / "gas_liu_iegs_6b7n.json").read_text(encoding="utf-8"))
    assert on_disk == json.loads(json.dumps(MC.planning("A1")))
    assert set(EXPECTED) == set(MC.POINTS)
    for name, exp in EXPECTED.items():
        assert exp["published"] == MC.POINTS[name].published


def test_units_and_corrections() -> None:
    sys_ = MC.planning("A1")["system"]
    # gas loads at nodes 1 / 2 / 3 (the corrected placement)
    assert [d["gas_node"] for d in sys_["gas_demand_array"]] == ["N1", "N2", "N3"]
    pipe = sys_["gas_pipe_array"][0]
    assert pipe["weymouth_k"] == pytest.approx(1e6 / 50.6**2)
    # pi_2 <= 2 pi_4 on squared pressure = ratio sqrt(2) on pressure
    assert sys_["gas_compressor_array"][0]["max_ratio"] == pytest.approx(2**0.5)
    assert {t["heat_rate"] for t in sys_["gas_turbine_array"]} == {0.04, 0.05}


def _solve(planning: dict, workdir: Path) -> tuple[float, Path]:
    workdir.mkdir(parents=True, exist_ok=True)
    (workdir / "planning.json").write_text(json.dumps(planning), encoding="utf-8")
    proc = subprocess.run(
        ["bash", "-c", f'ulimit -c unlimited; exec "{GTOPT_BIN}" planning.json'],
        cwd=workdir,
        capture_output=True,
        text=True,
        timeout=600,
        check=False,
    )
    assert proc.returncode == 0, proc.stderr[-2000:]
    out = workdir / "output"
    with (out / "solution.csv").open(encoding="utf-8") as fh:
        row = next(csv.DictReader(fh))
    assert row["status_name"] == "optimal", row
    return float(row["obj_value"]), out


@needs_gtopt
@pytest.mark.parametrize("point", sorted(MC.POINTS))
def test_gtopt_reproduces_published_point(point: str, tmp_path: Path) -> None:
    obj, out = _solve(MC.planning(point), tmp_path)
    assert obj == pytest.approx(MC.POINTS[point].published, abs=PUBLISHED_TOL)
    ref = EXPECTED[point]["reference"]
    assert obj == pytest.approx(ref["objective"], rel=1e-6)
    gen = output_reader.read_stream_pandas(out, "Generator/generation_sol")
    assert gen is not None
    got = dict(zip(gen["uid"], gen["value"], strict=True))
    # G1's output is unique at every point (it alone carries a cost).
    assert got[1] == pytest.approx(ref["generation"]["G1"], abs=1e-4)
