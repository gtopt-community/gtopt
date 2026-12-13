# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for gtopt_emission_dual."""

from __future__ import annotations

import importlib
import json
import runpy
import shutil
import subprocess
import sys
from pathlib import Path

import pandas as pd
import pytest

from gtopt_emission_dual.main import (
    emission_value_duals,
    emissions_overrides,
    main,
    read_storage_duals,
    run_emissions_solve,
    write_tables,
)

# The package re-exports ``main`` (the function): reach the module itself.
mod = importlib.import_module("gtopt_emission_dual.main")


def _write_dual(out: Path, cls: str, field: str, df: pd.DataFrame, fmt: str) -> None:
    d = out / cls
    d.mkdir(parents=True, exist_ok=True)
    if fmt == "parquet":
        df.to_parquet(d / f"{field}.parquet", index=False)
    elif fmt == "shards":
        df.to_csv(d / f"{field}_s0_p0.csv", index=False)
    else:  # legacy wide csv
        wide = df.pivot_table(
            index=["scenario", "stage", "block"], columns="uid", values="value"
        )
        wide.columns = [f"uid:{c}" for c in wide.columns]
        wide.reset_index().to_csv(d / f"{field}.csv", index=False)


def _dual_frame(values: list[float], uid: int = 1) -> pd.DataFrame:
    return pd.DataFrame(
        {
            "scenario": [1] * len(values),
            "stage": [1] * len(values),
            "block": list(range(1, len(values) + 1)),
            "uid": [uid] * len(values),
            "value": values,
        }
    )


def test_overrides_set_objective_and_optional_zone() -> None:
    assert emissions_overrides() == ["model_options.objective_mode=emissions"]
    assert emissions_overrides("home") == [
        "model_options.objective_mode=emissions",
        "model_options.emission_slack_zone=home",
    ]


@pytest.mark.parametrize("fmt", ["parquet", "shards", "wide"])
def test_read_storage_duals_all_layouts(tmp_path: Path, fmt: str) -> None:
    _write_dual(tmp_path, "Reservoir", "water_value_dual", _dual_frame([0.1, 0.2]), fmt)
    duals = read_storage_duals(tmp_path)
    assert set(duals) == {"Reservoir"}
    df = duals["Reservoir"]
    assert list(df.columns) == ["scenario", "stage", "block", "uid", "value"]
    assert df["uid"].tolist() == [1, 1]
    assert df["value"].tolist() == pytest.approx([0.1, 0.2])


def test_emission_value_duals_units_and_cost_merge(tmp_path: Path) -> None:
    em = {
        "Reservoir": _dual_frame([0.1, 0.2]),
        "Battery": _dual_frame([0.5], uid=7),
    }
    cost = {"Reservoir": _dual_frame([1.0, 2.0])}
    tables = emission_value_duals(em, cost)
    res = tables["Reservoir"]
    assert set(res["unit"]) == {"tCO2e/hm3"}
    assert set(res["objective_mode"]) == {"emissions"}
    assert res["cost_value"].tolist() == pytest.approx([1.0, 2.0])
    bat = tables["Battery"]
    assert set(bat["unit"]) == {"tCO2e/MWh"}
    assert "cost_value" not in bat.columns

    paths = write_tables(tables, tmp_path)
    assert sorted(p.relative_to(tmp_path).as_posix() for p in paths) == [
        "Battery/emission_value_dual.parquet",
        "Reservoir/emission_value_dual.parquet",
    ]
    back = pd.read_parquet(tmp_path / "Reservoir" / "emission_value_dual.parquet")
    assert back["value"].tolist() == pytest.approx([0.1, 0.2])


