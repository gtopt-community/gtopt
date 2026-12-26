# -*- coding: utf-8 -*-

"""End-to-end: agreement-text vs PLP irrigation models.

``scripts/cases/plp_min_irrigation`` (CEN plp_2y ``plplajam.dat`` /
``plpmaulen.dat`` verbatim) is converted with ``--irrigation-model
agreement`` (default) and ``plp``, every PAMPL constraint must assemble
and both models must solve to optimality with no negative water value.
The CEN data carries ``RelaxInvern = T``: the agreement model keeps the
La Invernada release rule (1947 art. 8) and its economias, the PLP model
drops both.
"""

from __future__ import annotations

import re
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Any

import pandas as pd
import pytest

from gtopt_shared.output_reader import read_stream_pandas
from gtopt_shared.testing.planning_json import load_case_system

from plp2gtopt.tests.test_irrigation_e2e import (  # pylint: disable=unused-import
    _FIXTURE,
    _TOL,
    _Results,
    _gtopt_fixture,  # noqa: F401
    _pampl_constraints,
    _run_gtopt,
    _solve,
)

pytestmark = pytest.mark.integration


def _convert(dst: Path, *extra: str) -> Path:
    src = dst / "plp"
    src.mkdir(parents=True)
    for dat in _FIXTURE.glob("*.dat"):
        shutil.copy(dat, src / dat.name)
    out = dst / "case"
    res = subprocess.run(
        [
            sys.executable,
            "-m",
            "plp2gtopt.main",
            str(src),
            "-o",
            str(out),
            "-M",
            "monolithic",
            "--expand-water-rights",
            *extra,
        ],
        capture_output=True,
        text=True,
        timeout=120,
        check=False,
    )
    assert res.returncode == 0, f"plp2gtopt failed:\n{res.stdout}\n{res.stderr}"
    return out


def _flow_right(case: Path, name: str) -> dict[str, Any]:
    # gtopt's view: the agreements live in their own system_files fragments
    rights = load_case_system(case / f"{case.name}.json").get("flow_right_array", [])
    return next(fr for fr in rights if fr["name"] == name)


@pytest.fixture(scope="module", name="models")
def _models_fixture(gtopt, tmp_path_factory) -> dict[str, _Results]:
    out: dict[str, _Results] = {}
    for model in ("agreement", "plp"):
        case = _convert(
            tmp_path_factory.mktemp(f"irr_model_{model}"),
            "--irrigation-model",
            model,
        )
        out[model] = _solve(gtopt, case)
    return out


@pytest.mark.parametrize("model", ["agreement", "plp"])
class TestBothModels:
    def test_optimal(self, models, model):
        status = pd.read_csv(models[model].root / "solution.csv")
        assert (status["status_name"] == "optimal").all(), status

    def test_every_pampl_constraint_is_assembled(self, gtopt, models, model):
        case = models[model].case
        res = _run_gtopt(
            gtopt,
            case,
            "--lp-only",
            "--lp-file",
            str(case / "model_lp"),
            "--lp-compression",
            "none",
        )
        assert res.returncode == 0, res.stdout + res.stderr
        lp_text = "\n".join(
            p.read_text("utf-8", errors="replace") for p in case.glob("model_lp*.lp")
        ).lower()
        missing = [
            n
            for n in _pampl_constraints(case)
            if f"{n.lower()}_constraint" not in lp_text
        ]
        assert not missing, missing

    def test_no_negative_water_values(self, models, model):
        wv = models[model].frame("Reservoir", "water_value_dual", "reservoir_array")
        assert wv["value"].min() >= -_TOL, wv.nsmallest(5, "value")


