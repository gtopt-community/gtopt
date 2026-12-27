# -*- coding: utf-8 -*-

"""End-to-end tests of the Maule 2025 agreements (opt-in).

Chain::

    scripts/cases/plp_min_irrigation (PLP .dat)
      -> plp2gtopt --expand-water-rights --maule-agreements <json>
      -> gtopt (strict PAMPL resolver) -> solve -> parquet assertions

Covers, on top of the 1947 Convenio + DGA Res. 105 model:

* the Colbún–Pehuenche–JVRM 2025–2035 savings / return agreement
  (deposit window and curve, ×0.98 account, room in Colbún, return
  at <= return_pct of the curve, Volumen Pehuenche + Laguna del Maule
  complement, deficit caps under the 1 Sep snapshot, Colbún >= 422.3 m
  net of the savings);
* the DOH–Enel upper-portion seasonal agreement (120 hm3 ordinary
  generation ledger, 45 hm3 mixed-use volume from La Invernada that is
  never an economía).

Design and clause mapping:
docs/irrigation/analysis/maule_savings_2025_design.md.

The fixture's stages are months Apr..Mar (uids 1..12, one block each),
with ``first_stage_year = 2025``: saving Sep–Nov = stages 6..8, return
Jan–Mar = stages 10..12.  Laguna del Maule starts at 400 hm3 (< 800), so
the deficit caps are active.
"""

from __future__ import annotations

import copy
import json
import re
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Any

import pandas as pd
import pytest

from plp2gtopt.tests.test_irrigation_e2e import _find_gtopt, _gtopt_logs, _Results

pytestmark = pytest.mark.integration

_FIXTURE = Path(__file__).resolve().parents[2] / "cases" / "plp_min_irrigation"
_TOL = 1e-3
_HM3 = 0.0036  # hm3 per (m3/s * h)

_SAVING, _RETURN, _GEN = (6, 7, 8), (10, 11, 12), tuple(range(1, 10))
_SEP, _FEB, _MAR = 6, 11, 12
# Res. 105 curve by stage (Sep..Apr; DGA Res. 105 table).
_CURVE = {6: 60.0, 7: 140.0, 8: 180.0, 9: 200.0, 10: 200.0, 11: 180.0, 12: 120.0}
_CURVE[1] = 80.0
_RETURN_PCT = 0.10
_APR_HOURS = 720.0  # 30 Apr closes the return window (past the horizon)
_TARGET = 60.0
_SHARE = 0.1265 + 0.1097  # Canal Melado + CMNA
_COLBUN_VMAX = 1550.0
_V4223 = 950.0

_AGREEMENTS: dict[str, Any] = {
    "first_stage_year": 2025,
    "savings_2025": {
        "enabled": True,
        "seasons": {
            "default": {
                "volume": 250,
                "return_pct": _RETURN_PCT,
                "target_volume": _TARGET,
            }
        },
        "colbun_level": {"enabled": True, "volume_422_3": _V4223},
        "deficit_caps": {"enabled": True, "stages": "auto"},
        "pehuenche": {"enabled": True},
        # The fixture's Colbún drain also feeds an irrigation canal, so
        # it is not a pure spill (design §4.2).
        "spill_deduction": False,
        "plan_penalty": 1.0e7,
        # These classes pin the LP-chosen accumulation (planned 60 hm3);
        # the worst-case default (max_allowed) has its own class.
        "savings_accumulation": "optimised",
    },
    "doh_enel_upper_portion": {
        "enabled": True,
        "seasons": [
            {
                "name": "2024-2025",
                "gen_ordinary_volume": 120,
                "gen_from": "2025-04",
                "gen_to": "2025-12",
                "mixed_use": {"2026-02": 15, "2026-03": 30},
            }
        ],
    },
}


def _patch_valor_105(maulen: Path, valor: float) -> None:
    """Set ValorRiego105 (the line after its comment) in plpmaulen.dat."""
    lines = maulen.read_text(encoding="latin-1").splitlines()
    for k, line in enumerate(lines):
        if line.startswith("# Valor Riego servido Conv Maule & Res 105"):
            lines[k + 1] = f"{valor} {valor}"
            break
    else:  # pragma: no cover - fixture layout guard
        raise AssertionError("ValorRiego105 line not found")
    maulen.write_text("\n".join(lines) + "\n", encoding="latin-1")


