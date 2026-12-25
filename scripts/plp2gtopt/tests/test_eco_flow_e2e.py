"""End-to-end: ``plpmanqeco.dat`` ecological minimum flows.
Fixture ``cases/plp_min_eco_flow``: one bus, one 2 h stage with demand
10 / 12 MW, a reservoir ``Reservoir1`` (Rendi 1, natural inflow 20 / 25
m³/s, spill arc to the downstream ``serie`` plant at CVert 1) and an
ecological minimum of 40 m³/s below the reservoir.  Without the minimum
the reservoir releases only what the load needs (10 / 12 m³/s, no
spill).  The minimum counts turbine + spill to the same river:

* ``cap`` (default): min(40, stage-mean natural inflow 22.5) = 22.5 m³/s,
  the excess over the turbine flow is spilled.  The spill is one flow per
  stage (``spill_profile`` auto): 12.5 m³/s, set by block 1, so block 2
  releases 12 + 12.5 = 24.5 m³/s;
* ``hard``: 40 m³/s, spill 30 m³/s, block 2 releases 42 m³/s;
* ``soft`` with a penalty below the spill cost: the shortfall is paid
  instead of spilling (unserved 30 / 28 m³/s);
* ``drop``: no minimum, as before #663.

Fixture ``cases/plp_min_eco_flow_dry``: the same system in a dry stage
with an almost empty reservoir (inflow 2 m³/s, 0.05 hm³ above the
minimum volume).  ``hard`` (40 m³/s) is infeasible; ``cap`` (floor =
inflow, 2 m³/s) and ``volume`` (floor ≈ 0, the reservoir is at 0.03 %
of the threshold band) solve.  A mixed run gives each central its own
mode (``--eco-flow-mode-for``).

Solved with HiGHS.
"""

import json
import shutil
import subprocess
from pathlib import Path

import pandas as pd
import pytest

from ..plp2gtopt import convert_plp_case

_CASES = Path(__file__).parent.parent.parent / "cases"
_CASE = _CASES / "plp_min_eco_flow"
_DRY = _CASES / "plp_min_eco_flow_dry"
_TURBINE_FLOW = {1: 10.0, 2: 12.0}  # = load, Rendi 1
_INFLOW_MEAN = (20.0 + 25.0) / 2.0
_QMIN = 40.0


def _with_uniform_spill(floor: float) -> dict[int, float]:
    """Release per block: turbine + the one spill that meets *floor*."""
    spill = max(floor - q for q in _TURBINE_FLOW.values())
    return {b: q + spill for b, q in _TURBINE_FLOW.items()}


def _solve(
    out: Path, gtopt_bin: str, case: Path = _CASE, ok: bool = True, **opts: object
) -> dict:
    convert_plp_case(
        {
            "input_dir": case,
            "output_dir": out,
            "output_file": out / "case.json",
            "hydrologies": "1",
            "method": "monolithic",
            "spill_destination": "downstream",
            **opts,
        }
    )
    res = subprocess.run(
        [
            "bash",
            "-c",
            f'ulimit -c unlimited; exec "{gtopt_bin}" case.json --solver highs'
            " --set output_format=csv --set output_compression=uncompressed",
        ],
        cwd=out,
        capture_output=True,
        text=True,
        check=False,
    )
    assert (res.returncode == 0) == ok, res.stdout + res.stderr
    return json.loads((out / "case.json").read_text(encoding="utf-8"))


def _by_block(rdir: Path, stem: str, uid: int) -> dict[int, float]:
    frames = [pd.read_csv(f) for f in sorted(rdir.glob(f"{stem}*.csv"))]
    if not frames:
        return {}
    df = pd.concat(frames)
    df = df[df["uid"] == uid]
    return {int(b): float(v) for b, v in zip(df["block"], df["value"], strict=True)}


def _uid(planning: dict, array: str, name: str) -> int:
    (uid,) = [e["uid"] for e in planning["system"][array] if e["name"] == name]
    return int(uid)


def _release(out: Path, planning: dict) -> dict[int, float]:
    """Turbine + same-river spill of Reservoir1 per block (m³/s)."""
    turbine = _by_block(
        out / "results" / "Turbine",
        "flow_sol",
        _uid(planning, "turbine_array", "Reservoir1"),
    )
    spill = _by_block(
        out / "results" / "Waterway",
        "flow_sol",
        _uid(planning, "waterway_array", "Reservoir1_ver_1_2"),
    )
    return {b: turbine.get(b, 0.0) + spill.get(b, 0.0) for b in (1, 2)}


@pytest.mark.integration
def test_e2e_drop_keeps_old_behaviour(tmp_path, gtopt_bin):
    """drop: no eco elements, the reservoir releases only the load."""
    out = tmp_path / "case"
    planning = _solve(out, gtopt_bin, eco_flow_mode="drop")
    names = {w["name"] for w in planning["system"]["waterway_array"]}
    assert not any("_eco" in n for n in names)
    assert _release(out, planning) == pytest.approx(_TURBINE_FLOW, abs=1e-6)