def test_run_emissions_solve_builds_command(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    calls: list[list[str]] = []

    def fake_run(cmd: list[str], check: bool) -> None:
        assert check
        calls.append(cmd)

    monkeypatch.setattr(mod.subprocess, "run", fake_run)
    out = tmp_path / "run"
    run_emissions_solve(
        tmp_path / "case.json",
        out,
        gtopt_bin="gtopt",
        slack_zone="home",
        extra_args=["--solver", "highs"],
    )
    assert out.is_dir()
    assert calls == [
        [
            "gtopt",
            str(tmp_path / "case.json"),
            "-d",
            str(out),
            "--set",
            "model_options.objective_mode=emissions",
            "--set",
            "model_options.emission_slack_zone=home",
            "--solver",
            "highs",
        ]
    ]


def test_main_reuses_existing_output(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    em = tmp_path / "em"
    cost = tmp_path / "cost"
    _write_dual(em, "Battery", "energy_dual", _dual_frame([0.5]), "parquet")
    _write_dual(cost, "Battery", "energy_dual", _dual_frame([5.0]), "parquet")
    out = tmp_path / "out"
    rc = main(
        [
            str(tmp_path / "case.json"),
            "--out",
            str(out),
            "--emissions-output",
            str(em),
            "--cost-output",
            str(cost),
        ]
    )
    assert rc == 0
    assert "emission_value_dual.parquet" in capsys.readouterr().out
    df = pd.read_parquet(out / "Battery" / "emission_value_dual.parquet")
    assert df["cost_value"].tolist() == pytest.approx([5.0])


def test_main_errors(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    case = str(tmp_path / "case.json")
    # Output directory without storage duals.
    (tmp_path / "empty").mkdir()
    assert (
        main(
            [
                case,
                "--out",
                str(tmp_path / "o"),
                "--emissions-output",
                str(tmp_path / "empty"),
            ]
        )
        == 1
    )
    # No gtopt binary anywhere.
    monkeypatch.setattr(mod, "find_gtopt_binary", lambda: None)
    assert main([case, "--out", str(tmp_path / "o")]) == 2

    # gtopt fails.
    def failing(*_a: object, **_k: object) -> None:
        raise subprocess.CalledProcessError(3, ["gtopt"])

    monkeypatch.setattr(mod.subprocess, "run", failing)
    assert main([case, "--out", str(tmp_path / "o"), "--gtopt", "gtopt", "-v"]) == 1


def test_module_entry_point(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(sys, "argv", ["gtopt_emission_dual", "--help"])
    with pytest.raises(SystemExit) as exc:
        runpy.run_module("gtopt_emission_dual", run_name="__main__")
    assert exc.value.code == 0


# ── End to end: solve a hydro-thermal pair and a battery case ──────────────

_HYDRO_CASE = {
    "options": {
        "output_format": "parquet",
        "model_options": {
            "use_single_bus": True,
            "scale_objective": 1,
            "demand_fail_cost": 1000,
        },
    },
    "simulation": {
        "annual_discount_rate": 0.0,
        "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1}],
        "stage_array": [{"uid": 1, "first_block": 0, "count_block": 2}],
        "scenario_array": [{"uid": 1, "probability_factor": 1}],
    },
    "system": {
        "name": "emission_dual_e2e",
        "bus_array": [{"uid": 1, "name": "b1"}],
        "junction_array": [
            {"uid": 1, "name": "j_top"},
            {"uid": 2, "name": "j_bot", "drain": True},
        ],
        "waterway_array": [
            {"uid": 1, "name": "ww_turb", "junction_a": 1, "junction_b": 2,
             "fmin": 0, "fmax": 100},
            {"uid": 2, "name": "ww_spill", "junction_a": 1, "junction_b": 2,
             "fmin": 0, "fmax": 10000},
        ],
        "reservoir_array": [
            {"uid": 1, "name": "rsv", "junction": 1, "capacity": 8, "emin": 0,
             "emax": 8, "eini": 0, "flow_conversion_rate": 3.6}
        ],
        "flow_array": [
            {"uid": 1, "name": "rain", "direction": 1, "junction": 1, "discharge": 4}
        ],
        "generator_array": [
            {"uid": 1, "name": "g_hydro", "bus": 1, "gcost": 0, "capacity": 100},
            {"uid": 2, "name": "g_thermal", "bus": 1, "gcost": 5, "capacity": 100},
        ],
        "turbine_array": [
            {"uid": 1, "name": "t", "waterway": 1, "generator": 1,
             "production_factor": 1}
        ],
        "demand_array": [{"uid": 1, "name": "d", "bus": 1, "capacity": 6}],
        "emission_array": [{"uid": 1, "name": "co2"}],
        "emission_zone_array": [
            {"uid": 1, "name": "z", "emission": "co2", "price": 35}
        ],
        "emission_source_array": [
            {"uid": 1, "name": "thermal_co2", "generator": "g_thermal",
             "zone": "z", "emission": "co2", "rate": 0.5}
        ],
    },
}  # fmt: skip


def test_end_to_end_carbon_value_of_water(tmp_path: Path) -> None:
    exe = shutil.which("gtopt")
    if exe is None:
        pytest.skip("gtopt binary not available")
    case = tmp_path / "case.json"
    case.write_text(json.dumps(_HYDRO_CASE), encoding="utf-8")
    cost_out = tmp_path / "cost"
    subprocess.run(  # noqa: S603 - argv list, no shell
        [exe, str(case), "-d", str(cost_out)], check=True
    )
    out = tmp_path / "dual"
    assert (
        main(
            [
                str(case),
                "--out",
                str(out),
                "--gtopt",
                exe,
                "--cost-output",
                str(cost_out),
            ]
        )
        == 0
    )
    df = pd.read_parquet(out / "Reservoir" / "emission_value_dual.parquet")
    assert not df.empty
    last = df[df["block"] == 2]
    # Thermal marginal in both objectives: the carbon value of water is
    # the thermal emission rate (0.5 tCO2-eq/MWh, one zone so weight 1)
    # where the cost value is its gcost plus the carbon charge
    # (5 + 0.5 · 35 $/MWh); tCO2-eq duals.
    ratio = (last["value"] / last["cost_value"]).abs()
    assert ratio.tolist() == pytest.approx([0.5 / (5.0 + 0.5 * 35.0)], rel=1e-6)


def test_run_emissions_solve_forwards_input_directory(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """The case input_directory is resolved against the planning JSON."""
    calls: list[list[str]] = []

    def fake_run(cmd: list[str], check: bool) -> None:
        assert check
        calls.append(cmd)

    monkeypatch.setattr(mod.subprocess, "run", fake_run)
    case = tmp_path / "case"
    case.mkdir()
    (case / "case.json").write_text(
        json.dumps({"options": {"input_directory": "input"}})
    )
    out = tmp_path / "run"
    run_emissions_solve(case / "case.json", out, gtopt_bin="gtopt", slack_zone=None)
    assert calls[0][:4] == ["gtopt", str(case / "case.json"), "-d", str(out)]
    assert calls[0][4:6] == [
        "--set",
        f"input_directory={case / 'input'}",
    ]


def test_run_emissions_solve_without_input_directory(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """No input_directory in the case: no extra --set, command unchanged."""
    calls: list[list[str]] = []

    def fake_run(cmd: list[str], check: bool) -> None:
        assert check
        calls.append(cmd)

    monkeypatch.setattr(mod.subprocess, "run", fake_run)
    case = tmp_path / "case"
    case.mkdir()
    (case / "case.json").write_text(json.dumps({"options": {}}))
    run_emissions_solve(case / "case.json", tmp_path / "run", gtopt_bin="gtopt")
    assert calls[0] == [
        "gtopt",
        str(case / "case.json"),
        "-d",
        str(tmp_path / "run"),
        "--set",
        "model_options.objective_mode=emissions",
    ]
