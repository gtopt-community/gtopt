# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Synthetic PLEXOS-like e2e of the hydro network projection.

A small solvable case (one bus, a demand, a thermal unit and the hydro
objects of :mod:`plexos2gtopt.tests.test_hydro_network`) goes through
:func:`apply_plexos_hydro_network` in every mode and is written as a case
JSON.  When a gtopt binary with the water-travel-time schema is available
(``GTOPT_BIN``), the cases are built and solved:

* the default-mode case and the case without tables give the SAME LP
  (the travel / pond fields are data only while the model options are off);
* the projected case solves with the delays and the ponds off and on.
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
from pathlib import Path
from typing import Any

import pytest

from plexos2gtopt._hydro_network import apply_plexos_hydro_network
from plexos2gtopt.tests.test_hydro_network import NB, _planning, _tables

assert _tables  # the fixture, re-exported for this module


def _solvable(planning: dict[str, Any]) -> dict[str, Any]:
    """Add the electrical side the hydro objects need to make a case."""
    system = planning["system"]
    system["name"] = "hydro_network_e2e"
    system["bus_array"] = [{"uid": 1, "name": "b1"}]
    for gen in system["generator_array"]:
        gen.update({"bus": "b1", "gcost": 0.0, "pmin": 0.0})
        gen.pop("type", None)
    system["generator_array"].append(
        {"uid": 99, "name": "THERMAL", "bus": "b1", "pmax": 500.0, "gcost": 80.0}
    )
    system["demand_array"] = [{"uid": 1, "name": "d1", "bus": "b1", "lmax": 40.0}]
    for rsv in system["reservoir_array"]:
        rsv.setdefault("eini", rsv.get("emax", 0.0))
        rsv.setdefault("efin", rsv.get("emin", 0.0))
    planning["options"] = {
        "input_directory": ".",
        "output_format": "csv",
        "model_options": {
            "demand_fail_cost": 1000.0,
            "use_single_bus": True,
            "scale_objective": 1.0,
        },
    }
    planning["simulation"]["block_array"] = [
        {"uid": i + 1, "duration": 1.0} for i in range(NB)
    ]
    return planning


def _case(tmp_path: Path, tables: dict[str, Any], tag: str, **opts: Any) -> Path:
    planning = _solvable(_planning())
    out = tmp_path / tag
    out.mkdir()
    apply_plexos_hydro_network(
        planning, {**tables, "output_dir": str(out), **opts}, nameplates={"UP_G": 6.0}
    )
    path = out / "case.json"
    path.write_text(json.dumps(planning, indent=1), encoding="utf-8")
    return path


def test_cases_are_written_in_every_mode(
    tmp_path: Path, tables: dict[str, Any]
) -> None:
    plain = _case(
        tmp_path,
        tables,
        "plain",
        travel_time_table="none",
        regulation_ponds_table="none",
    )
    default = _case(tmp_path, tables, "default")
    proj = _case(tmp_path, tables, "proj", hydro_network="plp-corrected")
    a, b, c = (json.loads(p.read_text()) for p in (plain, default, proj))
    assert a["system"]["turbine_array"] != b["system"]["turbine_array"]
    assert len(c["system"]["turbine_array"]) > len(b["system"]["turbine_array"])
    assert (proj.parent / "hydro_network_report.json").is_file()
    # Every element reference of the projection resolves.
    junctions = {j["name"] for j in c["system"]["junction_array"]}
    for tur in c["system"]["turbine_array"]:
        for key in ("junction_a", "junction_b"):
            if key in tur:
                assert tur[key] in junctions, (tur["name"], tur[key])
    for flow in c["system"]["flow_array"]:
        assert flow["junction"] in junctions
    generators = {g["name"] for g in c["system"]["generator_array"]}
    assert all(t["generator"] in generators for t in c["system"]["turbine_array"])


def _gtopt() -> Path | None:
    env = os.environ.get("GTOPT_BIN")
    if env and Path(env).is_file() and os.access(env, os.X_OK):
        return Path(env)
    found = shutil.which("gtopt")
    return (
        Path(found) if found and os.environ.get("GTOPT_TEST_ALLOW_INSTALLED") else None
    )


def _build(binary: Path, case: Path, tag: str, *sets: str) -> tuple[int, str, bytes]:
    lp = case.parent / f"lp_{tag}"
    cmd = [str(binary), case.name, "-c", "-l", str(lp / "model"), "-d", str(lp)]
    for s in sets:
        cmd += ["--set", s]
    proc = subprocess.run(
        cmd, cwd=case.parent, capture_output=True, text=True, timeout=600, check=False
    )
    lp_file = next(iter(lp.glob("model*")), None)
    return (
        proc.returncode,
        proc.stdout + proc.stderr,
        (lp_file.read_bytes() if lp_file else b""),
    )


@pytest.mark.skipif(_gtopt() is None, reason="needs GTOPT_BIN with travel times")
def test_lp_builds_and_identity(tmp_path: Path, tables: dict[str, Any]) -> None:
    binary = _gtopt()
    assert binary is not None
    plain = _case(
        tmp_path,
        tables,
        "plain",
        travel_time_table="none",
        regulation_ponds_table="none",
    )
    default = _case(tmp_path, tables, "default")
    proj = _case(tmp_path, tables, "proj", hydro_network="plp-corrected")
    rc, log, lp_plain = _build(binary, plain, "off")
    if rc != 0 and "Could not find member" in log:
        pytest.skip(f"{binary} predates the travel-time schema")
    assert rc == 0, log[-3000:]
    rc, log, lp_default = _build(binary, default, "off")
    assert rc == 0, log[-3000:]
    assert lp_default == lp_plain  # the data fields leave the LP unchanged
    for tag, sets in (
        ("off", ()),
        ("on", ("model_options.use_water_travel_time=true",)),
        ("ponds", ("model_options.regulation_ponds=cyclic",)),
    ):
        rc, log, lp = _build(binary, proj, tag, *sets)
        assert rc == 0, (tag, log[-3000:])
        assert lp, tag
    _, _, lp_on = _build(
        binary, proj, "on2", "model_options.use_water_travel_time=true"
    )
    _, _, lp_off = _build(binary, proj, "off2")
    assert lp_on != lp_off