def _convert(
    dst: Path,
    agreements: dict[str, Any] | None,
    valor_105: float | None = None,
    extra_dat: dict[str, str] | None = None,
    rules_mode: str = "legacy",
    extra_args: tuple[str, ...] = (),
) -> Path:
    """Convert the fixture (``rules_mode`` legacy: these classes pin the
    agreement's penalty semantics; :class:`TestHardFirst` covers the
    hard-first default)."""
    src = dst / "plp"
    src.mkdir(parents=True)
    for dat in _FIXTURE.glob("*.dat"):
        shutil.copy(dat, src / dat.name)
    for name, text in (extra_dat or {}).items():
        (src / name).write_text(text, encoding="latin-1")
    (src / "plplajam.dat").unlink()  # Maule only
    if valor_105 is not None:
        _patch_valor_105(src / "plpmaulen.dat", valor_105)
    cmd = [
        sys.executable,
        "-m",
        "plp2gtopt.main",
        str(src),
        "-o",
        str(dst / "case"),
        "-M",
        "monolithic",
        "--expand-water-rights",
        "--rules-mode",
        rules_mode,
    ]
    cmd += list(extra_args)
    if agreements is not None:
        agr = dst / "agreements.json"
        agr.write_text(json.dumps(agreements), encoding="utf-8")
        cmd += ["--maule-agreements", str(agr)]
    res = subprocess.run(cmd, capture_output=True, text=True, check=False)
    assert res.returncode == 0, f"plp2gtopt failed:\n{res.stdout}\n{res.stderr}"
    return dst / "case"


class _Run(_Results):
    """_Results plus stage hours and the generated PAMPL."""

    def __init__(self, case: Path):
        super().__init__(case)
        planning = json.loads((self.root / "planning.json").read_text("utf-8"))
        sim = planning["simulation"]
        blocks = sim["block_array"]
        self.hours = {
            s["uid"]: sum(
                b["duration"]
                for b in blocks[s["first_block"] : s["first_block"] + s["count_block"]]
            )
            for s in sim["stage_array"]
        }
        self.pampl = "\n".join(
            p.read_text("utf-8") for p in sorted(case.glob("*.pampl"))
        )

    def flow_right(self, name: str) -> pd.Series:
        """Served flow.

        A `stage_uniform` right (the physical return) has no per-block
        column and writes its single per-stage column as `qeh_sol`; a
        `stage_average` right writes BOTH (`qeh` is the average of the
        per-block flows), so `qeh_sol` is read only when the right has
        no `flow_sol` rows -- adding both would count the flow twice.
        """
        df = self.frame("FlowRight", "flow_sol", "flow_right_array")
        field = "flow_sol" if (df["name"] == name).any() else "qeh_sol"
        return self.values("FlowRight", field, "flow_right_array", name)

    def vol(self, series: pd.Series) -> pd.Series:
        """Flow (m3/s) per (scenario, stage) -> hm3."""
        hours = series.index.get_level_values("stage").map(self.hours)
        return series * hours.to_numpy() * _HM3


def _gtopt_or_skip() -> str:
    gtopt = _find_gtopt()
    if gtopt is None:
        pytest.skip("gtopt binary not found (set GTOPT_BIN or build gtopt)")
    return str(gtopt)


def _solve(
    dst: Path,
    agreements: dict[str, Any],
    valor_105: float | None = None,
    extra_dat: dict[str, str] | None = None,
    rules_mode: str = "legacy",
) -> _Run:
    gtopt = _gtopt_or_skip()
    case = _convert(dst, agreements, valor_105, extra_dat, rules_mode)
    # No timeout: solves run to completion.
    res = subprocess.run(
        [gtopt, "case.json"], cwd=case, capture_output=True, text=True, check=False
    )
    assert res.returncode == 0, (
        f"gtopt failed (rc={res.returncode}):\n{res.stdout}\n{res.stderr}\n"
        f"{_gtopt_logs(case)[-4000:]}"
    )
    return _Run(case)


def _with_savings(**changes: Any) -> dict[str, Any]:
    agreements = copy.deepcopy(_AGREEMENTS)
    agreements["savings_2025"].update(changes)
    return agreements


@pytest.fixture(scope="module", name="run")
def _run_fixture(tmp_path_factory) -> _Run:
    return _solve(tmp_path_factory.mktemp("maule_agreements"), _AGREEMENTS)


def _at(series: pd.Series, stages: tuple[int, ...]) -> pd.Series:
    return series[series.index.get_level_values("stage").isin(stages)]


def _outside(series: pd.Series, stages: tuple[int, ...]) -> pd.Series:
    return series[~series.index.get_level_values("stage").isin(stages)]


# ---------------------------------------------------------------------------


@pytest.mark.parametrize(
    "extra",
    [
        ("--maule-savings-agreement", "off"),
        ("--legacy-profile", "cen", "-M", "monolithic"),
    ],
    ids=["explicit_off", "cen_profile"],
)
def test_option_off_emits_nothing(tmp_path, extra):
    """--maule-savings-agreement off (or the cen profile): no
    2025-agreement entity or row."""
    case = _convert(tmp_path, None, extra_args=extra)
    text = (case / "maule.pampl").read_text("utf-8")
    rights = (case / "maule_water_rights.json").read_text("utf-8")
    assert "maule_ahorro" not in text and "maule_doh_enel" not in text
    assert "maule_vol_ahorro" not in rights


