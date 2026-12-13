#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""run_emissions_lt — long-term emissions runs of a PLP case.

Drives the whole emissions study of one PLP case (a CEN medium- or
long-term base) end to end:

``convert``
    ``plp2gtopt`` twice — cost mode and ``--only-emissions`` — both with
    ``--plexos-overlay-mode emissions`` so the PLP costs stay as they are
    and every fossil unit gets a heat rate, a fuel and its emission
    factors from a PLEXOS conversion.
``caps``
    Writes cost-mode variants with an annual ``EmissionZone.cap_window``
    at given fractions of the annual emissions of a solved cost run
    (``cost_cap90.json`` for 0.90, ...).  The cap is soft (``cap_cost``)
    so a dry hydrology does not make the SDDP forward pass infeasible.
``solve``
    Runs gtopt on one planning JSON into ``<out>/runs/<name>`` with
    ``ulimit -c unlimited``, ``/usr/bin/time -v`` and the given solver.
``post``
    ``gtopt_check_output``, ``gtopt_marginal_units`` (sensitivity LME and
    walk_up) and ``gtopt_emission_dual`` on solved runs.
``summary``
    Emissions per year, cap duals per window, carbon value of storage,
    SDDP gap / iterations, wall time and memory of every run, as JSON and
    Markdown.

Layout of ``--out``::

    cost/  emis/                 converted cases (planning JSON + inputs)
    cost/cost_cap90.json ...     cap variants (same input directory)
    runs/<name>/                 gtopt output, gtopt.log, time.log
    post/<name>/                 post-processing outputs
    summary.json  summary.md

Example::

    C=/path/to/plp_case            # PLP case: <C>/source/plp*.dat
    OV=/path/to/overlay.json       # optional PLEXOS-derived overlay
    T=tools/run_emissions_lt.py
    $T convert --source $C/source --out ~/tmp/emis-lt/case \\
        --plexos-overlay $OV -- -y 16,17,19,48 -a all --method sddp
    $T solve --out ~/tmp/emis-lt/case --case cost --solver cplex
    $T solve --out ~/tmp/emis-lt/case --case emis --solver cplex
    $T caps  --out ~/tmp/emis-lt/case --levels 0.9,0.75
    $T solve --out ~/tmp/emis-lt/case --case cost_cap90 --solver cplex
    $T solve --out ~/tmp/emis-lt/case --case cost_cap75 --solver cplex
    $T post  --out ~/tmp/emis-lt/case
    $T summary --out ~/tmp/emis-lt/case

The results are CEN study-scale data: keep ``--out`` outside the
repository and do not publish its numbers.
"""

from __future__ import annotations

import argparse
import json
import logging
import os
import re
import shlex
import subprocess
import sys
from collections.abc import Sequence
from pathlib import Path
from typing import Any

import pandas as pd

logger = logging.getLogger("run_emissions_lt")

REPO = Path(__file__).resolve().parent.parent
SCRIPTS = REPO / "scripts"
DEFAULT_EMISSIONS_FILE = SCRIPTS / "gtopt_shared/data/emissions/cen_chile.json"

#: Case names written by ``convert``.
COST, EMIS = "cost", "emis"

#: Units of the summary quantities: strict symbols of the SI unit
#: catalog (share/gtopt/units_catalog.json).
SUMMARY_UNITS: dict[str, str] = {
    "annual_t_co2eq": "tCO2e",
    "cap_dual_by_year": "USD/tCO2e",
    "lme": "tCO2e/MWh",
    "generation_gwh_per_year": "GWh",
    "upper_bound_cost": "USD",
    "upper_bound_emissions": "tCO2e",
}

#: Default soft-cap penalty [USD/tCO2e] of the cap variants.
DEFAULT_CAP_COST = 2000.0

HOURS_PER_YEAR = 8760.0

#: gtopt_marginal_units runs of ``post``: name -> method flags.
#: ``sensitivity`` = participation-factor LME on every bus;
#: ``walk_up`` = zone rule, negative-LMP cells walk up to the backfill unit.
MARGINAL_METHODS: dict[str, tuple[str, ...]] = {
    "sensitivity": (
        "--lme-method",
        "sensitivity",
        "--neg-lmp-emissions",
        "sensitivity",
    ),
    "walk_up": ("--lme-method", "zone", "--neg-lmp-emissions", "walk_up"),
}


# ---------------------------------------------------------------------------
# Small helpers
# ---------------------------------------------------------------------------


def python_env() -> dict[str, str]:
    """Environment whose PYTHONPATH puts this checkout's ``scripts/`` first."""
    env = dict(os.environ)
    old = env.get("PYTHONPATH")
    env["PYTHONPATH"] = str(SCRIPTS) + (os.pathsep + old if old else "")
    return env


def run(cmd: Sequence[str], *, log: Path | None = None, cwd: Path | None = None) -> int:
    """Run @p cmd (argv list), teeing nothing: output goes to @p log."""
    logger.info("run: %s", shlex.join(cmd))
    if log is None:
        return subprocess.run(cmd, check=False, cwd=cwd, env=python_env()).returncode
    log.parent.mkdir(parents=True, exist_ok=True)
    with open(log, "w", encoding="utf-8") as fh:
        return subprocess.run(
            cmd,
            check=False,
            cwd=cwd,
            env=python_env(),
            stdout=fh,
            stderr=subprocess.STDOUT,
        ).returncode


def planning_path(out: Path, case: str) -> Path:
    """Planning JSON of @p case (``cost``, ``emis`` or a cap variant)."""
    if case in (COST, EMIS):
        return out / case / f"{case}.json"
    base = COST if case.startswith(COST) else EMIS
    return out / base / f"{case}.json"


def load_json(path: Path) -> dict[str, Any]:
    with open(path, encoding="utf-8") as fh:
        data = json.load(fh)
    if not isinstance(data, dict):
        raise TypeError(f"{path}: expected a JSON object")
    return data


