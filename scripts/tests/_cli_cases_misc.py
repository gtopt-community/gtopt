# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""E2E smoke cases for public scripts not covered by the themed modules."""

from __future__ import annotations

import json
import shutil

from _cli_e2e import CASES_DIR, CliRun, e2e, load_json


def _mini_collection(ctx: CliRun):
    """A one-case ``gtopt-cases``-style collection around ieee_4b_ori."""
    root = ctx.tmp_path / "collection"
    case_dir = root / "ieee" / "case"
    case_dir.mkdir(parents=True)
    shutil.copy(CASES_DIR / "ieee_4b_ori" / "ieee_4b_ori.json", case_dir)
    catalog = {
        "cases": [
            {
                "id": "ieee/ieee_4b_ori",
                "path": "ieee",
                "application": "daily_scheduling",
                "case_json": "case/ieee_4b_ori.json",
            }
        ]
    }
    (root / "catalog.json").write_text(json.dumps(catalog), encoding="utf-8")
    return root


@e2e("gtopt_check_cases")
def case_missing_catalog(ctx: CliRun) -> None:
    """A directory without catalog.json is a clean usage error (rc 2)."""
    res = ctx.run(["--repo", ctx.tmp_path], expect_rc=2)
    assert "no catalog.json" in res.stderr


@e2e("gtopt_check_cases", needs_gtopt=True)
def case_update_then_check(ctx: CliRun) -> None:
    """``--update`` records the LP size; a second run then matches it."""
    root = _mini_collection(ctx)
    common = ["--repo", root, "--workdir", ctx.tmp_path / "work", "--threads", "1"]
    ctx.run([*common, "--update"])
    size = load_json(root / "catalog.json")["cases"][0]["size"]["lp"]
    assert size["rows"] > 0 and size["cols"] > 0, size
    res = ctx.run(common)
    assert "0 with problems" in res.stdout, res.stdout


@e2e("gtopt_compare_runs")
def case_compare_runs_self_and_perturbed(ctx: CliRun) -> None:
    """Two copies of a synthetic gtopt output: equal (rc 0), then perturbed (rc 1)."""
    import pandas as pd  # pylint: disable=import-outside-toplevel

    from gtopt_shared.testing.tiny_cases import (  # pylint: disable=import-outside-toplevel
        write_tiny_case,
        write_tiny_results,
    )

    runs = []
    for name in ("a", "b"):
        write_tiny_case(ctx.tmp_path / name)
        runs.append(write_tiny_results(ctx.tmp_path / name / "results"))
    report = ctx.tmp_path / "report.json"
    res = ctx.run([*runs, "--json", report])
    assert "PASS" in res.stdout
    assert load_json(report)["passed"] is True
    gen = runs[1] / "Generator" / "generation_sol.parquet"
    df = pd.read_parquet(gen)
    df["value"] *= 1.5
    df.to_parquet(gen, index=False)
    res = ctx.run([*runs, "--csv", ctx.tmp_path / "csv"], expect_rc=1)
    assert "FAIL" in res.stdout
    assert (ctx.tmp_path / "csv" / "elements.csv").stat().st_size > 0
    ctx.run([runs[0], ctx.tmp_path / "missing"], expect_rc=2)


@e2e("gtopt_usage")
def case_usage_theta_per_direction(ctx: CliRun) -> None:
    """θ per technology, service and direction from two synthetic runs."""
    import pandas as pd  # pylint: disable=import-outside-toplevel

    from gtopt_usage.tests.test_gtopt_usage import (  # pylint: disable=import-outside-toplevel
        UPDN_PARAMS,
        _base_run,
        _sscc_run_updn,
    )

    base = _base_run(ctx.tmp_path / "a")
    sscc = _sscc_run_updn(ctx.tmp_path / "b")
    params = ctx.tmp_path / "wear.json"
    params.write_text(json.dumps(UPDN_PARAMS), encoding="utf-8")
    out = ctx.tmp_path / "theta"
    ctx.run(["theta", base, sscc, "--params", params, "--csv", out])
    theta = pd.read_csv(out / "theta.csv")
    gt = theta[theta["technology"] == "gas_turbine"].set_index(
        ["service", "direction"]
    )["theta_maintenance"]
    assert gt[("cpf", "up")] > gt[("cpf", "dn")] > 0, gt
    ctx.run(["usage", ctx.tmp_path / "missing"], expect_rc=2)


