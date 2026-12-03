# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt planning JSON, AC sidecar, name mapping CSV and quality report.

gtopt fields used (``include/gtopt/{bus,line,generator}.hpp``):

* Bus: ``voltage`` [kV], ``shunt_q`` [MVAr at 1 p.u., + capacitive]
  (fixed shunts plus the line charging lumped half at each end),
  ``reference_theta``, ``reference_voltage``;
* Line: ``voltage`` [kV], ``resistance`` / ``reactance`` [Ω] (gtopt's
  per unit is ``X/V²``), ``tmax_ab`` / ``tmax_ba`` [MW], ``tap_ratio``,
  ``tap_ratio_min`` / ``tap_ratio_max`` (on-load tap changers),
  ``phase_shift_deg``, ``active``;
* Generator: ``pmin`` / ``pmax`` / ``capacity`` [MW], ``qmin`` / ``qmax``
  [MVAr].

Data with no gtopt field (branch charging susceptance, tap steps and
side, generator voltage set point / terminal limits / rating, the
technical minimum) go to ``ac_extras.json``; :data:`MISSING_GTOPT_FIELDS`
lists them.
"""

from __future__ import annotations

import csv
import re
from collections import Counter, defaultdict
from collections.abc import Iterable, Mapping
from pathlib import Path
from typing import Any

from infotec2gtopt import _typical as typ
from infotec2gtopt._network import Network, Unit
from infotec2gtopt._parse import norm, norm_words
from infotec2gtopt._quality import to_json

#: AC data the converter has but gtopt (master) has no input field for.
MISSING_GTOPT_FIELDS: dict[str, str] = {
    "Line.shunt_susceptance": "branch charging B (π model); lumped into "
    "Bus.shunt_q at both ends instead",
    "Line.tap_steps": "discrete tap positions (only on feat/ac-slp)",
    "Line.tap_side": "side of the tap changer (ratio is always on bus_a)",
    "Line.rating_mva": "apparent-power rating (tmax_* are MW limits)",
    "Generator.vset": "voltage set point of a PV unit [p.u.]",
    "Generator.smax": "apparent-power rating / capability curve",
    "Generator.vmin_pu / vmax_pu": "terminal voltage limits",
    "Demand.q / Demand.power_factor per block": "only a constant "
    "power_factor exists (lindistflow)",
    "Shunt (switched)": "switched reactor / capacitor banks with steps",
    "SeriesCapacitor": "series compensation of a line",
}


def bus_key(site_name: str, kv: float) -> str:
    """Normalised bus name for matching (``"ALTO JAHUEL", 220`` ->
    ``"altojahuel220"``), the PLP/PLEXOS style ``Name<kV>``."""
    return f"{norm(site_name)}{round(kv):d}"


def unit_key(central: str | None, name: str) -> str:
    """Normalised plant name of a unit (its central, else its name)."""
    return norm(central or name)


def reference_unit(net: Network, slack: str | None = None) -> Unit | None:
    """The unit named ``slack`` (case-insensitive substring), else the
    largest generator of the largest island."""
    gens = [u for u in net.units if u.kind == "generator"]
    if slack:
        key = norm(slack)
        for u in gens:
            if key in (norm(u.name), norm(u.central or "")) or key in norm(u.name):
                return u
    if not gens:
        return None
    main = set(net.islands[0]["bus_uids"]) if net.islands else set()
    pool = [u for u in gens if not main or u.bus in main] or gens
    return max(pool, key=lambda u: u.pmax)


def _r(v: float, nd: int = 6) -> float:
    return round(float(v), nd)


def to_planning(
    net: Network,
    name: str = "sen_ac_infotecnica",
    slack: str | None = None,
    vlimits: tuple[float, float] | None = None,
    active_branches: Mapping[int, bool] | None = None,
    active_units: Mapping[int, bool] | None = None,
    ac_fields: bool = False,
    shunt_band: tuple[float, float] = (0.97, 1.03),
) -> dict[str, Any]:
    """The gtopt planning JSON of a network (one block, no demand).

    ``active_*`` override the in-service state per uid (operating-point
    stages).  ``ac_fields`` writes the optional AC fields of gtopt's
    ``feat/ac-transmission`` (``Line.shunt_q`` / ``smax``,
    ``Generator.smax`` / ``vmin_pu`` / ``vmax_pu``, switched shunts as
    ``capacitor_array`` banks with a negative ``q_step`` for reactors and
    the AC switching band ``shunt_band``) instead of lumping line charging
    into ``Bus.shunt_q``; a gtopt without those fields rejects it, so it
    is off until that branch is merged."""
    ref = reference_unit(net, slack)
    buses = []
    for b in net.buses:
        rec: dict[str, Any] = {
            "uid": b.uid,
            "name": b.name,
            "voltage": _r(b.kv, 4),
            "description": f"infotecnica:{b.kind}:{b.site_name}",
        }
        q = b.shunt_q + (0.0 if ac_fields else b.charging_q)
        if abs(q) > 1e-6:
            rec["shunt_q"] = _r(q, 4)
        if vlimits is not None:
            rec["vmin_pu"], rec["vmax_pu"] = vlimits
        if ref is not None and b.uid == ref.bus:
            rec["reference_theta"] = 0.0
            rec["type"] = "slack"
        buses.append(rec)
    lines = []
    for br in net.branches:
        active = br.in_service
        if active_branches is not None:
            active = active_branches.get(br.uid, active)
        rec = {
            "uid": br.uid,
            "name": br.name,
            "type": "line" if br.kind == "line" else "transformer",
            "bus_a": br.bus_a,
            "bus_b": br.bus_b,
            "voltage": _r(br.kv, 4),
            "resistance": _r(br.r_ohm),
            "reactance": _r(br.x_ohm),
        }
        if br.rate_mva:
            rec["tmax_ab"] = rec["tmax_ba"] = _r(br.rate_mva, 3)
            if ac_fields:
                rec["smax"] = _r(br.rate_mva, 3)
        if ac_fields and br.b_us:
            rec["shunt_q"] = _r(br.kv * br.kv * br.b_us * 1e-6, 4)
        if abs(br.tap_ratio - 1.0) > 1e-9:
            rec["tap_ratio"] = _r(br.tap_ratio)
        if br.oltc and br.tap_min is not None and br.tap_max is not None:
            rec["tap_ratio_min"] = _r(br.tap_min)
            rec["tap_ratio_max"] = _r(br.tap_max)
        if br.phase_shift_deg:
            rec["phase_shift_deg"] = br.phase_shift_deg
        if not active:
            rec["active"] = 0
        lines.append(rec)
    gens = []
    caps: list[dict[str, Any]] = []
    for u in net.units:
        on = True if active_units is None else active_units.get(u.uid, True)
        if ac_fields and u.kind == "switched_shunt":
            q = (u.qmax or 0.0) if (u.qmax or 0.0) > 0 else (u.qmin or 0.0)
            cap: dict[str, Any] = {
                "uid": u.uid,
                "name": u.name,
                "bus": u.bus,
                "capacity": _r(abs(q), 4),
                "q_step": _r(q, 4),
                "switched": True,
                "vmin_pu": shunt_band[0],
                "vmax_pu": shunt_band[1],
            }
            if not on:
                cap["active"] = 0
            caps.append(cap)
            continue
        rec = {
            "uid": u.uid,
            "name": u.name,
            "type": u.tech or u.kind,
            "bus": u.bus,
            "pmin": 0.0,
            "pmax": _r(u.pmax, 4),
            "capacity": _r(u.pmax, 4),
            "gcost": 0.0,
        }
        if u.qmin is not None:
            rec["qmin"] = _r(u.qmin, 4)
        if u.qmax is not None:
            rec["qmax"] = _r(u.qmax, 4)
        if ac_fields:
            for key in ("smax", "vmin_pu", "vmax_pu"):
                if getattr(u, key) is not None:
                    rec[key] = _r(getattr(u, key), 4)
        if not on:
            rec["active"] = 0
        gens.append(rec)
    return {
        "options": {
            "model_options": {
                "use_single_bus": False,
                "use_kirchhoff": True,
                "scale_objective": 1000,
                "demand_fail_cost": 1000,
            },
        },
        "simulation": {
            "block_array": [{"uid": 1, "duration": 1}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {
            "name": name,
            "bus_array": buses,
            "line_array": lines,
            "generator_array": gens,
            **({"capacitor_array": caps} if caps else {}),
        },
    }


def extras(net: Network, base_mva: float = 100.0, f_hz: float = 50.0) -> dict[str, Any]:
    """AC data gtopt has no field for, keyed by gtopt uid."""
    return {
        "base_mva": base_mva,
        "f_hz": f_hz,
        "source": "CEN Infotécnica (https://infotecnica.coordinador.cl); "
        "data belong to the Coordinador Eléctrico Nacional",
        "missing_gtopt_fields": MISSING_GTOPT_FIELDS,
        "buses": {
            str(b.uid): {
                "kind": b.kind,
                "site": b.site_name,
                "shunt_q_fixed": round(b.shunt_q, 4),
                "charging_q": round(b.charging_q, 4),
                "barras": b.barras,
                "key": bus_key(b.site_name, b.kv),
            }
            for b in net.buses
        },
        "branches": {
            str(br.uid): {
                "kind": br.kind,
                "b_us": round(br.b_us, 4),
                "length_km": br.length_km,
                "sn_mva": br.sn_mva,
                "rate_mva": br.rate_mva,
                "tap_steps": br.tap_steps,
                "tap_side": br.tap_side,
                "tap_min": br.tap_min,
                "tap_max": br.tap_max,
                "oltc": br.oltc,
                "vector_group": br.vector_group,
                "in_service": br.in_service,
                "commissioning": br.commissioning.isoformat()
                if br.commissioning
                else None,
                "source_ids": br.source_ids,
            }
            for br in net.branches
        },
        "units": {
            str(u.uid): {
                "kind": u.kind,
                "smax": u.smax,
                "pf": u.pf,
                "q_approx": u.q_approx,
                "pmin_technical": u.pmin,
                "vmin_pu": u.vmin_pu,
                "vmax_pu": u.vmax_pu,
                "kv": u.kv,
                "central": u.central,
                "source_id": u.source_id,
                "commissioning": u.commissioning.isoformat()
                if u.commissioning
                else None,
            }
            for u in net.units
        },
        "islands": net.islands[:50],
        "checks": net.checks,
    }


MAPPING_COLUMNS = (
    "kind",
    "uid",
    "name",
    "site",
    "kv",
    "central",
    "pmax",
    "key",
    "match_name",
    "share",
)


def mapping_rows(net: Network) -> list[dict[str, Any]]:
    """One row per bus and per generating unit (``match_name`` empty)."""
    rows: list[dict[str, Any]] = []
    into = net.checks.get("merged_into", {})
    for b in net.buses:
        if b.kind == "star":
            continue
        rows.append(
            {
                "kind": "bus",
                "uid": into.get(b.uid, b.uid),
                "name": b.name,
                "site": b.site_name,
                "kv": b.kv,
                "central": "",
                "pmax": "",
                "key": bus_key(b.site_name, b.kv),
                "match_name": "",
                "share": "",
            }
        )
    for u in net.units:
        if u.kind != "generator":
            continue
        rows.append(
            {
                "kind": "unit",
                "uid": u.uid,
                "name": u.name,
                "site": net.bus(u.bus).site_name,
                "kv": u.kv or "",
                "central": u.central or "",
                "pmax": u.pmax,
                "key": unit_key(u.central, u.name),
                "match_name": "",
                "share": "",
            }
        )
    return rows


_PREFIXES = {
    "he", "hp", "ct", "cc", "tg", "tv", "ctm", "pe", "pfv", "fv", "pmgd",
    "central", "parque", "eolico", "eolica", "solar", "fotovoltaico",
    "fotovoltaica", "planta", "de", "del", "la", "el", "los", "las", "bess",
}  # fmt: skip


def canon(text: str) -> str:
    """Normalised name with digit groups as integers (``Arica066`` ->
    ``arica66``)."""
    return re.sub(r"\d+", lambda m: str(int(m.group(0))), norm(text))


#: Technology / fuel / model tokens of PLP and PLEXOS generator names.
_GEN_TOKENS = _PREFIXES | {
    "bat", "gen", "eo", "die", "diesel", "gn", "gnl", "ccgt", "int", "bus",
    "dem", "fo", "glp", "pv", "wind", "inf",
}  # fmt: skip
_ROMAN = {"i": "1", "ii": "2", "iii": "3", "iv": "4", "v": "5", "vi": "6"}
_UNIT_SUFFIX = re.compile(r"(u|tg|tv|g|unidad)\d+[a-z]?")


def _core(words: list[str], drop: set[str]) -> list[str]:
    return [_ROMAN.get(w, w) for w in words if w not in drop]


def unit_keys(central: str | None, name: str) -> set[str]:
    """Candidate keys of a unit: plant and unit names, with and without
    technology prefixes, unit suffixes and the plant number (``HE COLBUN
    U1`` -> ``colbun``, ``CC NEHUENCO II TG`` -> ``nehuenco2``)."""
    keys = set()
    for text in (central or "", name):
        words = norm_words(text).split()
        if not words:
            continue
        keys.add(canon(" ".join(words)))
        core = _core(words, _PREFIXES)
        while core and _UNIT_SUFFIX.fullmatch(core[-1]):
            core = core[:-1]
        if core:
            keys.add(canon(" ".join(core)))
        while core and core[-1].isdigit():
            core = core[:-1]
        if core:
            keys.add(canon(" ".join(core)))
    keys.discard("")
    return keys


def gen_keys(name: str) -> list[str]:
    """Keys of a PLP / PLEXOS generator name, most specific first:
    ``NEHUENCO_2-TG+TV_GNL_C`` -> [``nehuenco2tgtvgnlc``, ``nehuenco2``],
    ``BAT_CRISTALES_FV_gen`` -> [..., ``cristales``]."""
    out = [canon(name)]
    words = norm_words(name.split("-", 1)[0]).split()
    core = _core(words, _GEN_TOKENS)
    while core and len(core[-1]) == 1 and core[-1].isalpha():
        core = core[:-1]  # configuration letter (_A, _C)
    if core:
        out.append(canon(" ".join(core)))
    return [k for i, k in enumerate(out) if k and k not in out[:i]]


def unit_index(rows: Iterable[dict[str, Any]]) -> dict[str, list[dict[str, Any]]]:
    """Key -> unit mapping rows (see :func:`unit_keys`)."""
    idx: dict[str, list[dict[str, Any]]] = defaultdict(list)
    for r in rows:
        if r.get("kind") == "unit":
            for k in unit_keys(str(r.get("central") or ""), str(r["name"])):
                idx[k].append(r)
    return idx


def units_for(
    name: str, idx: Mapping[str, list[dict[str, Any]]]
) -> list[dict[str, Any]]:
    """Unit rows of a PLP / PLEXOS generator: those of its most specific
    key that has any (empty when none)."""
    for k in gen_keys(name):
        if idx.get(k):
            return idx[k]
    return []


def match_names(
    rows: list[dict[str, Any]],
    bus_names: Iterable[str],
    gen_names: Iterable[str],
) -> dict[str, int]:
    """Fill ``match_name`` by normalised-name equality (no fuzzy matching).

    Buses: ``canon(gtopt name) == canon(key)`` (``Colbun220`` == ``COLBUN
    220``, ``Arica066`` == ``ARICA 66``), then abbreviated names; units:
    the most specific of :func:`gen_keys` equal to one of
    :func:`unit_keys` (plant / unit name without technology words, unit
    suffixes, plant numbers).  Several gtopt generators of one plant
    (PLP fuel / configuration variants) are resolved again by
    ``oppoint``.  Rows already matched are kept.  Returns match
    counts."""
    by_bus = {canon(n): n for n in bus_names}
    counts: Counter[str] = Counter()
    for r in rows:
        if r["kind"] != "bus" or r.get("match_name"):
            continue
        keys = {canon(str(r["key"])), canon(str(r["name"]))}
        got = next((by_bus[k] for k in sorted(keys) if k in by_bus), None)
        if got is not None:
            r["match_name"] = got
            counts["bus"] += 1
    idx = unit_index(r for r in rows if not r.get("match_name"))
    for name in sorted(gen_names, key=canon):
        for r in units_for(name, idx):
            if not r.get("match_name"):
                r["match_name"] = name
                counts["unit"] += 1
    counts["bus_abbrev"] = _match_abbreviated(rows, by_bus.values())
    counts["bus"] += counts["bus_abbrev"]
    return {k: v for k, v in counts.items() if v}


#: PLP/PLEXOS abbreviations of whole words.
_ABBREV = {
    "nva": "nueva", "nvo": "nuevo", "sta": "santa", "sto": "santo",
    "pto": "puerto", "pta": "punta", "sn": "san", "cdo": "colorado",
}  # fmt: skip
_SKIP_WORDS = ({"de", "del"}, {"central"})


def split_abbreviated(name: str) -> tuple[list[str], float | None]:
    """``"NvaPAzucar220_BP1"`` -> (["nva", "p", "azucar"], 220.0): the
    CamelCase words and the trailing voltage of a PLP/PLEXOS bus name."""
    base = name.split("_", 1)[0]
    m = re.match(r"^(.*?)(\d+)$", base)
    if not m:
        return [], None
    words = re.findall(r"[A-Z][a-z]*|[a-z]+", m.group(1))
    return [w.lower() for w in words], float(int(m.group(2)))


def site_variants(site: str) -> list[list[str]]:
    """Word lists of an Infotécnica site name without ``(owner)`` and
    with / without ``de``, ``del`` and a leading ``central``."""
    words = norm_words(re.sub(r"\([^)]*\)", " ", site)).split()
    out = [words]
    for skip in _SKIP_WORDS:
        out += [[w for w in v if w not in skip] for v in list(out)]
    return [v for i, v in enumerate(out) if v and v not in out[:i]]


def _abbrev_fits(short: list[str], words: list[str]) -> bool:
    return len(short) == len(words) and all(
        w.startswith(_ABBREV.get(t, t)) for t, w in zip(short, words, strict=True)
    )


def _match_abbreviated(rows: list[dict[str, Any]], names: Iterable[str]) -> int:
    """Second pass for buses: each word of a PLP name is a prefix (or a
    known abbreviation) of the site word at the same place, and the
    voltages agree within 7 % (``AJahuel220`` -> ``ALTO JAHUEL 220``,
    ``PAzucar110`` -> ``PAN DE AZUCAR 110``).  Only unique matches."""
    taken = {r["match_name"] for r in rows if r["kind"] == "bus" and r["match_name"]}
    free = [r for r in rows if r["kind"] == "bus" and not r["match_name"]]
    n = 0
    for name in names:
        if name in taken:
            continue
        short, kv = split_abbreviated(name)
        if not short or kv is None:
            continue
        cands = [
            r for r in free
            if abs(float(r["kv"]) - kv) <= 0.07 * kv
            and any(_abbrev_fits(short, v) for v in site_variants(str(r["site"])))
        ]  # fmt: skip
        if len(cands) == 1 and not cands[0]["match_name"]:
            cands[0]["match_name"] = name
            n += 1
    return n


def write_mapping(path: Path, rows: list[dict[str, Any]]) -> None:
    """Write the mapping CSV."""
    with path.open("w", newline="", encoding="utf-8") as fh:
        w = csv.DictWriter(fh, fieldnames=MAPPING_COLUMNS)
        w.writeheader()
        for r in rows:
            w.writerow({k: r.get(k, "") for k in MAPPING_COLUMNS})


def read_mapping(path: Path) -> list[dict[str, Any]]:
    """Read a (possibly hand-edited) mapping CSV."""
    with path.open(newline="", encoding="utf-8") as fh:
        return list(csv.DictReader(fh))


# ---------------------------------------------------------------------------
# Quality report
# ---------------------------------------------------------------------------


def plausibility(net: Network) -> dict[str, dict[str, Any]]:
    """Per voltage class: lines, and the share whose final per-km R / X /
    B fall outside the overhead-line plausibility range."""
    out: dict[str, dict[str, Any]] = {}
    groups: dict[str, list[tuple[float, float, float, float]]] = defaultdict(list)
    for br in net.branches:
        if br.kind != "line" or not br.length_km:
            continue
        km = br.length_km
        groups[f"{typ.line_class(br.kv).kv:g}"].append(
            (br.kv, br.r_ohm / km, br.x_ohm / km, br.b_us / km)
        )
    for cls, vals in sorted(groups.items(), key=lambda kv: -float(kv[0])):
        n = len(vals)
        bad = {
            k: sum(1 for v in vals if not typ.plausible(k, v[0], v[i]))
            for i, k in ((1, "r"), (2, "x"), (3, "b"))
        }
        med = {
            k: sorted(v[i] for v in vals)[n // 2]
            for i, k in ((1, "r"), (2, "x"), (3, "b"))
        }
        out[cls] = {
            "lines": n,
            "outside_pct": {k: round(100.0 * c / n, 1) for k, c in bad.items()},
            "median": {k: round(v, 4) for k, v in med.items()},
        }
    return out


def summary(net: Network) -> dict[str, Any]:
    """Counts by element kind."""
    kinds_b = Counter(b.kind for b in net.buses)
    kinds_br = Counter(br.kind for br in net.branches)
    kinds_u = Counter(u.kind for u in net.units)
    gens = [u for u in net.units if u.kind == "generator"]
    return {
        "buses": dict(kinds_b),
        "branches": dict(kinds_br),
        "branches_out_of_service": sum(not br.in_service for br in net.branches),
        "units": dict(kinds_u),
        "generation_pmax_mw": round(sum(u.pmax for u in gens), 1),
        "reactive_sources_mvar": {
            "qmax": round(
                sum(u.qmax or 0 for u in net.units if u.kind != "generator"), 1
            ),
            "qmin": round(
                sum(u.qmin or 0 for u in net.units if u.kind != "generator"), 1
            ),
        },
        "fixed_shunt_mvar": round(sum(b.shunt_q for b in net.buses), 1),
        "line_charging_mvar": round(sum(b.charging_q for b in net.buses), 1),
        "islands": len(net.islands),
        "main_island_buses": net.islands[0]["buses"] if net.islands else 0,
    }


def quality_report(net: Network) -> dict[str, Any]:
    """The whole quality report (JSON body)."""
    return {
        "summary": summary(net),
        "quality": net.quality.to_dict(),
        "plausibility_per_class": plausibility(net),
        "islands": [
            {k: v for k, v in i.items() if k != "bus_uids"} for i in net.islands[:25]
        ],
        "checks": net.checks,
        "missing_gtopt_fields": MISSING_GTOPT_FIELDS,
    }


_HEADLINE = (
    ("line", ("r_per_km", "x_per_km", "b_per_km", "length_km", "i_summer", "i_winter")),
    ("transformer", ("z_pct", "r_pct", "tap_range", "vector_group", "kv_hv", "s_nom")),
    ("transformer3w", ("z_hm", "z_ml", "z_lh")),
    ("unit", ("pmax", "smax", "pf", "kv", "q_limits")),
)


def quality_markdown(rep: Mapping[str, Any]) -> str:
    """Human-readable quality report."""
    s = rep["summary"]
    cov = rep["quality"]["coverage"]
    lines = [
        "# SEN AC network from CEN Infotécnica -- quality report",
        "",
        "Data: Coordinador Eléctrico Nacional, Infotécnica "
        "(https://infotecnica.coordinador.cl).  Approximate: generator Q "
        "limits (rated pf), no load Q / set points / switching state.",
        "",
        "## Counts",
        "",
        f"- buses: {s['buses']}",
        f"- branches: {s['branches']} (out of service: {s['branches_out_of_service']})",
        f"- units: {s['units']}; generation Pmax {s['generation_pmax_mw']} MW",
        f"- fixed shunts {s['fixed_shunt_mvar']} MVAr; line charging "
        f"{s['line_charging_mvar']} MVAr",
        f"- islands: {s['islands']} (main island {s['main_island_buses']} buses)",
        "",
        "## Coverage per field",
        "",
        "| element | field | n | from data % | derived % | typical % | missing % |",
        "|---|---|---:|---:|---:|---:|---:|",
    ]
    for kind, fields in _HEADLINE:
        for f in fields:
            c = cov.get(kind, {}).get(f)
            if c is None:
                continue
            lines.append(
                f"| {kind} | {f} | {c['n']} | {c['from_data_pct']} | "
                f"{c['derived_pct']} | {c['typical_pct']} | {c['missing_pct']} |"
            )
    lines += ["", "## Plausibility of line per-km values", ""]
    lines += ["| class kV | lines | R out % | X out % | B out % | median R/X/B |"]
    lines += ["|---:|---:|---:|---:|---:|---|"]
    for cls, p in rep["plausibility_per_class"].items():
        o, m = p["outside_pct"], p["median"]
        lines.append(
            f"| {cls} | {p['lines']} | {o['r']} | {o['x']} | {o['b']} | "
            f"{m['r']} / {m['x']} / {m['b']} |"
        )
    lines += ["", "## Events", ""]
    for k, v in rep["quality"]["events"].items():
        lines.append(f"- {k}: {v}")
    lines += ["", "## Islands (largest first)", ""]
    for i in rep["islands"][:15]:
        lines.append(
            f"- {i['buses']} buses, {i['units']} units, {i['pmax_mw']} MW, "
            f"kV {i['kv']} (e.g. {i['example']})"
        )
    lines += ["", "## gtopt fields missing for AC", ""]
    for k, v in rep["missing_gtopt_fields"].items():
        lines.append(f"- `{k}`: {v}")
    return "\n".join(lines) + "\n"


def write_all(
    net: Network,
    out_dir: Path,
    slack: str | None = None,
    vlimits: tuple[float, float] | None = None,
    match: tuple[Iterable[str], Iterable[str]] | None = None,
    overrides: Iterable[Any] = (),
    ac_fields: bool = False,
) -> dict[str, Path]:
    """Write network.json, ac_extras.json, mapping.csv, quality.{json,md},
    islands_left.csv and island_joins.csv.  ``map_bus`` / ``map_unit``
    overrides fill the mapping before the name matching."""
    out_dir.mkdir(parents=True, exist_ok=True)
    paths = {
        "network": out_dir / "network.json",
        "extras": out_dir / "ac_extras.json",
        "mapping": out_dir / "mapping.csv",
        "quality_json": out_dir / "quality.json",
        "quality_md": out_dir / "quality.md",
        "islands_left": out_dir / "islands_left.csv",
        "island_joins": out_dir / "island_joins.csv",
    }
    paths["network"].write_text(
        to_json(to_planning(net, slack=slack, vlimits=vlimits, ac_fields=ac_fields)),
        encoding="utf-8",
    )
    paths["extras"].write_text(to_json(extras(net)), encoding="utf-8")
    rows = mapping_rows(net)
    rep = quality_report(net)
    rep["mapping_overrides"] = apply_mapping_overrides(rows, overrides)
    if match is not None:
        rep["name_matches"] = match_names(rows, *match)
    write_mapping(paths["mapping"], rows)
    paths["quality_json"].write_text(to_json(rep), encoding="utf-8")
    paths["quality_md"].write_text(quality_markdown(rep), encoding="utf-8")
    from infotec2gtopt import _repair as rp  # noqa: PLC0415 - cycle

    rp.write_rows(
        paths["islands_left"], rp.ISLAND_COLUMNS, net.checks.get("islands_left", [])
    )
    rp.write_rows(
        paths["island_joins"],
        ("bus", "into", "score"),
        net.checks.get("island_joins", []),
    )
    return paths


def apply_mapping_overrides(
    rows: list[dict[str, Any]], overrides: Iterable[Any]
) -> int:
    """``map_bus`` / ``map_unit`` rows: Infotécnica name ``b`` gets gtopt
    name ``a`` (and ``share``).  Returns how many rows were set."""
    kinds = {"map_bus": "bus", "map_unit": "unit"}
    by = {(r["kind"], norm(str(r["name"]))): r for r in rows}
    n = 0
    for ov in overrides:
        kind = kinds.get(ov.action)
        r = by.get((kind, norm(ov.b))) if kind else None
        if r is None:
            continue
        r["match_name"] = ov.a
        if ov.share is not None:
            r["share"] = ov.share
        n += 1
    return n