def test_default_uses_builtin_agreement(tmp_path):
    """No file, agreement model: the built-in A25 data (savings ON)."""
    case = _convert(tmp_path, None)
    rights = (case / "maule_water_rights.json").read_text("utf-8")
    assert "maule_vol_ahorro" in rights
    assert "maule_doh_enel" not in rights


def test_explicit_on_wins_over_cen_profile(tmp_path):
    case = _convert(
        tmp_path,
        None,
        extra_args=(
            "--legacy-profile",
            "cen",
            "-M",
            "monolithic",
            "--irrigation-model",
            "agreement",
            "--maule-savings-agreement",
            "a2025",
        ),
    )
    rights = (case / "maule_water_rights.json").read_text("utf-8")
    assert "maule_vol_ahorro" in rights


def test_optimal(run):
    status = pd.read_csv(run.root / "solution.csv")
    assert (status["status_name"] == "optimal").all(), status


class TestSavingsAccount:
    """Savings / return agreement §4.a."""

    def test_mass_balance(self, run):
        eini = run.volume_right("eini_sol", "maule_vol_ahorro")
        efin = run.volume_right("efin_sol", "maule_vol_ahorro")
        sav = run.volume_right("saving_sol", "maule_vol_ahorro")
        ext = run.volume_right("extraction_sol", "maule_vol_ahorro")
        rhs = eini + run.vol(sav) - run.vol(ext)
        assert (efin - rhs).abs().max() < _TOL, pd.concat(
            [eini, sav, ext, efin], axis=1, keys=["eini", "sav", "ext", "efin"]
        )
        # Chained: one stage's efin is the next stage's eini.
        for scen in run.scenarios:
            fin = efin.loc[scen]
            ini = eini.loc[scen]
            for stage in run.stages[1:]:
                assert ini[stage] == pytest.approx(fin[stage - 1], abs=_TOL)

    def test_deposit_window_and_loss(self, run):
        dep = run.flow_right("maule_ahorro_deposito")
        sav = run.volume_right("saving_sol", "maule_vol_ahorro")
        assert _outside(dep, _SAVING).abs().max() < _TOL
        assert (sav - 0.98 * dep).abs().max() < _TOL

    def test_planned_volume_saved(self, run):
        efin = run.volume_right("efin_sol", "maule_vol_ahorro")
        end = _at(efin, (_SAVING[-1],))
        assert (end >= _TARGET - _TOL).all(), end
        assert efin.max() <= 250.0 + _TOL

    def test_return_window_and_cap(self, run):
        ret = run.flow_right("maule_ahorro_devolucion")
        assert _outside(ret, _RETURN).abs().max() < _TOL
        for stage in _RETURN:
            assert _at(ret, (stage,)).max() <= _RETURN_PCT * _CURVE[stage] + _TOL

    def test_returned_all_and_never_negative(self, run):
        efin = run.volume_right("efin_sol", "maule_vol_ahorro")
        assert efin.min() >= -_TOL
        # Default `level` profile: one constant rate over the usable
        # window Jan..30 Apr.  The fixture ends in March, so the April
        # share (720 of the 2880 window hours) is still in the account
        # at the end of the horizon; everything else was returned.
        ret = run.vol(run.flow_right("maule_ahorro_devolucion"))
        dep = run.vol(run.volume_right("saving_sol", "maule_vol_ahorro"))
        window = sum(run.hours[s] for s in _RETURN) + _APR_HOURS
        for scen in run.scenarios:
            saved = dep.loc[scen].sum()
            left = efin.loc[(scen, _RETURN[-1])]
            assert left == pytest.approx(saved * _APR_HOURS / window, abs=1e-2)
            assert ret.loc[scen].sum() + left == pytest.approx(saved, abs=_TOL)
            rate = run.flow_right("maule_ahorro_devolucion").loc[scen]
            assert rate[list(_RETURN)].max() - rate[list(_RETURN)].min() < _TOL

    def test_res105_curve(self, run):
        qa = run.flow_right("maule_resolucion_105")
        dep = run.flow_right("maule_ahorro_deposito")
        for stage in _SAVING:
            assert (_at(qa + dep, (stage,)) <= _CURVE[stage] + _TOL).all()
        for stage in _RETURN:
            assert (_at(qa, (stage,)) <= _CURVE[stage] + _TOL).all()

    def test_room_in_colbun(self, run):
        vol = run.values("Reservoir", "efin_sol", "reservoir_array", "COLBUN")
        acct = run.volume_right("efin_sol", "maule_vol_ahorro")
        room = min(50.0, 250.0)
        assert (_at(vol - acct, _SAVING) <= _COLBUN_VMAX - room + _TOL).all()


