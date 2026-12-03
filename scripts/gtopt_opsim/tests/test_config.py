# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Scenario parsing and validation."""

from __future__ import annotations

import json
import math
from pathlib import Path
from typing import Any

import pytest

from gtopt_opsim.config import (
    ConfigError,
    ProfileSpec,
    UnitSpec,
    apply_overrides,
    load_scenario,
    scenario_from_dict,
)


def test_example_parses(example: dict[str, Any]) -> None:
    sc = scenario_from_dict(example)
    assert [u.name for u in sc.units] == ["coal", "ccgt", "peaker", "solar"]
    assert sc.unit("solar").renewable
    assert not sc.unit("coal").renewable
    assert sc.unit("ccgt").marginal_cost(100.0) == pytest.approx(45.0 + 4.0)
    assert sc.network.check == "dc"
    with pytest.raises(KeyError):
        sc.unit("nope")


def test_defaults_minimal() -> None:
    sc = scenario_from_dict(
        {
            "units": [{"name": "g"}],
            "demands": [{"name": "d", "profile": "p"}],
            "profiles": {"p": {"value": 50.0}},
        }
    )
    assert sc.options.step_s == 4.0
    assert sc.engine.kind == "merit"
    assert sc.agc.allocation == "participation"
    assert sc.replay is None
    assert sc.unit("g").ramp_up == math.inf


@pytest.mark.parametrize(
    ("patch", "match"),
    [
        ({"bogus": 1}, "unknown section"),
        ({"options": {"step_s": 0}}, "step_s"),
        ({"options": {"substep_s": 10.0}}, "substep_s"),
        ({"options": {"duration_s": 1.0}}, "duration_s"),
        ({"options": {"log_every": 0}}, "log_every"),
        ({"options": {"typo": 1}}, "unknown key"),
        ({"system": {"f0_hz": 0}}, "f0_hz"),
        ({"system": {"inertia_s": 0}}, "inertia_s"),
        ({"system": {"load_damping": -1}}, "load_damping"),
        ({"system": {"bias_mw_per_0p1hz": 5.0}}, "negative"),
        ({"system": {"epsilon1_hz": 0}}, "epsilon1"),
        ({"system": {"epsilon10_hz": 0}}, "epsilon10"),
        ({"system": {"ufls_fraction": 0}}, "ufls_fraction"),
        ({"scada": {"latency_s": -1}}, "latency_s"),
        ({"scada": {"noise_mw": -1}}, "noise"),
        ({"scada": {"dropout": 1.0}}, "dropout"),
        ({"agc": {"cycle_s": 0}}, "cycle_s"),
        ({"agc": {"allocation": "x"}}, "allocation"),
        ({"agc": {"engine_period_s": 0}}, "engine_period_s"),
        ({"agc": {"kp": -1}}, "gains"),
        ({"agc": {"filter_s": -1}}, "filter_s"),
        ({"engine": {"kind": "x"}}, "engine.kind"),
        ({"engine": {"period_s": 0}}, "period_s"),
        ({"engine": {"deadline_s": 0}}, "deadline_s"),
        ({"engine": {"latency": "x"}}, "engine.latency"),
        ({"engine": {"latency_s": -1}}, "latency_s"),
        ({"engine": {"fallback": "x"}}, "fallback"),
        ({"engine": {"base_profile": "x"}}, "base_profile"),
        ({"engine": {"horizon_s": 10}}, "horizon_s"),
        ({"engine": {"forecast_correction": "x"}}, "forecast_correction"),
        ({"network": {"check": "ac"}}, "network.check"),
        ({"network": {"check": "dc", "buses": []}}, "needs buses"),
        ({"replay": {"path": ""}}, "replay.path"),
        ({"replay": {"path": "x", "interpolation": "x"}}, "interpolation"),
        ({"replay": {"path": "x", "time_unit": "h"}}, "time_unit"),
        ({"units": []}, "needs units"),
        ({"demands": []}, "needs demands"),
    ],
)
def test_invalid_sections(
    example: dict[str, Any], patch: dict[str, Any], match: str
) -> None:
    example.update(patch)
    with pytest.raises(ConfigError, match=match):
        scenario_from_dict(example)


