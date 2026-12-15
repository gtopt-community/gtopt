# -*- coding: utf-8 -*-
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Social prices of emissions on a gtopt planning dict.

Runs after the emission defaults (:mod:`gtopt_shared.emissions`) on a
planning that already carries the synthesised ``global_ghg`` zone.
Three independent options, all off by default (the planning is left
unchanged):

``carbon_price_schedule``
    ``off`` (default) — leave the zone price alone (unset in cost mode,
    the constant ``--carbon-price`` in ``--only-emissions`` mode);
    ``constant`` — price the zone at ``carbon_price`` (35 USD/tCO2e by
    default) in every stage; ``psc-cl`` — price each stage at the
    official Chilean social price of carbon of its calendar year
    (MDSF/SNI, 32.5 USD/tCO2e in 2020 to 264.2 in 2050).
``pollutant_prices``
    ``gwp100`` (default) — one tCO2e price on the GWP-100 basket, the
    SNI method; ``epa2023-ratio`` — CO2, CH4 and N2O each priced on
    its own zone at the carbon price times the US EPA (2023)
    SC-gas / SC-CO2 ratio of the year.
``local_pollutants``
    ``off`` (default) or ``green-tax`` — MP, NOx and SO2 of every fuel
    unit priced at the green-tax rate of the commune it sits in
    (Ley 20.780 art. 8, Ley 21.210): ``0.1 * CCA * CSCpc * Pob``
    [USD/t], one ``EmissionZone`` per (pollutant, commune) and one
    explicit ``EmissionSource`` per (unit, pollutant) with the
    EMEP/EEA 2023 Tier 1 factor of the unit's fuel.

