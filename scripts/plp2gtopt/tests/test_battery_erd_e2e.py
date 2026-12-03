"""DCMod=2 regulation tank (ERD) → daily-cycle Reservoir in hm³.

PLP keeps a DCMod=2 ESS as an energy store (``genpdess.f``
GenPDEssBloA / GenPDEssBloFO): ``Emax`` bounds the MWh of the ESS central,
charge is bounded by the paired turbine's output and discharge shares the
turbine's ``PotMax``.  ``plp2gtopt`` maps it to a Reservoir on the
turbine's junction, so the volume must be ``Emax · 0.0036 / Rendi`` hm³.

Fixture ``cases/plp_min_ess_erd``: one bus, one 48 h stage with two 24 h
blocks (night 20 MW, day 80 MW), a ``serie`` plant (with a spill outlet) of Rendi 0.5
MW/(m³/s) and 100 m³/s inflow (50 MW), a 100 $/MWh thermal and a
120 MWh tank.  With the PLP daily cycle (each 24 h block weighs
``bdur·24/edur`` = 12 h of a typical day) the tank moves 120 MWh from the
night to the day: 10 MW more hydro in the day, so the thermal runs
80 − 50 − 10 = 20 MW.  The earlier mapping (120 hm³) would move the whole
30 MW surplus and leave no thermal at all.
"""

import json
import subprocess
from pathlib import Path

import pandas as pd
import pytest

from ..plp2gtopt import convert_plp_case

_CASE = Path(__file__).parent.parent.parent / "cases" / "plp_min_ess_erd"
_EMAX_MWH = 120.0
_RENDI = 0.5
_VMAX_HM3 = _EMAX_MWH * 0.0036 / _RENDI  # 0.864 hm³


def _convert(out: Path) -> dict:
    convert_plp_case(
        {
            "input_dir": _CASE,
            "output_dir": out,
            "output_file": out / "case.json",
            "hydrologies": "1",
            "method": "monolithic",
        }
    )
    return json.loads((out / "case.json").read_text(encoding="utf-8"))


@pytest.mark.integration
def test_erd_tank_volume_in_hm3(tmp_path):
    """The ERD reservoir holds Emax · 0.0036 / Rendi hm³ on the turbine junction."""
    data = _convert(tmp_path / "case")
    system = data["system"]
    assert not system.get("battery_array")
    (rsv,) = system["reservoir_array"]
    assert rsv["name"] == "HydroERD_ERD"
    assert rsv["uid"] == 3
    assert rsv["emax"] == pytest.approx(_VMAX_HM3)
    assert rsv["capacity"] == pytest.approx(_VMAX_HM3)
    assert rsv["daily_cycle"] is True
    (junction,) = system["junction_array"]
    assert rsv["junction"] == junction["uid"]
    (turbine,) = system["turbine_array"]
    assert turbine["production_factor"] == pytest.approx(_RENDI)


def _by_block(rdir: Path, stem: str, uid: int) -> dict[int, float]:
    frames = [pd.read_csv(f) for f in sorted(rdir.glob(f"{stem}*.csv"))]
    assert frames, f"no {stem} output in {rdir}"
    df = pd.concat(frames)
    if "uid" in df.columns:
        df = df[df["uid"] == uid]
        col = "value"
    else:
        col = f"uid:{uid}"
    return {int(b): float(v) for b, v in zip(df["block"], df[col], strict=True)}


@pytest.mark.integration
def test_e2e_erd_shifts_emax_mwh(tmp_path, gtopt_bin):
    """Solved: the tank shifts exactly Emax MWh of hydro from night to day."""
    out = tmp_path / "case"
    _convert(out)
    res = subprocess.run(
        [
            "bash",
            "-c",
            f'ulimit -c unlimited; exec "{gtopt_bin}" case.json'
            " --set output_format=csv --set output_compression=uncompressed",
        ],
        cwd=out,
        capture_output=True,
        text=True,
        check=False,
    )
    assert res.returncode == 0, res.stdout + res.stderr
    gdir = out / "results" / "Generator"
    hydro = _by_block(gdir, "generation_sol", 1)
    thermal = _by_block(gdir, "generation_sol", 2)
    # night: the hydro serves the 20 MW and charges the tank
    assert hydro[1] == pytest.approx(20.0, abs=1e-6)
    assert thermal.get(1, 0.0) == pytest.approx(0.0, abs=1e-6)
    # day: 50 MW of inflow + 120 MWh / 12 h from the tank
    assert hydro[2] == pytest.approx(60.0, abs=1e-6)
    assert thermal[2] == pytest.approx(20.0, abs=1e-6)
    # the tank fills to its hm³ volume at the end of the night block
    volume = _by_block(out / "results" / "Reservoir", "energy_sol", 3)
    assert volume[1] == pytest.approx(_VMAX_HM3, rel=1e-6)