class TestDeficitCaps:
    """§4.b: Laguna del Maule < 800 hm3 on 1 Sep (fixture: 400 hm3)."""

    def test_snapshot_is_zero(self, run):
        snap = run.volume_right("efin_sol", "maule_vol_lmaule_1sep")
        assert snap.abs().max() < _TOL

    def test_caps_hold(self, run):
        qa = run.flow_right("maule_resolucion_105")
        rows = re.findall(
            r"flow_right\('maule_resolucion_105'\)\.flow <= ([\d.]+) \+ [\d.]+ \* "
            r"volume_right\('maule_vol_lmaule_1sep'\)\.energy, "
            r"for\(stage in \{([\d, ]+)\}\)",
            run.pampl,
        )
        assert rows, "no deficit-cap rows emitted"
        for cap, stages in rows:
            sel = tuple(int(s) for s in stages.split(","))
            assert (_at(qa, sel) <= float(cap) + _TOL).all(), (cap, sel)


class TestColbunLevel:
    """§6: Colbún >= V(422.3 m) at the end of September, net of savings."""

    def test_level(self, run):
        vol = run.values("Reservoir", "efin_sol", "reservoir_array", "COLBUN")
        acct = run.volume_right("efin_sol", "maule_vol_ahorro")
        assert (_at(vol - acct, (_SEP,)) >= _V4223 - _TOL).all()


class TestPehuenche:
    """§4.c Volumen Pehuenche (Canal Melado + CMNA)."""

    def test_balance_non_negative(self, run):
        efin = run.volume_right("efin_sol", "maule_vol_ahorro_pehuenche")
        assert efin.min() >= -_TOL
        assert efin.max() > 0.0  # something was deposited

    def test_share_of_the_return(self, run):
        ret = run.flow_right("maule_ahorro_devolucion")
        parts = sum(
            run.flow_right(name)
            for name in (
                "maule_ahorro_peh_compensacion",
                "maule_ahorro_peh_compensacion_cota_alta",
                "maule_ahorro_peh_compensacion_cota_baja",
                "maule_ahorro_peh_complemento_lmaule",
            )
        )
        assert (_at(parts - _SHARE * ret, _RETURN)).abs().max() < _TOL

    def test_no_compensation_outside_return(self, run):
        ext = run.volume_right("extraction_sol", "maule_vol_ahorro_pehuenche")
        assert _outside(ext, _RETURN).abs().max() < _TOL


class TestDohEnel:
    """DOH–Enel upper-portion seasonal agreement."""

    def test_ordinary_generation_within_120(self, run):
        ext = run.vol(
            run.volume_right("extraction_sol", "maule_doh_enel_gen_ordinaria")
        )
        charged = run.vol(
            run.flow_right("maule_gasto_normal_elec")
            + run.flow_right("maule_gasto_ordinario_elec")
        )
        assert (_at(ext - charged, _GEN)).abs().max() < _TOL
        for scen in run.scenarios:
            assert ext.loc[scen].sum() <= 120.0 + _TOL

    def test_mixed_use_volume(self, run):
        match = re.search(
            r"dur\[b\] \* 0\.0036 \* (turbine|waterway|flow)\('(\w+)'\)\.flow >= 15",
            run.pampl,
        )
        assert match, "no mixed-use row"
        cls = {"turbine": "Turbine", "waterway": "Waterway", "flow": "Flow"}
        arr = {"turbine": "turbine_array", "waterway": "waterway_array"}
        arr["flow"] = "flow_array"
        flow = run.values(
            cls[match.group(1)], "flow_sol", arr[match.group(1)], match.group(2)
        )
        vol = run.vol(flow)
        assert (_at(vol, (_FEB,)) >= 15.0 - _TOL).all()
        assert (_at(vol, (_MAR,)) >= 30.0 - _TOL).all()

    def test_mixed_use_is_not_an_economia(self, run):
        for line in run.pampl.splitlines():
            if "turbine('CIPRESES')" in line:
                assert "volume_right(" not in line, line


# ---------------------------------------------------------------------------
# Exogenous usage (design decision, §3.2): the irrigators decide
# when the savings are used; the LP must not.
# ---------------------------------------------------------------------------

# 45 hm3 of withdrawals (< the 60 hm3 planned saving), in hm3 per month.
_SCHEDULE = {"jan": 20.0, "feb": 15.0, "mar": 10.0}
_MONTH_STAGE = {"jan": 10, "feb": 11, "mar": 12}


def _returned_hm3(run: _Run) -> pd.Series:
    return run.vol(run.flow_right("maule_ahorro_devolucion"))


