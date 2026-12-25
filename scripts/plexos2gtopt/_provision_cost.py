# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--reserve-provision-cost`` / ``--reserve-offers``: SSCC provision costs.

PLEXOS PCP prices reserve provision with the units' SSCC offers
(``Bid_Price*.csv`` Data Files, not in the published bundle) and puts the
non-offerers at a technology value.  gtopt writes the cost of a
``ReserveProvision`` as ``urcost`` / ``drcost`` [USD/MW-h]:

* ``physical`` (default, clean): every provision at its technology's
  physical wear cost theta_fis, read from ``--reserve-theta-file`` (a CSV,
  ``tech,theta`` or ``tech,cpf,csf,ctf``; the study's table is private, so
  it is never embedded); a technology missing from the file (or every
  one, with no file) gets 0, never the RE 636 pool value theta_tec;
* ``ceiling`` (``--legacy-profile cen``): the offer ceiling
  ``T = theta_ref * (1 + m)`` (theta_ref = RE 636, ``m`` =
  ``--reserve-ceiling-margin``), what PCP charges a non-offerer;
* ``zero``: no provision cost (the converter's former output).

``--reserve-offers synthetic-awarded`` adds a PRICE-only synthetic offer
for the units awarded in the operator's solution (quantity stays the
unit's physical reserve capability, decided by the dispatch): their cost
becomes the volume-weighted mean awarded price of their technology and
direction, from ``--reserve-award-source res`` (the PLEXOS RES solution:
per-unit ``Provision`` x the reserve's ``Cleared Offer Price``) or ``cen``
(the published ``OfertasSSCCAdj<date>.zip``; reader hook only).  The
others stay at the ``--reserve-provision-cost`` value.  The offer ceiling
T is reported for admissibility, never applied to the dispatch.

Technology classification follows the SSCC wear study: generator ``type``
(``thermal:carbon`` ...), gas / diesel split into ccgt / ocgt / engine (see
:func:`classify_thermal`), hydro into reservoir / run-of-river by the
turbine's upstream junction, ``<battery>_gen`` providers = bess.
"""

from __future__ import annotations

import csv
import logging
import re
from collections.abc import Mapping
from dataclasses import dataclass, field
from functools import lru_cache
from pathlib import Path
from typing import Any

from gtopt_shared.resources import package_data_file

logger = logging.getLogger(__name__)

#: ``--reserve-provision-cost`` choices.
PROVISION_COST_MODES = ("physical", "ceiling", "zero")
#: ``--reserve-offers`` choices.
RESERVE_OFFER_MODES = ("none", "synthetic-awarded")
#: ``--reserve-award-source`` choices.
AWARD_SOURCES = ("res", "cen")
#: ``--reserve-offer-granularity`` choices; the first is the default.
#: ``product``: a synthetic offer per (technology, product, direction);
#: ``tech``: one per (technology, direction), blended over cpf/csf/ctf.
OFFER_GRANULARITIES = ("product", "tech")

#: CNE Res. Exenta N 636 (2025-10-15), transitory Tabla 1: one value per
#: technology for every service [USD/MW-h].  Public.  ``cogen`` is not in
#: the table (the biomass steam value is used).
RE636: dict[str, float] = {
    "coal": 10.0,
    "ccgt": 6.0,
    "engine": 6.0,
    "biomass": 5.0,
    "ocgt": 4.0,
    "biogas": 4.0,
    "csp": 4.0,
    "hydro_ror": 2.0,
    "hydro_reservoir": 2.0,
    "solar": 2.0,
    "wind": 2.0,
    "bess": 2.0,
    "geothermal": 2.0,
    "cogen": 5.0,
}

_PRODUCTS = ("cpf", "csf", "ctf")
#: Largest plant taken for an engine on size alone [MW].
_ENGINE_MAX_MW = 40.0
#: A larger plant whose minimum load is below this fraction of its
#: nameplate is a bank of engines: it starts one set at a time, while an
#: open-cycle turbine holds 15-75 % (CEN PCP 2026-11-07).
_ENGINE_BANK_PMIN = 0.10
#: Smallest gas plant taken for a combined cycle without a name marker [MW].
_CCGT_MIN_MW = 200.0
_CC_PAT = re.compile(r"\+[0-9.]*TV|_TV\b|_TV_|-FA|_CC|CC_")
_TG_PAT = re.compile(r"(?:^|[-_+ ])TG|_CA(?:_|$)")
#: Fuel / contract suffix of a PLEXOS dispatch mode (``_GNL_INF``, ``_DIE``).
_FUEL_SUFFIX = re.compile(r"_(?:GNL?|GLP|DIE|IFO|HFO|FO6)(?:_[A-Z]+)?$")
_THERMAL_MULTI = frozenset(
    {"thermal:gas", "thermal:diesel", "thermal:fuel_oil", "thermal:glp", "thermal"}
)


# ── technology classification ───────────────────────────────────────────
def _peak(val: Any) -> float | None:
    """Largest number of a scalar or (nested) list field, None without one."""
    if isinstance(val, (int, float)):
        return float(val)
    if isinstance(val, list):
        peaks = [p for p in map(_peak, val) if p is not None]
        return max(peaks, default=None)
    return None


def _capacity(gen: Mapping[str, Any]) -> float:
    peaks = (_peak(gen.get(key)) for key in ("capacity", "pmax"))
    return next((p for p in peaks if p is not None), 0.0)


@lru_cache(maxsize=1)
def cen_thermal_tech() -> dict[str, str]:
    """``{unit: tech}`` of the CEN plants the physical rules cannot tell."""
    path = package_data_file("plexos2gtopt", "data", "cen_thermal_tech.csv")
    with path.open(newline="", encoding="utf-8") as fh:
        rows = csv.DictReader(line for line in fh if not line.startswith("#"))
        return {row["unit"]: row["tech"] for row in rows}


def classify_thermal(
    name: str, gtype: str, capacity: float = 0.0, pmin: float = 0.0
) -> str:
    """ccgt / ocgt / engine of a gas, diesel, fuel-oil or LPG unit.

    ``capacity`` is the nameplate [MW]: the dispatch ``pmax`` of the week
    is 0 for a unit on outage or a fuel contract without gas, which says
    nothing about the machine.  In order: combined-cycle name marker,
    :func:`cen_thermal_tech`, gas-turbine name marker, size and minimum
    load ``pmin`` [MW].
    """
    if _CC_PAT.search(name):
        return "ccgt"
    known = cen_thermal_tech().get(_FUEL_SUFFIX.sub("", name))
    if known:
        return known
    if _TG_PAT.search(name):
        return "ocgt"
    if capacity < _ENGINE_MAX_MW or 0.0 < pmin < _ENGINE_BANK_PMIN * capacity:
        return "engine"
    if gtype == "thermal:gas" and capacity >= _CCGT_MIN_MW:
        return "ccgt"
    return "ocgt"


def reservoir_generators(system: Mapping[str, Any]) -> set[str]:
    """Names / uids of generators whose turbine draws from a reservoir."""
    res_j = {str(r.get("junction")) for r in system.get("reservoir_array", [])}
    res_j |= {str(r.get("name")) for r in system.get("reservoir_array", [])}
    jname = {
        str(j.get("uid")): str(j.get("name")) for j in system.get("junction_array", [])
    }
    ways: dict[str, Mapping[str, Any]] = {}
    for w in system.get("waterway_array", []):
        ways[str(w.get("uid"))] = w
        ways[str(w.get("name"))] = w
    out: set[str] = set()
    for t in system.get("turbine_array", []):
        if t.get("main_reservoir") or str(t.get("junction_a")) in res_j:
            out.add(str(t.get("generator")))
            continue
        way = ways.get(str(t.get("waterway")))
        if way is None:
            continue
        ja = str(way.get("junction_a"))
        if ja in res_j or jname.get(ja) in res_j:
            out.add(str(t.get("generator")))
    return out


def classify_generator(
    gen: Mapping[str, Any],
    reservoir_gens: set[str] | frozenset[str] = frozenset(),
    *,
    nameplate: float = 0.0,
    pmin: float = 0.0,
) -> str:
    """Wear-study technology of one gtopt generator dict.

    ``nameplate`` / ``pmin`` [MW]: PLEXOS ``Max Capacity`` and minimum
    stable level, see :func:`classify_thermal`.
    """
    name = str(gen.get("name", ""))
    gtype = str(gen.get("type") or "")
    if gtype.startswith("renewable:"):
        sub = gtype.split(":", 1)[1]
        if sub == "hydro":
            hit = name in reservoir_gens or str(gen.get("uid")) in reservoir_gens
            return "hydro_reservoir" if hit else "hydro_ror"
        return sub
    simple = {
        "thermal:carbon": "coal",
        "thermal:biomasa": "biomass",
        "thermal:biomass": "biomass",
        "thermal:biogas": "biogas",
        "thermal:cogen": "cogen",
    }
    if gtype in simple:
        return simple[gtype]
    if gtype in _THERMAL_MULTI:
        return classify_thermal(name, gtype, max(nameplate, _capacity(gen)), pmin)
    if name.endswith("_gen") and gtype in ("", "battery"):
        return "bess"
    return "other"


# ── theta tables ────────────────────────────────────────────────────────
@dataclass(frozen=True)
class ThetaTable:
    """Per-technology wear cost, per product (cpf/csf/ctf) [USD/MW-h]."""

    values: Mapping[str, Mapping[str, float]] = field(default_factory=dict)
    source: str = "RE636"

    def get(self, tech: str, products: tuple[str, ...] = _PRODUCTS) -> float | None:
        """Mean over ``products`` of the technology's values (None: none)."""
        row = self.values.get(tech)
        if not row:
            return None
        vals = [row[p] for p in products if p in row] or list(row.values())
        return sum(vals) / len(vals)


def re636_table() -> ThetaTable:
    """The public CNE RE 636 table (one value for every product)."""
    return ThetaTable(
        {tech: dict.fromkeys(_PRODUCTS, v) for tech, v in RE636.items()}, "RE636"
    )


def load_theta_file(path: str | Path) -> ThetaTable:
    """Read a theta CSV: ``tech,theta`` or ``tech,cpf,csf,ctf`` (header row)."""
    values: dict[str, dict[str, float]] = {}
    with Path(path).open(newline="", encoding="utf-8") as fh:
        reader = csv.DictReader(fh)
        cols = {c.strip().lower(): c for c in (reader.fieldnames or [])}
        if "tech" not in cols:
            raise ValueError(f"{path}: theta file needs a 'tech' column")
        for row in reader:
            tech = (row.get(cols["tech"]) or "").strip()
            if not tech:
                continue
            entry: dict[str, float] = {}
            if "theta" in cols and (row.get(cols["theta"]) or "").strip():
                entry = dict.fromkeys(_PRODUCTS, float(row[cols["theta"]]))
            for prod in _PRODUCTS:
                cell = (row.get(cols[prod]) or "").strip() if prod in cols else ""
                if cell:
                    entry[prod] = float(cell)
            if entry:
                values[tech] = entry
    return ThetaTable(values, str(path))


# ── awards (operator solution) ──────────────────────────────────────────
@dataclass
class Awards:
    """Awarded reserve per unit and reserve, and the reserve clearing price.

    ``provision[(unit, reserve)]`` and ``price[reserve]`` are hourly lists
    (MW, USD/MW-h) over the awarded day.
    """

    provision: dict[tuple[str, str], list[float]] = field(default_factory=dict)
    price: dict[str, list[float]] = field(default_factory=dict)
    source: str = ""


def reserve_product(reserve: str) -> str | None:
    """``cpf`` / ``csf`` / ``ctf`` from a reserve zone name (None: other)."""
    up = reserve.upper()
    return next((p for p in _PRODUCTS if p.upper() in up), None)


def reserve_is_up(reserve: str) -> bool:
    """Raise (``_RS``) vs lower (``_LW``) reserve, by the CEN naming."""
    return "_LW" not in reserve.upper()


def read_res_awards(accdb: str | Path, *, hours: int = 24) -> Awards:
    """Awards from a PLEXOS RES solution: Reserve->Generators / Batteries
    ``Provision`` and the reserve ``Cleared Offer Price``, first ``hours``."""
    # pylint: disable=import-outside-toplevel
    from .plexos_solution import PlexosSolution

    sol = PlexosSolution.from_accdb(Path(accdb))
    if sol is None:
        return Awards(source=str(accdb))
    return awards_from_solution(sol, hours=hours, source=str(accdb))


def awards_from_solution(sol: Any, *, hours: int = 24, source: str = "") -> Awards:
    """:func:`read_res_awards` over an open :class:`PlexosSolution`."""
    member = sol.fetch_members("Reserve", ("Generators", "Batteries"), ("Provision",))
    system = sol.fetch((("Reserve", "Cleared Offer Price"),))
    awards = Awards(source=source)

    def _hourly(series: Mapping[int, float]) -> list[float]:
        return [float(sol.value_at_hour(series, h) or 0.0) for h in range(1, hours + 1)]

    for (reserve, unit, _prop), series in member.items():
        prof = _hourly(series)
        if any(v > 1e-6 for v in prof):
            awards.provision[(unit, reserve)] = prof
    for key, series in system.items():
        awards.price[key.object_name] = _hourly(series)
    return awards


def read_cen_awards(path: str | Path) -> Awards:
    """Hook for the published ``OfertasSSCCAdj<date>.zip`` (format pending)."""
    raise NotImplementedError(
        f"--reserve-award-source cen: the OfertasSSCCAdj reader is not "
        f"implemented yet ({path}); use --reserve-award-source res"
    )


# ── application ─────────────────────────────────────────────────────────
@dataclass
class ProvisionCostReport:
    """What :func:`apply_provision_cost` did (provenance sidecar)."""

    mode: str = "physical"
    theta_source: str = "RE636"
    ceiling_margin: float = 0.0
    offers: str = "none"
    award_source: str = ""
    by_tech: dict[str, int] = field(default_factory=dict)
    missing_theta: dict[str, int] = field(default_factory=dict)
    offer_price: dict[str, dict[str, float]] = field(default_factory=dict)
    offer_granularity: str = "product"
    offerers: int = 0
    ceiling: dict[str, float] = field(default_factory=dict)

    def as_dict(self) -> dict[str, Any]:
        """JSON-ready view."""
        return {
            "mode": self.mode,
            "theta_source": self.theta_source,
            "ceiling_margin": self.ceiling_margin,
            "ceiling": self.ceiling,
            "offers": self.offers,
            "award_source": self.award_source,
            "offerers": self.offerers,
            "offer_price": self.offer_price,
            "offer_granularity": self.offer_granularity,
            "provisions_by_tech": self.by_tech,
            "missing_theta": self.missing_theta,
        }


def _zone_products(zones: Any) -> tuple[str, ...]:
    names = zones if isinstance(zones, list) else str(zones or "").split(",")
    prods = {reserve_product(str(z)) for z in names}
    return tuple(p for p in _PRODUCTS if p in prods) or _PRODUCTS


def offer_prices(
    awards: Awards, tech_of_unit: Mapping[str, str]
) -> dict[str, dict[str, float]]:
    """Volume-weighted mean awarded price per technology and direction.

    ``{tech: {"up": USD/MW-h, "dn": ..., "cpf_up": ..., ...}}``:
    sum(provision x max(price, 0)) over sum(provision) of the awarded units
    of the technology, blended over the products (``up`` / ``dn``) and per
    product (``<product>_<up|dn>``).
    """
    acc: dict[tuple[str, str], list[float]] = {}
    for (unit, reserve), prof in awards.provision.items():
        tech = tech_of_unit.get(unit) or tech_of_unit.get(f"{unit}_gen") or "other"
        side = "up" if reserve_is_up(reserve) else "dn"
        prod = reserve_product(reserve)
        price = awards.price.get(reserve, [])
        keys = [side] + ([f"{prod}_{side}"] if prod else [])
        for h, mw in enumerate(prof):
            pr = max(price[h], 0.0) if h < len(price) else 0.0
            for key in keys:
                num_den = acc.setdefault((tech, key), [0.0, 0.0])
                num_den[0] += mw * pr
                num_den[1] += mw
    out: dict[str, dict[str, float]] = {}
    for (tech, key), (num, den) in acc.items():
        if den > 0.0:
            out.setdefault(tech, {})[key] = num / den
    return out


def _awarded_units(awards: Awards) -> dict[str, set[str]]:
    """``{unit: {"up", "dn", "<product>_<up|dn>"}}`` of the awarded units."""
    out: dict[str, set[str]] = {}
    for unit, reserve in awards.provision:
        side = "up" if reserve_is_up(reserve) else "dn"
        prod = reserve_product(reserve)
        out.setdefault(unit, set()).add(side)
        if prod:
            out[unit].add(f"{prod}_{side}")
    return out


def _offer_cost(
    offers: Mapping[str, float],
    sides: set[str],
    side: str,
    prods: tuple[str, ...],
    granularity: str,
) -> float | None:
    """The synthetic offer of one provision side (None: not an offerer)."""
    if granularity == "tech":
        return offers.get(side) if side in sides else None
    vals = [
        offers[f"{p}_{side}"]
        for p in prods
        if f"{p}_{side}" in sides and f"{p}_{side}" in offers
    ]
    return sum(vals) / len(vals) if vals else None


def apply_provision_cost(  # pylint: disable=too-many-locals
    planning: dict[str, Any],
    *,
    mode: str = "physical",
    theta: ThetaTable | None = None,
    ceiling_margin: float = 0.0,
    awards: Awards | None = None,
    granularity: str = "product",
    nameplates: Mapping[str, float] | None = None,
) -> ProvisionCostReport:
    """Set ``urcost`` / ``drcost`` on every ``ReserveProvision`` in place.

    ``nameplates`` ({generator name: MW}) sizes the thermal units for the
    technology split; without it the dispatch ``pmax`` is used.

    Offline (cold) provisions follow the same rule as the online ones.
    """
    if granularity not in OFFER_GRANULARITIES:
        raise ValueError(
            f"--reserve-offer-granularity must be one of "
            f"{', '.join(OFFER_GRANULARITIES)} (got {granularity!r})"
        )
    if mode not in PROVISION_COST_MODES:
        raise ValueError(
            f"--reserve-provision-cost must be one of "
            f"{', '.join(PROVISION_COST_MODES)} (got {mode!r})"
        )
    ref = re636_table()
    table = theta if theta is not None else ThetaTable({}, "none")
    report = ProvisionCostReport(
        mode=mode,
        theta_source=ref.source if mode == "ceiling" else table.source,
        ceiling_margin=ceiling_margin,
        offers="synthetic-awarded" if awards is not None else "none",
        award_source=awards.source if awards is not None else "",
        ceiling={t: v * (1.0 + ceiling_margin) for t, v in RE636.items()},
    )
    system = planning.get("system", {})
    gens = {str(g.get("name")): g for g in system.get("generator_array", [])}
    gens.update({str(g.get("uid")): g for g in system.get("generator_array", [])})
    res_gens = reservoir_generators(system)
    bat_gens = {f"{b.get('name')}_gen" for b in system.get("battery_array", [])}
    plates = nameplates or {}
    pmins = {
        str(c.get("generator")): _peak(c.get("pmin")) or 0.0
        for c in system.get("commitment_array", [])
    }
    tech_of: dict[str, str] = {}
    for gname, gen in gens.items():
        name, uid = str(gen.get("name")), str(gen.get("uid"))
        tech_of[gname] = (
            "bess"
            if gname in bat_gens
            else classify_generator(
                gen,
                res_gens,
                nameplate=plates.get(name, 0.0),
                pmin=pmins.get(name) or pmins.get(uid, 0.0),
            )
        )
    for bat in bat_gens:
        tech_of.setdefault(bat, "bess")
    offers = offer_prices(awards, tech_of) if awards is not None else {}
    awarded = _awarded_units(awards) if awards is not None else {}
    report.offer_price = offers
    report.offer_granularity = granularity
    offerer_names: set[str] = set()
    for prov in system.get("reserve_provision_array", []):
        gname = str(prov.get("generator"))
        tech = tech_of.get(gname, "other")
        report.by_tech[tech] = report.by_tech.get(tech, 0) + 1
        prods = _zone_products(prov.get("reserve_zones"))
        if mode == "zero":
            base = 0.0
        elif mode == "ceiling":
            base = (ref.get(tech, prods) or 0.0) * (1.0 + ceiling_margin)
        else:
            val = table.get(tech, prods)
            if val is None:
                val = 0.0
                report.missing_theta[tech] = report.missing_theta.get(tech, 0) + 1
            base = val
        unit = gname[:-4] if gname in bat_gens else gname
        sides = awarded.get(unit, set()) | awarded.get(gname, set())
        for side, key in (("up", "urcost"), ("dn", "drcost")):
            offer = _offer_cost(offers.get(tech, {}), sides, side, prods, granularity)
            cost = base if offer is None else offer
            if offer is not None:
                offerer_names.add(gname)
            if cost > 0.0:
                prov[key] = cost
            else:
                prov.pop(key, None)
    report.offerers = len(offerer_names)
    logger.info(
        "reserve provision cost: %s (theta %s%s), %d provision(s)%s",
        mode,
        table.source,
        f", ceiling margin {ceiling_margin:g}" if mode == "ceiling" else "",
        sum(report.by_tech.values()),
        f"; synthetic offers for {report.offerers} awarded unit(s) "
        f"({report.award_source})"
        if awards is not None
        else "",
    )
    if report.missing_theta:
        logger.info(
            "reserve provision cost physical: no theta_fis for %s (%s); "
            "those provisions cost 0 (RE 636 theta_tec only under ceiling)",
            ", ".join(f"{t} x{n}" for t, n in sorted(report.missing_theta.items())),
            table.source,
        )
    return report


__all__ = [
    "AWARD_SOURCES",
    "OFFER_GRANULARITIES",
    "PROVISION_COST_MODES",
    "RE636",
    "RESERVE_OFFER_MODES",
    "Awards",
    "ProvisionCostReport",
    "ThetaTable",
    "apply_provision_cost",
    "awards_from_solution",
    "cen_thermal_tech",
    "classify_generator",
    "classify_thermal",
    "load_theta_file",
    "offer_prices",
    "re636_table",
    "read_cen_awards",
    "read_res_awards",
    "reserve_is_up",
    "reserve_product",
    "reservoir_generators",
]