@pytest.mark.integration
def test_e2e_cap_binds_at_natural_inflow(tmp_path, gtopt_bin):
    """cap: the minimum is min(40, 22.5) = 22.5 m³/s; it binds in block 1."""
    out = tmp_path / "case"
    planning = _solve(out, gtopt_bin)
    release = _release(out, planning)
    assert release == pytest.approx(_with_uniform_spill(_INFLOW_MEAN), abs=1e-6)
    eco = _by_block(
        out / "results" / "Waterway",
        "flow_sol",
        _uid(planning, "waterway_array", "Reservoir1_eco_min"),
    )
    assert eco == pytest.approx({1: _INFLOW_MEAN, 2: _INFLOW_MEAN}, abs=1e-6)
    # the turbine still follows the load; the rest of the minimum is spill
    turbine = _by_block(
        out / "results" / "Turbine",
        "flow_sol",
        _uid(planning, "turbine_array", "Reservoir1"),
    )
    assert turbine == pytest.approx(_TURBINE_FLOW, abs=1e-6)


@pytest.mark.integration
def test_e2e_hard_binds_at_qmin(tmp_path, gtopt_bin):
    """hard: the minimum is QMin = 40 m³/s; it binds in block 1."""
    out = tmp_path / "case"
    planning = _solve(out, gtopt_bin, eco_flow_mode="hard")
    assert _release(out, planning) == pytest.approx(
        _with_uniform_spill(_QMIN), abs=1e-6
    )


@pytest.mark.integration
def test_e2e_soft_pays_the_shortfall(tmp_path, gtopt_bin):
    """soft below the spill cost: the shortfall is paid, nothing is spilled."""
    out = tmp_path / "case"
    planning = _solve(out, gtopt_bin, eco_flow_mode="soft", eco_flow_fcost=0.01)
    assert _release(out, planning) == pytest.approx(_TURBINE_FLOW, abs=1e-6)
    unserved = _by_block(
        out / "results" / "Waterway",
        "fmin_unserved_sol",
        _uid(planning, "waterway_array", "Reservoir1_eco_min"),
    )
    assert unserved == pytest.approx(
        {b: _QMIN - q for b, q in _TURBINE_FLOW.items()}, abs=1e-6
    )


def _flow_right(out: Path, planning: dict, name: str) -> dict[int, float]:
    return _by_block(
        out / "results" / "FlowRight",
        "flow_sol",
        _uid(planning, "flow_right_array", name),
    )


@pytest.mark.integration
def test_e2e_dry_hard_is_infeasible(tmp_path, gtopt_bin):
    """hard: 40 m³/s for 2 h needs 0.288 hm³; only 0.064 hm³ exist."""
    out = tmp_path / "case"
    _solve(out, gtopt_bin, _DRY, ok=False, eco_flow_mode="hard")
    (row,) = pd.read_csv(out / "results" / "solution.csv").to_dict("records")
    assert row["status"] != 0
    assert row["infeasible_count"] >= 1


@pytest.mark.integration
def test_e2e_dry_cap_solves_at_inflow(tmp_path, gtopt_bin):
    """cap: the floor is the 2 m³/s natural inflow, feasible."""
    out = tmp_path / "case"
    planning = _solve(out, gtopt_bin, _DRY)
    eco = _by_block(
        out / "results" / "Waterway",
        "flow_sol",
        _uid(planning, "waterway_array", "Reservoir1_eco_min"),
    )
    assert eco == pytest.approx({1: 2.0, 2: 2.0}, abs=1e-6)


@pytest.mark.integration
def test_e2e_dry_volume_solves_near_zero(tmp_path, gtopt_bin):
    """volume: B(V) = 40 · 0.05 / (0.2 · 900) at the case eini."""
    out = tmp_path / "case"
    planning = _solve(out, gtopt_bin, _DRY, eco_flow_mode="volume")
    (fr,) = [
        f
        for f in planning["system"]["flow_right_array"]
        if f["name"] == "Reservoir1_eco_min"
    ]
    assert fr["bound_rule"]["reservoir"] == "Reservoir1"
    assert fr["bound_rule"]["axis"] == "reservoir_volume"
    assert fr["consumptive"] is False
    floor = 40.0 * 0.05 / (0.2 * 900.0)
    eco = _flow_right(out, planning, "Reservoir1_eco_min")
    assert eco == pytest.approx({1: floor, 2: floor}, rel=1e-4)


_MIXED = """# two centrals, two modes
2
'Reservoir1'
  1 1
  'Reservoir1'
  1 40.0
'TurbineGen'
  1 1
  'Reservoir1'
  1 1.0
"""


