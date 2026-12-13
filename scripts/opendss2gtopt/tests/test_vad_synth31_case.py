# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``cases/vad_synth31`` is regenerable: the committed e2e case equals what
``opendss2gtopt --study vad`` writes today for the synthetic 31-bus feeder
(``feeders.synthetic_feeder_dss(31)``).  The e2e test
``e2e_vad_synth31_*`` solves the committed copy and checks the plan."""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from opendss2gtopt.feeders import synthetic_feeder_dss
from opendss2gtopt.main import main

CASE = Path(__file__).resolve().parents[3] / "cases" / "vad_synth31"
#: the flags of the case README ("How it was built")
FLAGS = [
    "--name",
    "vad_synth31",
    "--network-model",
    "lindistflow",
    "--time-mode",
    "daily",
    "--study",
    "vad",
    "--serve-all-demand",
    "--capacitors",
    "3",
    "--regulators",
    "2",
]


def test_committed_case_is_regenerable(tmp_path: Path) -> None:
    committed = CASE / "vad_synth31.json"
    if not committed.is_file():
        pytest.skip(f"{committed} not found")
    dss = tmp_path / "synth31.dss"
    dss.write_text(synthetic_feeder_dss(31), encoding="utf-8")
    out = tmp_path / "case"
    with pytest.raises(SystemExit) as exc:
        main(["-i", str(dss), "-o", str(out), *FLAGS])
    assert exc.value.code == 0
    fresh = json.loads((out / "vad_synth31.json").read_text(encoding="utf-8"))
    ref = json.loads(committed.read_text(encoding="utf-8"))
    assert fresh["system"] == ref["system"]
    assert fresh["simulation"] == ref["simulation"]
    assert fresh["options"]["model_options"] == ref["options"]["model_options"]
    system = ref["system"]
    candidates = [ln for ln in system["line_array"] if ln.get("type") == "candidate"]
    assert len(system["bus_array"]) == 32  # 31 feeder buses + ideal source
    parallel = [ln for ln in candidates if ln.get("replaces") is None]
    assert len(parallel) == 30  # a parallel circuit on every section
    assert len(candidates) - len(parallel) == 2  # --regulators 2 (replacements)
    assert len(system["capacitor_array"]) == 3  # --capacitors 3
