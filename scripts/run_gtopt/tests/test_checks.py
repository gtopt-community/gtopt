# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Pre-flight checks: JSON syntax, input-file references, output dir, filters."""

import json
from pathlib import Path

from run_gtopt._checks import (
    available_checks,
    check_input_files,
    check_json_syntax,
    check_output_directory,
    run_preflight_checks,
)


def _write_json(path: Path, data: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(data))


def test_check_json_syntax_ok(tmp_path: Path):
    """Valid JSON passes."""
    p = tmp_path / "plan.json"
    _write_json(p, {"system": {}, "simulation": {}})
    result = check_json_syntax(p)
    assert result.passed
    assert not result.errors


def test_check_json_syntax_invalid(tmp_path: Path):
    """Invalid JSON returns error."""
    p = tmp_path / "bad.json"
    p.write_text("{ invalid }")
    result = check_json_syntax(p)
    assert not result.passed
    assert any("syntax error" in e.lower() for e in result.errors)


def test_check_json_syntax_empty(tmp_path: Path):
    """Empty file is an error."""
    p = tmp_path / "empty.json"
    p.write_text("")
    result = check_json_syntax(p)
    assert not result.passed
    assert any("empty" in e.lower() for e in result.errors)


def test_check_json_syntax_missing(tmp_path: Path):
    """Non-existent file is an error."""
    result = check_json_syntax(tmp_path / "nope.json")
    assert not result.passed
    assert any("does not exist" in e for e in result.errors)


def test_check_json_syntax_not_object(tmp_path: Path):
    """JSON array root is an error."""
    p = tmp_path / "array.json"
    p.write_text("[1, 2, 3]")
    result = check_json_syntax(p)
    assert not result.passed
    assert any("object" in e.lower() for e in result.errors)


def test_check_input_files_ok(tmp_path: Path):
    """No issues when input dir and files exist."""
    case = tmp_path / "case"
    case.mkdir()
    input_dir = case / "input"
    input_dir.mkdir()
    (input_dir / "Generator").mkdir()
    (input_dir / "Generator" / "pmax.parquet").write_text("")

    plan = {
        "options": {"input_directory": "input", "input_format": "parquet"},
        "system": {"generator_array": [{"uid": 1, "name": "g1", "pmax": "pmax"}]},
    }
    json_path = case / "case.json"
    _write_json(json_path, plan)
    result = check_input_files(json_path)
    assert result.passed
    assert not result.warnings


def test_check_input_files_missing_dir(tmp_path: Path):
    """Missing input_directory is reported."""
    plan = {"options": {"input_directory": "no_such_dir"}, "system": {}}
    json_path = tmp_path / "plan.json"
    _write_json(json_path, plan)
    result = check_input_files(json_path)
    assert any("does not exist" in w for w in result.warnings)


def test_check_output_directory_ok(tmp_path: Path):
    """Writable output directory passes."""
    plan = {"options": {"output_directory": str(tmp_path / "results")}}
    json_path = tmp_path / "plan.json"
    _write_json(json_path, plan)
    result = check_output_directory(json_path)
    assert result.passed


def test_check_output_directory_bad_parent(tmp_path: Path):
    """Non-existent parent is an error."""
    plan = {"options": {"output_directory": "/no/such/parent/results"}}
    json_path = tmp_path / "plan.json"
    _write_json(json_path, plan)
    result = check_output_directory(json_path)
    assert not result.passed
    assert any("does not exist" in e for e in result.errors)


def test_json_syntax_warns_missing_sections(tmp_path: Path):
    """Missing system/simulation sections produce warnings, not errors."""
    p = tmp_path / "plan.json"
    _write_json(p, {"options": {}})
    result = check_json_syntax(p)
    assert result.passed  # passed but with warnings
    assert any("system" in w for w in result.warnings)


def test_input_files_missing_file_reference(tmp_path: Path):
    """Missing file-referenced data produces a warning."""
    case = tmp_path / "case"
    case.mkdir()
    input_dir = case / "input"
    input_dir.mkdir()
    (input_dir / "Generator").mkdir()

    plan = {
        "options": {"input_directory": "input", "input_format": "parquet"},
        "system": {"generator_array": [{"uid": 1, "name": "g1", "pmax": "pmax"}]},
    }
    json_path = case / "case.json"
    _write_json(json_path, plan)
    result = check_input_files(json_path)
    assert any("missing" in w.lower() for w in result.warnings)


def test_input_files_skips_cross_reference_fields(tmp_path: Path):
    """Cross-reference fields are not treated as file references."""
    case = tmp_path / "case"
    case.mkdir()
    (case / "input").mkdir()

    plan = {
        "options": {"input_directory": "input"},
        "system": {
            "turbine_array": [
                {
                    "uid": 1,
                    "name": "t1",
                    "generator": "g1",
                    "flow": "f1",
                    "junction": "j1",
                }
            ]
        },
    }
    json_path = case / "case.json"
    _write_json(json_path, plan)
    result = check_input_files(json_path)
    assert not any("generator" in w.lower() for w in result.warnings)