class TestExogenousReturn:
    """return_mode = exogenous: schedule, balance limit, no shifting."""

    @pytest.fixture(scope="class", name="sched")
    def _sched(self, tmp_path_factory) -> _Run:
        return _solve(
            tmp_path_factory.mktemp("sched"),
            _with_savings(return_profile="schedule", return_schedule=_SCHEDULE),
        )

    def test_schedule_honoured_exactly(self, sched):
        ret = _returned_hm3(sched)
        for month, vol in _SCHEDULE.items():
            got = _at(ret, (_MONTH_STAGE[month],))
            assert (got - vol).abs().max() < _TOL, (month, got)
        assert _outside(ret, _RETURN).abs().max() < _TOL

    def test_unused_balance_stays_for_forfeit(self, sched):
        # 60 saved - 45 withdrawn = 15 hm3 left; the account resets to 0
        # in May (reset_month), i.e. forfeited at 30 Apr.
        efin = sched.volume_right("efin_sol", "maule_vol_ahorro")
        assert (_at(efin, (_RETURN[-1],)) - 15.0).abs().max() < 1e-2
        rights = json.loads((sched.case / "maule_water_rights.json").read_text())
        acct = next(
            v
            for v in rights["system"]["volume_right_array"]
            if v["name"] == "maule_vol_ahorro"
        )
        assert acct["reset_month"] == "may" and acct["reset_value"] == 0.0

    @pytest.fixture(scope="class", name="short")
    def _short(self, tmp_path_factory) -> _Run:
        # The agreed volume is 60 hm3 (emax): the res105_pct profile
        # asks 10 % of the curve every return month (Jan 53.6 + Feb
        # 43.5 + Mar 32.1 hm3), more than the balance can give.
        seasons = {"default": {"volume": 60, "return_pct": _RETURN_PCT}}
        return _solve(
            tmp_path_factory.mktemp("short"),
            _with_savings(seasons=seasons, return_profile="res105_pct"),
        )

    def test_balance_limit_in_calendar_order(self, short):
        ret = _returned_hm3(short)
        saved = short.volume_right("efin_sol", "maule_vol_ahorro")
        for scen in short.scenarios:
            left = saved.loc[(scen, _SAVING[-1])]
            assert left <= 60.0 + _TOL
            for stage in _RETURN:
                ask = 0.1 * _CURVE[stage] * short.hours[stage] * _HM3
                want = min(ask, max(left, 0.0))
                assert ret.loc[(scen, stage)] == pytest.approx(want, abs=1e-2)
                left -= ret.loc[(scen, stage)]
        efin = short.volume_right("efin_sol", "maule_vol_ahorro")
        assert efin.min() >= -_TOL

    def test_shortfall_is_visible(self, run):
        # The gap target - flow is reported, not hidden.
        rights = json.loads((run.case / "maule_water_rights.json").read_text())
        ret = next(
            f
            for f in rights["system"]["flow_right_array"]
            if f["name"] == "maule_ahorro_devolucion"
        )
        assert "target" in ret and "fcost" in ret

    @pytest.mark.parametrize("valor", [300.0, 5000.0])
    def test_costs_do_not_move_withdrawals(self, sched, tmp_path, valor):
        other = _solve(
            tmp_path,
            _with_savings(return_profile="schedule", return_schedule=_SCHEDULE),
            valor_105=valor,
        )
        diff = (_returned_hm3(other) - _returned_hm3(sched)).abs().max()
        assert diff < _TOL, f"withdrawals moved by {diff} hm3 at valor {valor}"


class TestActualsSolved:
    """Reported actuals are fixed; the remaining plan fits the balance."""

    @pytest.mark.parametrize("mode", ["rescale", "truncate"])
    def test_actuals_and_adjusted_plan(self, tmp_path, mode):
        run = _solve(
            tmp_path,
            _with_savings(
                actual_deposits={"2025-09": 0.0, "2025-10": 49.0, "2025-11": 0.0},
                actual_withdrawals={"2026-01": 25.0},
                plan_adjust=mode,
                return_profile="res105_pct",
            ),
        )
        sav = run.volume_right("saving_sol", "maule_vol_ahorro")
        credit = run.vol(sav)
        assert (_at(credit, (7,)) - 49.0).abs().max() < _TOL
        assert _at(credit, (6, 8)).abs().max() < _TOL
        ret = _returned_hm3(run)
        assert (_at(ret, (10,)) - 25.0).abs().max() < _TOL
        rest = _at(ret, (11,)).to_numpy() + _at(ret, (12,)).to_numpy()
        assert abs(rest - 24.0).max() < 1e-2  # 49 - 25, nothing left over
        if mode == "truncate":
            assert _at(ret, (12,)).abs().max() < _TOL

    def test_actuals_relevel_default(self, tmp_path):
        # Default `level` profile: after the January actual the rest of
        # the balance (49 - 25) is re-levelled over Feb..30 Apr.
        run = _solve(
            tmp_path,
            _with_savings(
                actual_deposits={"2025-09": 0.0, "2025-10": 49.0, "2025-11": 0.0},
                actual_withdrawals={"2026-01": 25.0},
            ),
        )
        ret = _returned_hm3(run)
        assert (_at(ret, (10,)) - 25.0).abs().max() < _TOL
        rate = run.flow_right("maule_ahorro_devolucion")
        tail = run.hours[11] + run.hours[12] + _APR_HOURS
        want = 24.0 / (tail * _HM3)
        assert (_at(rate, (11, 12)) - want).abs().max() < 1e-4


