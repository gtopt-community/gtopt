# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""De Wolf & Smeers (2000) Belgian gas network vs its published results.

Cases ``cases/gas_dewolf_belgium{,_fixed,_lng}`` (built by
``cases/gas_dewolf_belgium/make_case.py``):

* unit tier (no gtopt): the pipe constants reproduce the published
  pressures of Bakhouya & De Wolf (2008) Table 3 from the flows of
  Table 2; the supplies of Table 3 give exactly the flows of Table 2;
  the merit-order bound equals the published optimum 89.08584
  (MINLPLib / GAMS ``gastrans``); the committed JSON files are current;
* small e2e tier (gtopt, the CI default solver): objective 89.08584
  (1e-7 relative), the fixed-supply flows (Table 2, 1e-3 Mm3/d), the
  pressures (exact Weymouth of the published flows, 2e-3 bar; published
  table, see ``PUBLISHED_TOL``) and the compression ratios;
* the LNG variants (Zeebrugge as an ``LngTerminal`` feeding its gas
  node) need ``LngTerminal.gas_node`` (feat/lng-terminal-gas-node): they
  skip while the gtopt binary rejects that field.

The larger integration tier is the CTest registration of the same
cases (``add_e2e_case``, HiGHS goldens).
"""

from __future__ import annotations

import csv
import importlib.util
import json
import os
import subprocess
from pathlib import Path
from types import ModuleType
from typing import Any

import pytest

from gtopt_shared import output_reader

REPO = Path(__file__).resolve().parents[3]
CASES = REPO / "cases"
GTOPT_BIN = os.environ.get("GTOPT_BIN", "")
needs_gtopt = pytest.mark.skipif(
    not GTOPT_BIN or not Path(GTOPT_BIN).is_file(),
    reason="set GTOPT_BIN to a gtopt build with the gas elements",
)

#: km3/h per Mm3/d.
Q = 1000.0 / 24.0

#: Published pressures [bar] that the De Wolf & Smeers pipe data do not
#: reproduce to the 0.06 bar of the other nodes: the two compressor
#: discharges and Liege.  Back-computed from Table 3, the published
#: solution implies a constant 17-18 % larger on the merged
#: Berneau-Liege and Liege-Warnand arcs (890 + 395 mm in parallel) and
#: 0.9 % smaller on Wanze-Sinsin-Arlon than the paper's own formula;
#: the deviation is in the source tables, not in the model.
PUBLISHED_TOL = {"Berneau_out": 0.35, "Sinsin_out": 0.22, "Liege": 0.11}
PUBLISHED_TOL_DEFAULT = 0.06


def _make_case() -> ModuleType:
    path = CASES / "gas_dewolf_belgium" / "make_case.py"
    spec = importlib.util.spec_from_file_location("gas_dewolf_make_case", path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


MC = _make_case()


def _expected() -> dict[str, Any]:
    path = CASES / "gas_dewolf_belgium" / "expected.json"
    return json.loads(path.read_text(encoding="utf-8"))


# ---------------------------------------------------------------- unit tier


def test_merit_order_equals_published_optimum() -> None:
    bound, supply = MC.merit_order_bound()
    assert bound == pytest.approx(MC.PUBLISHED_OBJECTIVE, abs=1e-9)
    assert supply["Voeren"] == pytest.approx(22.012)
    assert supply["Peronnes"] == pytest.approx(0.96)
    assert supply["Anderlues"] == pytest.approx(1.2)


def test_table3_supplies_give_table2_flows() -> None:
    flows = MC.tree_flows(MC._injection(True))  # pylint: disable=protected-access
    assert set(flows) == set(MC.PUBLISHED_FLOWS)
    for arc, f in MC.PUBLISHED_FLOWS.items():
        assert flows[arc] == pytest.approx(f, abs=1e-9), arc


def test_pipe_constants_reproduce_published_pressures() -> None:
    exact = MC.exact_pressures()
    for node, p in MC.PUBLISHED_PRESSURES.items():
        tol = PUBLISHED_TOL.get(node, PUBLISHED_TOL_DEFAULT)
        assert exact[node] == pytest.approx(p, abs=tol), node
    for st, ratio in MC.PUBLISHED_RATIOS.items():
        got = exact[f"{st}_out"] / exact[st]
        assert got == pytest.approx(ratio, abs=0.008), st


def test_parallel_merge_and_units() -> None:
    k = {(a, b): v for a, b, v in MC.merged_pipes()}
    assert len(k) == 19  # 24 arcs, 5 parallel pairs merged: a tree
    single = 1.0 / MC.pipe_constant(890.0, 4.0)
    assert k[("Zeebrugge", "Dudzele")] == pytest.approx(single / 4.0)
    planning = MC.planning("cost")
    pipe = planning["system"]["gas_pipe_array"][0]
    assert pipe["weymouth_k"] == pytest.approx(single / 4.0 / Q**2)


def test_committed_json_is_current() -> None:
    for variant, path in MC.VARIANTS.items():
        on_disk = json.loads(path.read_text(encoding="utf-8"))
        assert on_disk == json.loads(json.dumps(MC.planning(variant))), variant
    assert _expected() == json.loads(json.dumps(MC.expected()))


def test_lng_variant_prices_match_the_paper() -> None:
    term = MC.planning("lng")["system"]["lng_terminal_array"][0]
    # 2.28 $/MBTU-unit per Mm3 of gas = 2.28e-3 $/km3 x 0.6 km3/m3 LNG.
    assert term["spot_cost"] == pytest.approx(2.28e-3 * 0.6)
    lo = term["sendout_min"] * term["regas_factor"] * 24.0 / 1000.0
    hi = term["sendout_max"] * term["regas_factor"] * 24.0 / 1000.0
    assert (lo, hi) == pytest.approx(MC.ZEEBRUGGE_SENDOUT)
    exp = _expected()["lng"]
    assert exp["objective_stock"] == pytest.approx(89.08584 - 2.28 * 7.2)


# ------------------------------------------------------------ e2e tier


class _Run:
    """One gtopt solve of a case JSON in ``workdir``."""

    def __init__(self, case_json: Path, workdir: Path) -> None:
        self.planning = json.loads(case_json.read_text(encoding="utf-8"))
        workdir.mkdir(parents=True, exist_ok=True)
        (workdir / "planning.json").write_text(
            json.dumps(self.planning), encoding="utf-8"
        )
        self.proc = subprocess.run(
            ["bash", "-c", f'ulimit -c unlimited; exec "{GTOPT_BIN}" planning.json'],
            cwd=workdir,
            capture_output=True,
            text=True,
            timeout=600,
            check=False,
        )
        self.out = workdir / "output"

    @property
    def obj(self) -> float:
        assert self.proc.returncode == 0, self.proc.stderr[-2000:]
        with (self.out / "solution.csv").open(encoding="utf-8") as fh:
            row = next(csv.DictReader(fh))
        assert row["status_name"] == "optimal", row
        return float(row["obj_value"])

    def table(self, cls: str, attr: str, array: str) -> dict[str, float]:
        """``{element name: value}`` of ``<cls>/<attr>`` (one block)."""
        names = {e["uid"]: e["name"] for e in self.planning["system"][array]}
        df = output_reader.read_stream_pandas(self.out, f"{cls}/{attr}")
        assert df is not None, f"no {cls}/{attr} in {self.out}"
        return {
            names[int(u)]: float(v) for u, v in zip(df["uid"], df["value"], strict=True)
        }


@needs_gtopt
def test_cost_case_reaches_published_optimum(tmp_path: Path) -> None:
    run = _Run(CASES / "gas_dewolf_belgium" / "gas_dewolf_belgium.json", tmp_path)
    assert run.obj == pytest.approx(MC.PUBLISHED_OBJECTIVE, rel=1e-7)
    # The SLP fixed point satisfies the exact Weymouth equation.
    err = run.table("GasPipe", "pressure_error_sol", "gas_pipe_array")
    assert max(map(abs, err.values()), default=0.0) < 1e-3


@needs_gtopt
def test_fixed_case_flows_pressures_ratios(tmp_path: Path) -> None:
    case = CASES / "gas_dewolf_belgium_fixed" / "gas_dewolf_belgium_fixed.json"
    run = _Run(case, tmp_path)
    exp = _expected()
    assert run.obj == pytest.approx(exp["fixed_exact"]["objective"], rel=1e-7)
    flows = run.table("GasPipe", "flow_sol", "gas_pipe_array")
    for arc, f in MC.PUBLISHED_FLOWS.items():
        assert flows[arc] / Q == pytest.approx(f, abs=1e-3), arc
    press = run.table("GasNode", "pressure_sol", "gas_node_array")
    for node, p in exp["fixed_exact"]["pressures"].items():
        assert press[node] == pytest.approx(p, abs=2e-3), node
    for node, p in MC.PUBLISHED_PRESSURES.items():
        tol = PUBLISHED_TOL.get(node, PUBLISHED_TOL_DEFAULT)
        assert press[node] == pytest.approx(p, abs=tol), node
    ratio = run.table("GasCompressor", "ratio_sol", "gas_compressor_array")
    for st, r in MC.PUBLISHED_RATIOS.items():
        assert ratio[f"C_{st}"] == pytest.approx(r, abs=0.008), st


def _lng_run(stem: str, tmp_path: Path) -> _Run:
    run = _Run(CASES / "gas_dewolf_belgium_lng" / f"{stem}.json", tmp_path)
    if run.proc.returncode != 0 and "Could not find member" in (
        run.proc.stdout + run.proc.stderr
    ):
        pytest.skip(
            "pending: this gtopt has no LngTerminal.gas_node "
            "(feat/lng-terminal-gas-node)"
        )
    return run


@needs_gtopt
def test_lng_spot_case_reaches_published_optimum(tmp_path: Path) -> None:
    run = _lng_run("gas_dewolf_belgium_lng", tmp_path)
    assert run.obj == pytest.approx(MC.PUBLISHED_OBJECTIVE, rel=1e-7)
    inj = run.table("LngTerminal", "gas_injection_sol", "lng_terminal_array")
    zee = inj["Zeebrugge_LNG"] / Q  # Mm3/d
    assert MC.ZEEBRUGGE_SENDOUT[0] - 1e-6 <= zee <= MC.ZEEBRUGGE_SENDOUT[1] + 1e-6


@needs_gtopt
def test_lng_stock_case_burns_the_sunk_cargo_first(tmp_path: Path) -> None:
    run = _lng_run("gas_dewolf_belgium_lng_stock", tmp_path)
    exp = _expected()["lng"]
    assert run.obj == pytest.approx(exp["objective_stock"], rel=1e-7)
    inj = run.table("LngTerminal", "gas_injection_sol", "lng_terminal_array")
    assert inj["Zeebrugge_LNG"] / Q >= exp["stock_gas_mm3"] - 1e-6