class TestDifferences:
    def test_invernada_rule_and_economy(self, models):
        agreement = set(_pampl_constraints(models["agreement"].case))
        plp = set(_pampl_constraints(models["plp"].case))
        assert {"invernada_nivel", "invernada_ahorro_econ"} <= agreement
        assert not {"invernada_nivel", "invernada_ahorro_econ"} & plp
        assert "invernada_ledger_econ" in plp  # PLP IVMDEIF still spent

    def test_res105_shortfall_price(self, models):
        net = _flow_right(models["agreement"].case, "deficit_Melado")["uvalue"]
        plp = _flow_right(models["plp"].case, "deficit_Melado")["uvalue"]
        assert net < plp < 0

    def test_deficit_follows_each_hydrology(self, models):
        """PLP GetQsMaule: max(demand - inflow, 0) with the scenario's inflow."""
        r = models["plp"]
        carrier = _flow_right(r.case, "maule_qdef_riego")
        rule = carrier["fmin_rule"]
        inflow = sum(
            r.values("Flow", "flow_sol", "flow_array", name) for name in rule["flows"]
        )
        demand = {s["months"][0]: s["constant"] for s in rule["segments"]}
        month = r.stage_month
        floor = pd.Series(
            {
                key: max(demand[month[key[1]]] - q, 0.0) if demand[month[key[1]]] else 0
                for key, q in inflow.items()
            }
        )
        assert (r.flow_right("maule_qdef_riego") >= floor - _TOL).all()
        by_scenario = floor.unstack(0)
        assert (by_scenario.max(axis=1) - by_scenario.min(axis=1)).max() > 1.0

    def test_economy_saving_equals_release_above_inflow(self, models):
        r = models["agreement"]
        saving = r.volume_right("saving_sol", "invernada_vol_econ")
        release = r.flow_right("invernada_holgura_superior")
        assert (saving >= -_TOL).all()
        assert saving.sum() <= release.sum() + _TOL


def test_legacy_profile_cen_selects_plp_model(tmp_path):
    case = _convert(tmp_path, "--legacy-profile", "cen")
    names = set(_pampl_constraints(case))
    assert "invernada_nivel" not in names
    assert _flow_right(case, "maule_compensacion_elec")["fmax"] > 1000.0


# ---------------------------------------------------------------------------
# Laguna del Maule zone thresholds (maule_zone_thresholds + overrides)
# ---------------------------------------------------------------------------

#: (irrigation model, extra --irrigation-option values, upper boundary)
#: on the CEN plp_2y data (VReservaExtraord 129, VReservaOrdinaria 452).
_ZONE_CASES = {
    "agreement_curve2025": ("agreement", ["maule_zone_thresholds=curve2025"], 670.0),
    "plp_override": ("plp", ["maule_upper_min_hm3=650"], 650.0),
}


def _maule_pampl(case: Path) -> str:
    return "\n".join(p.read_text("utf-8") for p in sorted(case.rglob("*maule*.pampl")))


@pytest.fixture(scope="module", name="zone_models")
def _zone_models_fixture(gtopt, tmp_path_factory) -> dict[str, _Results]:
    out: dict[str, _Results] = {}
    for key, (model, options, _upper) in _ZONE_CASES.items():
        extra = ["--irrigation-model", model]
        for opt in options:
            extra += ["--irrigation-option", opt]
        case = _convert(tmp_path_factory.mktemp(f"irr_zones_{key}"), *extra)
        out[key] = _solve(gtopt, case)
    return out


@pytest.mark.parametrize("key", sorted(_ZONE_CASES))
class TestZoneThresholds:
    def test_threshold_reaches_the_pampl(self, zone_models, key):
        upper = _ZONE_CASES[key][2]
        text = _maule_pampl(zone_models[key].case)
        assert f"param v_zone_normal = {upper};" in text
        assert "param v_reserva_extraord = 129.0;" in text

    def test_optimal(self, zone_models, key):
        status = pd.read_csv(zone_models[key].root / "solution.csv")
        assert (status["status_name"] == "optimal").all(), status

    def test_every_pampl_constraint_is_assembled(self, gtopt, zone_models, key):
        case = zone_models[key].case
        res = _run_gtopt(
            gtopt,
            case,
            "--lp-only",
            "--lp-file",
            str(case / "model_lp"),
            "--lp-compression",
            "none",
        )
        assert res.returncode == 0, res.stdout + res.stderr
        lp_text = "\n".join(
            p.read_text("utf-8", errors="replace") for p in case.glob("model_lp*.lp")
        ).lower()
        missing = [
            n
            for n in _pampl_constraints(case)
            if f"{n.lower()}_constraint" not in lp_text
        ]
        assert not missing, missing

    def test_no_negative_water_values(self, zone_models, key):
        wv = zone_models[key].frame("Reservoir", "water_value_dual", "reservoir_array")
        assert wv["value"].min() >= -_TOL, wv.nsmallest(5, "value")


def test_default_conversion_zone_thresholds(models):
    # agreement: curve2025 (upper / intermediate boundary 670 hm3, JVRM
    # Memoria 2025-26); plp: plpmaulen.dat 129 + 452 = 581 hm3.
    assert "param v_zone_normal = 670.0;" in _maule_pampl(models["agreement"].case)
    assert "param v_zone_normal = 581.0;" in _maule_pampl(models["plp"].case)