# Colbún seepage (plpfilemb.dat), q = 0.004 V [m3/s, hm3]: 4 m3/s at the
# 1000 hm3 initial volume, to the downstream RieCMNA central.
_FILEMB = """# Archivo de Filtraciones de Embalses (plpfilemb.dat)
# Numero Embalses con filtraciones
1
# Nombre de embalse
'COLBUN'
# Filtraciones medias [m3/s]
4.0
# Numero de Tramos
1
#Tramo    Vol[10e6 m3]    Pendiente       Constante
     1     0.0            0.004000        0.0
# Nombre de la Central aguas abajo
'RieCMNA'
"""


class TestSavingsSeepage:
    """savings_seepage: none (default) | proportional, solved."""

    @staticmethod
    def _seepage_flow(run: _Run) -> pd.Series:
        planning = json.loads((run.root / "planning.json").read_text("utf-8"))
        seep = next(
            e
            for e in planning["system"]["reservoir_seepage_array"]
            if e["reservoir"] == "COLBUN"
        )
        return run.values("Waterway", "flow_sol", "waterway_array", seep["waterway"])

    @pytest.fixture(scope="class", name="none")
    def _none(self, tmp_path_factory) -> _Run:
        return _solve(
            tmp_path_factory.mktemp("seep_none"),
            _AGREEMENTS,
            extra_dat={"plpfilemb.dat": _FILEMB},
        )

    @pytest.fixture(scope="class", name="prop")
    def _prop(self, tmp_path_factory) -> _Run:
        return _solve(
            tmp_path_factory.mktemp("seep_prop"),
            _with_savings(savings_seepage="proportional"),
            extra_dat={"plpfilemb.dat": _FILEMB},
        )

    def test_none_leaves_the_balance_alone(self, none):
        assert "maule_ahorro_filtracion" not in none.pampl
        assert self._seepage_flow(none).max() > 0.0  # Colbún does seep
        eini = none.volume_right("eini_sol", "maule_vol_ahorro")
        efin = none.volume_right("efin_sol", "maule_vol_ahorro")
        sav = none.vol(none.volume_right("saving_sol", "maule_vol_ahorro"))
        ret = _returned_hm3(none)
        assert (efin - (eini + sav - ret)).abs().max() < _TOL

    def test_proportional_debits_the_share(self, prop):
        rows = re.findall(
            r"= ([\d.e-]+) \* seepage\('[^']+'\)\.flow, for\(stage in \{([\d, ]+)\}\)",
            prop.pampl,
        )
        assert rows, "no seepage-share rows"
        debit = prop.flow_right("maule_ahorro_filtracion")
        unpaid = prop.flow_right("maule_ahorro_filtracion_no_debitada")
        seep = self._seepage_flow(prop)
        for share, stages in rows:
            sel = tuple(int(x) for x in stages.split(","))
            want = float(share) * _at(seep, sel)
            assert (_at(debit + unpaid, sel) - want).abs().max() < _TOL
        assert unpaid.abs().max() < _TOL  # the balance paid all of it
        assert debit.max() > 0.0
        # the share follows the stage-start balance: zero once expired
        assert _at(debit, (1, 2, 3, 4, 5)).abs().max() < _TOL

    def test_balance_includes_the_debit_and_stays_non_negative(self, prop):
        eini = prop.volume_right("eini_sol", "maule_vol_ahorro")
        efin = prop.volume_right("efin_sol", "maule_vol_ahorro")
        sav = prop.vol(prop.volume_right("saving_sol", "maule_vol_ahorro"))
        out = _returned_hm3(prop) + prop.vol(prop.flow_right("maule_ahorro_filtracion"))
        assert (efin - (eini + sav - out)).abs().max() < _TOL
        assert efin.min() >= -_TOL

    def test_constant_return_relevelled_net_of_seepage(self, prop, none):
        rate = prop.flow_right("maule_ahorro_devolucion")
        rate0 = none.flow_right("maule_ahorro_devolucion")
        for scen in prop.scenarios:
            q = rate.loc[scen][list(_RETURN)]
            assert q.max() - q.min() < _TOL  # one constant flow
            assert q.max() < rate0.loc[scen][list(_RETURN)].max()