def find_gtopt(explicit: str | None) -> str:
    """gtopt binary: --gtopt, $GTOPT_BIN, else the in-tree build."""
    for cand in (
        explicit,
        os.environ.get("GTOPT_BIN"),
        str(REPO / "build/standalone/gtopt"),
    ):
        if cand and Path(cand).is_file():
            return cand
    raise FileNotFoundError("no gtopt binary: pass --gtopt or set GTOPT_BIN")


# ---------------------------------------------------------------------------
# Stage calendar and annual windows
# ---------------------------------------------------------------------------


def stage_years(planning: dict[str, Any]) -> dict[int, int]:
    """Map stage uid -> calendar-year index (0 = first year of the horizon).

    Follows the ``annual`` cap_window rule of gtopt: by the stage
    ``month`` when every stage has one (a new year starts when the month
    goes back), else by accumulated duration (8760 h per year).
    """
    sim = planning.get("simulation", {}) or {}
    stages = sim.get("stage_array", []) or []
    blocks = sim.get("block_array", []) or []
    months = [s.get("month") for s in stages]
    out: dict[int, int] = {}
    if stages and all(m is not None for m in months):
        year, prev = 0, None
        for st, month in zip(stages, months):
            m = month_index(month)
            if prev is not None and m < prev:
                year += 1
            prev = m
            out[int(st["uid"])] = year
        return out
    hours = 0.0
    for st in stages:
        first = int(st.get("first_block", 0))
        count = int(st.get("count_block", 0))
        out[int(st["uid"])] = int(hours // HOURS_PER_YEAR)
        hours += sum(
            float(b.get("duration", 0.0)) for b in blocks[first : first + count]
        )
    return out


_MONTHS = (
    "january",
    "february",
    "march",
    "april",
    "may",
    "june",
    "july",
    "august",
    "september",
    "october",
    "november",
    "december",
)


def month_index(month: Any) -> int:
    if isinstance(month, int):
        return month
    text = str(month).strip().lower()
    if text.isdigit():
        return int(text)
    return _MONTHS.index(text) + 1


def cap_schedule(
    stage_year: dict[int, int], annual_cap: dict[int, float]
) -> list[float]:
    """Per-stage cap list (stage order) holding each stage's year budget."""
    return [float(annual_cap[stage_year[uid]]) for uid in sorted(stage_year)]


def make_cap_variant(
    planning: dict[str, Any],
    annual_emissions: dict[int, float],
    level: float,
    *,
    zone: str | None = None,
    cap_cost: float = DEFAULT_CAP_COST,
) -> dict[str, Any]:
    """Copy of @p planning with an annual soft cap at @p level x emissions.

    The cap goes on @p zone (default: the only / first EmissionZone), as a
    per-stage schedule whose value at each year's last stage is
    ``level * annual_emissions[year]``.
    """
    variant = json.loads(json.dumps(planning))
    zones = variant.get("system", {}).get("emission_zone_array") or []
    if not zones:
        raise ValueError("the planning has no EmissionZone to cap")
    target = (
        zones[0] if zone is None else next(z for z in zones if z.get("name") == zone)
    )
    years = stage_years(variant)
    target["cap"] = cap_schedule(
        years, {y: level * e for y, e in annual_emissions.items()}
    )
    target["cap_window"] = "annual"
    target["cap_cost"] = float(cap_cost)
    variant["system"]["name"] = (
        f"{variant['system'].get('name', 'case')}_cap{round(level * 100)}"
    )
    return variant


# ---------------------------------------------------------------------------
# Output readers
# ---------------------------------------------------------------------------


def _read_table(class_dir: Path, stream: str) -> pd.DataFrame | None:

    paths = sorted(class_dir.glob(f"{stream}*.parquet")) + sorted(
        class_dir.glob(f"{stream}*.csv*")
    )
    if not paths:
        return None
    frames = [
        pd.read_parquet(p) if ".parquet" in p.name else pd.read_csv(p) for p in paths
    ]
    df = pd.concat(frames, ignore_index=True)
    if "value" not in df.columns:
        keys = [c for c in ("scenario", "stage", "block") if c in df.columns]
        wide = [c for c in df.columns if str(c).startswith("uid:")]
        df = df.melt(id_vars=keys, value_vars=wide, var_name="uid", value_name="value")
        df["uid"] = df["uid"].str.slice(4).astype("int64")
    return df


def scenario_weights(planning: dict[str, Any]) -> dict[int, float]:
    """Probability of each scenario uid (normalised to 1)."""
    scen = planning.get("simulation", {}).get("scenario_array", []) or []
    probs = {
        int(s["uid"]): float(s.get("probability_factor", 1.0) or 1.0) for s in scen
    }
    total = sum(probs.values()) or 1.0
    return {k: v / total for k, v in probs.items()}


def block_hours(planning: dict[str, Any]) -> dict[int, float]:
    """Duration [h] of each block uid."""
    blocks = planning.get("simulation", {}).get("block_array", []) or []
    return {int(b["uid"]): float(b.get("duration", 0.0)) for b in blocks}


#: ``--ghg-weights`` of ``summary`` / ``caps``: ``planning`` uses the
#: zone weights the run was solved with; ``gwp100`` / ``unit`` override
#: them (exact re-accounting of a cost-mode run, whose dispatch does not
#: depend on the weights of a pure-reporting zone).
GHG_WEIGHT_CHOICES = ("planning", "gwp100", "unit")
_GWP100 = {"co2": 1.0, "ch4": 27.9, "n2o": 273.0}


def source_weights(run_dir: Path, ghg_weights: str = "planning") -> dict[int, float]:
    """CO2-eq weight per EmissionSource uid of a solved run.

    gtopt writes the expanded ``emission_source_array`` (one source per
    generator x pollutant x zone) to ``<run_dir>/planning.json``; the
    weight is the zone's weight of the source's pollutant.  Empty when
    that file is missing (callers then sum with weight 1).
    """
    path = run_dir / "planning.json"
    if not path.is_file():
        return {}
    system = load_json(path).get("system", {})
    zones = system.get("emission_zone_array", []) or []
    ghg = ghg_zone_ids(zones)
    zone_w: dict[tuple[str, str], float] = {}
    for z in zones:
        for e in z.get("emissions", []) or []:
            w = float(e.get("weight", 1.0))
            for ref in (str(z.get("uid")), str(z.get("name"))):
                zone_w[(ref, str(e["emission"]).lower())] = w
    out: dict[int, float] = {}
    for src in system.get("emission_source_array", []) or []:
        pol = str(src.get("emission", "")).lower()
        zone = str(src.get("zone", ""))
        if zone not in ghg:
            w = 0.0
        elif ghg_weights == "gwp100":
            w = _GWP100.get(pol, 1.0)
        elif ghg_weights == "unit":
            w = 1.0
        else:
            w = zone_w.get((zone, pol), 1.0)
        out[int(src["uid"])] = w
    return out


#: Names of the synthesised GHG zone (gtopt_shared.emissions).
_GHG_ZONE_NAMES = ("global_ghg", "global_co2")


def ghg_zone_ids(zones: list[dict[str, Any]]) -> set[str]:
    """Uid and name of the zone that reports the GHG total.

    The synthesised ``global_ghg`` zone when present (the per-gas
    social zones and the local-pollutant zones duplicate or
    extend it and are left out), else every zone.
    """
    named = [z for z in zones if z.get("name") in _GHG_ZONE_NAMES]
    chosen = named[:1] or zones
    return {str(z.get(k)) for z in chosen for k in ("uid", "name")}


def annual_emissions(
    planning: dict[str, Any], run_dir: Path, ghg_weights: str = "planning"
) -> dict[int, float]:
    """Expected tCO2e per year of a solved run.

    ``EmissionSource/emissions_sol`` holds physical tonnes per block
    (combustion + upstream, net of capture) of each source's pollutant;
    each source is weighted by its zone weight (see ``source_weights``,
    GWP-100 for CH4 / N2O now), by the scenario
    probability, and grouped by the year of the stage.
    """
    df = _read_table(run_dir / "EmissionSource", "emissions_sol")
    if df is None:
        raise FileNotFoundError(f"{run_dir}: no EmissionSource/emissions_sol output")
    weights = scenario_weights(planning)
    years = stage_years(planning)
    src_w = source_weights(run_dir, ghg_weights)
    df = df.copy()
    df["t"] = (
        df["value"].astype(float)
        * df["uid"].map(src_w).fillna(1.0)
        * df["scenario"].map(weights).fillna(0.0)
    )
    df["year"] = df["stage"].map(years)
    return {int(y): float(v) for y, v in df.groupby("year")["t"].sum().items()}


def zone_cap_duals(run_dir: Path) -> pd.DataFrame | None:
    """``EmissionZone/cap_dual`` rows (scenario, stage, uid, value) or None."""
    return _read_table(run_dir / "EmissionZone", "cap_dual")


def sddp_convergence(run_dir: Path) -> dict[str, Any]:
    """Iterations, bounds and gap from the gtopt log / solver status."""
    out: dict[str, Any] = {}
    status = run_dir / "solver_status.json"
    if status.is_file():
        try:
            data = load_json(status)
        except (ValueError, json.JSONDecodeError):
            data = {}
        for key in ("iteration", "upper_bound", "lower_bound", "gap", "converged"):
            if key in data:
                out[key] = data[key]
    logs = sorted((run_dir / "logs").glob("gtopt*.log"))
    if logs:
        last = None
        rx = re.compile(r"iter\s+(\d+)\s+obj\s+ub=(\S+)\s+lb=(\S+)\s+gap=(\S+)")
        for line in logs[-1].read_text(errors="replace").splitlines():
            m = rx.search(line)
            if m:
                last = m.groups()
        if last:
            out.setdefault("iteration", int(last[0]))
            out["log_ub"], out["log_lb"], out["log_gap"] = last[1], last[2], last[3]
    return out


def time_stats(run_dir: Path) -> dict[str, Any]:
    """Wall time and peak RSS from ``time.log`` (``/usr/bin/time -v``)."""
    log = run_dir / "time.log"
    out: dict[str, Any] = {}
    if not log.is_file():
        return out
    for line in log.read_text(errors="replace").splitlines():
        line = line.strip()
        if line.startswith("Elapsed (wall clock) time"):
            out["wall"] = line.rsplit(" ", 1)[-1]
        elif line.startswith("Maximum resident set size"):
            out["max_rss_gib"] = round(int(line.rsplit(" ", 1)[-1]) / 2**20, 2)
        elif line.startswith("Exit status"):
            out["exit_status"] = int(line.rsplit(" ", 1)[-1])
    return out


# ---------------------------------------------------------------------------
# Commands
# ---------------------------------------------------------------------------


def cmd_convert(args: argparse.Namespace) -> int:
    out: Path = args.out
    out.mkdir(parents=True, exist_ok=True)
    base = [
        sys.executable,
        "-m",
        "plp2gtopt.main",
        "-i",
        str(args.source),
        "--plexos-overlay",
        str(args.plexos_overlay),
        "--plexos-overlay-mode",
        "emissions",
        "--emissions-file",
        str(args.emissions_file),
        *args.plp2gtopt_args,
    ]
    rc = 0
    wanted = set(args.cases.split(","))
    for case, extra in (
        (COST, []),
        (EMIS, ["--only-emissions", "--emissions-ray-mode", args.ray_mode]),
    ):
        if case not in wanted:
            continue
        rc |= run(
            [*base, "-o", str(out / case), *extra], log=out / f"convert_{case}.log"
        )
    return rc


def cmd_caps(args: argparse.Namespace) -> int:
    out: Path = args.out
    planning = load_json(planning_path(out, COST))
    emissions = annual_emissions(
        planning, out / "runs" / args.reference, args.ghg_weights
    )
    for level in (float(x) for x in args.levels.split(",")):
        variant = make_cap_variant(
            planning, emissions, level, zone=args.zone, cap_cost=args.cap_cost
        )
        path = planning_path(out, f"{COST}_cap{round(level * 100)}")
        path.write_text(json.dumps(variant, indent=1), encoding="utf-8")
        logger.warning("wrote %s", path)
    (out / "annual_emissions_reference.json").write_text(
        json.dumps({"reference": args.reference, "t_co2eq": emissions}, indent=1),
        encoding="utf-8",
    )
    return 0


def cmd_solve(args: argparse.Namespace) -> int:
    out: Path = args.out
    planning = planning_path(out, args.case)
    run_dir = out / "runs" / (args.name or args.case)
    run_dir.mkdir(parents=True, exist_ok=True)
    gtopt = find_gtopt(args.gtopt)
    cmd = [gtopt, str(planning), "--set", f"output_directory={run_dir}"]
    if args.solver:
        cmd += ["--solver", args.solver]
    for assignment in args.set or []:
        cmd += ["--set", assignment]
    cmd += list(args.gtopt_args)
    shell = (
        "ulimit -c unlimited; exec /usr/bin/time -v -o "
        + shlex.quote(str(run_dir / "time.log"))
        + " "
        + shlex.join(cmd)
    )
    return run(["bash", "-c", shell], log=run_dir / "gtopt.log", cwd=run_dir)


def cmd_stop(args: argparse.Namespace) -> int:
    """Ask a running SDDP solve to stop after its current iteration.

    gtopt polls ``<output_directory>/sddp_stop_request.json``; it then
    finishes the iteration, saves the cuts and writes the outputs.
    """
    if str(SCRIPTS) not in sys.path:
        sys.path.insert(0, str(SCRIPTS))
    from gtopt_shared.status import write_stop_request

    written = write_stop_request(
        args.out / "runs" / args.name, source="run_emissions_lt stop"
    )
    if written is None:
        logger.error(
            "could not write the stop request in %s", args.out / "runs" / args.name
        )
        return 1
    logger.warning("wrote %s", written)
    return 0


def cmd_post(args: argparse.Namespace) -> int:
    out: Path = args.out
    rc = 0
    runs = sorted(p.name for p in (out / "runs").iterdir() if p.is_dir())
    for name in args.runs.split(",") if args.runs else runs:
        planning = planning_path(out, name)
        run_dir = out / "runs" / name
        post = out / "post" / name
        post.mkdir(parents=True, exist_ok=True)
        py = sys.executable
        rc |= run(
            [
                py,
                "-m",
                "gtopt_check_output",
                "-r",
                str(run_dir),
                "-j",
                str(planning),
                "--no-color",
                "--summary-json",
                str(post / "check_output.json"),
            ],
            log=post / "check_output.log",
        )
        if not name.startswith(EMIS):
            for method, extra in MARGINAL_METHODS.items():
                mrc = run(
                    [
                        py,
                        "-m",
                        "gtopt_marginal_units",
                        "--planning",
                        str(planning),
                        "--output",
                        str(run_dir),
                        "--out",
                        str(post / f"marginal_{method}"),
                        "--report",
                        str(post / f"marginal_{method}" / "report.md"),
                        *extra,
                    ],
                    log=post / f"marginal_{method}.log",
                )
                # Exit code 2 = unattributed cells (reported in the log).
                rc |= 0 if mrc in (0, 2) else mrc
    emis_run = out / "runs" / EMIS
    if emis_run.is_dir():
        cost_run = out / "runs" / COST
        cmd = [
            sys.executable,
            "-m",
            "gtopt_emission_dual",
            str(planning_path(out, EMIS)),
            "--out",
            str(out / "post" / EMIS / "emission_dual"),
            "--emissions-output",
            str(emis_run),
        ]
        if cost_run.is_dir():
            cmd += ["--cost-output", str(cost_run)]
        rc |= run(cmd, log=out / "post" / EMIS / "emission_dual.log")
    return rc


#: Variants written by ``social``: name -> (base case, local pollutants on).
SOCIAL_VARIANTS: dict[str, tuple[str, bool]] = {
    "cost_carbon": (COST, False),
    "cost_carbon_local": (COST, True),
    "emis_social": (EMIS, True),
}


def cmd_social(args: argparse.Namespace) -> int:
    """Social-price variants of the converted cost / emis cases."""
    if str(SCRIPTS) not in sys.path:
        sys.path.insert(0, str(SCRIPTS))
    from gtopt_shared.emissions import load_emission_defaults
    from gtopt_shared.social_costs import (
        apply_social_costs,
        load_commune_map,
    )

    out: Path = args.out
    commune_map = load_commune_map(args.commune_map) if args.commune_map else None
    defaults = load_emission_defaults(args.emissions_file)
    for name in args.variants.split(","):
        base, local = SOCIAL_VARIANTS[name]
        if local and commune_map is None:
            raise SystemExit(f"{name}: --commune-map is required")
        planning = load_json(planning_path(out, base))
        report = apply_social_costs(
            planning,
            carbon_price_schedule=args.schedule,
            carbon_price=args.carbon_price,
            pollutant_prices=args.pollutant_prices,
            local_pollutants="green-tax" if local else "off",
            start_year=args.start_year,
            commune_map=commune_map,
            emission_defaults=defaults,
            report_path=out / base / f"social_costs_report_{name}.json",
        )
        planning["system"]["name"] = f"{planning['system'].get('name', 'case')}_{name}"
        path = planning_path(out, name)
        path.write_text(json.dumps(planning, indent=1), encoding="utf-8")
        logger.warning(
            "wrote %s (carbon %s, %d zones added, %d sources, %d units unmapped)",
            path,
            report.carbon_price_by_year,
            len(report.zones_added),
            report.sources_added,
            len(report.generators_unmapped),
        )
    return 0


def _stage_map(planning: dict[str, Any], key: str, default: float) -> dict[int, float]:
    stages = planning.get("simulation", {}).get("stage_array", []) or []
    return {int(s["uid"]): float(s.get(key, default) or default) for s in stages}


def _price_by_stage(price: Any, stage_uids: list[int]) -> dict[int, float]:
    if isinstance(price, list):
        return {u: float(p) for u, p in zip(stage_uids, price)}
    return {u: float(price or 0.0) for u in stage_uids}


def social_evaluation(
    priced: dict[str, Any],
    planning: dict[str, Any],
    run_dir: Path,
    *,
    top: int = 10,
) -> dict[str, Any]:
    """Ex-post carbon and local-pollutant cost of a solved run.

    @p priced is a planning priced by ``social`` (``cost_carbon_local``):
    its ``global_ghg`` price and its explicit local-pollutant sources
    are applied to the run's GHG emissions and generation, so every
    run is valued at the same social prices whatever it was solved
    with.  Costs are expected (scenario probability) and discounted
    (stage ``discount_factor``), in USD; tonnes are expected.  Local
    sources on a fuel basis (non-scalar heat rate) are counted in
    ``fuel_basis_skipped``.
    """
    system = priced.get("system", {})
    stage_uids = [
        int(s["uid"]) for s in priced.get("simulation", {}).get("stage_array", [])
    ]
    disc = _stage_map(planning, "discount_factor", 1.0)
    weights = scenario_weights(planning)
    years = stage_years(planning)
    zones = {str(z["name"]): z for z in system.get("emission_zone_array", []) or []}
    ghg = next((zones[n] for n in _GHG_ZONE_NAMES if n in zones), None)
    out: dict[str, Any] = {}
    df = _read_table(run_dir / "EmissionSource", "emissions_sol")
    if ghg is not None and df is not None:
        price = _price_by_stage(ghg.get("price"), stage_uids)
        src_w = source_weights(run_dir)
        d = df.copy()
        d["t"] = (
            d["value"].astype(float)
            * d["uid"].map(src_w).fillna(0.0)
            * d["scenario"].map(weights).fillna(0.0)
        )
        d["usd"] = d["t"] * d["stage"].map(price).fillna(0.0) * d["stage"].map(disc)
        d["year"] = d["stage"].map(years)
        out["carbon_t"] = round(float(d["t"].sum()), 1)
        out["carbon_cost_usd"] = round(float(d["usd"].sum()), 1)
        out["carbon_cost_by_year"] = {
            int(y): round(float(v), 1)
            for y, v in d.groupby("year")["usd"].sum().items()
        }
    gen = _read_table(run_dir / "Generator", "generation_sol")
    if gen is None:
        return out
    names = {
        int(g["uid"]): str(g.get("name"))
        for g in system.get("generator_array", []) or []
    }
    hours = block_hours(planning)
    rows: list[tuple[int, str, str, float, dict[int, float]]] = []
    skipped = 0
    for src in system.get("emission_source_array", []) or []:
        zone = zones.get(str(src.get("zone")))
        if zone is None or not str(zone["name"]).startswith("local_"):
            continue
        if "rate" not in src:
            skipped += 1
            continue
        rows.append(
            (
                int(src["generator"]),
                str(src["emission"]),
                str(zone["name"]).split("_", 2)[2],
                float(src["rate"]),
                _price_by_stage(zone.get("price"), stage_uids),
            )
        )
    out["fuel_basis_skipped"] = skipped
    if not rows:
        return out
    g = gen.copy()
    g["mwh"] = (
        g["value"].astype(float)
        * g["block"].map(hours).fillna(0.0)
        * g["scenario"].map(weights).fillna(0.0)
    )
    per_stage = g.groupby(["uid", "stage"])["mwh"].sum()
    dispatched = set(per_stage.index.get_level_values(0))
    rec = []
    for uid, pol, commune, rate, price in rows:
        if uid not in dispatched:
            continue
        mwh = per_stage.loc[uid]
        t = mwh * rate
        usd = t * mwh.index.map(price).to_numpy() * mwh.index.map(disc).to_numpy()
        rec.append(
            (names.get(uid, str(uid)), commune, pol, float(t.sum()), float(usd.sum()))
        )
    loc = pd.DataFrame(rec, columns=["unit", "commune", "pollutant", "t", "usd"])
    out["local_t"] = {
        str(k): round(float(v), 1)
        for k, v in loc.groupby("pollutant")["t"].sum().items()
    }
    out["local_cost_usd"] = round(float(loc["usd"].sum()), 1)
    out["local_cost_by_pollutant"] = {
        str(k): round(float(v), 1)
        for k, v in loc.groupby("pollutant")["usd"].sum().items()
    }
    by_commune = loc.groupby("commune")["usd"].sum().sort_values(ascending=False)
    out["local_cost_top_communes"] = {
        str(k): round(float(v), 1) for k, v in by_commune.head(top).items()
    }
    by_unit = loc.groupby("unit")["usd"].sum().sort_values(ascending=False)
    out["local_cost_top_units"] = {
        str(k): round(float(v), 1) for k, v in by_unit.head(top).items()
    }
    return out


#: Fuel-name prefixes of the CEN PLEXOS fuels -> reporting group.
_FUEL_GROUPS: dict[str, str] = {
    "carbon": "coal",
    "petcoke": "coal",
    "gas": "gas",
    "gnl": "gas",
    "gn": "gas",
    "glp": "oil",
    "diesel": "oil",
    "fueloil": "oil",
    "ifo": "oil",
    "biomasa": "biomass",
    "biogas": "biomass",
}


def generator_group(gen: dict[str, Any]) -> str:
    """Reporting group: the fuel family when the unit burns fuel, else its type."""
    fuel = gen.get("fuel")
    if isinstance(fuel, str) and fuel:
        prefix = fuel.split("_", maxsplit=1)[0].lower()
        return _FUEL_GROUPS.get(prefix, f"fuel:{prefix}")
    return str(gen.get("type") or "?").split(":", maxsplit=1)[0]


def generation_by_type(planning: dict[str, Any], run_dir: Path) -> dict[str, float]:
    """Expected generation [GWh per horizon year] by ``Generator.type``."""
    df = _read_table(run_dir / "Generator", "generation_sol")
    if df is None:
        return {}
    types = {
        int(g["uid"]): generator_group(g)
        for g in planning.get("system", {}).get("generator_array", []) or []
    }
    hours = block_hours(planning)
    weights = scenario_weights(planning)
    years = len(set(stage_years(planning).values())) or 1
    df = df.copy()
    df["mwh"] = (
        df["value"].astype(float)
        * df["block"].map(hours).fillna(0.0)
        * df["scenario"].map(weights).fillna(0.0)
    )
    df["type"] = df["uid"].map(types).fillna("?")
    return {
        str(k): round(float(v) / 1e3 / years, 1)
        for k, v in df.groupby("type")["mwh"].sum().items()
    }


def cap_duals_by_year(planning: dict[str, Any], run_dir: Path) -> dict[int, float]:
    """Expected ``EmissionZone/cap_dual`` per year (the window's cap row)."""
    duals = zone_cap_duals(run_dir)
    if duals is None or duals.empty:
        return {}
    years = stage_years(planning)
    weights = scenario_weights(planning)
    d = duals.copy()
    d["year"] = d["stage"].map(years)
    d["wv"] = d["value"].astype(float) * d["scenario"].map(weights).fillna(0.0)
    return {int(y): float(v) for y, v in d.groupby("year")["wv"].sum().items()}


def lme_summary(post_dir: Path) -> dict[str, Any]:
    """Distribution of the marginal emission factor of a marginal_units run."""

    path = post_dir / "bus_emission_intensity_recipe.parquet"
    if not path.is_file():
        return {}
    df = pd.read_parquet(path)
    col = next(
        (
            c
            for c in (
                "effective_emission_intensity_t_per_mwh",
                "lme_t_per_mwh",
                "emission_intensity_t_per_mwh",
            )
            if c in df.columns
        ),
        None,
    )
    if col is None:
        return {"columns": list(df.columns)[:20]}
    v = pd.to_numeric(df[col], errors="coerce").dropna()
    out: dict[str, Any] = {
        "column": col,
        "rows": len(v),
        "mean": round(float(v.mean()), 4),
        "p10": round(float(v.quantile(0.1)), 4),
        "p50": round(float(v.quantile(0.5)), 4),
        "p90": round(float(v.quantile(0.9)), 4),
        "share_zero": round(float((v.abs() < 1e-9).mean()), 4),
        "share_negative": round(float((v < 0).mean()), 4),
    }
    if "lme_status" in df.columns:
        out["lme_status"] = {
            str(k): int(n) for k, n in df["lme_status"].value_counts().items()
        }
    return out


def storage_carbon_value(post_emis: Path, planning: dict[str, Any]) -> dict[str, Any]:
    """Mean carbon value of stored water / energy per storage unit."""

    out: dict[str, Any] = {}
    weights = scenario_weights(planning)
    for cls, key in (("Reservoir", "reservoir_array"), ("Battery", "battery_array")):
        path = post_emis / "emission_dual" / cls / "emission_value_dual.parquet"
        if not path.is_file():
            continue
        df = pd.read_parquet(path)
        names = {
            int(e["uid"]): str(e.get("name"))
            for e in planning.get("system", {}).get(key, []) or []
        }
        df["w"] = df["scenario"].map(weights).fillna(0.0)
        df["wv"] = df["value"].astype(float) * df["w"]
        g = df.groupby("uid")
        mean = (g["wv"].sum() / g["w"].sum()).sort_values(ascending=False)
        entry = {
            "unit": str(df["unit"].iloc[0]) if "unit" in df.columns else "",
            "mean_by_unit": {
                names.get(int(u), str(u)): round(float(v), 4) for u, v in mean.items()
            },
        }
        if "cost_value" in df.columns:
            df["wc"] = (
                pd.to_numeric(df["cost_value"], errors="coerce").fillna(0.0) * df["w"]
            )
            cmean = df.groupby("uid")["wc"].sum() / g["w"].sum()
            entry["cost_mean_by_unit"] = {
                names.get(int(u), str(u)): round(float(v), 4) for u, v in cmean.items()
            }
        out[cls] = entry
    return out


def cmd_summary(args: argparse.Namespace) -> int:
    out: Path = args.out
    summary: dict[str, Any] = {"case": out.name, "units": SUMMARY_UNITS, "runs": {}}
    wanted = set(args.runs.split(",")) if args.runs else None
    priced_path = planning_path(out, args.social_reference)
    priced = load_json(priced_path) if priced_path.is_file() else None
    for run_dir in sorted(p for p in (out / "runs").iterdir() if p.is_dir()):
        name = run_dir.name
        if wanted is not None and name not in wanted:
            continue
        if not planning_path(out, name).is_file():
            # Ad-hoc diagnostic runs (`solve --case X --name Y`) have no
            # `<case>/<name>.json`; list them with --runs only if needed.
            logger.warning(
                "summary: skip run %s (no %s)", name, planning_path(out, name)
            )
            continue
        planning = load_json(planning_path(out, name))
        entry: dict[str, Any] = {
            "time": time_stats(run_dir),
            "sddp": sddp_convergence(run_dir),
        }
        try:
            entry["annual_t_co2eq"] = annual_emissions(
                planning, run_dir, args.ghg_weights
            )
        except FileNotFoundError as exc:
            entry["annual_t_co2eq_error"] = str(exc)
        entry["cap_dual_by_year"] = cap_duals_by_year(planning, run_dir)
        entry["generation_gwh_per_year"] = generation_by_type(planning, run_dir)
        post = out / "post" / name
        lme = {
            m: lme_summary(post / f"marginal_{m}") for m in ("sensitivity", "walk_up")
        }
        entry["lme"] = {k: v for k, v in lme.items() if v}
        if name == EMIS:
            entry["storage_carbon_value"] = storage_carbon_value(post, planning)
        if priced is not None:
            entry["social"] = social_evaluation(priced, planning, run_dir)
        summary["runs"][name] = entry
    (out / "summary.json").write_text(json.dumps(summary, indent=1), encoding="utf-8")
    (out / "summary.md").write_text(summary_markdown(summary), encoding="utf-8")
    print(summary_markdown(summary))
    return 0


def _fmt_mt(x: float) -> str:
    return f"{x / 1e6:.2f}"


def summary_markdown(summary: dict[str, Any]) -> str:
    """Markdown tables of a summary dict (emissions, convergence, cost)."""
    runs: dict[str, Any] = summary["runs"]
    years = sorted(
        {int(y) for r in runs.values() for y in (r.get("annual_t_co2eq") or {})}
    )
    lines = [f"### {summary.get('case', '')}", ""]
    lines += [
        "| run | iters | UB | LB | gap | wall | RSS GiB |",
        "|---|---:|---:|---:|---:|---:|---:|",
    ]
    for name, r in runs.items():
        s, tm = r.get("sddp", {}), r.get("time", {})
        lines.append(
            f"| {name} | {s.get('iteration', '')} | {s.get('upper_bound', '')} | "
            f"{s.get('lower_bound', '')} | {s.get('gap', '')} | {tm.get('wall', '')} | "
            f"{tm.get('max_rss_gib', '')} |"
        )
    lines += ["", "Emissions [MtCO2e per year, expected]:", ""]
    lines.append("| run | " + " | ".join(f"y{y}" for y in years) + " | total |")
    lines.append("|---|" + "---:|" * (len(years) + 1))
    for name, r in runs.items():
        ann = {int(k): v for k, v in (r.get("annual_t_co2eq") or {}).items()}
        cells = [_fmt_mt(ann[y]) if y in ann else "" for y in years]
        lines.append(
            f"| {name} | " + " | ".join(cells) + f" | {_fmt_mt(sum(ann.values()))} |"
        )
    caps = {
        n: r["cap_dual_by_year"] for n, r in runs.items() if r.get("cap_dual_by_year")
    }
    if caps:
        lines += [
            "",
            (
                "Carbon price of the annual caps (-cap_dual, expected, USD/tCO2e; "
                "equal to cap_cost where the soft cap is exceeded):"
            ),
            "",
        ]
        lines.append("| run | " + " | ".join(f"y{y}" for y in years) + " |")
        lines.append("|---|" + "---:|" * len(years))
        for name, d in caps.items():
            dd = {int(k): v for k, v in d.items()}
            lines.append(
                f"| {name} | "
                + " | ".join(f"{-dd[y]:.2f}" if y in dd else "" for y in years)
                + " |"
            )
    lines += _social_lines(runs)
    lines += _lme_lines(runs) + _storage_lines(runs) + _generation_lines(runs)
    return "\n".join(lines) + "\n"


def _musd(x: float | None) -> str:
    return "" if x is None else f"{x / 1e6:.1f}"


def _social_lines(runs: dict[str, Any]) -> list[str]:
    rows = {n: r["social"] for n, r in runs.items() if r.get("social")}
    if not rows:
        return []
    out = [
        "",
        (
            "Social costs, ex post at the same prices for every run "
            "[MUSD, expected, discounted; t expected]:"
        ),
        "",
        "| run | GHG MtCO2e | carbon cost | local cost | MP t | NOx t | SO2 t |",
        "|---|---:|---:|---:|---:|---:|---:|",
    ]
    for name, s in rows.items():
        lt = s.get("local_t") or {}
        out.append(
            f"| {name} | {_fmt_mt(s.get('carbon_t', 0.0))} | "
            f"{_musd(s.get('carbon_cost_usd'))} | {_musd(s.get('local_cost_usd'))} | "
            f"{lt.get('pm', 0.0):.0f} | {lt.get('nox', 0.0):.0f} | "
            f"{lt.get('so2', 0.0):.0f} |"
        )
    for name, s in rows.items():
        top = s.get("local_cost_top_communes") or {}
        if top:
            out += ["", f"Local cost by commune ({name}, top {len(top)}) [MUSD]:", ""]
            out += [f"- {c}: {_musd(v)}" for c, v in top.items()]
    return out


def _lme_lines(runs: dict[str, Any]) -> list[str]:
    rows = [
        (name, m, s)
        for name, r in runs.items()
        for m, s in (r.get("lme") or {}).items()
        if "mean" in s
    ]
    if not rows:
        return []
    out = [
        "",
        "Marginal emission factor per bus-block [tCO2e/MWh]:",
        "",
        "| run | method | mean | p10 | p50 | p90 | zero | negative | fallback |",
        "|---|---|---:|---:|---:|---:|---:|---:|---:|",
    ]
    for name, m, s in rows:
        fb = (s.get("lme_status") or {}).get("fallback", 0)
        out.append(
            f"| {name} | {m} | {s['mean']} | {s['p10']} | {s['p50']} | {s['p90']} | "
            f"{s['share_zero']:.1%} | {s['share_negative']:.1%} | {fb} |"
        )
    return out


def _storage_lines(runs: dict[str, Any]) -> list[str]:
    out: list[str] = []
    for name, r in runs.items():
        for cls, e in (r.get("storage_carbon_value") or {}).items():
            vals = e.get("mean_by_unit") or {}
            cost = e.get("cost_mean_by_unit") or {}
            top = list(vals.items())[:10]
            out += [
                "",
                (
                    f"Carbon value of storage, {cls} ({name}, mean over cells, "
                    f"top {len(top)} of {len(vals)}):"
                ),
                "",
                f"| unit | {e.get('unit', '')} | cost-mode dual |",
                "|---|---:|---:|",
            ]
            out += [
                f"| {u} | {v:.4g} | {cost.get(u, float('nan')):.4g} |" for u, v in top
            ]
    return out


def _generation_lines(runs: dict[str, Any]) -> list[str]:
    types = sorted(
        {t for r in runs.values() for t in r.get("generation_gwh_per_year") or {}}
    )
    if not types:
        return []
    out = [
        "",
        "Generation by type [GWh per year, expected]:",
        "",
        "| run | " + " | ".join(types) + " |",
        "|---|" + "---:|" * len(types),
    ]
    for name, r in runs.items():
        g = r.get("generation_gwh_per_year") or {}
        out.append(f"| {name} | " + " | ".join(str(g.get(t, "")) for t in types) + " |")
    return out


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        prog="run_emissions_lt",
        description="Long-term emissions runs of a PLP case (convert, caps, solve, post, summary).",
    )
    p.add_argument("-v", "--verbose", action="store_true")
    sub = p.add_subparsers(dest="command", required=True)

    c = sub.add_parser("convert", help="plp2gtopt in cost and --only-emissions mode")
    c.add_argument("--source", type=Path, required=True, help="PLP input directory")
    c.add_argument("--out", type=Path, required=True)
    c.add_argument("--plexos-overlay", type=Path, required=True)
    c.add_argument("--emissions-file", type=Path, default=DEFAULT_EMISSIONS_FILE)
    c.add_argument("--ray-mode", default="volume", choices=("volume", "legacy"))
    c.add_argument("--cases", default=f"{COST},{EMIS}", help="which conversions to run")
    c.add_argument(
        "plp2gtopt_args", nargs="*", help="extra plp2gtopt arguments (after --)"
    )
    c.set_defaults(func=cmd_convert)

    k = sub.add_parser("caps", help="annual cap variants of the cost case")
    k.add_argument("--out", type=Path, required=True)
    k.add_argument("--levels", default="0.9,0.75")
    k.add_argument("--reference", default=COST, help="solved run giving the emissions")
    k.add_argument("--zone", default=None)
    k.add_argument("--cap-cost", type=float, default=DEFAULT_CAP_COST)
    k.add_argument(
        "--ghg-weights",
        choices=GHG_WEIGHT_CHOICES,
        default="planning",
        help="pollutant weights of the reference totals (default: the run's zones)",
    )
    k.set_defaults(func=cmd_caps)

    s = sub.add_parser("solve", help="run gtopt on one case")
    s.add_argument("--out", type=Path, required=True)
    s.add_argument("--case", required=True, help="cost, emis or a cap variant")
    s.add_argument("--name", default=None, help="run directory name (default: case)")
    s.add_argument("--solver", default=None)
    s.add_argument("--gtopt", default=None)
    s.add_argument("--set", action="append", help="gtopt --set assignment (repeatable)")
    s.add_argument("gtopt_args", nargs="*", help="extra gtopt arguments (after --)")
    s.set_defaults(func=cmd_solve)

    st = sub.add_parser("stop", help="stop a running SDDP solve after its iteration")
    st.add_argument("--out", type=Path, required=True)
    st.add_argument("--name", required=True, help="run directory name")
    st.set_defaults(func=cmd_stop)

    q = sub.add_parser("post", help="check_output, marginal_units, emission_dual")
    q.add_argument("--out", type=Path, required=True)
    q.add_argument("--runs", default=None, help="comma list (default: every run)")
    q.set_defaults(func=cmd_post)

    so = sub.add_parser("social", help="social-price variants")
    so.add_argument("--out", type=Path, required=True)
    so.add_argument(
        "--variants",
        default=",".join(SOCIAL_VARIANTS),
        help=f"comma list of {', '.join(SOCIAL_VARIANTS)}",
    )
    so.add_argument("--schedule", choices=("constant", "psc-cl"), default="psc-cl")
    so.add_argument("--carbon-price", type=float, default=None)
    so.add_argument(
        "--pollutant-prices", choices=("gwp100", "epa2023-ratio"), default="gwp100"
    )
    so.add_argument("--start-year", type=int, required=True)
    so.add_argument("--commune-map", type=Path, default=None)
    so.add_argument("--emissions-file", type=Path, default=DEFAULT_EMISSIONS_FILE)
    so.set_defaults(func=cmd_social)

    m = sub.add_parser("summary", help="summary.json of every run")
    m.add_argument("--out", type=Path, required=True)
    m.add_argument("--runs", help="comma-separated run names (default: all)")
    m.add_argument(
        "--ghg-weights",
        choices=GHG_WEIGHT_CHOICES,
        default="planning",
        help="pollutant weights of the emission totals (default: the run's zones)",
    )
    m.add_argument(
        "--social-reference",
        default="cost_carbon_local",
        help="priced planning of the ex-post social costs (skipped when missing)",
    )
    m.set_defaults(func=cmd_summary)
    return p


def main(argv: Sequence[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    logging.basicConfig(
        level=logging.INFO if args.verbose else logging.WARNING,
        format="%(levelname)s %(message)s",
    )
    return int(args.func(args))


if __name__ == "__main__":
    sys.exit(main())