def test_input_files_cross_class_reference(tmp_path: Path):
    """Cross-class file reference (OtherClass@field) is handled."""
    case = tmp_path / "case"
    case.mkdir()
    input_dir = case / "input"
    input_dir.mkdir()
    (input_dir / "Flow").mkdir()
    (input_dir / "Flow" / "discharge.parquet").write_text("")

    plan = {
        "options": {"input_directory": "input"},
        "system": {
            "generator_profile_array": [
                {
                    "uid": 1,
                    "name": "gp1",
                    "generator": "g1",
                    "profile": "Flow@discharge",
                }
            ]
        },
    }
    json_path = case / "case.json"
    _write_json(json_path, plan)
    result = check_input_files(json_path)
    assert not any("missing" in w.lower() for w in result.warnings)


def test_output_directory_existing_writable(tmp_path: Path):
    """Existing writable output dir passes."""
    out = tmp_path / "results"
    out.mkdir()
    plan = {"options": {"output_directory": str(out)}}
    json_path = tmp_path / "plan.json"
    _write_json(json_path, plan)
    result = check_output_directory(json_path)
    assert result.passed


def test_preflight_checks_bad_json(tmp_path: Path):
    """Preflight fails immediately on bad JSON syntax."""
    p = tmp_path / "bad.json"
    p.write_text("{ invalid }")
    ok = run_preflight_checks(p)
    assert not ok


def test_preflight_checks_good_json(tmp_path: Path):
    """Preflight passes on valid minimal JSON."""
    case = tmp_path / "case"
    case.mkdir()
    plan = {
        "options": {"input_directory": ".", "output_directory": str(case / "results")},
        "system": {},
        "simulation": {},
    }
    json_path = case / "plan.json"
    _write_json(json_path, plan)
    ok = run_preflight_checks(json_path)
    assert ok


def test_preflight_strict_mode(tmp_path: Path):
    """Strict mode aborts on warnings."""
    case = tmp_path / "case"
    case.mkdir()
    (case / "input").mkdir()
    (case / "input" / "Generator").mkdir()

    plan = {
        "options": {"input_directory": "input"},
        "system": {"generator_array": [{"uid": 1, "name": "g1", "pmax": "pmax"}]},
        "simulation": {},
    }
    json_path = case / "plan.json"
    _write_json(json_path, plan)
    ok = run_preflight_checks(json_path, strict=True)
    assert not ok


def test_preflight_with_enabled_filter(tmp_path: Path):
    """Only enabled checks run."""
    p = tmp_path / "plan.json"
    _write_json(p, {"system": {}, "simulation": {}, "options": {}})
    ok = run_preflight_checks(p, enabled={"json_syntax"})
    assert ok


def test_available_checks():
    """available_checks returns pre and post check names."""
    checks = available_checks()
    assert "pre" in checks
    assert "post" in checks
    assert "json_syntax" in checks["pre"]
    assert "check_lp" in checks["post"]


def test_input_files_checks_every_contract_array(tmp_path: Path):
    """File references of newer elements (LNG, gas, carriers) are checked too."""
    case = tmp_path / "case"
    case.mkdir()
    input_dir = case / "input"
    input_dir.mkdir()
    (input_dir / "LngTerminal").mkdir()
    (input_dir / "LngTerminal" / "delivery.parquet").write_bytes(b"")

    plan = {
        "options": {"input_directory": "input", "input_format": "parquet"},
        "system": {
            "lng_terminal_array": [{"uid": 1, "name": "t1", "delivery": "delivery"}],
            "gas_demand_array": [{"uid": 1, "name": "d1", "load": "load"}],
            "hydrogen_demand_array": [{"uid": 1, "name": "h1", "lmax": "lmax"}],
        },
    }
    json_path = case / "case.json"
    _write_json(json_path, plan)
    result = check_input_files(json_path)
    missing = " ".join(result.warnings)
    assert "LngTerminal/delivery" not in missing
    assert "GasDemand/load" in missing
    assert "HydrogenDemand/lmax" in missing


def test_input_files_class_map_is_the_contract():
    """Every System array of the contract maps to its ClassName directory."""
    from gtopt_shared.json_contracts import (  # pylint: disable=import-outside-toplevel
        array_types,
    )

    arrays = array_types("System")
    assert arrays["lng_terminal_array"] == "LngTerminal"
    assert arrays["reservoir_seepage_array"] == "ReservoirSeepage"
    assert {"gas_pipe_array", "inertia_zone_array", "allowance_pool_array"} <= set(
        arrays
    )