class TestWorstCaseTransfer:
    """Default savings_accumulation = max_allowed: a transfer of rights.

    Saving takes the flow s out of the irrigators' immediate right
    (qa105 + s <= their right), credits 0.98 s to the account, moves no
    water by itself (s stays in Colbún), and the balance comes back as
    the constant-rate physical return.
    """

    @pytest.fixture(scope="class", name="worst")
    def _worst(self, tmp_path_factory) -> _Run:
        agreements = _with_savings(savings_accumulation="max_allowed")
        season = agreements["savings_2025"]["seasons"]["default"]
        season.pop("target_volume")
        season["return_pct"] = 1.0  # no monthly return cap binds
        return _solve(tmp_path_factory.mktemp("worst"), agreements)

    @staticmethod
    def _rights(run: _Run) -> dict[str, Any]:
        rights = json.loads((run.case / "maule_water_rights.json").read_text())
        return {f["name"]: f for f in rights["system"]["flow_right_array"]}

    def test_saves_the_most_allowed(self, worst):
        dep = self._rights(worst)["maule_ahorro_deposito"]
        # the September target is the monthly cap (Res. 105 curve)
        assert float(dep["target"][_SAVING[0] - 1][0]) == pytest.approx(_CURVE[6])
        credit = worst.vol(worst.volume_right("saving_sol", "maule_vol_ahorro"))
        s = worst.flow_right("maule_ahorro_deposito")
        qa = worst.flow_right("maule_resolucion_105")
        for scen in worst.scenarios:
            assert credit.loc[scen].sum() <= 250.0 + _TOL
        # s never exceeds the immediate right: where it falls short of
        # the target, the irrigators kept no immediate delivery at all
        target = {st: float(dep["target"][st - 1][0]) for st in _SAVING}
        for (scen, stage), value in _at(s, _SAVING).items():
            if value < target[stage] - 1e-3:
                assert qa.loc[(scen, stage)] < _TOL, (scen, stage)

    def test_transfer_conserves_water(self, worst):
        s = worst.vol(worst.flow_right("maule_ahorro_deposito"))
        credit = worst.vol(worst.volume_right("saving_sol", "maule_vol_ahorro"))
        assert (credit - 0.98 * s).abs().max() < _TOL  # 2 % to no one
        # no water created: the saving is accounting only (no junction)
        assert "junction_a" not in self._rights(worst)["maule_ahorro_deposito"]
        # account: returned + left (forfeited 30 Apr) = 0.98 x saved
        ret = _returned_hm3(worst)
        efin = worst.volume_right("efin_sol", "maule_vol_ahorro")
        qa = worst.vol(worst.flow_right("maule_resolucion_105"))
        for scen in worst.scenarios:
            left = efin.loc[(scen, _RETURN[-1])]
            saved = s.loc[scen].sum()
            assert ret.loc[scen].sum() + left == pytest.approx(0.98 * saved, abs=1e-2)
            # deliveries = immediate rights - 2 % - what is forfeited
            delivered = qa.loc[scen].sum() + ret.loc[scen].sum()
            rights = qa.loc[scen].sum() + saved
            assert delivered == pytest.approx(rights - 0.02 * saved - left, abs=1e-2)

    def test_balance_flows_out_at_a_constant_rate(self, worst):
        rate = worst.flow_right("maule_ahorro_devolucion")
        for scen in worst.scenarios:
            q = rate.loc[scen][list(_RETURN)]
            assert q.min() > 0.0
            assert q.max() - q.min() < _TOL


# ---------------------------------------------------------------------------
# rules_mode = hard_first (the converter default, owner 2026-12-06)
# ---------------------------------------------------------------------------


