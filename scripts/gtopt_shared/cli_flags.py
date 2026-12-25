# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Shared ``argparse`` flag registrars for gtopt converters.

Single source of truth for the canonical CLI flags every gtopt
converter (``plp2gtopt``, ``plexos2gtopt``, ``sddp2gtopt``,
``pp2gtopt``) needs to expose — so the per-converter ``make_parser``
code stays focused on converter-specific options and the flag
defaults / help text / choice lists never drift between tools.

Each ``add_*_argument(parser, *, default=…, dialect=…)`` helper
adds a single ``argparse`` argument to the supplied *parser* and
returns nothing.  ``default=`` accepts per-converter overrides;
``dialect=`` selects between known semantic variants (e.g. the
plp2gtopt ``--use-single-bus`` uses ``BooleanOptionalAction`` while
the plexos2gtopt one uses ``store_true``).

The grouped :func:`add_common_arguments` helper installs every
canonical flag at once with per-flag default overrides — convenient
when a new converter wants the entire baseline.
"""

from __future__ import annotations

import argparse
import logging
import sys
from collections.abc import Mapping, Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Final, Literal

from gtopt_shared.arg_types import finite_float
from gtopt_shared.demand_tiers import (
    DEFAULT_TIER_SEGMENTS,
    FIRST_ALL_SEGMENT_CHOICES,
    TIER_SEGMENT_CHOICES,
)
from gtopt_shared.element_options import ElementListAction, ElementValueAction

from gtopt_shared.operator import add_operator_argument

__all__ = [
    "APERTURE_CHUNK_MODE_CHOICES",
    "DEFAULT_CONVERTER_SPILL_OM_COST",
    "DEFAULT_WRITE_OUT",
    "LEGACY_PROFILE_CHOICES",
    "LINE_LOSSES_MODE_CHOICES",
    "LINE_LOSSES_PWL_CHOICES",
    "LegacyToggle",
    "add_legacy_profile_argument",
    "apply_legacy_profile",
    "add_aperture_chunk_mode_argument",
    "add_aperture_chunk_size_argument",
    "add_common_arguments",
    "add_demand_fail_cost_argument",
    "add_demand_tier_segments_argument",
    "add_emissions_arguments",
    "add_lift_line_caps_argument",
    "add_line_losses_mode_argument",
    "add_line_losses_pwl_argument",
    "add_operator_argument",
    "add_loss_thermal_cost_argument",
    "add_loss_secant_segments_argument",
    "add_scale_objective_argument",
    "add_soft_storage_bounds_argument",
    "add_spill_om_cost_argument",
    "apply_spill_om_cost",
    "add_use_kirchhoff_argument",
    "add_use_single_bus_argument",
    "add_write_out_argument",
]


# ---------------------------------------------------------------------------
# Canonical default for ``options.write_out``
# ---------------------------------------------------------------------------
#
# Exactly the streams every downstream gtopt consumer needs by default —
# the union of:
#
#   * ``sol``           — primal column values (generation, line flow,
#                          load, fail, etc.)
#   * ``dual``          — row duals (Bus/balance_dual, Junction/balance_dual,
#                          Reservoir/water_value_dual, Battery/energy_dual,
#                          Reservoir/efin_dual, etc.)
#   * ``rc:Generator``  — Generator/generation_cost (reduced cost of the
#                          primary generation column — required by
#                          ``gtopt_marginal_units`` for the basic-vs-bound
#                          test that identifies the marginal unit)
#   * ``rc:Line``       — Line/overload{p,n}_cost / loss_cost — used by
#                          the loss-audit + congestion-attribution paths
#
# Narrower than ``"all"`` (which also writes ``extras`` — every dispatch
# variable for every element, plus per-element shadow prices) so the
# on-disk solution footprint stays lean by default.  Override with
# ``--write-out all`` for the full audit-grade output, or with
# ``--write-out sol`` for a primal-only run.
DEFAULT_WRITE_OUT: Final[str] = "sol,dual,rc:Generator,Line"


# ---------------------------------------------------------------------------
# Canonical line-losses-mode choices
# ---------------------------------------------------------------------------
#
# Mirrors the C++ ``gtopt::LineLossesMode`` enum in
# ``include/gtopt/line_enums.hpp``.  The 8 modes (in enum order) are:
#
#   0 none, 1 linear, 2 piecewise, 3 bidirectional, 4 adaptive,
#   5 dynamic, 6 piecewise_direct, 7 tangent_signed_flow
#
# The list is exported as a constant so converters can introspect or
# extend it (e.g. for `--help` group ordering) without duplicating
# the string literals.
LINE_LOSSES_MODE_CHOICES: Final[tuple[str, ...]] = (
    "none",
    "linear",
    "piecewise",
    "bidirectional",
    "adaptive",
    "dynamic",
    "piecewise_direct",
    "tangent_signed_flow",
)

# Mirrors the C++ ``LineLossPwl`` enum (``include/gtopt/line_enums.hpp``,
# ``line_loss_pwl_entries``): the PWL shape of the ``tangent_signed_flow``
# loss rows, ``model_options.line_losses_pwl``.
#
#   0 tangent (gtopt default), 1 secant, 2 centered, 3 mean_value
LINE_LOSSES_PWL_CHOICES: Final[tuple[str, ...]] = (
    "tangent",
    "secant",
    "centered",
    "mean_value",
)

# Mirrors the C++ ``ApertureChunkMode`` enum
# (``include/gtopt/sddp_enums.hpp``, ``aperture_chunk_mode_entries``):
#
#   0 per_scene (default), 1 per_aperture, 2 chunked
APERTURE_CHUNK_MODE_CHOICES: Final[tuple[str, ...]] = (
    "per_scene",
    "per_aperture",
    "chunked",
)


# ---------------------------------------------------------------------------
# Emissions (gtopt_shared.emissions integration)
# ---------------------------------------------------------------------------


def add_emissions_arguments(
    parser: argparse.ArgumentParser,
    defaults: dict[str, Any] | None = None,
) -> None:
    """Register ``--emissions`` / ``--emissions-file`` / ``--emissions-report``.

    ``--emissions`` is a master switch (off by default).  When set, the
    converter loads per-fuel CO2 factors from ``--emissions-file``
    (default: the bundled IPCC-2006 defaults), injects them onto every
    Fuel element that lacks one, synthesizes the
    ``emission_array['co2']`` pollutant row, and writes the
    ``--emissions-report``.  Any factor the converter source already
    supplied (PLEXOS XML, plp2gtopt's ``--plexos-overlay``, project
    JSON merge) always wins over the defaults.

    See :mod:`gtopt_shared.emissions` for the fill-in semantics.

    Uses the ``defaults`` dict-of-overrides convention (rather than the
    keyword-only ``default=`` of the other helpers in this module) for
    backward compatibility with the pre-#507 call sites in
    :mod:`plp2gtopt._parsers` and :mod:`plexos2gtopt.main`.
    """
    d = defaults or {}
    parser.add_argument(
        "--emissions",
        dest="emissions",
        action="store_true",
        default=d.get("emissions", False),
        help=(
            "DEPRECATED: no-op since 2026-06.  Per-fuel CO2 factors and "
            "the EmissionZone (CO2/CH4/N2O) are now ALWAYS populated by "
            "the converter so cost-mode planning JSONs carry the data "
            "downstream tools (gtopt_marginal_units, gtopt_check) need "
            "for marginal-CO2 attribution.  Kept as a no-op flag for "
            "back-compat — use --only-emissions to actually switch the "
            "LP objective to tCO2eq, or --no-emissions to opt out."
        ),
    )
    parser.add_argument(
        "--no-emissions",
        dest="no_emissions",
        action="store_true",
        default=d.get("no_emissions", False),
        help=(
            "Opt OUT of emission data emission.  When set, the converter "
            "skips the IPCC fallback injection AND strips emission-only "
            "fields (Fuel.emission_factors, EmissionZone, "
            "EmissionSource, Generator.emission_rate) from the planning "
            "JSON.  Fuel.heat_content is preserved (needed for "
            "cost/heat-rate conversions).  Use for lean cost-only "
            "planning JSONs.  Mutually exclusive with --only-emissions."
        ),
    )
    parser.add_argument(
        "--emissions-file",
        dest="emissions_file",
        type=Path,
        metavar="PATH",
        default=d.get("emissions_file", None),
        help=(
            "Custom emissions JSON file.  Only meaningful when "
            "--emissions is set.  Default: the bundled IPCC-2006 Vol 2 "
            "Ch 1 Table 1.4 file at "
            "gtopt_shared/data/ipcc_emission_factors.json."
        ),
    )
    parser.add_argument(
        "--ghg-weights",
        dest="ghg_weights",
        choices=("gwp100", "unit"),
        default=d.get("ghg_weights", "gwp100"),
        help=(
            "Pollutant weights of the synthesised GHG EmissionZone "
            "(global_ghg): gwp100 (default) = IPCC AR6 GWP-100 "
            "(CO2 1, CH4 27.9, N2O 273), so the zone total, the "
            "emissions objective and every carbon dual are tCO2-eq; "
            "unit = every pollutant at weight 1 (mass sum, the "
            "earlier behaviour).  Also re-weights "
            "unit-weight entries of a global_ghg zone carried from "
            "another conversion (plp2gtopt --plexos-overlay)."
        ),
    )
    parser.add_argument(
        "--emissions-report",
        dest="emissions_report",
        type=Path,
        metavar="FILE",
        default=d.get("emissions_report", None),
        help=(
            "Write a JSON report of the emissions fill-in (factor_added / "
            "factor_preserved / unknown_fuels / emission_array status) to "
            "FILE.  Only meaningful when --emissions is set.  Defaults to "
            "<output-dir>/plexos_emissions_report.json."
        ),
    )
    parser.add_argument(
        "--only-emissions",
        dest="only_emissions",
        action="store_true",
        default=d.get("only_emissions", False),
        help=(
            "Configure the LP for pure-emissions objective mode.  "
            "Implies --emissions.  Emits "
            "``model_options.objective_mode = 'emissions'`` (GTOpt swaps "
            "the LP objective from $-dispatch-cost to tCO2eq dispatch) "
            "AND stamps the synthesised EmissionZone with "
            "``price = 35.0 USD/tCO2eq`` (Chile's social cost of carbon, "
            "the Comisión Nacional de Energía reference for emission "
            "opportunity cost in least-cost dispatch).  In cost-mode "
            "runs the price is left unset, so dispatch is not silently "
            "distorted by a phantom carbon tax."
        ),
    )
    parser.add_argument(
        "--carbon-price",
        dest="carbon_price",
        type=float,
        metavar="USD_PER_TCO2EQ",
        default=d.get("carbon_price", None),
        help=(
            "Override the default carbon price stamped on EmissionZone "
            "when --only-emissions is set, and the price of "
            "--carbon-price-schedule constant.  Default: 35.0 USD/tCO2eq "
            "(Chile SCC)."
        ),
    )
    add_social_cost_arguments(parser, d)
    parser.add_argument(
        "--emissions-discount-rate",
        dest="emissions_discount_rate",
        type=float,
        metavar="RATE",
        default=d.get("emissions_discount_rate", 0.05),
        help=(
            "Annual discount rate of the NPV factor of the legacy "
            "synthetic emissions ray (--emissions-ray-mode legacy) that "
            "replaces the cost-mode FCF in --only-emissions mode.  "
            "Default: 0.05 (5%% / yr)."
        ),
    )
    parser.add_argument(
        "--emissions-horizon-years",
        dest="emissions_horizon_years",
        type=float,
        metavar="YEARS",
        default=d.get("emissions_horizon_years", None),
        help=(
            "Horizon (in years) of the NPV factor of the legacy "
            "emissions ray (--emissions-ray-mode legacy).  Unset = "
            "perpetuity (NPV = 1 / discount_rate)."
        ),
    )
    parser.add_argument(
        "--emissions-ray-mode",
        dest="emissions_ray_mode",
        choices=("volume", "legacy"),
        default=d.get("emissions_ray_mode", "volume"),
        help=(
            "Terminal value of the synthetic emissions ray written in "
            "--only-emissions mode.  'volume' (default): every hm3 kept "
            "at the horizon end saves EPF * 0.5 * 0.95 * 277.78 tCO2eq "
            "(the Reservoir.water_value of the overlay).  'legacy': the "
            "first perpetual-flow form, EPF * 0.5 * 0.95 * 8760 * NPV "
            "with rhs 0 (stored water raises the future cost)."
        ),
    )


# ---------------------------------------------------------------------------
# Individual flag registrars
# ---------------------------------------------------------------------------


def add_social_cost_arguments(
    parser: argparse.ArgumentParser,
    defaults: dict[str, Any] | None = None,
    *,
    price_flag: str = "--carbon-price",
    emissions_mode: bool = True,
) -> None:
    """Register the social-price flags of :mod:`gtopt_shared.social_costs`.

    ``--carbon-price-schedule``, ``--pollutant-prices``,
    ``--local-pollutants``, ``--commune-map``, ``--price-start-year`` and
    ``--social-costs-file``; all off by default.  Part
    of :func:`add_emissions_arguments`; ``gtopt-daily build`` registers
    them alone.  ``price_flag`` names the caller's carbon-price flag and
    ``emissions_mode`` says whether it has ``--only-emissions``, so the
    help names only flags the command has.
    """
    d = defaults or {}
    off_help = (
        f"no price in cost mode, {price_flag} in --only-emissions mode"
        if emissions_mode
        else f"the {price_flag} price, if given"
    )
    parser.add_argument(
        "--carbon-price-schedule",
        dest="carbon_price_schedule",
        choices=("off", "constant", "psc-cl"),
        default=d.get("carbon_price_schedule", "off"),
        help=(
            "Carbon price of the global_ghg EmissionZone"
            + (", in cost AND emissions mode" if emissions_mode else "")
            + f".  off (default): unchanged ({off_help}); constant: "
            f"{price_flag} (default 35 USD/tCO2e) in "
            "every stage; psc-cl: per stage, the official Chilean social "
            "price of carbon of the stage's calendar year (MDSF/SNI, "
            "71.1 USD/tCO2e in 2025, linear to 264.2 in 2050; needs "
            "--price-start-year).  See docs/emissions.md, Social costs."
        ),
    )
    parser.add_argument(
        "--pollutant-prices",
        dest="pollutant_prices",
        choices=("gwp100", "epa2023-ratio"),
        default=d.get("pollutant_prices", "gwp100"),
        help=(
            "How CH4 and N2O are priced under --carbon-price-schedule.  "
            "gwp100 (default): one tCO2e price on the GWP-100 basket "
            "(the SNI method); epa2023-ratio: one zone per gas, CH4 and "
            "N2O at the carbon price times the US EPA 2023 SC-gas / "
            "SC-CO2 ratio of the year (global_ghg kept unpriced for "
            "reporting)."
        ),
    )
    parser.add_argument(
        "--local-pollutants",
        dest="local_pollutants",
        choices=("off", "green-tax"),
        default=d.get("local_pollutants", "off"),
        help=(
            "Price MP, NOx and SO2 of every fuel unit at the green-tax "
            "rate of its commune (Ley 20.780 art. 8 / Ley 21.210: "
            "0.1 * CCA * CSCpc * population, USD/t; EMEP/EEA 2023 "
            "Tier 1 factors).  off (default) or green-tax (needs "
            "--commune-map and --price-start-year)."
        ),
    )
    parser.add_argument(
        "--commune-map",
        dest="commune_map",
        type=Path,
        metavar="CSV",
        default=d.get("commune_map", None),
        help=(
            "generator,commune CSV for --local-pollutants green-tax "
            "(tools/build_commune_map.py builds it from CEN Infotécnica)."
        ),
    )
    parser.add_argument(
        "--price-start-year",
        dest="price_start_year",
        type=int,
        metavar="YEAR",
        default=d.get("price_start_year", None),
        help=(
            "Calendar year of the first stage, for the per-year prices "
            "of --carbon-price-schedule psc-cl and --local-pollutants."
        ),
    )
    parser.add_argument(
        "--social-costs-file",
        dest="social_costs_file",
        type=Path,
        metavar="PATH",
        default=d.get("social_costs_file", None),
        help=(
            "Social-price tables (default: the bundled "
            "gtopt_shared/data/social_costs/chile.json)."
        ),
    )


def add_scale_objective_argument(
    parser: argparse.ArgumentParser,
    *,
    default: float = 1000.0,
) -> None:
    """Register ``--scale-objective`` (objective scaling factor).

    Emitted as ``options.model_options.scale_objective``.  The C++
    default is 1000 for every method (monolithic, sddp, cascade); pass
    ``default=`` to reflect the converter's preferred baseline.
    """
    parser.add_argument(
        "--scale-objective",
        dest="scale_objective",
        type=finite_float(0.0, exclusive_minimum=True),
        metavar="FACTOR",
        default=default,
        help=("objective function scaling factor. (default: %(default)s)"),
    )


def add_scale_theta_argument(parser: argparse.ArgumentParser) -> None:
    """Register ``--scale-theta FACTOR`` (opt-in voltage-angle scale).

    Default ``None``: nothing is emitted and gtopt's C++
    ``auto_scale_theta`` picks the scale from the median line X/V².  An
    explicit value is emitted as ``options.model_options.scale_theta``
    (θ_LP = FACTOR · θ), e.g. ``1000`` for milliradians.
    """
    parser.add_argument(
        "--scale-theta",
        dest="scale_theta",
        type=finite_float(0.0, exclusive_minimum=True),
        metavar="FACTOR",
        default=None,
        help=(
            "voltage-angle scale factor: the LP angle is FACTOR × θ "
            "(1 = radians, 1000 = milliradians).  Only emitted when "
            "explicitly set; by default gtopt (C++ auto_scale_theta) "
            "picks it from the median line X/V²."
        ),
    )


def add_demand_fail_cost_argument(
    parser: argparse.ArgumentParser,
    *,
    default: float | None = 1000.0,
    help_text: str | None = None,
) -> None:
    """Register ``--demand-fail-cost`` (unserved-load penalty in $/MWh).

    Emitted as ``options.model_options.demand_fail_cost``.  ``default``
    of ``None`` signals "auto-derive from the case" — converters that
    can extract a per-case penalty (e.g. plp2gtopt's FALLA centrals)
    should pass ``default=None`` and substitute the derived value
    after parsing.
    """
    parser.add_argument(
        "--demand-fail-cost",
        dest="demand_fail_cost",
        type=finite_float(minimum=0.0),
        metavar="COST",
        default=default,
        help=(
            help_text
            if help_text is not None
            else ("cost penalty for demand curtailment in $/MWh (default: %(default)s)")
        ),
    )


#: Per-converter spelling of the deficit-tier flag: each tool keeps its
#: source model's vocabulary (PLP / OSE2000 "falla", PSR SDDP "Costo
#: Deficit").  Entries: ``(flag, dest, choices, help)``.  Every dialect
#: defaults to ``first`` (:data:`DEFAULT_TIER_SEGMENTS`, owner decision
#: 2026-12-10); ``all`` is opt-in.
_TIER_SEGMENT_DIALECTS: Final[dict[str, tuple[str, str, tuple[str, ...], str]]] = {
    "plp": (
        "--falla-segments",
        "falla_segments",
        TIER_SEGMENT_CHOICES,
        "PLP failure (falla) tiers: 'first' = one demand per bus with "
        "fcost = cheapest tier; 'all' = native Demand.fail_segments "
        "curve (fraction = tier share of the demand from plpmance, cost "
        "= tier cost); 'split' = one '<demand>_falla<k>' demand per tier "
        "(legacy sibling split) (default: %(default)s)",
    ),
    "sddp": (
        "--deficit-segments",
        "deficit_segments",
        TIER_SEGMENT_CHOICES,
        "PSR SDDP deficit cost curve (sddp.dat 'Costo Deficit' %% / cost "
        "pairs): 'first' = one demand per bus with fcost = first segment "
        "cost; 'all' = native stepwise curve "
        "(model_options.demand_fail_segments, last segment open); "
        "'split' = one '<demand>_deficit<k>' demand per segment with "
        "lmax = segment depth x demand (legacy sibling split) "
        "(default: %(default)s)",
    ),
    "ose": (
        "--falla-segments",
        "falla_segments",
        FIRST_ALL_SEGMENT_CHOICES,
        "OSE2000 failure units (CenFalPar: %% of demand, cost): 'first' = "
        "one Demand.fail_segments segment covering 100 %% of the demand at "
        "the cost of the first unit (lowest CenITra, the cheapest in the "
        "CNE databases); 'all' = the full stepwise curve, one segment per "
        "unit.  model_options.demand_fail_cost is the cheapest unit in both "
        "modes (default: %(default)s, as in plp2gtopt / sddp2gtopt)",
    ),
}


def add_demand_tier_segments_argument(
    parser: argparse.ArgumentParser,
    *,
    dialect: Literal["plp", "sddp", "ose"],
    default: str = DEFAULT_TIER_SEGMENTS,
) -> None:
    """Register the deficit-tier flag (``--falla-segments`` / ``--deficit-segments``).

    Every flag shares the default (``first`` = a single tier priced at
    the first tier) and the helpers of :mod:`gtopt_shared.demand_tiers`;
    the spelling follows the source model (``dialect="plp"`` / ``"ose"``
    → ``--falla-segments``, ``dialect="sddp"`` → ``--deficit-segments``)
    and the choices what it supports (PLP / SDDP:
    :data:`TIER_SEGMENT_CHOICES`, with the legacy ``split``; OSE2000:
    :data:`FIRST_ALL_SEGMENT_CHOICES`).
    """
    flag, dest, choices, help_text = _TIER_SEGMENT_DIALECTS[dialect]
    parser.add_argument(
        flag,
        dest=dest,
        choices=choices,
        default=default,
        help=help_text,
    )


def add_soft_storage_bounds_argument(
    parser: argparse.ArgumentParser,
    *,
    default: bool = False,
) -> None:
    """Register ``--soft-storage-bounds`` / ``--no-soft-storage-bounds``.

    Global toggle shared by plp2gtopt and plexos2gtopt that selects whether
    reservoir end-of-horizon / maintenance floors are SOFT or HARD:

    * HARD (the default): the floor stays (``efin`` and, in plp2gtopt, the
      per-stage ``emin`` schedule) but NO slack cost is set, so gtopt
      enforces a hard ``vol_end >= efin`` / ``vol >= emin`` constraint —
      matching PLP, whose ``EmbVMin`` / ``EmbVFin`` (leemanem.f /
      volfinem.f) are hard bounds, and plexos' hard trajectories.

    * SOFT (``--soft-storage-bounds``): the ``efin`` (and, in plp2gtopt,
      the per-stage ``emin``) floor is emitted with a priced slack column
      (``efin_cost`` / ``soft_emin_cost``) so ``vol_end + slack >= efin``.
      The LP can buy out of the floor at the slack cost, which keeps an
      unreachable floor feasible.

    Emitted as ``options.soft_storage_bounds`` (``BooleanOptionalAction``,
    ``dest="soft_storage_bounds"``).
    """
    parser.add_argument(
        "--soft-storage-bounds",
        dest="soft_storage_bounds",
        action=argparse.BooleanOptionalAction,
        default=default,
        help=(
            "make reservoir efin/emin SOFT (slack priced at efin_cost) "
            "instead of HARD (vol_end >= efin); default: %(default)s"
        ),
    )


# ---------------------------------------------------------------------------
# Reservoir spill O&M cost (model_options.spill_om_cost)
# ---------------------------------------------------------------------------

#: Spill / vertimiento O&M cost [USD/hm³] every converter writes as
#: ``options.model_options.spill_om_cost``: the reservoir-gate O&M
#: tie-break on each reservoir's own spill.  The C++ default
#: (``PlanningOptionsLP::default_spill_om_cost``) stays 1 USD/hm³ for
#: hand-written cases; converter cases get this smaller value.
DEFAULT_CONVERTER_SPILL_OM_COST: Final[float] = 0.1  # USD/hm3


def _non_negative_float(text: str) -> float:
    """``argparse`` type: a finite float ``>= 0``."""
    try:
        value = float(text)
    except ValueError as exc:
        raise argparse.ArgumentTypeError(f"not a number: {text!r}") from exc
    if not 0.0 <= value < float("inf"):
        raise argparse.ArgumentTypeError(f"must be a finite number >= 0: {text!r}")
    return value


def add_spill_om_cost_argument(
    parser: argparse.ArgumentParser,
    *,
    default: float | None = DEFAULT_CONVERTER_SPILL_OM_COST,
) -> None:
    """Register ``--spill-om-cost USD_PER_HM3``.

    Emitted as ``options.model_options.spill_om_cost`` through
    :func:`apply_spill_om_cost`.  ``0`` writes ``0`` (spill O&M off,
    the LP of a case without the cost); per-reservoir
    ``Reservoir.spill_om_cost`` values of the source data are untouched.
    ``default=None`` lets a converter tell "flag not given" apart (its
    config / base case value then wins; else
    :data:`DEFAULT_CONVERTER_SPILL_OM_COST`).
    """
    shown = DEFAULT_CONVERTER_SPILL_OM_COST if default is None else default
    parser.add_argument(
        "--spill-om-cost",
        dest="spill_om_cost",
        type=_non_negative_float,
        metavar="USD_PER_HM3",
        default=default,
        help=(
            "reservoir spill (vertimiento) O&M cost in USD/hm3, written as "
            "options.model_options.spill_om_cost: a small cost on each "
            "reservoir's own spill (gates, tunnel) that breaks "
            "spill-degenerate ties; added on top of any spill / drain cost "
            "of the source data.  0 writes 0 (off).  gtopt's own default "
            f"for cases without the field is 1.  (default: {shown:g})"
        ),
    )


def apply_spill_om_cost(
    model_options: dict[str, Any],
    value: float | None = None,
) -> dict[str, Any]:
    """Write ``spill_om_cost`` into *model_options* unless already set.

    *value* is the ``--spill-om-cost`` flag value (``None`` =
    :data:`DEFAULT_CONVERTER_SPILL_OM_COST`).  A value already in
    *model_options* (template, source conf, user JSON) wins; gtopt's
    run-time ``--set model_options.spill_om_cost=...`` wins over both.
    Returns *model_options* for chaining.
    """
    cost = DEFAULT_CONVERTER_SPILL_OM_COST if value is None else float(value)
    if not 0.0 <= cost < float("inf"):
        raise ValueError(f"spill_om_cost must be a finite number >= 0, got {cost}")
    model_options.setdefault("spill_om_cost", cost)
    return model_options


def add_use_kirchhoff_argument(
    parser: argparse.ArgumentParser,
    *,
    default: bool = True,
) -> None:
    """Register ``--use-kirchhoff`` / ``--no-use-kirchhoff``.

    Emitted as ``options.model_options.use_kirchhoff``.  ``True`` by
    default — DC-OPF with voltage angles is the standard formulation.
    """
    parser.add_argument(
        "-k",
        "--use-kirchhoff",
        dest="use_kirchhoff",
        action=argparse.BooleanOptionalAction,
        default=default,
        help="enable Kirchhoff voltage-law constraints (default: %(default)s)",
    )


def add_use_single_bus_argument(
    parser: argparse.ArgumentParser,
    *,
    default: bool | None = None,
    dialect: str = "boolean_optional",
) -> None:
    """Register ``--use-single-bus`` (copper-plate collapse).

    Two dialects to match the existing converters:

    * ``"boolean_optional"`` (plp2gtopt): ``BooleanOptionalAction``
      with ``-b`` short flag and tri-state ``default=None`` semantics
      (the converter auto-picks single-bus when the case has zero
      transmission lines, multi-bus otherwise).  ``--no-use-single-bus``
      explicitly forces multi-bus.

    * ``"store_true"`` (plexos2gtopt): plain boolean flag that toggles
      single-bus mode on when present.  No short flag, no auto-detect.

    Emitted as ``options.use_single_bus`` (or whatever the converter's
    writer hands to gtopt).
    """
    if dialect == "boolean_optional":
        parser.add_argument(
            "-b",
            "--use-single-bus",
            dest="use_single_bus",
            action=argparse.BooleanOptionalAction,
            default=default,
            help=(
                "use single-bus (copper-plate) mode; pass --no-use-single-bus "
                "to force the multi-bus network "
                "(default: auto — single-bus when the parsed PLP case has 0 "
                "transmission lines, multi-bus otherwise)"
            ),
        )
    elif dialect == "store_true":
        parser.add_argument(
            "--use-single-bus",
            action="store_true",
            help="collapse the multi-bus topology to a single bus (copperplate)",
        )
    else:
        raise ValueError(
            f"add_use_single_bus_argument: unknown dialect {dialect!r}; "
            "expected 'boolean_optional' or 'store_true'"
        )


def add_line_losses_mode_argument(
    parser: argparse.ArgumentParser,
    *,
    default: str | None = None,
) -> None:
    """Register ``--line-losses-mode`` (PWL/linear loss formulation).

    Choice list mirrors the C++ ``LineLossesMode`` enum
    (:data:`LINE_LOSSES_MODE_CHOICES`).  Emitted as
    ``options.model_options.line_losses_mode``.  ``default=None``
    leaves the field unset so gtopt picks ``adaptive``.
    """
    parser.add_argument(
        "--line-losses-mode",
        dest="line_losses_mode",
        metavar="MODE",
        default=default,
        choices=list(LINE_LOSSES_MODE_CHOICES),
        help=(
            "transmission-line loss model emitted as "
            "model_options.line_losses_mode. 'adaptive' (GTOpt default) "
            "picks the smallest-LP PWL model — `piecewise` for fixed-"
            "capacity lines, `bidirectional` for expandable ones. "
            "'piecewise_direct' mirrors PLP `genpdlin.f` (per-segment "
            "bus stamps, no loss rows) at the cost of 2·K segment cols "
            "per direction — use for PLP LP-diff parity only: with no "
            "loss rows it is NOT arbitrage-safe (negative bus prices "
            "create fictitious losses and hide negative LMPs). "
            "'tangent_signed_flow' (Coffrin-Van Hentenryck 2014) uses a "
            "single signed-flow column + K outer-approximation tangents "
            "and a |f|-aux chord upper bound — strongest LP relaxation, "
            "no bidirectional-flow degeneracy. "
            + (
                "(default: not set — gtopt picks 'adaptive')"
                if default is None
                else "(default: %(default)s)"
            )
        ),
    )


def add_line_losses_pwl_argument(
    parser: argparse.ArgumentParser,
    *,
    default: str | None = None,
) -> None:
    """Register ``--line-losses-pwl`` (PWL shape of the tsf loss rows).

    Choice list mirrors the C++ ``LineLossPwl`` enum
    (:data:`LINE_LOSSES_PWL_CHOICES`).  Emitted as
    ``options.model_options.line_losses_pwl``; gtopt reads it only under
    ``line_losses_mode = tangent_signed_flow``.  ``default=None`` leaves
    the field unset so gtopt picks ``tangent``.
    """
    parser.add_argument(
        "--line-losses-pwl",
        dest="line_losses_pwl",
        metavar="PWL",
        default=default,
        choices=list(LINE_LOSSES_PWL_CHOICES),
        help=(
            "PWL shape of the tangent_signed_flow loss rows, emitted as "
            "model_options.line_losses_pwl: 'tangent' (outer "
            "approximation, underestimates c*f^2 by up to c*(F/K)^2), "
            "'secant' (inner approximation, m = ceil(K/2) secants per "
            "direction, overestimates by up to c*F^2/(4m^2)), "
            "'centered' (the secants lowered by c*w^2/8: zero-mean error "
            "+-c*F^2/(8m^2), exact at 0, same rows as secant) or "
            "'mean_value' (the secants lowered by c*w^2/6: least-squares "
            "pieces).  Only "
            "meaningful under --line-losses-mode tangent_signed_flow.  "
            + (
                "(default: not set — gtopt picks 'tangent')"
                if default is None
                else "(default: %(default)s)"
            )
        ),
    )


def add_loss_thermal_cost_argument(
    parser: argparse.ArgumentParser,
    *,
    default: float | None = None,
    dialect: str = "plp",
) -> None:
    """Register ``--loss-thermal-cost`` (per-MWh cost on the loss columns).

    The default lives in gtopt (C++): ``model_options.loss_thermal_cost``
    unset resolves to 0.1 $/MWh.  Converters therefore keep
    ``default=None`` (flag not passed -> key not emitted) and emit the
    value only when given — an explicit ``0`` is emitted too, since it
    is the only way to disable the loss thermal cost now that the C++
    default is non-zero.

    Both dialects (``"plp"`` for plp2gtopt, ``"plexos"`` for
    plexos2gtopt) share the same semantics; the dialect is kept so the
    help text and the ``metavar`` match each converter's conventions.

    Emitted as ``options.model_options.loss_thermal_cost``.
    """
    if dialect not in ("plp", "plexos"):
        raise ValueError(
            f"add_loss_thermal_cost_argument: unknown dialect {dialect!r}; "
            "expected 'plp' or 'plexos'"
        )
    parser.add_argument(
        "--loss-thermal-cost",
        dest="loss_thermal_cost",
        type=float,
        default=default,
        metavar="USD_PER_MWH",
        help=(
            "Loss thermal cost (USD/MWh of losses) on the line-loss columns "
            "of PWL / tangent_signed_flow loss lines: the cost of the heat "
            "the losses dissipate.  It also prevents fictitious losses "
            "(loss arbitrage) under negative LMPs and breaks the LP-relax "
            "bidirectional-flow degeneracy.  Emitted as options.model_options.loss_thermal_cost; "
            "pass 0 to disable.  "
            "(default: not set — gtopt picks 0.1 $/MWh)"
        ),
    )


def add_loss_secant_segments_argument(
    parser: argparse.ArgumentParser,
    *,
    default: int | None = None,
) -> None:
    """Register ``--loss-secant-segments`` (L-secant chord count).

    Global default for the number of secant chord segments the
    ``tangent_signed_flow`` loss model uses for its ``|f|``-aux upper
    bracket.  Emitted as ``options.model_options.loss_secant_segments``;
    ``default=None`` leaves the field unset so gtopt picks its built-in
    default (1 — the single-chord legacy bracket).
    """
    parser.add_argument(
        "--loss-secant-segments",
        dest="loss_secant_segments",
        type=int,
        default=default,
        metavar="S",
        help=(
            "L-secant chord segments for the tangent_signed_flow loss "
            "upper bracket (the |f|-aux chord that caps the tangent "
            "lower approximation from above). S counts chords on |f| over "
            "[0, envelope], i.e. PER DIRECTION (unlike --loss-tangents, "
            "which counts pieces in total). S>1 tightens the bracket "
            "but, without SOS2, relies on loss_thermal_cost > 0 (the "
            "internal v-pin) to keep the segment fill-order honest in "
            "a pure LP. S also sets the SOS2 lambda-form resolution "
            "when loss_use_sos2 is enabled per line. Emitted as "
            "options.model_options.loss_secant_segments."
        ),
    )


#: Default ``--lift-line-caps`` set for the plexos dialect.  Under the
#: default ``--el0-lines enforced`` (``strict``) mode every EL=0 ("Never
#: enforce") line is a plain hard cap (the ``unenforced`` mode of
#: ``--legacy-profile cen`` ignores this list for EL=0 lines and
#: sub-threshold EL=1 lines); this list LIFTS back to a soft cap (3× free /
#: 6× hard band) the EL=0 lines that the PLEXOS solution actually runs
#: ABOVE their rating, plus
#: the one EL=1 radial corridor (``Capricornio110->LaNegra110``) PLEXOS
#: over-uses.  The EL=0 members are data-derived: a 14-case CEN PCP sweep
#: (2025-10 → 2026-05) found exactly these 34 EL=0 lines lifted in ≥1 case
#: (util > 1.02× rating); the other ~154 EL=0 lines are never lifted and stay
#: hard (see ``DEFAULT_NO_LIFT_LINES_PLEXOS`` for the cable kept hard even
#: under ``--el0-lines extended``).
_DEFAULT_LIFT_LINES_PLEXOS: tuple[str, ...] = (
    "AJahuel220->AJahuel154",
    "AJahuel220->PAltoCmpc110",
    "ASanta220->ASanta110",
    "Almendros220->Almendros110",
    "Ancoa220->Itahue154",
    "Arica066->PAlmonte110",
    "CNavia220->CNavia110",
    "Capricorn220->Capricorn110",
    "Capricornio110->LaNegra110",
    "Charrua220->Conce154",
    "Chuqui220->Chuqui100",
    "Chuquicamata100->S-Km6100",
    "Conce154->Conce066",
    "Encuentro220->Colla220",
    "Encuentro220->ElTesoro220",
    "Esmeralda110->Portada110",
    "Esmeralda220->Esmeralda110",
    "Futuro033_CRCA2B>Andes220",
    "Futuro033_CRCA4>Andes220",
    "GasAta220->Esmeralda220",
    "LaNegra110->AltoNorte110",
    "Lagunas220->Collahuasi220",
    "Mejillones110->Pampa110",
    "Mejillones220->Mejillones110",
    "PAlmonte220->PAlmonte110",
    "PAzucar110->ElPenon110",
    "Pampa110->Desalant110",
    "PuntaSierra220->Mauro220",
    "Quillota110->Mirafl110",
    "Quillota220->Quillota110",
    "S-Km6100->Salar110",
    "Tamaya110->S-AA100_3B",
    "Tamaya110->Salar110_4B",
    "Temuco66->LasVioletas66",
    "Trupan220->Charrua220",
)
DEFAULT_LIFT_LINE_CAPS_PLEXOS = ",".join(_DEFAULT_LIFT_LINES_PLEXOS)

#: Factor of a ``--lift-line-caps`` line given without ``=FACTOR`` (plp).
DEFAULT_LIFT_LINE_CAPS_FACTOR = 2.0


def add_lift_line_caps_argument(
    parser: argparse.ArgumentParser,
    *,
    default: str | None = None,
    dialect: str = "plp",
) -> None:
    """Register ``--lift-line-caps`` (per-line cap-lift list).

    Two dialects to match the existing converters:

    * ``"plp"`` (plp2gtopt): a comma-separated list of line names
      (optionally ``Name:Factor``) widening the ``loss_envelope`` for
      named lines.  ``default=None`` — no lift unless requested.

    * ``"plexos"`` (plexos2gtopt): a comma-separated list of line
      names to demote from PLEXOS EL=1 (hard cap) down to EL=0 (no
      cap).  ``default='Capricornio110->LaNegra110'`` ships a single
      curated entry for the CEN PCP weekly bundle.

    Emitted differently in each writer; see the respective converter
    for the post-parse interpretation.
    """
    if dialect == "plp":
        parser.add_argument(
            "--lift-line-caps",
            dest="lift_line_caps",
            metavar="NAME[=FACTOR]",
            action=ElementValueAction,
            value_type=float,
            bare_value=DEFAULT_LIFT_LINE_CAPS_FACTOR,
            legacy_colon=True,
            default=default,
            help=(
                "Line names (comma list, repeatable, globs) whose "
                "loss_envelope is "
                "widened beyond tmax_normal to cover the overload band the "
                "LP can actually flow into under PWL-loss relaxation. "
                "Format: 'L1=FACTOR,L2=FACTOR' (FACTOR multiplies tmax_ab; "
                "the old 'L1:FACTOR' is deprecated); "
                "or 'L1,L2' to use the converter's default factor (2.0). "
                "Emitted as per-line Line.loss_envelope. Useful when the "
                "default envelope [0, tmax_normal] under-approximates the "
                "true loss curve in the overload band, producing inflated "
                "secant losses or phantom flow."
            ),
        )
    elif dialect == "plexos":
        eff_default = DEFAULT_LIFT_LINE_CAPS_PLEXOS if default is None else default
        parser.add_argument(
            "--lift-line-caps",
            action=ElementListAction,
            as_text=True,
            default=eff_default,
            help=(
                "Line names (comma list, repeatable) to LIFT to a soft cap "
                "(3x-free / 6x-hard band) instead of the plain hard cap that "
                "is used for both EL=0 ('Never enforce', under "
                "``--el0-lines strict``) and the demoted EL=1 corridors.  "
                "Used for PLEXOS lines whose dispatched flow exceeds the "
                "published rating (radial / load-pocket feeders with no "
                "alternative path) — hard-capping them in GTOpt would create "
                "unserved demand.\n"
                "\n"
                "Default ships a curated list of EL=0 radial / load-pocket "
                "lines plus the EL=1 radial corridor "
                "``Capricornio110->LaNegra110`` (76 MW rated).  Every other "
                "EL=0 line stays hard-capped at its rating.  Pass an empty "
                "string (``--lift-line-caps=''``) "
                "to lift NOTHING (every EL=0/EL=1 line strictly hard-capped)."
            ),
        )
    else:
        raise ValueError(
            f"add_lift_line_caps_argument: unknown dialect {dialect!r}; "
            "expected 'plp' or 'plexos'"
        )


#: Default ``--no-lift-lines`` list for the plexos dialect.  Under the
#: ``--el0-lines strict`` opt-in every EL=0 line is already hard-capped, so
#: this list matters under the default ``--el0-lines unenforced`` (it pins
#: the named lines to a hard cap) and under ``--el0-lines
#: extended`` (soft EL=0 everywhere): it keeps the named lines HARD even then.
#: The Chacao submarine cable ``PMontt220->Chiloe110`` is the canonical entry —
#: EL=0 in PLEXOS, yet a genuine physical limit (90 MW rating; Chiloé is a
#: bounded load island whose demand sits below the cable rating), so it must
#: never be lifted.
DEFAULT_NO_LIFT_LINES_PLEXOS = "PMontt220->Chiloe110"


def add_no_lift_lines_argument(
    parser: argparse.ArgumentParser,
    *,
    default: str | None = None,
    dialect: str = "plexos",
) -> None:
    """Register ``--no-lift-lines`` (per-line hard-cap pin list).

    The INVERSE of ``--lift-line-caps``: instead of demoting a line to
    EL=0 (soft cap with a free over-rating band), this PINS named EL=0
    lines back to a plain HARD cap at their rating — forward
    ``tmax_ab = Lin_MaxRating``, reverse ``tmax_ba = |Lin_MinRating|`` —
    with NO free band and NO overload penalty.

    Acts ONLY on genuine EL=0 lines (its sole purpose is to suppress the
    EL=0 soft-cap free band).  A named line that PLEXOS already hard-caps
    (EL=1/EL=2) is a no-op — its enforce level is left untouched.

    Used for genuine physical limits that the source model flags EL=0
    (e.g. the Chacao submarine cable ``PMontt220->Chiloe110``): the EL=0 soft-cap free band would
    otherwise let gtopt's DC-OPF over-import into the bounded pocket.

    Only the ``"plexos"`` dialect is defined; ``default=None`` uses the
    curated :data:`DEFAULT_NO_LIFT_LINES_PLEXOS`.  Pass an empty string
    (``--no-lift-lines=''``) to disable the pin entirely.
    """
    if dialect != "plexos":
        raise ValueError(
            f"add_no_lift_lines_argument: unknown dialect {dialect!r}; "
            "expected 'plexos'"
        )
    eff_default = DEFAULT_NO_LIFT_LINES_PLEXOS if default is None else default
    parser.add_argument(
        "--no-lift-lines",
        dest="no_lift_lines",
        action=ElementListAction,
        as_text=True,
        default=eff_default,
        help=(
            "EL=0 Line names (comma list, repeatable) to PIN to a plain "
            "HARD cap at their rating (tmax_ab = Lin_MaxRating, tmax_ba = "
            "|Lin_MinRating|), overriding the EL=0 soft-cap free band.  "
            "Acts only on EL=0 lines (no-op on EL=1/EL=2, already hard-"
            "capped).  The inverse of --lift-line-caps.  Use for genuine "
            "physical "
            "limits flagged EL=0 in the source model (the keep-vs-lift "
            "call is not derivable from the input).  Default pins the "
            f"Chacao cable ``{DEFAULT_NO_LIFT_LINES_PLEXOS}`` (90 MW, EL=0, "
            "feeding the Chiloé island pocket).  Pass an empty string "
            "(``--no-lift-lines=''``) to disable."
        ),
    )


def add_aperture_chunk_mode_argument(
    parser: argparse.ArgumentParser,
    *,
    default: str | None = None,
) -> None:
    """Register ``--aperture-chunk-mode`` (SDDP backward aperture grouping).

    Choice list mirrors the C++ ``ApertureChunkMode`` enum
    (:data:`APERTURE_CHUNK_MODE_CHOICES`).  Emitted as
    ``options.sddp_options.aperture_chunk_mode``.  ``default=None``
    leaves the field unset so gtopt picks ``per_scene``.
    """
    parser.add_argument(
        "--aperture-chunk-mode",
        dest="aperture_chunk_mode",
        metavar="MODE",
        default=default,
        choices=list(APERTURE_CHUNK_MODE_CHOICES),
        help=(
            "SDDP backward-pass aperture grouping, emitted as "
            "options.sddp_options.aperture_chunk_mode. 'per_scene' "
            "(gtopt default): all apertures of a scene solved in series "
            "on one LP clone with warm-start reuse (fastest measured; "
            "parallelism capped at the scene count). 'per_aperture': one "
            "task per aperture, fresh clone, cold solve. 'chunked': "
            "--aperture-chunk-size K apertures per task. "
            "(default: not set — gtopt picks 'per_scene')"
        ),
    )


def add_aperture_chunk_size_argument(
    parser: argparse.ArgumentParser,
    *,
    default: int | None = None,
) -> None:
    """Register ``--aperture-chunk-size`` (K for ``chunked``).

    Emitted as ``options.sddp_options.aperture_chunk_size``.  Meaningful
    with ``--aperture-chunk-mode chunked``; without a mode gtopt still
    accepts the legacy integer as a (deprecated) mode selector:
    -1 = per_scene, 1 = per_aperture, K > 1 = chunked K.
    """
    parser.add_argument(
        "--aperture-chunk-size",
        dest="aperture_chunk_size",
        type=int,
        default=default,
        metavar="K",
        help=(
            "apertures per task for --aperture-chunk-mode chunked "
            "(0/unset = auto formula). Emitted as "
            "options.sddp_options.aperture_chunk_size. Deprecated as a "
            "mode selector without --aperture-chunk-mode: -1 = per_scene, "
            "1 = per_aperture, K > 1 = chunked K."
        ),
    )


# ---------------------------------------------------------------------------
# Output selection (--write-out)
# ---------------------------------------------------------------------------


def add_write_out_argument(
    parser: argparse.ArgumentParser,
    *,
    default: str | None = None,
) -> None:
    """Register ``--write-out`` (output selection passed through to gtopt).

    The CLI value is forwarded verbatim to the planning JSON's
    ``options.write_out`` field; gtopt parses it via
    ``parse_output_selection`` (see ``include/gtopt/planning_enums.hpp``).

    Recognised tokens:

    * ``sol`` / ``solution``  — primal column values
    * ``dual``                — row duals
    * ``rc`` / ``reduced_cost`` — column reduced costs
    * ``extras``              — secondary slack / shadow / per-element
                                 detail columns
    * ``all``                  — alias for ``sol,dual,rc,extras``

    Element-class restriction with ``rc:Generator,Line`` etc.:
    space-free, comma-separated list of element class names appended
    after a colon limits the bit to those classes (others stay off).
    The default :data:`DEFAULT_WRITE_OUT` is exactly what
    ``gtopt_marginal_units`` needs — lean enough not to blow up disk
    on 2-year runs.
    """
    parser.add_argument(
        "--write-out",
        dest="write_out",
        metavar="SPEC",
        default=DEFAULT_WRITE_OUT if default is None else default,
        help=(
            "gtopt output selection (passed through to "
            "``options.write_out``).  Comma-separated tokens: "
            "``sol`` / ``dual`` / ``rc`` / ``extras`` / ``all``, optionally "
            "restricted to a class list via ``rc:Generator,Line``.  "
            "Default: %(default)r — exactly what gtopt_marginal_units, "
            "loss-audit, and the LMP-attribution pipelines need."
        ),
    )


# ---------------------------------------------------------------------------
# Grouped registrar
# ---------------------------------------------------------------------------


def add_common_arguments(
    parser: argparse.ArgumentParser,
    *,
    defaults: dict[str, Any] | None = None,
    dialects: dict[str, str] | None = None,
    skip: set[str] | None = None,
) -> None:
    """Install every canonical gtopt flag on *parser* in one call.

    Parameters
    ----------
    parser
        argparse parser to register the flags on.
    defaults
        Per-flag default overrides keyed by ``dest`` name
        (``scale_objective``, ``demand_fail_cost``, ``use_kirchhoff``,
        ``use_single_bus``, ``line_losses_mode``, ``loss_thermal_cost``,
        ``lift_line_caps``, ``aperture_chunk_mode``,
        ``aperture_chunk_size``).
    dialects
        Per-flag dialect overrides for the multi-dialect flags
        (``use_single_bus``, ``loss_thermal_cost``, ``lift_line_caps``).
    skip
        Set of ``dest`` names to omit (useful when the converter
        already declares one of these via a converter-specific
        registrar and only needs the rest).
    """
    defaults = defaults or {}
    dialects = dialects or {}
    skip = skip or set()

    if "scale_objective" not in skip:
        add_scale_objective_argument(
            parser,
            default=float(defaults.get("scale_objective", 1000.0)),
        )
    if "demand_fail_cost" not in skip:
        dfc = defaults.get("demand_fail_cost", 1000.0)
        add_demand_fail_cost_argument(
            parser,
            default=None if dfc is None else float(dfc),
        )
    if "use_kirchhoff" not in skip:
        add_use_kirchhoff_argument(
            parser, default=bool(defaults.get("use_kirchhoff", True))
        )
    if "use_single_bus" not in skip:
        add_use_single_bus_argument(
            parser,
            default=defaults.get("use_single_bus"),
            dialect=dialects.get("use_single_bus", "boolean_optional"),
        )
    if "line_losses_mode" not in skip:
        add_line_losses_mode_argument(
            parser,
            default=defaults.get("line_losses_mode"),
        )
    if "loss_thermal_cost" not in skip:
        add_loss_thermal_cost_argument(
            parser,
            default=defaults.get("loss_thermal_cost"),
            dialect=dialects.get("loss_thermal_cost", "plp"),
        )
    if "lift_line_caps" not in skip:
        add_lift_line_caps_argument(
            parser,
            default=defaults.get("lift_line_caps"),
            dialect=dialects.get("lift_line_caps", "plp"),
        )
    if "aperture_chunk_mode" not in skip:
        add_aperture_chunk_mode_argument(
            parser,
            default=defaults.get("aperture_chunk_mode"),
        )
    if "aperture_chunk_size" not in skip:
        add_aperture_chunk_size_argument(
            parser,
            default=defaults.get("aperture_chunk_size"),
        )
    if "write_out" not in skip:
        add_write_out_argument(
            parser,
            default=defaults.get("write_out"),
        )


# ---------------------------------------------------------------------------
# --legacy-profile: operator-replica toggle sets (default: clean gtopt)
# ---------------------------------------------------------------------------
#
# The converters' default is the clean gtopt formulation: no artificial
# negative prices.  Reproducing an operator's published model (its quirks
# included) is a diagnostic step, so every such quirk sits behind a named
# profile.  The quirks belong to the operator's model, not to the source
# tool (several PLEXOS operators exist), hence profiles are named after
# the operator.  ``plexos2gtopt`` and ``plp2gtopt`` each declare their own
# toggle set per profile; the flag, its deprecated per-tool alias
# (``--plexos-legacy`` / ``--plp-legacy``), the precedence rule and the
# log line are shared here.

_LEGACY_LOG = logging.getLogger(__name__)

#: Known ``--legacy-profile`` names.
LEGACY_PROFILE_CHOICES: Final[tuple[str, ...]] = ("cen",)


@dataclass(frozen=True)
class LegacyToggle:
    """One operator-replica quirk a ``--legacy-profile`` turns on.

    ``dest`` is the ``argparse`` destination the profile sets to
    ``value``.  ``flags`` lists the CLI spellings that set the same
    destination: when the user typed any of them, the explicit value
    wins over the profile.  A toggle without ``flags`` is internal (no
    individual CLI flag): the profile always sets it.
    """

    dest: str
    value: Any
    note: str
    flags: tuple[str, ...] = ()

    def spelling(self) -> str:
        """How the toggle reads in ``--help``."""
        if not self.flags:
            return f"{self.dest} (internal)"
        if self.value is True:
            return self.flags[0]
        if self.value is False:
            return f"{self.dest}=false"
        return f"{self.flags[0]} {self.value}"


def add_legacy_profile_argument(
    parser: argparse.ArgumentParser,
    *,
    profiles: Mapping[str, Sequence[LegacyToggle]],
    alias: str | None,
    alias_dest: str | None,
) -> None:
    """Add ``--legacy-profile {...}`` plus the deprecated *alias* flag.

    The help text lists each profile's toggles.  *alias* (e.g.
    ``--plexos-legacy``) is a ``store_true`` on *alias_dest* that
    :func:`apply_legacy_profile` maps to ``--legacy-profile cen`` with a
    deprecation warning.  A tool without a legacy alias passes ``None``.
    """
    parts = [
        "replicate an operator's published model, quirks included "
        "(diagnostic reconciliation only).  Default: no profile, i.e. the "
        "clean gtopt formulation, which produces no artificial negative "
        "prices.  Explicit flags override a profile's toggles."
    ]
    for name, toggles in profiles.items():
        items = "; ".join(f"{t.spelling()}: {t.note}" for t in toggles)
        parts.append(f"Profile '{name}' applies: {items}.")
    parser.add_argument(
        "--legacy-profile",
        dest="legacy_profile",
        choices=tuple(profiles),
        default=None,
        help="  ".join(parts),
    )
    if alias is None or alias_dest is None:
        return
    parser.add_argument(
        alias,
        dest=alias_dest,
        action="store_true",
        default=False,
        help="deprecated alias of --legacy-profile cen",
    )


def apply_legacy_profile(
    args: argparse.Namespace,
    profiles: Mapping[str, Sequence[LegacyToggle]],
    *,
    alias_dest: str | None,
    alias_flag: str | None,
    argv: Sequence[str] | None = None,
) -> list[str]:
    """Resolve ``--legacy-profile`` and apply its toggles to *args*.

    The deprecated alias (*alias_flag*, stored on *alias_dest*) selects
    ``cen`` with a warning.  Each toggle sets its destination unless the
    user typed one of its ``flags`` in *argv* (default ``sys.argv[1:]``).
    Afterwards ``args.legacy_profile`` holds the profile (or ``None``),
    ``args.<alias_dest>`` is ``True`` iff a profile is active, and
    ``args.legacy_toggles`` lists the applied ``dest=value`` items, which
    callers record in their provenance.  Idempotent: a second call
    returns the recorded list.
    """
    done = getattr(args, "legacy_toggles", None)
    if done is not None:
        return list(done)
    profile = getattr(args, "legacy_profile", None)
    if alias_dest is not None and getattr(args, alias_dest, False):
        _LEGACY_LOG.warning(
            "%s is deprecated: use --legacy-profile cen (same toggles)", alias_flag
        )
        if profile is None:
            profile = "cen"
    if profile is not None and profile not in profiles:
        raise ValueError(f"unknown --legacy-profile {profile!r}")
    args.legacy_profile = profile
    if alias_dest is not None:
        setattr(args, alias_dest, profile is not None)
    applied: list[str] = []
    if profile is None:
        args.legacy_toggles = applied
        return applied
    typed = {a.split("=", 1)[0] for a in (sys.argv[1:] if argv is None else argv)}
    kept: list[str] = []
    for toggle in profiles[profile]:
        if typed & set(toggle.flags):
            kept.append(toggle.dest)
            continue
        setattr(args, toggle.dest, toggle.value)
        applied.append(f"{toggle.dest}={toggle.value}")
    _LEGACY_LOG.info(
        "--legacy-profile %s: applying %s", profile, ", ".join(applied) or "nothing"
    )
    if kept:
        _LEGACY_LOG.info(
            "--legacy-profile %s: explicit flags keep %s", profile, ", ".join(kept)
        )
    args.legacy_toggles = applied
    return applied
