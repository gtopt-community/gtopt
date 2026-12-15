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

import json
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Any

import pandas as pd
import pytest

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
    planning = json.loads((case / f"{case.name}.json").read_text("utf-8"))
    rights = planning["system"].get("flow_right_array", [])
    for path in case.glob("*_water_rights.json"):
        rights += json.loads(path.read_text("utf-8")).get("flow_right_array", [])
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


def test_default_conversion_keeps_plp_thresholds(models):
    for model in ("agreement", "plp"):
        text = _maule_pampl(models[model].case)
        assert "param v_zone_normal = 581.0;" in text