@e2e("gtopt_emission_dual", needs_gtopt=True)
def case_emission_dual_hydro(ctx: CliRun) -> None:
    """Carbon value of stored water from the emissions-objective solve."""
    import pandas as pd  # pylint: disable=import-outside-toplevel

    case = CASES_DIR / "emission_objective_hydro" / "emission_objective_hydro.json"
    out = ctx.tmp_path / "dual"
    ctx.run([case, "--out", out])
    df = pd.read_parquet(out / "Reservoir" / "emission_value_dual.parquet")
    assert not df.empty
    assert set(df["unit"]) == {"tCO2e/hm3"}
    ctx.run([ctx.tmp_path / "missing.json", "--out", out], expect_rc=1)


@e2e("gtopt-cuts")
def case_cuts_keygen_certify_verify(ctx: CliRun) -> None:
    """Throwaway key, certify the shared fixture cuts, verify under --strict."""
    fixtures = CASES_DIR.parent / "test" / "fixtures" / "cuts"
    cuts = ctx.tmp_path / "basic.csv"
    shutil.copy(fixtures / "basic.csv", cuts)
    trust = ctx.tmp_path / "trust"
    trust.mkdir()
    ctx.run(["keygen", "--secret", ctx.tmp_path / "k.key", "--public", trust / "k.pub"])
    trust.chmod(0o755)
    (trust / "k.pub").chmod(0o644)
    ctx.run(["verify", cuts, "--trust-dir", trust, "--strict"], expect_rc=1)
    ctx.run(["certify", cuts, "--key", ctx.tmp_path / "k.key"])
    res = ctx.run(["verify", cuts, "--trust-dir", trust, "--strict"])
    assert "signature verified" in res.stdout, res.stdout
    res = ctx.run(["inspect", cuts])
    assert "status: imported" in res.stdout, res.stdout


@e2e("gtopt-case")
def case_case_keygen_certify_verify(ctx: CliRun) -> None:
    """Certify a copy of ieee_4b_ori, verify it --strict, then tamper it."""
    case = ctx.tmp_path / "ieee_4b_ori"
    case.mkdir()
    shutil.copy(CASES_DIR / "ieee_4b_ori" / "ieee_4b_ori.json", case)
    keys = ctx.tmp_path / "keys"
    ctx.run(["keygen", "org", "--dir", keys])
    # trusted keys: owned by the user, not group/world-writable
    trust = ctx.tmp_path / "trust"
    trust.mkdir()
    shutil.copy(keys / "org.pub", trust / "org.pub")
    trust.chmod(0o755)
    (trust / "org.pub").chmod(0o644)
    # no credential yet: nothing to verify (usage error)
    ctx.run(["verify", case, "--trust-dir", trust, "--strict"], expect_rc=2)
    ctx.run(["certify", case / "ieee_4b_ori.json", "--key", keys / "org.key"])
    res = ctx.run(["verify", case, "--trust-dir", trust, "--strict"])
    assert res.returncode == 0, res.stdout
    res = ctx.run(["inspect", case / "gtopt_case.cred.json"])
    assert res.stdout.strip(), res.stdout
    js = case / "ieee_4b_ori.json"
    js.write_text(js.read_text(encoding="utf-8") + "\n", encoding="utf-8")
    ctx.run(["verify", case, "--trust-dir", trust, "--strict"], expect_rc=1)