Every value and its source is in
``gtopt_shared/data/social_costs/chile.json``; see docs/emissions.md,
section *Social costs*.
"""

from __future__ import annotations

import bisect
import csv
import json
import logging
import re
import unicodedata
from collections.abc import Mapping
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from gtopt_shared.committed_csv import open_csv_text
from gtopt_shared.emissions import EmissionDefaults, load_emission_defaults

logger = logging.getLogger(__name__)

DATA_DIR: Path = Path(__file__).parent / "data" / "social_costs"
DEFAULT_SOCIAL_COSTS_FILE: Path = DATA_DIR / "chile.json"

CARBON_PRICE_SCHEDULES: tuple[str, ...] = ("off", "constant", "psc-cl")
POLLUTANT_PRICE_MODES: tuple[str, ...] = ("gwp100", "epa2023-ratio")
LOCAL_POLLUTANT_MODES: tuple[str, ...] = ("off", "green-tax")
#: Local pollutants of the green tax, in emission_array names.
LOCAL_POLLUTANTS: tuple[str, ...] = ("pm", "nox", "so2")
#: GHGs that ``epa2023-ratio`` prices on their own zone.
SOCIAL_GHGS: tuple[str, ...] = ("co2", "ch4", "n2o")
DEFAULT_CARBON_PRICE = 35.0

_GHG_ZONE_NAMES = ("global_ghg", "global_co2")
_HOURS_PER_YEAR = 8760.0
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
#: Commune spellings that differ between sources (CEN Infotécnica,
#: INE): normalised alias -> normalised INE name.
_COMMUNE_ALIASES: dict[str, str] = {
    "LLAYLLAY": "LLAILLAY",
    "LACALERA": "CALERA",
    "COIHAIQUE": "COYHAIQUE",
    "TILTIL": "TILTIL",
    "SANVICENTEDETAGUATAGUA": "SANVICENTE",
    "SANJOSEDELAMARIQUINA": "MARIQUINA",
}


def normalize_commune(name: str) -> str:
    """Upper-case ASCII letters and digits only (accents folded)."""
    text = unicodedata.normalize("NFKD", str(name))
    text = text.encode("ascii", "ignore").decode().upper()
    key = re.sub(r"[^A-Z0-9]", "", text)
    return _COMMUNE_ALIASES.get(key, key)


# ---------------------------------------------------------------------------
# Data
# ---------------------------------------------------------------------------


def _interp(xs: list[float], ys: list[float], x: float) -> float:
    """Piecewise-linear interpolation, flat outside ``[xs[0], xs[-1]]``."""
    if x <= xs[0]:
        return ys[0]
    if x >= xs[-1]:
        return ys[-1]
    i = bisect.bisect_left(xs, x)
    t = (x - xs[i - 1]) / (xs[i] - xs[i - 1])
    return ys[i - 1] + t * (ys[i] - ys[i - 1])


@dataclass(frozen=True)
class SocialCostData:
    """The social-price tables of one country file."""

    raw: dict[str, Any]
    #: INE commune code -> (name, {year: population}).
    population: dict[str, tuple[str, dict[int, int]]]
    #: Normalised commune name -> INE code.
    commune_codes: dict[str, str] = field(default_factory=dict)

    def psc(self, year: int) -> float:
        """Chilean social price of carbon [USD/tCO2e] of @p year."""
        values = self.raw["carbon_price"]["psc_cl"]["values"]
        years = sorted(int(y) for y in values)
        clamped = min(max(int(year), years[0]), years[-1])
        return float(values[str(clamped)])

    def ghg_ratio(self, gas: str, year: int) -> float:
        """US EPA 2023 SC-gas / SC-CO2 of @p year (1 for CO2)."""
        epa = self.raw["ghg_social_cost_ratios"]["epa2023"]
        xs = [float(y) for y in epa["years"]]
        co2 = _interp(xs, [float(v) for v in epa["co2"]], float(year))
        return _interp(xs, [float(v) for v in epa[gas]], float(year)) / co2

    def commune_code(self, commune: str) -> str | None:
        """INE code of @p commune (a code or a name, any spelling)."""
        text = str(commune).strip()
        if text in self.population:
            return text
        return self.commune_codes.get(normalize_commune(text))

    def commune_name(self, code: str) -> str:
        return self.population[code][0]

    def commune_population(self, code: str, year: int) -> int:
        by_year = self.population[code][1]
        years = sorted(by_year)
        clamped = min(max(int(year), years[0]), years[-1])
        return by_year[clamped]

    def cca(self, pollutant: str, code: str) -> float:
        """Green-tax air-quality coefficient of @p pollutant in @p code."""
        tax = self.raw["green_tax"]
        coef = tax["cca"]
        best = "none"
        for zone in tax["zones"]:
            status = zone.get(pollutant)
            if status is None or not self._zone_has(zone, code):
                continue
            if coef[status] > coef[best]:
                best = status
        return float(coef[best])

    def _zone_has(self, zone: dict[str, Any], code: str) -> bool:
        for entry in zone["communes"]:
            if entry.startswith("@region:"):
                if code[:-3] == entry.split(":", 1)[1]:
                    return True
            elif self.commune_code(entry) == code:
                return True
        return False

    def green_tax_rate(self, pollutant: str, code: str, year: int) -> float:
        """Green-tax rate [USD/t] of @p pollutant emitted in commune @p code."""
        tax = self.raw["green_tax"]
        return (
            float(tax["factor"])
            * self.cca(pollutant, code)
            * float(tax["cscpc_usd"][pollutant])
            * float(self.commune_population(code, year))
        )

    def fuel_group(self, canonical_fuel: str) -> str | None:
        return self.raw["local_emission_factors"]["fuel_groups"].get(canonical_fuel)

    def local_factor(self, group: str, pollutant: str) -> float:
        """EMEP/EEA Tier 1 factor of @p pollutant [t/GJ] for fuel @p group."""
        grams = self.raw["local_emission_factors"]["groups"][group].get(pollutant, 0.0)
        return float(grams) * 1e-6


def load_social_cost_data(path: Path | None = None) -> SocialCostData:
    """Load the social-price tables (default: the bundled Chile file)."""
    src = Path(path) if path is not None else DEFAULT_SOCIAL_COSTS_FILE
    raw = json.loads(src.read_text(encoding="utf-8"))
    pop_file = src.parent / raw["green_tax"]["population"]["file"]
    population: dict[str, tuple[str, dict[int, int]]] = {}
    codes: dict[str, str] = {}
    with open_csv_text(pop_file) as fh:
        for row in csv.DictReader(fh):
            code = row.pop("code").strip()
            name = row.pop("commune").strip()
            population[code] = (name, {int(y): int(v) for y, v in row.items()})
            codes[normalize_commune(name)] = code
    return SocialCostData(raw=raw, population=population, commune_codes=codes)


# ---------------------------------------------------------------------------
# Calendar
# ---------------------------------------------------------------------------


def _month_index(month: Any) -> int:
    if isinstance(month, int):
        return month
    text = str(month).strip().lower()
    if text.isdigit():
        return int(text)
    return _MONTHS.index(text) + 1


def stage_calendar_years(planning: dict[str, Any], start_year: int) -> list[int]:
    """Calendar year of every stage (stage-array order).

    By the stage ``month`` when every stage has one (a new year starts
    when the month goes back, the ``annual`` cap-window rule), else by
    the accumulated block duration (8760 h per year).  @p start_year is
    the calendar year of the first stage.
    """
    sim = planning.get("simulation", {}) or {}
    stages = sim.get("stage_array", []) or []
    blocks = sim.get("block_array", []) or []
    months = [s.get("month") for s in stages]
    out: list[int] = []
    if stages and all(m is not None for m in months):
        year, prev = int(start_year), None
        for month in months:
            m = _month_index(month)
            if prev is not None and m < prev:
                year += 1
            prev = m
            out.append(year)
        return out
    hours = 0.0
    for st in stages:
        first = int(st.get("first_block", 0))
        count = int(st.get("count_block", 0))
        out.append(int(start_year) + int(hours // _HOURS_PER_YEAR))
        hours += sum(
            float(b.get("duration", 0.0)) for b in blocks[first : first + count]
        )
    return out


# ---------------------------------------------------------------------------
# Commune map
# ---------------------------------------------------------------------------


def load_commune_map(path: Path) -> dict[str, str]:
    """Read a ``generator,commune`` CSV (extra columns ignored).

    Rows with an empty commune are unmapped units and are skipped.
    """
    out: dict[str, str] = {}
    with open_csv_text(path) as fh:
        for row in csv.DictReader(fh):
            gen = (row.get("generator") or "").strip()
            commune = (row.get("commune") or "").strip()
            if gen and commune:
                out[gen] = commune
    return out


# ---------------------------------------------------------------------------
# Report
# ---------------------------------------------------------------------------


@dataclass
class SocialCostReport:
    """What :func:`apply_social_costs` changed."""

    carbon_price_schedule: str = "off"
    pollutant_prices: str = "gwp100"
    local_pollutants: str = "off"
    #: Calendar year -> carbon price [USD/tCO2e] applied (first stage
    #: of the year).
    carbon_price_by_year: dict[int, float] = field(default_factory=dict)
    zones_priced: list[str] = field(default_factory=list)
    zones_added: list[str] = field(default_factory=list)
    sources_added: int = 0
    generators_priced: list[str] = field(default_factory=list)
    #: Fuel units without a commune (local pollutants not priced).
    generators_unmapped: list[str] = field(default_factory=list)
    #: Fuel units whose fuel has no local-pollutant factor.
    generators_no_factor: list[str] = field(default_factory=list)
    #: Commune name -> {pollutant: rate [USD/t] of the first year}.
    commune_rates: dict[str, dict[str, float]] = field(default_factory=dict)
    reference_zone: str | None = None

    @property
    def changed(self) -> bool:
        return bool(self.zones_priced or self.zones_added or self.sources_added)

    def to_dict(self) -> dict[str, Any]:
        return {
            "carbon_price_schedule": self.carbon_price_schedule,
            "pollutant_prices": self.pollutant_prices,
            "local_pollutants": self.local_pollutants,
            "carbon_price_by_year": {
                str(y): p for y, p in sorted(self.carbon_price_by_year.items())
            },
            "zones_priced": self.zones_priced,
            "zones_added": self.zones_added,
            "sources_added": self.sources_added,
            "generators_priced": len(self.generators_priced),
            "generators_unmapped": self.generators_unmapped,
            "generators_no_factor": self.generators_no_factor,
            "commune_rates": self.commune_rates,
            "reference_zone": self.reference_zone,
        }


# ---------------------------------------------------------------------------
# Main pass
# ---------------------------------------------------------------------------


def _next_uid(items: list[dict[str, Any]]) -> int:
    uids = [int(x["uid"]) for x in items if isinstance(x.get("uid"), int)]
    return max(uids, default=0) + 1


def _ensure_emission(system: dict[str, Any], name: str) -> None:
    emissions = system.setdefault("emission_array", [])
    if not any(e.get("name") == name for e in emissions):
        emissions.append({"uid": _next_uid(emissions), "name": name})


def _ghg_zone(zones: list[dict[str, Any]]) -> dict[str, Any] | None:
    for name in _GHG_ZONE_NAMES:
        for zone in zones:
            if zone.get("name") == name:
                return zone
    return None


def _schedule(values: list[float]) -> float | list[float]:
    """Scalar when every stage has the same value, else the per-stage list."""
    if values and all(v == values[0] for v in values):
        return values[0]
    return [round(v, 6) for v in values]


def _by_year(years: list[int], values: list[float]) -> dict[int, float]:
    out: dict[int, float] = {}
    for year, value in zip(years, values):
        out.setdefault(year, round(value, 6))
    return out


def _scalar(value: Any) -> float | None:
    if isinstance(value, bool):
        return None
    if isinstance(value, (int, float)):
        return float(value)
    return None


def _source_rate(
    gen: dict[str, Any], heat_content: float, factor: float
) -> dict[str, float] | None:
    """Rate field of an explicit EmissionSource, mirroring the C++ pass.

    A scalar ``heat_rate`` folds into a t/MWh ``rate``; any other heat
    rate (schedule, file, piecewise segments) uses the fuel basis
    ``fuel_rate`` [t / fuel unit] that gtopt applies to the fuel burn.
    """
    hr = _scalar(gen.get("heat_rate"))
    segments = gen.get("heat_rate_segments") or []
    if segments or (gen.get("heat_rate") is not None and hr is None):
        return {"fuel_rate": heat_content * factor}
    if hr is None or hr == 0.0:
        return None
    return {"rate": hr * heat_content * factor}


def _validate(
    carbon_price_schedule: str,
    pollutant_prices: str,
    local_pollutants: str,
    start_year: int | None,
) -> None:
    if carbon_price_schedule not in CARBON_PRICE_SCHEDULES:
        raise ValueError(
            f"carbon_price_schedule must be one of {CARBON_PRICE_SCHEDULES}, "
            f"got {carbon_price_schedule!r}"
        )
    if pollutant_prices not in POLLUTANT_PRICE_MODES:
        raise ValueError(
            f"pollutant_prices must be one of {POLLUTANT_PRICE_MODES}, "
            f"got {pollutant_prices!r}"
        )
    if local_pollutants not in LOCAL_POLLUTANT_MODES:
        raise ValueError(
            f"local_pollutants must be one of {LOCAL_POLLUTANT_MODES}, "
            f"got {local_pollutants!r}"
        )
    if pollutant_prices != "gwp100" and carbon_price_schedule == "off":
        raise ValueError(
            f"pollutant_prices={pollutant_prices!r} needs a carbon price: "
            "set carbon_price_schedule to 'constant' or 'psc-cl'"
        )
    needs_year = carbon_price_schedule == "psc-cl" or local_pollutants != "off"
    if needs_year and start_year is None:
        raise ValueError(
            "start_year (calendar year of the first stage) is required by "
            "carbon_price_schedule='psc-cl' and local_pollutants='green-tax'"
        )


def apply_social_costs(  # noqa: PLR0913
    planning: dict[str, Any],
    *,
    carbon_price_schedule: str = "off",
    carbon_price: float | None = None,
    pollutant_prices: str = "gwp100",
    local_pollutants: str = "off",
    start_year: int | None = None,
    commune_map: dict[str, str] | None = None,
    data: SocialCostData | None = None,
    emission_defaults: EmissionDefaults | None = None,
    report_path: Path | None = None,
    unit_fuels: Mapping[str, tuple[dict[str, Any], float]] | None = None,
) -> SocialCostReport:
    """Price the emissions of @p planning at social values (in place).

    With the defaults (``off`` / ``gwp100`` / ``off``) nothing changes.
    @p unit_fuels gives ``generator name -> (fuel, scalar heat rate)`` for
    generators without a ``fuel`` of their own, for the green-tax sources
    (the fuel element itself is not added to the planning).
    Raises ``ValueError`` on an invalid combination, or when a carbon
    price is asked for and the planning has no ``global_ghg`` zone.
    """
    _validate(carbon_price_schedule, pollutant_prices, local_pollutants, start_year)
    report = SocialCostReport(
        carbon_price_schedule=carbon_price_schedule,
        pollutant_prices=pollutant_prices,
        local_pollutants=local_pollutants,
    )
    if carbon_price_schedule == "off" and local_pollutants == "off":
        return report

    data = data or load_social_cost_data()
    system = planning.setdefault("system", {})
    zones: list[dict[str, Any]] = system.setdefault("emission_zone_array", [])
    n_stages = len((planning.get("simulation") or {}).get("stage_array") or [])
    years = (
        stage_calendar_years(planning, start_year)
        if start_year is not None
        else [0] * n_stages
    )

    reference: str | None = None
    carbon: list[float] = []
    if carbon_price_schedule != "off":
        ghg = _ghg_zone(zones)
        if ghg is None:
            raise ValueError(
                "carbon_price_schedule needs the synthesised global_ghg "
                "EmissionZone; convert with the emission defaults on"
            )
        if carbon_price_schedule == "constant":
            price = DEFAULT_CARBON_PRICE if carbon_price is None else carbon_price
            carbon = [float(price)] * n_stages
        else:
            carbon = [data.psc(y) for y in years]
        report.carbon_price_by_year = _by_year(years, carbon)
        if pollutant_prices == "gwp100":
            ghg["price"] = _schedule(carbon)
            report.zones_priced.append(str(ghg["name"]))
            reference = str(ghg["name"])
        else:
            reference = _add_ratio_zones(ghg, zones, carbon, years, data, report)

    if local_pollutants == "green-tax":
        _add_green_tax(
            planning,
            years,
            commune_map or {},
            data,
            emission_defaults or load_emission_defaults(),
            report,
            unit_fuels or {},
        )

    if report.zones_added and reference is None:
        ghg = _ghg_zone(zones)
        reference = str(ghg["name"]) if ghg is not None else None
    if report.zones_added and reference is not None:
        model = planning.setdefault("options", {}).setdefault("model_options", {})
        model.setdefault("emission_slack_zone", reference)
        report.reference_zone = model["emission_slack_zone"]

    if report_path is not None:
        report_path.parent.mkdir(parents=True, exist_ok=True)
        report_path.write_text(
            json.dumps(report.to_dict(), indent=2, ensure_ascii=False) + "\n",
            encoding="utf-8",
        )
    return report


def _add_ratio_zones(
    ghg: dict[str, Any],
    zones: list[dict[str, Any]],
    carbon: list[float],
    years: list[int],
    data: SocialCostData,
    report: SocialCostReport,
) -> str:
    """``epa2023-ratio``: one zone per GHG of @p ghg, @p ghg kept unpriced."""
    gases = [
        str(e["emission"])
        for e in ghg.get("emissions", [])
        if str(e.get("emission")) in SOCIAL_GHGS
    ]
    ghg["price"] = 0.0
    report.zones_priced.append(str(ghg["name"]))
    for gas in gases:
        name = f"ghg_social_{gas}"
        if any(z.get("name") == name for z in zones):
            raise ValueError(f"EmissionZone {name!r} already exists")
        prices = [c * data.ghg_ratio(gas, y) for c, y in zip(carbon, years)]
        zones.append(
            {
                "uid": _next_uid(zones),
                "name": name,
                "emissions": [{"emission": gas, "weight": 1.0}],
                "price": _schedule(prices),
            }
        )
        report.zones_added.append(name)
    return "ghg_social_co2" if "co2" in gases else f"ghg_social_{gases[0]}"


def _fuel_heat_content(fuel: dict[str, Any] | None) -> float:
    hc = _scalar((fuel or {}).get("heat_content"))
    return hc if hc is not None and hc > 0.0 else 1.0


def _add_green_tax(  # noqa: PLR0913
    planning: dict[str, Any],
    years: list[int],
    commune_map: dict[str, str],
    data: SocialCostData,
    defaults: EmissionDefaults,
    report: SocialCostReport,
    unit_fuels: Mapping[str, tuple[dict[str, Any], float]],
) -> None:
    system = planning["system"]
    zones: list[dict[str, Any]] = system["emission_zone_array"]
    sources: list[dict[str, Any]] = system.setdefault("emission_source_array", [])
    fuels = {f.get("name"): f for f in system.get("fuel_array", []) or []}
    zone_of: dict[tuple[str, str], str] = {}
    first_year = years[0] if years else 0
    src_uid = _next_uid(sources)

    for gen in system.get("generator_array", []) or []:
        name = str(gen.get("name", gen.get("uid")))
        fuel_name = gen.get("fuel")
        rate_gen: dict[str, Any] = gen
        if fuel_name:
            fuel = fuels.get(fuel_name)
        elif name in unit_fuels:
            # Fuel-less generator (e.g. a PLP base unit): fuel and scalar
            # heat rate come from the caller (gtopt_daily: the PCP unit).
            fuel, heat_rate = unit_fuels[name]
            fuel_name = fuel.get("name")
            rate_gen = {"heat_rate": heat_rate}
        else:
            continue
        hit = defaults.lookup(
            str(fuel_name), subtype_hint=(fuel or {}).get("subtype") or None
        )
        group = data.fuel_group(hit.name) if hit is not None else None
        if group is None:
            report.generators_no_factor.append(name)
            continue
        commune = commune_map.get(name)
        code = data.commune_code(commune) if commune else None
        if code is None:
            report.generators_unmapped.append(name)
            continue
        heat_content = _fuel_heat_content(fuel)
        added = 0
        for pol in LOCAL_POLLUTANTS:
            factor = data.local_factor(group, pol)
            rate = _source_rate(rate_gen, heat_content, factor) if factor > 0 else None
            if rate is None:
                continue
            zname = zone_of.get((pol, code))
            if zname is None:
                zname = _add_local_zone(zones, system, pol, code, years, data)
                zone_of[(pol, code)] = zname
                report.zones_added.append(zname)
                report.commune_rates.setdefault(data.commune_name(code), {})[pol] = (
                    round(data.green_tax_rate(pol, code, first_year), 3)
                )
            sources.append(
                {
                    "uid": src_uid,
                    "name": f"{name}_{pol}_local",
                    "generator": gen.get("uid", name),
                    "zone": zname,
                    "emission": pol,
                    **rate,
                }
            )
            src_uid += 1
            added += 1
        if added:
            report.sources_added += added
            report.generators_priced.append(name)
    if report.generators_unmapped:
        logger.warning(
            "green-tax: %d fuel unit(s) have no commune; their MP/NOx/SO2 "
            "stay unpriced: %s",
            len(report.generators_unmapped),
            ", ".join(report.generators_unmapped[:20]),
        )


def _add_local_zone(  # noqa: PLR0913
    zones: list[dict[str, Any]],
    system: dict[str, Any],
    pol: str,
    code: str,
    years: list[int],
    data: SocialCostData,
) -> str:
    _ensure_emission(system, pol)
    name = f"local_{pol}_{normalize_commune(data.commune_name(code)).lower()}"
    zones.append(
        {
            "uid": _next_uid(zones),
            "name": name,
            "emissions": [{"emission": pol, "weight": 1.0}],
            "price": _schedule([data.green_tax_rate(pol, code, y) for y in years]),
        }
    )
    return name


# ---------------------------------------------------------------------------
# Converter integration
# ---------------------------------------------------------------------------

#: Converter option keys of the social-cost pass (``add_emissions_arguments``).
SOCIAL_COST_OPTION_KEYS: tuple[str, ...] = (
    "carbon_price_schedule",
    "pollutant_prices",
    "local_pollutants",
    "commune_map",
    "price_start_year",
    "social_costs_file",
)


def social_cost_options(args: Any) -> dict[str, Any]:
    """The social-cost options of a parsed converter command line."""
    return {key: getattr(args, key, None) for key in SOCIAL_COST_OPTION_KEYS}


def apply_social_costs_from_options(
    planning: dict[str, Any],
    options: dict[str, Any],
    *,
    emissions_file: Path | None = None,
    report_path: Path | None = None,
) -> SocialCostReport:
    """Run :func:`apply_social_costs` with converter options.

    Missing keys take the defaults, so a converter run without the
    social-cost flags leaves the planning unchanged.
    """
    commune_map_path = options.get("commune_map")
    data_path = options.get("social_costs_file")
    local = options.get("local_pollutants") or "off"
    if local != "off" and not commune_map_path:
        raise ValueError("--local-pollutants green-tax needs --commune-map")
    schedule = options.get("carbon_price_schedule") or "off"
    if schedule == "off" and local == "off":
        return SocialCostReport(
            pollutant_prices=options.get("pollutant_prices") or "gwp100"
        )
    return apply_social_costs(
        planning,
        carbon_price_schedule=schedule,
        carbon_price=options.get("carbon_price"),
        pollutant_prices=options.get("pollutant_prices") or "gwp100",
        local_pollutants=local,
        start_year=options.get("price_start_year"),
        commune_map=(
            load_commune_map(Path(commune_map_path)) if commune_map_path else None
        ),
        data=load_social_cost_data(Path(data_path)) if data_path else None,
        emission_defaults=load_emission_defaults(
            Path(emissions_file) if emissions_file else None
        ),
        report_path=report_path,
    )