def test_cross_checks(example: dict[str, Any]) -> None:
    bad = json.loads(json.dumps(example))
    bad["units"].append(dict(bad["units"][0]))
    with pytest.raises(ConfigError, match="duplicate unit"):
        scenario_from_dict(bad)
    bad = json.loads(json.dumps(example))
    bad["demands"].append(dict(bad["demands"][0]))
    with pytest.raises(ConfigError, match="duplicate demand"):
        scenario_from_dict(bad)
    bad = json.loads(json.dumps(example))
    bad["demands"][0]["name"] = "coal"
    with pytest.raises(ConfigError, match="overlap"):
        scenario_from_dict(bad)
    bad = json.loads(json.dumps(example))
    bad["demands"][0]["profile"] = "missing"
    with pytest.raises(ConfigError, match="unknown profile"):
        scenario_from_dict(bad)
    bad = json.loads(json.dumps(example))
    bad["units"][0]["bus"] = "b9"
    with pytest.raises(ConfigError, match="unknown bus"):
        scenario_from_dict(bad)
    bad = json.loads(json.dumps(example))
    bad["network"]["lines"][0]["bus_b"] = "b9"
    with pytest.raises(ConfigError, match="unknown bus"):
        scenario_from_dict(bad)
    # In replay mode the profiles are optional.
    ok = json.loads(json.dumps(example))
    ok["demands"][0]["profile"] = "missing"
    ok["replay"] = {"path": "x.csv"}
    assert scenario_from_dict(ok).replay is not None


@pytest.mark.parametrize(
    ("unit", "match"),
    [
        ({"name": ""}, "name"),
        ({"name": "g", "pmin": 5, "pmax": 1}, "pmin"),
        ({"name": "g", "ramp_up": 0}, "ramps"),
        ({"name": "g", "cost": [1.0]}, "cost"),
        ({"name": "g", "droop": 0}, "droop"),
        ({"name": "g", "delay_s": -1}, "delay"),
        ({"name": "g", "governor_s": 0}, "governor_s"),
        ({"name": "g", "pf": -1}, "pf"),
    ],
)
def test_invalid_unit(unit: dict[str, Any], match: str) -> None:
    with pytest.raises(ConfigError, match=match):
        UnitSpec(**unit)


def test_missing_required_key() -> None:
    with pytest.raises(ConfigError, match="units"):
        scenario_from_dict({"units": [{"pmax": 5}], "demands": []})


@pytest.mark.parametrize(
    ("spec", "match"),
    [
        ({"kind": "x"}, "kind"),
        ({"interpolation": "x"}, "interpolation"),
        ({"kind": "points"}, "needs points"),
        ({"kind": "points", "points": [[5, 1], [1, 1]]}, "sorted"),
        ({"kind": "solar", "sunrise_h": 10, "sunset_h": 9}, "sunset"),
        ({"shocks": [[10, 5, 0.5]]}, "shock"),
        ({"error": {"sigma_mw": -1}}, "sigma"),
        ({"error": {"phi_per_min": 1.0}}, "phi"),
        ({"error": {"bogus": 1.0}}, "unknown key"),
    ],
)
def test_invalid_profile(spec: dict[str, Any], match: str) -> None:
    with pytest.raises(ConfigError, match=match):
        ProfileSpec(**spec).error_spec()


def test_invalid_lines_and_demands(example: dict[str, Any]) -> None:
    for line, match in [
        ({"reactance": 0}, "reactance"),
        ({"rating": 0}, "rating"),
        ({"bus_b": "b1"}, "bus_a == bus_b"),
    ]:
        data = json.loads(json.dumps(example))
        data["network"]["lines"][0].update(line)
        with pytest.raises(ConfigError, match=match):
            scenario_from_dict(data)
    data = json.loads(json.dumps(example))
    data["demands"][0] = {"name": ""}
    with pytest.raises(ConfigError, match="demand name"):
        scenario_from_dict(data)
    data["demands"][0] = {"name": "d"}
    with pytest.raises(ConfigError, match="profile must be set"):
        scenario_from_dict(data)


def test_overrides(example: dict[str, Any]) -> None:
    out = apply_overrides(
        example,
        [
            "engine.period_s=60",
            "engine.kind=participation",
            "units.0.pmax=210",
            "events.0=5m trip coal",
            "new.section.key=[1, 2]",
        ],
    )
    assert out["engine"]["period_s"] == 60
    assert out["engine"]["kind"] == "participation"
    assert out["units"][0]["pmax"] == 210
    assert out["events"][0] == "5m trip coal"
    assert out["new"]["section"]["key"] == [1, 2]
    assert example["engine"]["period_s"] == 300.0  # input untouched
    with pytest.raises(ConfigError, match="key=value"):
        apply_overrides(example, ["engine.period_s"])


def test_load_scenario_resolves_replay(tmp_path: Path, example: dict[str, Any]) -> None:
    example["replay"] = {"path": "truth.csv"}
    path = tmp_path / "sc.json"
    path.write_text(json.dumps(example), encoding="utf-8")
    sc = load_scenario(path, ["options.seed=7"])
    assert sc.options.seed == 7
    assert sc.replay is not None
    assert Path(sc.replay.path) == tmp_path / "truth.csv"
    example["replay"] = {"path": str(tmp_path / "abs.csv")}
    path.write_text(json.dumps(example), encoding="utf-8")
    assert load_scenario(path).replay.path == str(tmp_path / "abs.csv")  # type: ignore[union-attr]
    path.write_text("[1, 2]", encoding="utf-8")
    with pytest.raises(ConfigError, match="JSON object"):
        load_scenario(path)