@pytest.mark.integration
def test_e2e_mixed_modes_per_central(tmp_path, gtopt_bin):
    """Reservoir1 volume, TurbineGen hard: each element stands alone."""
    src = tmp_path / "src"
    shutil.copytree(_DRY, src)
    (src / "plpmanqeco.dat").write_text(_MIXED, encoding="ascii")
    # TurbineGen on bus 1: a terminal built-in turbine (as ANGOSTURA)
    cnfce = (src / "plpcnfce.dat").read_text(encoding="ascii")
    transit = "             0.0  1.000      0      0      0    0.0  0000.0"
    assert transit in cnfce
    (src / "plpcnfce.dat").write_text(
        cnfce.replace(transit, transit.replace("1.000      0", "1.000      1")),
        encoding="ascii",
    )
    out = tmp_path / "case"
    planning = _solve(
        out,
        gtopt_bin,
        src,
        eco_flow_mode="cap",
        eco_flow_mode_for=["Reservoir1=volume", "TurbineGen=hard"],
        eco_flow_vol_threshold=0.5,
    )
    system = planning["system"]
    rights = {f["name"]: f for f in system.get("flow_right_array", [])}
    ways = {w["name"]: w for w in system["waterway_array"]}
    assert "bound_rule" in rights["Reservoir1_eco_min"]
    assert "Reservoir1_eco_min" not in ways
    hard = ways["TurbineGen_eco_min"]
    assert hard["fmin"] == hard["fmax"] == "eco_flow_qmin"
    assert "fmin_rule" not in hard
    floor = 40.0 * 0.05 / (0.5 * 900.0)
    eco = _flow_right(out, planning, "Reservoir1_eco_min")
    assert eco == pytest.approx({1: floor, 2: floor}, rel=1e-4)
    tg = _by_block(
        out / "results" / "Waterway",
        "flow_sol",
        _uid(planning, "waterway_array", "TurbineGen_eco_min"),
    )
    assert tg == pytest.approx({1: 1.0, 2: 1.0}, abs=1e-6)


def test_unknown_central_in_mode_for_is_an_error(tmp_path):
    with pytest.raises(
        RuntimeError, match=r"no plpmanqeco central matches 'NOPE'.*Reservoir1"
    ):
        convert_plp_case(
            {
                "input_dir": _DRY,
                "output_dir": tmp_path / "case",
                "output_file": tmp_path / "case" / "case.json",
                "hydrologies": "1",
                "method": "monolithic",
                "eco_flow_mode_for": ["NOPE=volume"],
            }
        )


_OUTAGE_MANCE = """\
# Archivo de mantenimientos de centrales (plpmance.dat)
# numero de centrales con mantenimientos
 1
# Nombre de la central
'Reservoir1'
#   Numero de Bloques e Intervalos
   2                 01
#   Mes    Bloque  NIntPot   PotMin   PotMax
     01      001        1     0.00     0.00
     01      002        1     0.00     0.00
"""

_OUTAGE_ECO = """\
# Archivo de Caudales Ecologicos
1
'TurbineGen'
    1   1
    'Reservoir1'
    1   40.0
"""


def _outage_case(tmp_path: Path) -> Path:
    """Reservoir1 out (Pmax 0), spill on the sink, eco minimum at TurbineGen."""
    src = tmp_path / "src"
    shutil.copytree(_CASE, src)
    (src / "plpmance.dat").write_text(_OUTAGE_MANCE, encoding="ascii")
    (src / "plpmanqeco.dat").write_text(_OUTAGE_ECO, encoding="ascii")
    cnfce = (src / "plpcnfce.dat").read_text(encoding="ascii")
    transit = "             0.0  1.000      0      0      0    0.0  0000.0"
    (src / "plpcnfce.dat").write_text(
        cnfce.replace(transit, transit.replace("1.000      0", "1.000      1")),
        encoding="ascii",
    )
    return src


@pytest.mark.parametrize(("mode", "ok"), [("cap", False), ("reach", True)])
def test_e2e_reach_floor_during_an_upstream_outage(tmp_path, gtopt_bin, mode, ok):
    """Nothing reaches TurbineGen while Reservoir1 is out: cap is infeasible.

    The cap floor min(40, 22.5) counts Reservoir1's inflow, but with the
    turbine at Pmax 0 and the spill on the sink none of it reaches
    TurbineGen; ``reach`` caps the floor at what can reach it (0).
    """
    out = tmp_path / "case"
    planning = _solve(
        out,
        gtopt_bin,
        _outage_case(tmp_path),
        ok=ok,
        eco_flow_mode=mode,
        spill_destination="sink",
    )
    qmin = pd.read_parquet(out / "Waterway" / "eco_flow_qmin.parquet")
    uid = _uid(planning, "waterway_array", "TurbineGen_eco_min")
    expected = 40.0 if mode == "cap" else 0.0
    assert qmin[qmin.uid == uid]["value"].tolist() == [expected, expected]