@e2e("gtopt_sced", needs_gtopt=True)
def case_sced_rolling_then_agc(ctx: CliRun) -> None:
    """Hourly UC -> two rolling 15-min SCED windows -> 1-min AGC."""
    import csv  # pylint: disable=import-outside-toplevel

    case_dir = CASES_DIR / "sced_3b_solar"
    snaps = case_dir / "snapshots_1min.csv"
    out = ctx.tmp_path / "sced"
    ctx.run(
        [
            "sced",
            case_dir / "sced_3b_solar.json",
            "--upstream-out",
            ctx.tmp_path / "up",
            "--solve-upstream",
            "--interval-minutes",
            "15",
            "--horizon",
            "4",
            "--start-minute",
            "390",
            "--steps",
            "2",
            "--snapshots",
            snaps,
            "--out",
            out,
            "--gtopt",
            str(ctx.gtopt_bin),
        ]
    )
    with (out / "intervals.csv").open(encoding="utf-8", newline="") as fh:
        rows = list(csv.DictReader(fh))
    assert [float(r["minute"]) for r in rows] == [390.0, 405.0], rows
    assert all(r["fallback"] == "0" for r in rows), rows
    assert (out / "lmp.csv").stat().st_size > 0
    agc = ctx.tmp_path / "agc.csv"
    ctx.run(
        [
            "agc",
            "--sced-out",
            out,
            "--units",
            case_dir / "agc_units.csv",
            "--snapshots",
            snaps,
            "--out",
            agc,
        ]
    )
    with agc.open(encoding="utf-8", newline="") as fh:
        assert any(r["unit"] == "__area__" for r in csv.DictReader(fh))
    ctx.run(["sced", ctx.tmp_path / "missing.json", "--out", out], expect_rc=(1, 2))


@e2e("gtopt_opsim")
def case_opsim_example_closed_loop(ctx: CliRun) -> None:
    """Example scenario, 10 min closed loop with the stub engine."""
    scenario = ctx.tmp_path / "scenario.json"
    ctx.run(["example", "-o", scenario])
    out = ctx.tmp_path / "out"
    ctx.run(
        [
            "run",
            scenario,
            "-o",
            out,
            "-q",
            "--set",
            "options.duration_s=600",
            "--set",
            "options.substep_s=0.5",
        ]
    )
    summary = load_json(out / "summary.json")
    assert summary["engine"]["dispatch"]["calls"] == 2, summary["engine"]
    assert (out / "system.parquet").exists()
    ctx.run(["run", ctx.tmp_path / "missing.json", "-o", out], expect_rc=1)


@e2e("gtopt-mcp")
def case_mcp_list_tools(ctx: CliRun) -> None:
    """``--list-tools`` builds the MCP server and prints its tools (no client)."""
    res = ctx.run(["--root", ctx.tmp_path, "--list-tools"])
    tools = {t["name"]: t for t in json.loads(res.stdout)}
    assert tools["validate_case"]["read_only"] is True
    assert tools["run_case"]["read_only"] is False
    ctx.run(["--list-tools"], expect_rc=2)  # --root is required


@e2e("gtopt_unit_study")
def case_unit_study_help(ctx: CliRun) -> None:
    """``--help`` documents the cold reference and the opt-in hot comparison."""
    res = ctx.run(["--help"])
    assert "--hot" in res.stdout


@e2e("gtopt_pricing_uplift")
def case_pricing_uplift_fast_start(ctx: CliRun) -> None:
    """Uplift of the committed fast-start UC golden: make-whole + LOC."""
    case = CASES_DIR / "uc_pricing_fast_start"
    out = ctx.tmp_path / "uplift.json"
    ctx.run(
        [
            case / "output",
            "--planning",
            case / "uc_pricing_fast_start.json",
            "--json-out",
            out,
            "-q",
        ]
    )
    report = load_json(out)
    assert report["pricing_mode"] == "fast_start", report["pricing_mode"]
    assert report["make_whole"] == 600.0, report["make_whole"]
    assert report["lost_opportunity"] == 1300.0, report["lost_opportunity"]
    assert report["total_uplift"] == 1900.0, report["total_uplift"]


@e2e("gtopt_weather")
def case_gtopt_weather_help(ctx: CliRun) -> None:
    """``--help`` lists the options and exits 0 (no network, no data)."""
    res = ctx.run(["--help"])
    assert "usage" in res.stdout.lower()


@e2e("gridrecon2gtopt")
def case_gridrecon2gtopt_help(ctx: CliRun) -> None:
    """``--help`` lists the build / validate sub-commands."""
    res = ctx.run(["--help"])
    assert "build" in res.stdout and "validate" in res.stdout
