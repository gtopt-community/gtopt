# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Emission accounting and an optional carbon price for the daily case.

The PLP base has no fuels, so its generators carry no emission data.  The
PCP week (``plexos2gtopt``) has, per thermal unit, a ``fuel`` with
``heat_content`` [GJ / fuel unit] and per-pollutant
``emission_factors[].combustion`` [t / GJ], and a ``heat_rate``
[fuel unit / MWh].  For every PCP unit mapped onto a base generator this
module writes one ``EmissionSource`` per pollutant with

    rate [t/MWh] = heat_rate * heat_content * combustion factor

into a system-wide ``global_ghg`` zone (CO2 / CH4 / N2O at GWP-100, the
PCP zone weights), over the whole horizon, so the price applies the same
way in phase 0 and in the medium-term phases.

``price = None`` writes the accounting only (emissions are reported, the
dispatch is unchanged); a price (USD/tCO2e) adds ``price * rate`` to the
cost of every MWh.

Double counting: the CEN variable costs used by PLP and the PCP carry no
carbon component -- the PLEXOS ``Emission`` class is disabled in the PCP
database and no emission objects exist, and Ley 20.780 art. 8 (as
amended by Ley 21.210) keeps the green tax out of the marginal-cost
dispatch (it is settled ex post in the *balance de impuesto a las
emisiones*).  So the price is added on top of the costs as they are;
see ``docs/scripts/gtopt_daily.md``.
"""

from __future__ import annotations

from collections.abc import Mapping
from typing import Any

from gtopt_daily.names import NameMap

#: GWP-100 (IPCC AR6), the weights of the PCP ``global_ghg`` zone.
DEFAULT_WEIGHTS: dict[str, float] = {"co2": 1.0, "ch4": 27.9, "n2o": 273.0}

#: Chile's social price of carbon (MDSF), USD/tCO2e.
CHILE_SOCIAL_CARBON_PRICE = 35.0

ZONE_NAME = "global_ghg"


def unit_rates(pcp_sys: Mapping[str, Any]) -> dict[str, dict[str, float]]:
    """``{pcp unit: {pollutant: t/MWh}}`` from fuel x heat rate."""
    fuels = {f["name"]: f for f in pcp_sys.get("fuel_array", [])}
    out: dict[str, dict[str, float]] = {}
    for g in pcp_sys.get("generator_array", []):
        fuel = fuels.get(str(g.get("fuel") or ""))
        hr = g.get("heat_rate")
        if fuel is None or not isinstance(hr, (int, float)) or hr <= 0:
            continue
        hc = float(fuel.get("heat_content") or 0.0)
        rates = {
            str(ef["emission"]): float(hr) * hc * float(ef.get("combustion") or 0.0)
            for ef in fuel.get("emission_factors", [])
        }
        rates = {k: v for k, v in rates.items() if v > 0.0}
        if rates:
            out[str(g["name"])] = rates
    return out


def add_emissions(
    system: dict[str, Any],
    pcp_sys: Mapping[str, Any],
    gen_map: NameMap,
    price: float | None,
) -> dict[str, Any]:
    """Add the emission elements to *system*; return a report section."""
    rates = unit_rates(pcp_sys)
    weights = dict(DEFAULT_WEIGHTS)
    for z in pcp_sys.get("emission_zone_array", []):
        if z.get("name") == ZONE_NAME:
            weights = {
                str(e["emission"]): float(e.get("weight", 1.0))
                for e in z.get("emissions", [])
            }
    sources: list[dict[str, Any]] = []
    co2e_rate: dict[str, float] = {}
    unmapped = []
    for unit, r in sorted(rates.items()):
        tgt = gen_map.get(unit)
        if tgt is None:
            unmapped.append(unit)
            continue
        for pol, val in sorted(r.items()):
            if pol not in weights:
                continue
            sources.append(
                {
                    "uid": len(sources) + 1,
                    "name": f"{tgt}_{pol}",
                    "generator": tgt,
                    "zone": ZONE_NAME,
                    "emission": pol,
                    "rate": val,
                }
            )
            co2e_rate[tgt] = co2e_rate.get(tgt, 0.0) + weights[pol] * val
    pollutants = sorted(weights)
    system["emission_array"] = [
        {"uid": i + 1, "name": p} for i, p in enumerate(pollutants)
    ]
    zone: dict[str, Any] = {
        "uid": 1,
        "name": ZONE_NAME,
        "emissions": [{"emission": p, "weight": weights[p]} for p in pollutants],
    }
    if price is not None:
        zone["price"] = float(price)
    system["emission_zone_array"] = [zone]
    system["emission_source_array"] = sources
    return {
        "zone": ZONE_NAME,
        "price_usd_per_tco2e": price,
        "weights": weights,
        "generators": len(co2e_rate),
        "sources": len(sources),
        "pcp_units_with_rates": len(rates),
        "pcp_units_unmapped": sorted(unmapped),
        "co2e_rate_t_per_mwh": dict(sorted(co2e_rate.items())),
    }


def set_pcp_emissions(
    pcp_sys: dict[str, Any], enabled: bool, price: float | None
) -> dict[str, Any]:
    """The emission options on a PCP system used as it is (``--base pcp``).

    There gtopt derives the emissions of every unit from its fuel, so the
    price goes on the PCP zone and turning them off removes the zone and
    the factors (as ``plexos2gtopt --no-emissions``).  Returns the report.
    """
    if not enabled:
        for arr in ("emission_array", "emission_zone_array", "emission_source_array"):
            pcp_sys.pop(arr, None)
        for fuel in pcp_sys.get("fuel_array", []):
            fuel.pop("emission_factors", None)
        for gen in pcp_sys.get("generator_array", []):
            for k in ("emission_rate", "emission_captures", "emissions"):
                gen.pop(k, None)
        return {"enabled": False}
    zones = [
        z for z in pcp_sys.get("emission_zone_array", []) if z.get("name") == ZONE_NAME
    ]
    if price is not None:
        if not zones:
            raise ValueError(
                f"--emission-price: the PCP case has no {ZONE_NAME!r} emission zone "
                "(convert it without plexos2gtopt --no-emissions)"
            )
        zones[0]["price"] = float(price)
    return {
        "enabled": True,
        "zone": ZONE_NAME if zones else None,
        "price_usd_per_tco2e": zones[0].get("price") if zones else None,
    }


def unit_fuels(
    pcp_sys: Mapping[str, Any], gen_map: NameMap
) -> dict[str, tuple[dict[str, Any], float]]:
    """``{base generator: (PCP fuel, scalar heat rate)}`` of the mapped units.

    Input of the green-tax pricing (``gtopt_shared.social_costs``,
    ``unit_fuels``): the base generators carry no fuel.  When several PCP
    units map onto one generator the first by name is used.
    """
    fuels = {f["name"]: f for f in pcp_sys.get("fuel_array", [])}
    out: dict[str, tuple[dict[str, Any], float]] = {}
    for g in sorted(pcp_sys.get("generator_array", []), key=lambda u: str(u["name"])):
        fuel = fuels.get(str(g.get("fuel") or ""))
        hr = g.get("heat_rate")
        tgt = gen_map.get(str(g["name"]))
        if fuel is None or tgt is None or tgt in out:
            continue
        if isinstance(hr, bool) or not isinstance(hr, (int, float)) or hr <= 0:
            continue
        out[tgt] = (fuel, float(hr))
    return out
