# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Market price conventions and the analyses of the final output.

**Market presets** (``run_gtopt --market NAME``): each preset names the
existing gtopt pricing settings of one market (today the post-MIP
``pricing_mode``, selected in gtopt by ``--price-convention NAME``) and
the way run_gtopt reports the nodal marginal costs (CMg) after the run.
Explicit flags (``--pricing-mode``, ``--cmg-level``, ``--postproc``)
override the preset.  Sources and the conventions gtopt does not
reproduce are in ``docs/market-price-conventions.md``.

**Final analyses** (``--postproc``), on the final output only (for a
cascade the last level, which gtopt writes into ``<out>`` itself), into
``<out>/postproc/``:

* ``cmg`` (cheap, default): expected nodal CMg per bus, stage and block
  (``gtopt_node_price``), negative values kept as they are;
* ``emissions`` (cheap, default): emissions per unit, block and stage,
  the average intensity per zone, the cap duals and, when ``marginal``
  ran, the marginal emission factor (LME / MOER) per bus and block;
* ``marginal`` (opt-in, default for ``--market cl``): the marginal units
  (centrales marginales) per bus and block (``gtopt_marginal_units``).

Every analysis only reads the output: a failure is logged as a warning
and never changes the run's exit code.
"""

from __future__ import annotations

import json
import logging
import math
from collections.abc import Iterable, Sequence
from dataclasses import asdict, dataclass, field
from pathlib import Path
from typing import Any

import pandas as pd

log = logging.getLogger(__name__)

#: Sub-directory of the output directory the analyses write to.
POSTPROC_DIR = "postproc"
SUMMARY_FILE = "summary.json"

CMG = "cmg"
EMISSIONS = "emissions"
MARGINAL = "marginal"
#: Analyses in run order (``marginal`` first: ``emissions`` reads its LME).
ANALYSES = (MARGINAL, CMG, EMISSIONS)
#: ``gtopt_marginal_units`` exit code: written, some cells unattributed.
EXIT_UNATTRIBUTED = 2
#: The cheap analyses, on by default.
CHEAP_ANALYSES = frozenset({CMG, EMISSIONS})
CMG_LEVELS = ("block", "stage")
PRICING_MODES = ("fixed", "relaxed", "fast_start")


@dataclass(frozen=True)
class MarketPreset:
    """The price-reporting convention of one market."""

    name: str
    label: str
    #: gtopt ``pricing_mode`` the preset selects (``--price-convention``).
    pricing_mode: str
    #: ``bus_dual`` = the CMg is the bus balance dual; ``marginal_unit``
    #: = it is reported with the unit that sets it.
    cmg_source: str = "bus_dual"
    cmg_level: str = "block"
    analyses: frozenset[str] = CHEAP_ANALYSES
    sources: tuple[str, ...] = ()
    #: What the market does that gtopt does not reproduce.
    missing: tuple[str, ...] = ()
    aliases: tuple[str, ...] = field(default=(), compare=False)


_NO_DECOMPOSITION = "LMP split into energy / congestion / loss components"

MARKET_PRESETS: dict[str, MarketPreset] = {
    p.name: p
    for p in (
        MarketPreset(
            name="default",
            label="gtopt defaults",
            pricing_mode="fixed",
        ),
        MarketPreset(
            name="cl",
            label="Chile (CEN)",
            pricing_mode="fixed",
            cmg_source="marginal_unit",
            analyses=CHEAP_ANALYSES | {MARGINAL},
            sources=(
                "https://www.cne.cl/wp-content/uploads/2021/08/"
                "NT-de-Coordinacion-y-Operacion-del-SEN.pdf",
            ),
            missing=(
                "15-minute calculation periods averaged by minutes "
                "(gtopt reports per block)",
                "reference-bar price x penalty factors (gtopt: nodal duals)",
                "exclusion lists of the operator (out-of-merit, SSCC units)",
            ),
            aliases=("chile",),
        ),
        MarketPreset(
            name="pe",
            label="Peru (COES PR-07)",
            pricing_mode="fixed",
            sources=("https://busquedas.elperuano.pe/dispositivo/NL/2022719-1",),
            missing=("30-minute CMgCP intervals (gtopt reports per block)",),
            aliases=("peru",),
        ),
        MarketPreset(
            name="bo",
            label="Bolivia (CNDC)",
            pricing_mode="fixed",
            sources=("https://www.lexivox.org/norms/BO-RE-DS26094.html",),
            missing=("basic energy price x node loss factor (gtopt: nodal duals)",),
            aliases=("bolivia",),
        ),
        MarketPreset(
            name="pjm",
            label="PJM (fast-start pricing)",
            pricing_mode="fast_start",
            sources=("https://insidelines.pjm.com/?p=171736",),
            missing=(
                _NO_DECOMPOSITION,
                "start-up cost amortised over the minimum run time",
                "fast-start rule on notification + start-up time "
                "(gtopt: min up / down time, model_options."
                "fast_start_max_hours)",
            ),
        ),
        MarketPreset(
            name="nyiso",
            label="NYISO (fast-start pricing)",
            pricing_mode="fast_start",
            sources=(
                "https://nyisoviewer.etariff.biz/ViewerDocLibrary/FercOrders/"
                "20210129%20Ordr%20Accpt%20Fst%20Strt%20Eff%20Dte%20"
                "ER20-659-001_27000.pdf",
            ),
            missing=(_NO_DECOMPOSITION,),
        ),
        MarketPreset(
            name="ercot",
            label="ERCOT (SCED on committed units)",
            pricing_mode="fixed",
            sources=("https://www.ercot.com/mktrules/nprotocols/current",),
            missing=(
                _NO_DECOMPOSITION,
                "ORDC / reliability price adders, price cap and floor",
            ),
        ),
    )
}

#: Markets asked for that gtopt cannot price faithfully (not presets).
UNSUPPORTED_MARKETS: dict[str, str] = {
    "aemo": "regional reference prices with marginal loss factors "
    "(gtopt prices every bus)",
    "sem": "single-zone ex-ante market and imbalance pricing with "
    "flagging / tagging of non-marginal units",
}


def market_names() -> list[str]:
    """Preset names and aliases accepted by ``--market``."""
    names = list(MARKET_PRESETS)
    for preset in MARKET_PRESETS.values():
        names.extend(preset.aliases)
    return names


def resolve_market(name: str | None) -> MarketPreset:
    """The preset of *name* (case-insensitive, aliases accepted);
    ``None`` is ``default``.  ``ValueError`` for an unknown name."""
    if name is None:
        return MARKET_PRESETS["default"]
    key = name.strip().lower()
    for preset in MARKET_PRESETS.values():
        if key == preset.name or key in preset.aliases:
            return preset
    if key in UNSUPPORTED_MARKETS:
        raise ValueError(
            f"market {name!r} is not supported: {UNSUPPORTED_MARKETS[key]}"
        )
    raise ValueError(
        f"unknown market {name!r}; choose one of {', '.join(market_names())}"
    )


def market_table() -> str:
    """``--list-markets``: one line per preset."""
    lines = [f"{'MARKET':<8} {'PRICING':<11} {'CMG':<14} {'ANALYSES':<23} LABEL"]
    for p in MARKET_PRESETS.values():
        analyses = ",".join(a for a in ANALYSES if a in p.analyses)
        lines.append(
            f"{p.name:<8} {p.pricing_mode:<11} {p.cmg_source:<14} "
            f"{analyses:<23} {p.label}"
        )
    lines.append("")
    for key, why in UNSUPPORTED_MARKETS.items():
        lines.append(f"not supported: {key} ({why})")
    lines.append("sources: docs/market-price-conventions.md")
    return "\n".join(lines)


def _has_flag(extra: Sequence[str], flag: str, set_key: str) -> bool:
    """*flag* (``--x V`` / ``--x=V``) or ``--set set_key=V`` in *extra*."""
    for i, arg in enumerate(extra):
        if arg == flag or arg.startswith(flag + "="):
            return True
        if arg.startswith(set_key + "=") and i > 0 and extra[i - 1] == "--set":
            return True
        if arg == "--set=" + set_key or arg.startswith(f"--set={set_key}="):
            return True
    return False


def gtopt_market_args(
    preset: MarketPreset, pricing_mode: str | None, gtopt_extra: Sequence[str]
) -> list[str]:
    """The gtopt arguments of the preset and ``--pricing-mode``.

    A setting already given after ``--`` (flag or ``--set``) is left
    alone; ``default`` passes nothing, so a case keeps its own
    ``model_options``."""
    args: list[str] = []
    if preset.name != "default" and not _has_flag(
        gtopt_extra, "--price-convention", "model_options.price_convention"
    ):
        args += ["--price-convention", preset.name]
    if pricing_mode is not None and not _has_flag(
        gtopt_extra, "--pricing-mode", "model_options.pricing_mode"
    ):
        args += ["--pricing-mode", pricing_mode]
    return args


def parse_postproc(spec: str | None, preset: MarketPreset) -> set[str]:
    """The analyses of ``--postproc`` (comma list of ``cmg``,
    ``emissions``, ``marginal``, ``all``, ``none``; ``None`` = the
    preset's set).  ``ValueError`` for an unknown name."""
    if spec is None:
        return set(preset.analyses)
    out: set[str] = set()
    for raw in spec.split(","):
        name = raw.strip().lower()
        if not name:
            continue
        if name == "all":
            out |= set(ANALYSES)
        elif name == "none":
            out.clear()
        elif name in ANALYSES:
            out.add(name)
        else:
            raise ValueError(
                f"unknown --postproc analysis {name!r}; choose from "
                f"{', '.join((*ANALYSES, 'all', 'none'))}"
            )
    return out


# ---------------------------------------------------------------------------
# Analyses
# ---------------------------------------------------------------------------


@dataclass
class PostprocReport:
    """What the analyses wrote and their one-line summaries."""

    market: str
    pricing_mode: str
    analyses: list[str]
    files: list[str] = field(default_factory=list)
    lines: list[str] = field(default_factory=list)
    warnings: list[str] = field(default_factory=list)
    data: dict[str, Any] = field(default_factory=dict)
    #: Analyses that did not complete (an error, or the planning JSON
    #: unreadable): their output under ``postproc/`` is missing or partial.
    failed: list[str] = field(default_factory=list)

    @property
    def complete(self) -> bool:
        """Every requested analysis ran to the end."""
        return not self.failed


def _write(df: pd.DataFrame, path: Path, report: PostprocReport) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    df.to_parquet(path, index=False, compression="zstd")
    report.files.append(str(path))


def _read(results_dir: Path, stem: str) -> pd.DataFrame | None:
    # pylint: disable-next=import-outside-toplevel
    from gtopt_shared.output_reader import open_results

    df = open_results(results_dir).read_pandas(stem)
    if df is None or df.empty:
        return None
    df = df.copy()
    if "scenario" not in df:
        df["scenario"] = 1
    for col in ("scenario", "stage", "block", "uid"):
        if col in df:
            df[col] = pd.to_numeric(df[col]).astype("int64")
    df["value"] = pd.to_numeric(df["value"]).astype(float)
    return df


def _case_time(planning: dict) -> Any:
    # pylint: disable-next=import-outside-toplevel
    from gtopt_node_price.expected_cmg import CaseTime

    return CaseTime.from_planning(planning)


def _names(items: Iterable[dict]) -> tuple[dict[object, int], dict[int, str]]:
    """(uid-or-name -> uid, uid -> name) of a JSON element array."""
    ref: dict[object, int] = {}
    names: dict[int, str] = {}
    for i, item in enumerate(items):
        uid = int(item["uid"]) if item.get("uid") is not None else i
        ref[uid] = uid
        name = str(item.get("name", uid))
        names[uid] = name
        ref[name] = uid
    return ref, names


def pricing_summary(results_dir: Path) -> str | None:
    """One line from ``pricing.csv`` (MIP runs only), else ``None``."""
    path = results_dir / "pricing.csv"
    if not path.is_file():
        return None
    df = pd.read_csv(path)
    if df.empty:
        return None
    applied = ",".join(sorted(set(df["applied_mode"].astype(str))))
    fallbacks = int(pd.to_numeric(df["fallback"]).sum())
    return (
        f"pricing LP: applied {applied} in {len(df)} MIP cell(s), "
        f"{fallbacks} fallback(s) to fixed"
    )


def cmg_analysis(
    planning: dict,
    results_dir: Path,
    out_dir: Path,
    level: str,
    report: PostprocReport,
) -> None:
    """Expected nodal CMg (``cmg.parquet``); negative values are kept."""
    # pylint: disable-next=import-outside-toplevel
    from gtopt_node_price.expected_cmg import expected_nodal_cmg

    table = expected_nodal_cmg(planning, results_dir, level=level).to_pandas()
    _write(table, out_dir / "cmg.parquet", report)
    cmg = table["cmg_mean"]
    per_bus = (
        table.groupby(["bus_uid", "bus"], as_index=False)
        .agg(
            cmg_mean=("cmg_mean", "mean"),
            cmg_min=("cmg_mean", "min"),
            cmg_max=("cmg_mean", "max"),
            negative_cells=("cmg_mean", lambda s: int((s < 0).sum())),
        )
        .sort_values("bus_uid")
    )
    _write(per_bus, out_dir / "cmg_by_bus.parquet", report)
    negative = int((cmg < 0).sum())
    report.data[CMG] = {
        "level": level,
        "buses": int(table["bus_uid"].nunique()),
        "cells": len(table),
        "mean_usd_per_mwh": float(cmg.mean()),
        "min_usd_per_mwh": float(cmg.min()),
        "max_usd_per_mwh": float(cmg.max()),
        "negative_cells": negative,
    }
    report.lines.append(
        f"CMg ({level}): {table['bus_uid'].nunique()} buses, mean "
        f"{cmg.mean():.2f} USD/MWh, min {cmg.min():.2f} USD/MWh, max "
        f"{cmg.max():.2f} USD/MWh, {negative} negative cell(s) (kept)"
    )
    pricing = pricing_summary(results_dir)
    if pricing:
        report.lines.append(pricing)


def _marginal_unit_table(
    planning: dict, mu_dir: Path, results_dir: Path
) -> pd.DataFrame | None:
    """Bus price per cell with the units that set it (``cmg_source =
    marginal_unit``)."""
    path = mu_dir / "bus_price_recipe.parquet"
    if not path.exists():
        return None
    recipe = pd.read_parquet(path)
    if recipe.empty:
        return None
    system = planning.get("system", {})
    _, gen_names = _names(system.get("generator_array", []))
    _, bus_names = _names(system.get("bus_array", []))
    out = recipe[
        [
            "scenario",
            "stage",
            "block",
            "bus_uid",
            "formula_kind",
            "marginal_gen_uids",
            "marginal_weights",
            "marginal_costs",
            "recomputed_lmp",
        ]
    ].copy()
    for col in ("scenario", "stage", "block", "bus_uid"):
        out[col] = pd.to_numeric(out[col]).astype("int64")
    out["bus"] = out["bus_uid"].map(bus_names).fillna("")
    out["marginal_units"] = [
        ",".join(gen_names.get(int(u), str(u)) for u in uids)
        for uids in out["marginal_gen_uids"]
    ]
    for col in ("marginal_gen_uids", "marginal_weights", "marginal_costs"):
        out[col] = [list(v) for v in out[col]]
    duals = _read(results_dir, "Bus/balance_dual")
    if duals is not None:
        duals = duals.rename(columns={"uid": "bus_uid", "value": "bus_dual"})
        out = out.merge(
            duals[["scenario", "stage", "block", "bus_uid", "bus_dual"]],
            on=["scenario", "stage", "block", "bus_uid"],
            how="left",
        )
    return out.rename(columns={"recomputed_lmp": "cmg_marginal_unit"})


def marginal_analysis(
    planning: dict,
    planning_json: Path,
    results_dir: Path,
    out_dir: Path,
    report: PostprocReport,
) -> None:
    """Marginal units per bus and block (``gtopt_marginal_units``)."""
    # pylint: disable-next=import-outside-toplevel
    from gtopt_marginal_units.main import cli as marginal_cli

    mu_dir = out_dir / "marginal_units"
    argv = [
        "--planning",
        str(planning_json),
        "--output",
        str(results_dir),
        "--out",
        str(mu_dir),
        "--report",
        str(out_dir / "marginal_units.md"),
        "-q",
    ]
    if _read(results_dir, "Generator/generation_cost") is None:
        # No reduced costs written (--write-out without rc): declared costs.
        argv.append("--no-require-reduced-cost")
        report.warnings.append(
            "marginal units: no Generator/generation_cost output; "
            "declared costs used (write reduced costs for exact attribution)"
        )
    rc = marginal_cli(argv)
    if rc == EXIT_UNATTRIBUTED:
        report.warnings.append(
            "marginal units: some cells have no attributable marginal unit"
        )
    elif rc != 0:
        raise RuntimeError(f"gtopt_marginal_units exited {rc}")
    report.files.append(str(mu_dir))
    table = _marginal_unit_table(planning, mu_dir, results_dir)
    if table is None:
        report.lines.append("marginal units: no attributable cell")
        return
    _write(table, out_dir / "cmg_marginal_unit.parquet", report)
    counts = (
        table["marginal_units"]
        .str.split(",")
        .explode()
        .loc[lambda s: s != ""]
        .value_counts()
    )
    top = ", ".join(f"{name} ({n})" for name, n in counts.head(5).items())
    unattributed = int((table["marginal_units"] == "").sum())
    report.data[MARGINAL] = {
        "cells": len(table),
        "unattributed_cells": unattributed,
        "units": {str(k): int(v) for k, v in counts.items()},
    }
    report.lines.append(
        f"marginal units: {len(counts)} unit(s) set the price in "
        f"{len(table) - unattributed} of {len(table)} bus-block cell(s); "
        f"most often: {top or 'none'}"
    )


def _emission_sources(planning: dict) -> pd.DataFrame:
    """One row per emission source: uid, generator, zone, pollutant and
    the zone weight (CO2-eq factor) of the pollutant."""
    # pylint: disable-next=import-outside-toplevel
    from gtopt_marginal_units._gtopt_reader import source_uid

    system = planning.get("system", {})
    gen_ref, gen_names = _names(system.get("generator_array", []))
    zone_ref, zone_names = _names(system.get("emission_zone_array", []))
    em_ref, em_names = _names(system.get("emission_array", []))
    weights: dict[tuple[int, int], float] = {}
    for z in system.get("emission_zone_array", []):
        zuid = zone_ref.get(z.get("uid"), zone_ref.get(z.get("name")))
        entries = z.get("emissions") or (
            [{"emission": z["emission"], "weight": 1.0}] if "emission" in z else []
        )
        for e in entries:
            euid = em_ref.get(e.get("emission"))
            if zuid is not None and euid is not None:
                weights[(zuid, euid)] = float(e.get("weight", 1.0))
    rows = []
    for pos, src in enumerate(system.get("emission_source_array", [])):
        guid = gen_ref.get(src.get("generator"))
        zuid = zone_ref.get(src.get("zone"))
        euid = em_ref.get(src.get("emission"))
        rows.append(
            {
                "source_uid": source_uid(src, pos),
                "source": str(src.get("name", "")),
                "generator_uid": -1 if guid is None else guid,
                "generator": gen_names.get(guid, "") if guid is not None else "",
                "zone": zone_names.get(zuid, "") if zuid is not None else "",
                "emission": em_names.get(euid, "") if euid is not None else "",
                "weight": weights.get((zuid, euid), 0.0)
                if zuid is not None and euid is not None
                else 0.0,
            }
        )
    return pd.DataFrame(rows)


def _zone_generation(
    planning: dict, results_dir: Path, hours: dict[int, float]
) -> dict[str, pd.DataFrame]:
    """Generation [MWh] per cell inside each emission zone (all buses
    when the zone lists none)."""
    gen = _read(results_dir, "Generator/generation_sol")
    if gen is None:
        return {}
    system = planning.get("system", {})
    bus_ref, _ = _names(system.get("bus_array", []))
    gen_bus = {}
    for i, g in enumerate(system.get("generator_array", [])):
        uid = int(g["uid"]) if g.get("uid") is not None else i
        gen_bus[uid] = bus_ref.get(g.get("bus"))
    gen = gen.assign(mwh=gen["value"] * gen["block"].map(hours).fillna(1.0))
    out = {}
    for z in system.get("emission_zone_array", []):
        buses = {bus_ref.get(b) for b in z.get("buses") or []} - {None}
        part = gen
        if buses:
            part = gen[gen["uid"].map(gen_bus).isin(buses)]
        out[str(z.get("name", z.get("uid")))] = part.groupby(
            ["scenario", "stage", "block"], as_index=False
        )["mwh"].sum()
    return out


def emissions_analysis(
    planning: dict,
    results_dir: Path,
    out_dir: Path,
    report: PostprocReport,
) -> None:
    """Emissions per unit / block / stage, average and marginal factors."""
    em = _read(results_dir, "EmissionSource/emissions_sol")
    if em is None:
        report.lines.append("emissions: no EmissionSource output (no emission data)")
        return
    time = _case_time(planning)
    sources = _emission_sources(planning)
    keys = ["scenario", "stage", "block"]
    by_unit = em.rename(columns={"uid": "source_uid", "value": "tonnes"})[
        [*keys, "source_uid", "tonnes"]
    ].merge(sources, on="source_uid", how="left")
    by_unit["co2eq_t"] = by_unit["tonnes"] * by_unit["weight"].fillna(0.0)
    _write(by_unit, out_dir / "emissions_by_unit.parquet", report)

    by_block = by_unit.groupby([*keys, "zone"], as_index=False)[["co2eq_t"]].sum()
    generation = _zone_generation(planning, results_dir, time.block_hours)
    frames = []
    for zone, part in by_block.groupby("zone"):
        gen = generation.get(str(zone))
        if gen is not None:
            part = part.merge(gen, on=keys, how="left")
        frames.append(part)
    by_block = pd.concat(frames, ignore_index=True)
    if "mwh" not in by_block:
        by_block["mwh"] = math.nan
    by_block = by_block.rename(columns={"mwh": "generation_mwh"})
    by_block["avg_t_per_mwh"] = by_block["co2eq_t"] / by_block["generation_mwh"]
    _write(by_block, out_dir / "emissions_by_block.parquet", report)

    by_stage = by_block.groupby(["scenario", "stage", "zone"], as_index=False)[
        ["co2eq_t", "generation_mwh"]
    ].sum(min_count=1)
    by_stage["avg_t_per_mwh"] = by_stage["co2eq_t"] / by_stage["generation_mwh"]
    _write(by_stage, out_dir / "emissions_by_stage.parquet", report)

    duals = _read(results_dir, "EmissionZone/cap_dual")
    if duals is not None:
        _, zone_names = _names(
            planning.get("system", {}).get("emission_zone_array", [])
        )
        duals = duals.rename(columns={"uid": "zone_uid", "value": "cap_dual"})
        duals["zone"] = duals["zone_uid"].map(zone_names).fillna("")
        _write(duals, out_dir / "emission_cap_duals.parquet", report)

    lme_rows = _marginal_emissions(planning, out_dir, report)

    # Expected totals (scenario probabilities).
    prob = by_stage["scenario"].map(time.probability).fillna(0.0)
    totals = (
        by_stage.assign(
            e=by_stage["co2eq_t"] * prob, g=by_stage["generation_mwh"] * prob
        )
        .groupby("zone")[["e", "g"]]
        .sum()
    )
    top_units = (
        by_unit.assign(e=by_unit["co2eq_t"] * by_unit["scenario"].map(time.probability))
        .groupby("generator")["e"]
        .sum()
        .sort_values(ascending=False)
    )
    report.data[EMISSIONS] = {
        "zones": {
            str(z): {
                "co2eq_t": float(r.e),
                "generation_mwh": float(r.g),
                "avg_t_per_mwh": float(r.e / r.g) if r.g else None,
            }
            for z, r in totals.iterrows()
        },
        "top_units_co2eq_t": {str(k): float(v) for k, v in top_units.head(10).items()},
        "cap_duals": duals is not None,
        "marginal_emission_cells": lme_rows,
    }
    for zone, r in totals.iterrows():
        avg = f"{r.e / r.g:.4f} tCO2e/MWh" if r.g else "n/a"
        report.lines.append(
            f"emissions [{zone}]: {r.e:,.1f} tCO2e expected, average {avg}"
        )
    if not top_units.empty:
        top = ", ".join(f"{k} {v:,.1f} t" for k, v in top_units.head(3).items())
        report.lines.append(f"emissions top units: {top}")
    if lme_rows:
        report.lines.append(
            f"marginal emissions (LME/MOER): {lme_rows} bus-block cell(s) "
            "-> marginal_emissions.parquet"
        )


def _marginal_emissions(planning: dict, out_dir: Path, report: PostprocReport) -> int:
    """``marginal_emissions.parquet`` from the marginal-units recipe (0
    when ``marginal`` did not run)."""
    path = out_dir / "marginal_units" / "bus_emission_intensity_recipe.parquet"
    if not path.exists():
        return 0
    recipe = pd.read_parquet(path)
    if recipe.empty:
        return 0
    _, bus_names = _names(planning.get("system", {}).get("bus_array", []))
    cols = [
        c
        for c in (
            "scenario",
            "stage",
            "block",
            "bus_uid",
            "marginal_gen_uids",
            "recomputed_emission_intensity",
            "lme_method",
            "lme_t_per_mwh",
            "effective_emission_intensity_t_per_mwh",
        )
        if c in recipe
    ]
    out = recipe[cols].copy()
    out["marginal_gen_uids"] = [list(v) for v in out["marginal_gen_uids"]]
    out["bus"] = pd.to_numeric(out["bus_uid"]).map(bus_names).fillna("")
    out = out.rename(
        columns={
            "effective_emission_intensity_t_per_mwh": "marginal_t_per_mwh",
            "recomputed_emission_intensity": "zone_rule_t_per_mwh",
        }
    )
    _write(out, out_dir / "marginal_emissions.parquet", report)
    return len(out)


# ---------------------------------------------------------------------------
# Driver
# ---------------------------------------------------------------------------


def effective_pricing_mode(planning: dict, explicit: str | None = None) -> str:
    """The pricing mode the run used: *explicit* (run_gtopt
    ``--pricing-mode``), else ``model_options.pricing_mode`` of the
    output planning, else its ``price_convention``'s, else ``fixed``
    (gtopt's resolution order)."""
    if explicit:
        return explicit
    mo = planning.get("options", {}).get("model_options", {}) or {}
    if mo.get("pricing_mode"):
        return str(mo["pricing_mode"]).replace("-", "_")
    try:
        return resolve_market(mo.get("price_convention")).pricing_mode
    except ValueError:
        return "fixed"


def run_final_postproc(
    results_dir: Path,
    planning_json: Path,
    *,
    analyses: set[str],
    preset: MarketPreset,
    pricing_mode: str | None = None,
    cmg_level: str | None = None,
) -> PostprocReport | None:
    """Run *analyses* on the final output in *results_dir*.

    Writes ``<results_dir>/postproc/`` and its ``summary.json``; returns
    the report (``None`` when nothing ran).  Never raises: a failing
    analysis is a warning in the report."""
    if not analyses:
        return None
    # pylint: disable-next=import-outside-toplevel
    from gtopt_shared.json_input import load_json

    report = PostprocReport(
        market=preset.name,
        pricing_mode=pricing_mode or "",
        analyses=[a for a in ANALYSES if a in analyses],
    )
    try:
        planning = load_json(planning_json)
    except (OSError, ValueError) as exc:
        report.warnings.append(f"cannot read {planning_json}: {exc}")
        report.failed = list(report.analyses)
        return report
    report.pricing_mode = effective_pricing_mode(planning, pricing_mode)
    out_dir = results_dir / POSTPROC_DIR
    out_dir.mkdir(parents=True, exist_ok=True)
    level = cmg_level or preset.cmg_level
    steps = {
        MARGINAL: lambda: marginal_analysis(
            planning, planning_json, results_dir, out_dir, report
        ),
        CMG: lambda: cmg_analysis(planning, results_dir, out_dir, level, report),
        EMISSIONS: lambda: emissions_analysis(planning, results_dir, out_dir, report),
    }
    for name in report.analyses:
        try:
            steps[name]()
        # Analyses never fail the run: any error becomes a warning.
        except Exception as exc:  # noqa: BLE001  # pylint: disable=broad-exception-caught
            log.warning("final analysis %s failed: %s", name, exc)
            report.warnings.append(f"{name}: {exc}")
            report.failed.append(name)
    summary = out_dir / SUMMARY_FILE
    summary.write_text(json.dumps(asdict(report), indent=2, default=str), "utf-8")
    report.files.append(str(summary))
    return report


def print_report(report: PostprocReport | None, out_dir: Path) -> None:
    """The ``== run_gtopt final analyses ==`` block of the log."""
    if report is None:
        return
    print("\n== run_gtopt final analyses ==")
    print(
        f"  market {report.market}, pricing {report.pricing_mode}, "
        f"output {out_dir / POSTPROC_DIR}"
    )
    for line in report.lines:
        print(f"  {line}")
    for warning in report.warnings:
        print(f"  warning: {warning}")