def _laja_rule_at(rule: dict[str, Any], month: str, inflow: float) -> float:
    """Python evaluation of an inflow fmin_rule with a months filter."""
    active = None
    for seg in rule["segments"]:
        if month not in seg["months"]:
            continue
        if active is None or seg["volume"] <= inflow:
            active = seg
        else:
            break
    if active is None:
        return 0.0
    return max(active["constant"] + active["slope"] * inflow, rule["floor"])


def _laja_hoya_case(tmp_path: Path) -> Path:
    """Convert the fixture with --irrigation-model plp and one hoya Flow.

    The fixture has no hoya-intermedia Flows, so the lake's own inflow
    (ELTORO) stands in for them."""
    dst = tmp_path / "laja_hoya"
    src = dst / "plp"
    src.mkdir(parents=True)
    for dat in _FIXTURE.glob("*.dat"):
        shutil.copy(dat, src / dat.name)
    lajam = src / "plplajam.dat"
    text = lajam.read_text(encoding="latin-1")
    head, _, tail = text.partition("# Volumen maximo Lago Laja")
    head = head.split("# Numero Caudales Hoya Intermedia")[0]
    lajam.write_text(
        head
        + "# Numero Caudales Hoya Intermedia\n1\n"
        + "# Nombre Caudales Hoya Intermedia\n'ELTORO'\n"
        + "# Volumen maximo Lago Laja"
        + tail,
        encoding="latin-1",
    )
    out = dst / "case"
    res = subprocess.run(
        [
            sys.executable,
            "-m",
            "plp2gtopt.main",
            str(src),
            "-o",
            str(out),
            "-M",
            "monolithic",
            "--expand-water-rights",
            "--irrigation-model",
            "plp",
            # Keep the blank-injection districts (PLP drops them,
            # leelajam.f:290): the 1o_reg rows live on RIEGZACO.
            "--irrigation-option",
            "laja_districts=all",
        ],
        capture_output=True,
        text=True,
        timeout=120,
        check=False,
    )
    assert res.returncode == 0, f"plp2gtopt failed:\n{res.stdout}\n{res.stderr}"
    return out


def test_laja_qdefm_per_hydrology_builds_and_solves(gtopt, tmp_path):
    """laja_qdefm_inflow = hydrology on a 12-month case: the multi-month
    inflow rule (sorted by breakpoint across months, as gtopt requires)
    builds, solves, and pins the carrier at the rule value of the
    scenario's own inflow.  The fixture has no hoya-intermedia Flows, so
    the lake's own inflow (ELTORO) stands in for them."""
    out = _laja_hoya_case(tmp_path)
    rule = _flow_right(out, "laja_qdefm")["fmin_rule"]
    volumes = [seg["volume"] for seg in rule["segments"]]
    assert volumes == sorted(volumes)
    # Several months, at least one with a knee (flat piece, then -1).
    assert len({seg["months"][0] for seg in rule["segments"]}) > 1
    assert any(seg["volume"] > 0.0 for seg in rule["segments"])

    r = _solve(gtopt, out)
    flows = r.frame("Flow", "flow_sol", "flow_array")
    flows = flows[flows["name"].isin(rule["flows"])]
    blocks = flows.groupby(["scenario", "stage"])["value"].count()
    blocks = blocks / len(rule["flows"])
    inflow = flows.groupby(["scenario", "stage"])["value"].sum() / blocks
    carrier = r.values("FlowRight", "flow_sol", "flow_right_array", "laja_qdefm")
    for (scenario, stage), q in inflow.items():
        expected = _laja_rule_at(rule, r.stage_month[stage], q)
        got = carrier[(scenario, stage)] / blocks[(scenario, stage)]
        # Parquet results are float32.
        assert got == pytest.approx(expected, rel=1e-6, abs=1e-4), (
            scenario,
            stage,
            q,
        )


