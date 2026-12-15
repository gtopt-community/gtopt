# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""PLP snowmelt (FDesh) treatment of plp2gtopt (plp2gtopt.snowmelt).

Default ``rebuild``: stagewise-independent apertures, no flag.  PLP's
repeated own hydrology (``keep``) only under ``--legacy-profile cen``.
"""

from __future__ import annotations

import importlib
import json
import re
import shutil
from pathlib import Path
from typing import Any

import pytest

from plp2gtopt.snowmelt import (
    DEFAULT_SNOWMELT_APERTURES,
    keeps_plp_snowmelt,
    snowmelt_apertures,
    snowmelt_stages,
)

_CASES = Path(__file__).resolve().parents[2] / "cases"
# ``plp2gtopt.main`` the module (the package re-exports ``main`` the function).
main_mod = importlib.import_module("plp2gtopt.main")


def test_default_is_rebuild() -> None:
    """No option -> rebuild; the legacy value -> keep."""
    assert DEFAULT_SNOWMELT_APERTURES == "rebuild"
    assert snowmelt_apertures(None) == "rebuild"
    assert snowmelt_apertures({}) == "rebuild"
    assert snowmelt_apertures({"snowmelt_apertures": None}) == "rebuild"
    assert not keeps_plp_snowmelt({"snowmelt_apertures": "rebuild"})
    assert keeps_plp_snowmelt({"snowmelt_apertures": "keep"})


@pytest.mark.parametrize("bad", ["plp", "independent", "persistent", "off"])
def test_old_values_are_errors(bad: str) -> None:
    """The removed option values are not accepted under the new name."""
    with pytest.raises(ValueError, match="snowmelt apertures"):
        snowmelt_apertures({"snowmelt_apertures": bad})


def test_snowmelt_stages_from_plpeta_rows() -> None:
    """FDesh = T rows -> their PLP stage numbers."""
    rows = [
        {"number": 1, "dependent_hydrology": False},
        {"number": 4, "dependent_hydrology": True},
        {"number": 5, "dependent_hydrology": True},
        {"number": 6},
    ]
    assert snowmelt_stages(rows) == {4, 5}
    assert snowmelt_stages([]) == set()


def _snowmelt_case(tmp_path: Path) -> Path:
    """plp_hydro_4b: FDesh on stage 2 (which lists h3 twice), HydroRoR rain."""
    src = tmp_path / "plp"
    shutil.copytree(_CASES / "plp_hydro_4b", src)
    eta = src / "plpeta.dat"
    lines = eta.read_text(encoding="latin-1").splitlines()
    lines[5] = lines[5].replace("     F  ", "     T  ")
    eta.write_text("\n".join(lines) + "\n", encoding="latin-1")
    idap2 = src / "plpidap2.dat"
    text = idap2.read_text(encoding="utf-8")
    text = text.replace(
        "  002    002      3    1   2   3", "  002    002      4    1   2   3   3"
    )
    idap2.write_text(text, encoding="utf-8")
    cnf = src / "plpcnfce.dat"
    out = []
    for line in cnf.read_text(encoding="utf-8").split("\n"):
        match = re.match(r"^\s+\d+\s+'([^']+)'", line)
        if match and match.group(1) == "HydroRoR":
            parts = re.split(r"(\s+)", line)
            words = [k for k, tok in enumerate(parts) if tok.strip()]
            parts[words[7]] = "T"
            line = "".join(parts)
        out.append(line)
    cnf.write_text("\n".join(out), encoding="utf-8")
    return src


def _cli(tmp_path: Path, name: str, *extra: str) -> dict[str, Any]:
    src = _snowmelt_case(tmp_path / name)
    out = tmp_path / name / "case"
    main_mod.main([str(src), "-o", str(out), "-M", "sddp", "-y", "1", *extra])
    return json.loads((out / "case.json").read_text(encoding="utf-8"))


def _weights(case: dict[str, Any], uid: int) -> dict[int, float]:
    sim = case["simulation"]
    phase = next(p for p in sim["phase_array"] if p["uid"] == uid)
    pf = {a["uid"]: a.get("probability_factor", 1.0) for a in sim["aperture_array"]}
    uids = phase.get("apertures") or list(pf)
    weights = phase.get("aperture_probabilities") or [pf[u] for u in uids]
    assert len(set(uids)) == len(uids), "every phase lists a hydrology once"
    return {u: w / sum(weights) for u, w in zip(uids, weights)}


def test_cli_default_rebuilds_to_json(tmp_path: Path) -> None:
    """Plain CLI: no snowmelt flag anywhere, the FDesh repeat rebuilt."""
    case = _cli(tmp_path, "default")
    sim = case["simulation"]
    assert all("hydro_dependent" not in p for p in sim["phase_array"])
    assert all("dependent_hydrology" not in s for s in sim["stage_array"])
    assert all("independent_hydrology" not in f for f in case["system"]["flow_array"])
    sddp = case["options"].get("sddp_options", {})
    assert "dependent_hydrology_mode" not in sddp
    assert _weights(case, 2) == pytest.approx(
        {1: 0.25 + 1 / 6, 2: 0.25 + 1 / 6, 3: 1 / 6}
    )
    assert sum(_weights(case, 2).values()) == pytest.approx(1.0)


def test_cli_legacy_profile_keeps_plp_to_json(tmp_path: Path) -> None:
    """``--legacy-profile cen``: PLP's flags + persistent, merge only."""
    case = _cli(tmp_path, "legacy", "--legacy-profile", "cen")
    sim = case["simulation"]
    assert [s["uid"] for s in sim["stage_array"] if s.get("dependent_hydrology")] == [2]
    flows = case["system"]["flow_array"]
    assert sorted(f["name"] for f in flows if f.get("independent_hydrology")) == [
        "HydroRoR"
    ]
    assert case["options"]["sddp_options"]["dependent_hydrology_mode"] == "persistent"
    assert all("hydro_dependent" not in p for p in sim["phase_array"])
    assert _weights(case, 2) == pytest.approx({1: 0.25, 2: 0.25, 3: 0.5})