class TestHardFirst:
    """The default hard-first rules solve; binding rows are met exactly."""

    @pytest.fixture(scope="class", name="hard")
    def _hard_fixture(self, tmp_path_factory) -> _Run:
        agreements = _with_savings(
            savings_accumulation="max_allowed",
            return_profile="schedule",
            return_schedule=_SCHEDULE,
        )
        return _solve(
            tmp_path_factory.mktemp("hard_first"), agreements, rules_mode="hard_first"
        )

    def test_report_written(self, hard):
        report = hard.case / "maule_rules_screen.json"
        data = json.loads(report.read_text("utf-8"))
        kinds = {r["kind"] for r in data["rules"]}
        assert data["rules_mode"] == "hard_first"
        assert {"maule_savings_trajectory", "maule_doh_mixed_use"} <= kinds

    def test_trajectories_follow_the_schedule(self, hard):
        """Both exogenous schedules are hard (fmin = fmax): met exactly."""
        rights = TestWorstCaseTransfer._rights(hard)
        for name in ("maule_ahorro_deposito", "maule_ahorro_devolucion"):
            fr = rights[name]
            assert "fcost" not in fr and fr["fmin"] == fr["fmax"], name
            served = hard.flow_right(name)
            sched = {i + 1: float(r[0]) for i, r in enumerate(fr["fmax"])}
            for (_scen, stage), value in served.items():
                assert value == pytest.approx(sched[stage], abs=_TOL), (name, stage)

    def test_no_plan_or_mixed_use_penalty(self, hard):
        for line in hard.pampl.splitlines():
            if "maule_doh_enel_uso_mixto" in line or "maule_ahorro_plan" in line:
                assert "penalty" not in line, line

    def test_mixed_use_met(self, hard):
        match = re.search(
            r"dur\[b\] \* 0\.0036 \* (turbine|waterway|flow)\('(\w+)'\)\.flow >= 15",
            hard.pampl,
        )
        assert match, "no mixed-use row"
        cls = {"turbine": "Turbine", "waterway": "Waterway", "flow": "Flow"}
        arr = {"turbine": "turbine_array", "waterway": "waterway_array"}
        arr["flow"] = "flow_array"
        flow = hard.values(
            cls[match.group(1)], "flow_sol", arr[match.group(1)], match.group(2)
        )
        vol = hard.vol(flow)
        assert (_at(vol, (_FEB,)) >= 15.0 - _TOL).all()
        assert (_at(vol, (_MAR,)) >= 30.0 - _TOL).all()


def test_mandatory_savings_are_not_charged(tmp_path):
    """balance_cost: the fixed saving / return is not a Res. 105 shortfall.

    Same case twice; the second one with the target at the whole curve (the
    form before the fix).  The volume delivered is the same and the reported
    cost differs only by the fixed flows priced at the shortfall cost.  The
    case has several optima that move the delivery between stages.
    """
    gtopt = _gtopt_or_skip()
    case = _convert(
        tmp_path,
        _with_savings(
            savings_accumulation="max_allowed",
            return_profile="schedule",
            return_schedule=_SCHEDULE,
        ),
        rules_mode="hard_first",
        extra_args=("--irrigation-sign-form", "balance_cost"),
    )
    name = "maule_resolucion_105"
    old = tmp_path / "whole_curve"
    shutil.copytree(case, old)
    changed = 0
    agreed: list[float] = []
    cost = 0.0
    for path in sorted(old.glob("*.json")):
        data = json.loads(path.read_text("utf-8"))
        rights = []
        if isinstance(data, dict):
            rights = (data.get("system") or data).get("flow_right_array") or []
        for right in rights:
            if isinstance(right, dict) and right.get("name") == name:
                agreed = [
                    curve[0] - target[0]
                    for curve, target in zip(right["fmax"], right["target"])
                ]
                right["target"] = right["fmax"]
                cost = float(right["fcost"])
                changed += 1
        if rights:
            path.write_text(json.dumps(data), encoding="utf-8")
    assert changed == 1 and max(agreed) > 0.0

    runs = {}
    for key, folder in (("new", case), ("old", old)):
        res = subprocess.run(
            [gtopt, "case.json"],
            cwd=folder,
            capture_output=True,
            text=True,
            check=False,
        )
        assert res.returncode == 0, res.stdout + res.stderr
        runs[key] = _Run(folder)
    new, whole = runs["new"], runs["old"]
    served = {key: run.flow_right(name) for key, run in runs.items()}
    pd.testing.assert_series_equal(
        new.vol(served["new"]).groupby("scenario").sum(),
        whole.vol(served["old"]).groupby("scenario").sum(),
        rtol=1e-6,
        check_names=False,
    )
    extra = whole.values("FlowRight", "fail_sol", "flow_right_array", name).sub(
        new.values("FlowRight", "fail_sol", "flow_right_array", name), fill_value=0.0
    )
    moved = served["old"].sub(served["new"], fill_value=0.0)
    extra = extra.add(moved, fill_value=0.0)
    stages = extra.index.get_level_values("stage")
    assert extra.to_numpy() == pytest.approx([agreed[s - 1] for s in stages], abs=1e-4)
    # reported cost [USD]: fixed flow x hours x cost (no discount here)
    charged = sum(q * whole.hours[k + 1] * cost for k, q in enumerate(agreed))
    total = {
        key: float(
            pd.read_csv(run.case / "results" / "solution.csv")["obj_value"].sum()
        )
        for key, run in runs.items()
    }
    assert charged > 0.0
    assert total["old"] - total["new"] == pytest.approx(charged, rel=1e-6)