def test_delivery_shape_of_both_agreements(gtopt, tmp_path):
    """One irrigation flow per stage in the Laja and in the Maule solves,
    and the physical intakes then take the same flow in every block."""
    out = _convert(
        tmp_path,
        "--irrigation-option",
        "laja_delivery_shape=stage_uniform",
        "--irrigation-option",
        "res105_shape=stage_uniform",
    )
    rights = load_case_system(out / f"{out.name}.json")["flow_right_array"]
    uniform = [fr["name"] for fr in rights if fr.get("flow_mode") == "stage_uniform"]
    assert "maule_resolucion_105" in uniform
    assert any(name.endswith("_1o_reg") for name in uniform)
    _solve(gtopt, out)
    shapes = _intake_shapes(out)
    assert shapes, "no intake tied to a delivery"
    for name, spread in shapes.items():
        assert spread == pytest.approx(0.0, abs=1e-3), name


def _intake_shapes(case: Path) -> dict[str, float]:
    """Largest spread over the blocks of a stage [m3/s] of each intake."""
    text = "".join((case / f"{a}.pampl").read_text("utf-8") for a in ("laja", "maule"))
    rows = re.findall(
        r"constraint dist_anclaje_\S+ .*?flow_right\('([^']+)'\)\.flow =", text, re.S
    )
    rights = load_case_system(case / f"{case.name}.json")["flow_right_array"]
    uid = {fr["name"]: fr["uid"] for fr in rights}
    sol = read_stream_pandas(case / "results", "FlowRight/flow_sol")
    out: dict[str, float] = {}
    for name in rows:
        own = sol[sol["uid"] == uid[name]]
        cells = own.groupby(["scenario", "stage"])["value"]
        if len(own):
            out[name] = float((cells.max() - cells.min()).max())
    return out


def test_laja_primary_demand_per_hydrology(gtopt, tmp_path):
    """laja_primary_target = hydrology: the first irrigators' demand is
    PLP's re-set QPRiego = min(QP, QFiltHist + QHoya) of each scenario
    (genpdlajam.f:448-467), carried by laja_qpr, and the 1o_reg deficit
    is booked against it (delivered + deficit >= pct x qpr, the deficit
    priced like PLP qrhr).  A dry scenario lowers the demand instead of
    reporting a deficit against the nominal flow."""
    out = _laja_hoya_case(tmp_path)
    rule = _flow_right(out, "laja_qpr")["fmin_rule"]
    volumes = [seg["volume"] for seg in rule["segments"]]
    assert volumes == sorted(volumes)
    assert any(seg["slope"] == 1.0 for seg in rule["segments"])

    pampl = (out / "laja.pampl").read_text("utf-8")
    rows = re.findall(
        r"constraint laja_primario_(\S+?) .*?flow_right\('(\S+?)'\)\.flow - "
        r"([0-9.eE+-]+) \* sum\{b in stage\} dur\[b\] \* "
        r"flow_right\('(laja_qpr\S*?)'\)",
        pampl,
        flags=re.S,
    )
    assert rows, "no laja_primario_* rows"
    for _, deficit, _, _ in rows:
        fr = _flow_right(out, deficit)
        assert fr["target"] == 0.0
        assert "uvalue" in fr
    districts = {
        deficit.removesuffix("_deficit"): float(pct) for _, deficit, pct, _ in rows
    }
    for name in districts:
        fr = _flow_right(out, name)
        assert "target" not in fr and "fcost" not in fr

    r = _solve(gtopt, out)
    flows = r.frame("Flow", "flow_sol", "flow_array")
    flows = flows[flows["name"].isin(rule["flows"])]
    blocks = flows.groupby(["scenario", "stage"])["value"].count()
    blocks = blocks / len(rule["flows"])
    inflow = flows.groupby(["scenario", "stage"])["value"].sum() / blocks
    qpr = r.values("FlowRight", "flow_sol", "flow_right_array", "laja_qpr")
    for (scenario, stage), q in inflow.items():
        if (scenario, stage) not in qpr:
            continue
        expected = _laja_rule_at(rule, r.stage_month[stage], q)
        got = qpr[(scenario, stage)] / blocks[(scenario, stage)]
        assert got == pytest.approx(expected, rel=1e-6, abs=1e-4)
    for name, pct in districts.items():
        delivered = r.values("FlowRight", "flow_sol", "flow_right_array", name)
        deficit = r.values(
            "FlowRight", "flow_sol", "flow_right_array", f"{name}_deficit"
        )
        for key, demand in qpr.items():
            # Parquet results are float32: absolute slack on the sums.
            assert delivered.get(key, 0.0) + deficit.get(key, 0.0) >= (
                pct * demand - 1e-3
            ), (name, key)
            # Never a deficit beyond the (re-set) demand.
            assert deficit.get(key, 0.0) <= pct * demand + 1e-3, (name, key)
