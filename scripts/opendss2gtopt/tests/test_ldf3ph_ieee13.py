# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""IEEE 13-node feeder: coupled three-phase LinDistFlow against OpenDSS.

The published OpenDSS script of the IEEE 13-node test feeder (Kersting,
"Radial distribution test feeders", IEEE PES 2001) is solved in OpenDSS
(regulator controls on); its regulator taps, per phase, are fixed in the
gtopt case.  ``opendss2gtopt`` writes the per-phase network with
(``coupled``) and without (``per-phase``) the mutual impedance of the
line codes, and gtopt's LinDistFlow voltages are compared with the
OpenDSS phase-to-neutral voltages at every phase node.

Bands (closed-form prototype of the same rows: coupled
1.2e-2 lossless / 2.1e-2 with series losses fed back, decoupled
7.1e-2): the coupled model stays within 0.025 p.u. and at least halves
the decoupled error.  The rest is the linearisation on a heavily loaded
feeder (drops near 10 %), constant-PQ loads in place of the feeder's
constant-Z / constant-I ones and delta loads shared over their phases.

The feeder scripts state no ``normamps``: OpenDSS's default, 400 A, is
below the feeder-head current.  A power flow does not enforce it, so the
gtopt case drops the line limits (``--line-rating none``) and the test
checks that all the load is served.

Skips without ``opendssdirect.py``, the feeder scripts or a gtopt
binary (``GTOPT_BIN``).
"""

from __future__ import annotations

import json
import math
import subprocess
from pathlib import Path

import pytest

from gtopt_shared.testing.roundtrip import gtopt_binary
from opendss2gtopt.convert import build_planning
from opendss2gtopt.dss_parser import parse_dss
from opendss2gtopt.feeders import feeder_path
from opendss2gtopt.network import build_network
from opendss2gtopt.phase_split import PHASES, split_phases

dss = pytest.importorskip("opendssdirect")

COUPLED_MAX = 0.025


def _opendss(path: Path) -> tuple[dict[str, float], dict[str, float]]:
    """OpenDSS phase voltages ``<bus>_<a|b|c>`` [p.u.] and the tap of
    every single-phase regulator, keyed by its phase branch name."""
    dss.Text.Command("Clear")
    dss.Text.Command(f"Redirect [{path}]")
    dss.Text.Command("Solve")
    assert dss.Solution.Converged()
    volts: dict[str, float] = {}
    for bus in dss.Circuit.AllBusNames():
        dss.Circuit.SetActiveBus(bus)
        for node, v in zip(dss.Bus.Nodes(), dss.Bus.puVmagAngle()[0::2], strict=False):
            if node in (1, 2, 3):
                volts[f"{bus.lower()}_{PHASES[node - 1]}"] = float(v)
    taps: dict[str, float] = {}
    for xf in dss.Transformers.AllNames():
        dss.Transformers.Name(xf)
        buses = dss.CktElement.BusNames()
        nodes = buses[0].split(".")[1:]
        if len(nodes) == 1 and nodes[0] in ("1", "2", "3"):
            dss.Transformers.Wdg(2)
            taps[xf.lower()] = (PHASES[int(nodes[0]) - 1], dss.Transformers.Tap())
    return volts, taps


def _gtopt_voltages(gtopt: str, planning: dict, tmp: Path) -> dict[str, float]:
    from gtopt_shared import output_reader  # noqa: PLC0415  # pylint: disable=import-outside-toplevel

    tmp.mkdir(parents=True, exist_ok=True)
    case = tmp / "case.json"
    case.write_text(json.dumps(planning), encoding="utf-8")
    out = tmp / "out"
    proc = subprocess.run(  # noqa: S603 - argument list, no shell
        [gtopt, str(case), "-d", str(out), "--solver", "highs"],
        capture_output=True,
        text=True,
        check=False,
    )
    assert proc.returncode == 0, proc.stderr[-2000:]
    shed = output_reader.read_stream_pandas(out, "Demand/fail_sol")
    assert shed is None or shed["value"].abs().sum() < 1e-6
    df = output_reader.read_stream_pandas(out, "Bus/vsq_sol")
    assert df is not None
    name = {int(b["uid"]): b["name"] for b in planning["system"]["bus_array"]}
    return {
        name[int(u)]: math.sqrt(float(v))
        for u, v in zip(df["uid"], df["value"], strict=True)
    }


@pytest.mark.integration
def test_ieee13_coupled_vs_opendss(tmp_path: Path) -> None:
    gtopt = gtopt_binary()
    if gtopt is None:
        pytest.skip("gtopt binary not found (set GTOPT_BIN)")
    path = feeder_path("ieee13")
    if path is None:
        pytest.skip("ieee13 feeder not available (set GTOPT_OPENDSS_FEEDERS)")
    ref, taps = _opendss(path)
    errors: dict[str, float] = {}
    for model in ("per-phase", "coupled"):
        net = split_phases(build_network(parse_dss(path)), coupled=model == "coupled")
        for br in net.branches:
            br.rating_mva = None
        planning = build_planning(
            net,
            network_model="lindistflow",
            optimize_taps=False,
            vmin=0.8,
            vmax=1.2,
        )
        lines = {ln["name"]: ln for ln in planning["system"]["line_array"]}
        for br in net.branches:
            if not br.regulator:
                continue
            for member in br.members:
                phase, tap = taps[member.split(".", 1)[1].lower()]
                if br.name.endswith(f"_{phase}"):
                    lines[br.name]["tap_ratio"] = 1.0 / tap
        if model == "coupled":
            mo = planning["options"]["model_options"]
            assert mo["ldf_phase_model"] == "coupled"
            assert any(ln.get("ldf_mutual_lines") for ln in lines.values())
        got = _gtopt_voltages(gtopt, planning, tmp_path / model)
        errors[model] = max(abs(got[k] - v) for k, v in ref.items() if k in got)
        print(f"ieee13 {model}: max|dV| = {errors[model]:.4f} p.u.")
    assert errors["coupled"] < COUPLED_MAX
    assert errors["coupled"] < 0.5 * errors["per-phase"]
