# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Distribution expansion studies on a converted feeder.

Adds expansion candidates to a LinDistFlow planning built by
:func:`opendss2gtopt.convert.build_planning`:

* ``vad``: the Chilean *Valor Agregado de Distribución* sizing core --
  the feeder at its dimensioning (grown) peak day must meet the NTD
  voltage band at minimum annualised cost.  Candidates: a parallel
  circuit on every line section (reconductoring / new circuit, binary
  under ``integer=True``), transformer upgrades in modules (the
  substation and every other transformer, all at the HV/MV per-MVA
  cost -- an assumption for MV/LV units), and a battery (non-wires
  alternative) at the feeder end.
  Capex is annualised (``overnight_capcost`` + ``economic_life``) at
  ONE rate, the regulated VAD rate (LGSE art. 182), set as the social
  rate ``simulation.annual_discount_rate``; no candidate carries a
  ``wacc`` (the empresa modelo is remunerated at the regulated rate, so
  there is no private-rate wedge).  COyM is a fixed O&M share of capex,
  energy and losses are valued at the PNP and unserved energy at the
  outage cost.
* ``hosting``: PV hosting capacity -- zero-cost PV candidates at the
  chosen buses; the LP builds PV until a voltage or thermal limit binds.

Cost parameters come from ``data/vad_params.json`` (public CNE / NTD /
NREL sources with URLs and date; see docs/methods/distribution-expansion.md).
Values the public sources do not give (BESS capex) are explicit
arguments, labelled as assumptions.
"""

from __future__ import annotations

import copy
import json
from collections.abc import Callable
from pathlib import Path
from typing import Any

from gtopt_shared.numeric import capital_recovery_factor

from .network import Network

DATA = Path(__file__).resolve().parent / "data" / "vad_params.json"

# Assumption (not in the public VAD sources): 4 h utility BESS, USD/kWh.
DEFAULT_BESS_USD_KWH = 400.0

STUDIES = ("none", "vad", "hosting")

#: How line-section candidates enter a VAD study: ``parallel`` (a second
#: circuit, the default) or ``replace`` (a heavier conductor that swaps
#: the section's impedance and rating, ``Line.replaces``).
LINE_CANDIDATE_MODES = ("parallel", "replace")

#: Heavier conductor of a ``replace`` candidate: impedance x0.5, rating x2
#: (one standard ACSR size step up, roughly; an ASSUMPTION).
RECONDUCTOR_Z_FACTOR = 0.5
RECONDUCTOR_RATING_FACTOR = 2.0

#: Conductor alternatives of a ``replace`` section: (rating factor,
#: impedance factor, cost factor on ``line_usd_km``).  The default is the
#: single heavier conductor above; several entries give one corridor
#: several mutually exclusive alternatives (gtopt keeps sum(alpha) <= 1).
DEFAULT_CONDUCTORS: tuple[tuple[float, float, float], ...] = (
    (RECONDUCTOR_RATING_FACTOR, RECONDUCTOR_Z_FACTOR, 1.0),
)


def parse_conductors(text: str) -> tuple[tuple[float, float, float], ...]:
    """Parse ``"2:0.5:1,3:0.33:1.6"`` (rating:impedance:cost factors)."""
    out = []
    for item in text.split(","):
        parts = item.strip().split(":")
        if len(parts) != 3:
            raise ValueError(f"conductor '{item}': expected rating:z:cost factors")
        rf, zf, cf = (float(x) for x in parts)
        if rf <= 0.0 or zf <= 0.0 or cf <= 0.0:
            raise ValueError(f"conductor '{item}': factors must be positive")
        out.append((rf, zf, cf))
    if not out:
        raise ValueError("no conductor alternatives")
    return tuple(out)


#: Candidate line regulator: +/-10 % in 32 steps (ANSI 5/8 % steps).
REGULATOR_RANGE = 0.1
REGULATOR_STEPS = 32


def load_vad_params(path: str | Path | None = None) -> dict[str, Any]:
    """The derived VAD parameter set (``data/vad_params.json``)."""
    with open(path or DATA, encoding="utf-8") as fh:
        data: dict[str, Any] = json.load(fh)
    return data


def item(params: dict[str, Any], key: str) -> float:
    """Value of one ``items`` entry of the parameter set."""
    for it in params["items"]:
        if it["key"] == key:
            return float(it["value"])
    raise KeyError(key)


def crf(rate: float, life: float) -> float:
    """Capital recovery factor ``r(1+r)^n / ((1+r)^n - 1)``."""
    if rate <= 0.0:
        return 1.0 / life
    return capital_recovery_factor(rate, life)


def _loads(system: dict[str, Any]) -> list[dict[str, Any]]:
    """The feeder loads: every Demand but the substation export sink."""
    return [d for d in system["demand_array"] if d.get("type") != "export"]


def _feeder_end(planning: dict[str, Any]) -> str:
    """Bus farthest (in series resistance) from the slack."""
    dist, _ = _distances(planning)
    return max(dist, key=lambda k: dist[k])


def add_vad_candidates(  # pylint: disable=too-many-arguments
    planning: dict[str, Any],
    net: Network,
    *,
    params: dict[str, Any] | None = None,
    growth: float = 1.5,
    voltage_band: float | None = None,
    integer: bool = False,
    bess_bus: str | None = None,
    bess_usd_kwh: float = DEFAULT_BESS_USD_KWH,
    line_usd_km: float | None = None,
    line_candidates: str = "parallel",
    conductors: tuple[tuple[float, float, float], ...] = DEFAULT_CONDUCTORS,
    regulators: int = 0,
    discrete_taps: bool = False,
    capacitors: int = 0,
    capacitor_mvar: float = 0.3,
    capacitor_modules: int = 8,
    serve_all: bool = False,
) -> dict[str, Any]:
    """Turn *planning* (LinDistFlow, daily) into a VAD sizing study.

    ``line_candidates = "replace"`` offers a heavier conductor that
    replaces each rated section instead of a parallel circuit, one
    alternative per entry of ``conductors`` (rating, impedance and cost
    factors; the first keeps the ``<line>_rc`` name, the others
    ``<line>_rc2`` ...);
    ``regulators = k`` offers a line voltage regulator (an alternative of
    the section with a +/-10 % tap, discrete under ``discrete_taps``) on
    the k sections at 1/(k+1) ... k/(k+1) of the way to the feeder end;
    ``capacitors = k`` offers a switched capacitor bank (modules of
    ``capacitor_mvar``) at the k buses farthest from the source.
    ``serve_all`` makes every demand hard (``forced``): the model company
    serves the whole load instead of shedding at CFLD, and the LP is
    infeasible when the candidates cannot hold the voltage band.
    """
    if line_candidates not in LINE_CANDIDATE_MODES:
        raise ValueError(f"unknown line_candidates '{line_candidates}'")
    p = params or load_vad_params()
    rate = float(p["annuity_rate"])
    coym = float(p["coym_pct"])
    lives = p["lives"]
    band = (
        voltage_band
        if voltage_band is not None
        else p["quality"]["mv_voltage_band_pct_high_medium_density"] / 100.0
    )
    usd_km = (
        line_usd_km
        if line_usd_km is not None
        else item(p, "mv_line_23kv_overhead_per_km_long_rural")
    )
    system = planning["system"]
    opts = planning["options"]
    mo = opts["model_options"]
    mo["demand_fail_cost"] = item(p, "cfld_sen_0_5pct")
    # One rate for annuities and discounting: the regulated VAD rate as
    # the social rate.  No per-candidate wacc -> annuities fall back to it.
    opts.pop("annual_discount_rate", None)
    planning["simulation"]["annual_discount_rate"] = rate

    for bus in system["bus_array"][1:]:
        bus["vmin_pu"] = round(1.0 - band, 6)
        bus["vmax_pu"] = round(1.0 + band, 6)
    for d in _loads(system):
        d["lmax"] = [[round(v * growth, 9) for v in row] for row in d["lmax"]]
        if serve_all:
            d["forced"] = True
    src = system["generator_array"][0]
    src["gcost"] = float(p["loss_energy_price_usd_mwh"])

    def econ(overnight_per_unit: float, life: float) -> dict[str, Any]:
        return {
            "overnight_capcost": round(overnight_per_unit, 6),
            "economic_life": life,
            "fixed_om_cost": round(coym * overnight_per_unit, 6),
        }

    by_name = {b.name: b for b in net.branches}
    lines = system["line_array"]
    new_lines: list[dict[str, Any]] = []
    for ln in list(lines):
        br = by_name.get(str(ln["name"]))
        if br is None:
            continue
        rating = float(br.rating_mva or 0.0)
        if br.kind == "line" and line_candidates == "replace" and rating > 0.0:
            km = br.length_m / 1000.0 if br.length_m else 1.0
            for k, (rf, zf, cf) in enumerate(conductors):
                new_rating = rating * rf
                cand = {
                    "uid": len(lines) + len(new_lines) + 1,
                    "name": f"{br.name}_rc" if k == 0 else f"{br.name}_rc{k + 1}",
                    "bus_a": ln["bus_a"],
                    "bus_b": ln["bus_b"],
                    "voltage": ln["voltage"],
                    "resistance": round(ln["resistance"] * zf, 9),
                    "reactance": round(ln["reactance"] * zf, 9),
                    "type": "candidate",
                    "replaces": ln["name"],
                    "capacity": 0.0,
                    "expcap": round(new_rating, 6),
                    "expmod": 1,
                    **econ(
                        cf * usd_km * km / new_rating,
                        float(lives["conductor_bare_yr"]),
                    ),
                }
                if integer:
                    cand["integer_expmod"] = True
                new_lines.append(cand)
        elif br.kind == "line":
            step = max(rating, 1.0)
            km = br.length_m / 1000.0 if br.length_m else 1.0
            cand = {
                "uid": len(lines) + len(new_lines) + 1,
                "name": f"{br.name}_x2",
                "bus_a": ln["bus_a"],
                "bus_b": ln["bus_b"],
                "voltage": ln["voltage"],
                "resistance": ln["resistance"],
                "reactance": ln["reactance"],
                "type": "candidate",
                "capacity": 0.0,
                "expcap": round(step, 6),
                "expmod": 1,
                **econ(usd_km * km / step, float(lives["conductor_bare_yr"])),
            }
            if integer:
                cand["integer_expmod"] = True
            new_lines.append(cand)
        elif br.kind == "transformer" and rating > 0.0:
            # every transformer gets upgrade modules at the HV/MV
            # substation per-MVA cost: the first one from the source is
            # the substation; for the others (MV/MV, MV/LV, regulators)
            # the per-MVA cost is an ASSUMPTION (Chilean MV/LV unit
            # costs are not public).
            ln.pop("tmax_ab", None)
            ln.pop("tmax_ba", None)
            ln["capacity"] = round(rating, 6)
            ln["expcap"] = round(rating / 2.0, 6)
            ln["expmod"] = 2
            ln.update(
                econ(
                    item(p, "hv_mv_substation_package_per_mva"),
                    float(lives["electromechanical_equipment_yr"]),
                )
            )
            if integer:
                ln["integer_expmod"] = True
    lines.extend(new_lines)

    path = _path_to_end(planning)
    if regulators > 0:
        _add_regulators(
            planning,
            path,
            regulators,
            item(p, "line_voltage_regulator_12kv"),
            float(lives["electromechanical_equipment_yr"]),
            coym,
            integer=integer,
            discrete=discrete_taps,
        )
    if capacitors > 0:
        _add_capacitors(
            planning,
            capacitors,
            capacitor_mvar,
            capacitor_modules,
            item(p, "capacitor_bank_3ph_300kvar") / 0.3,
            float(lives["electromechanical_equipment_yr"]),
            coym,
            integer=integer,
        )

    bus = bess_bus or _feeder_end(planning)
    peak = sum(max(row) for d in _loads(system) for row in d["lmax"])
    e_step = max(round(peak * 0.25, 3), 0.1)  # MWh per module
    bat = {
        "uid": len(system.get("battery_array", [])) + 1,
        "name": "bess_nwa",
        "bus": bus,
        "eini": 0.0,
        "capacity": 0.0,
        "expcap": e_step,
        "expmod": 8,
        "input_efficiency": 0.95,
        "output_efficiency": 0.95,
        "pmax_charge": round(e_step * 8 / 4, 6),
        "pmax_discharge": round(e_step * 8 / 4, 6),
        **econ(bess_usd_kwh * 1000.0, float(lives["backup_generators_yr"])),
    }
    if integer:
        bat["integer_expmod"] = True
    system.setdefault("battery_array", []).append(bat)
    system["name"] = f"{system['name']}_vad"
    return planning


def _distances(planning: dict[str, Any]) -> tuple[dict[str, float], dict[str, str]]:
    """Series-resistance distance of every bus from the slack, and the
    line that reaches each bus on that (tree) path."""
    system = planning["system"]
    slack = str(system["bus_array"][0]["name"])
    adj: dict[str, list[tuple[str, float, str]]] = {}
    for ln in system["line_array"]:
        if ln.get("type") == "candidate":
            continue
        a, b = str(ln["bus_a"]), str(ln["bus_b"])
        r = (
            float(ln.get("resistance", 0.0))
            / max(float(ln.get("voltage", 1.0)), 1e-9) ** 2
        )
        adj.setdefault(a, []).append((b, r, str(ln["name"])))
        adj.setdefault(b, []).append((a, r, str(ln["name"])))
    dist = {slack: 0.0}
    via: dict[str, str] = {}
    stack = [slack]
    while stack:
        u = stack.pop()
        for v, r, name in adj.get(u, []):
            if v not in dist:
                dist[v] = dist[u] + r
                via[v] = name
                stack.append(v)
    return dist, via


def _path_to_end(planning: dict[str, Any]) -> list[tuple[str, float]]:
    """(line name, distance of its far bus) from the slack to the
    feeder end, in order."""
    dist, via = _distances(planning)
    end = max(dist, key=lambda k: dist[k])
    by_name = {str(ln["name"]): ln for ln in planning["system"]["line_array"]}
    path: list[tuple[str, float]] = []
    bus = end
    while bus in via:
        name = via[bus]
        path.append((name, dist[bus]))
        ln = by_name[name]
        bus = str(ln["bus_a"]) if str(ln["bus_b"]) == bus else str(ln["bus_b"])
    path.reverse()
    return path


def _add_regulators(
    planning: dict[str, Any],
    path: list[tuple[str, float]],
    count: int,
    usd_each: float,
    life: float,
    coym: float,
    *,
    integer: bool,
    discrete: bool,
) -> None:
    """Regulator alternatives (same impedance, +/-10 % tap) of the rated
    plain line sections at 1/(k+1) ... k/(k+1) of the path length."""
    if not path:
        return
    lines = planning["system"]["line_array"]
    by_name = {str(ln["name"]): ln for ln in lines}
    total = path[-1][1]
    chosen: list[str] = []
    for i in range(1, count + 1):
        target = total * i / (count + 1)
        for name, d in path:
            ln = by_name[name]
            ok = ln.get("tmax_ab") and "tap_ratio" not in ln and "capacity" not in ln
            if d >= target and ok and name not in chosen:
                chosen.append(name)
                break
    for name in chosen:
        ln = by_name[name]
        rating = float(ln["tmax_ab"])
        reg: dict[str, Any] = {
            "uid": len(lines) + 1,
            "name": f"{name}_reg",
            "bus_a": ln["bus_a"],
            "bus_b": ln["bus_b"],
            "voltage": ln["voltage"],
            "resistance": ln["resistance"],
            "reactance": ln["reactance"],
            "type": "candidate",
            "replaces": name,
            "tap_ratio_min": round(1.0 - REGULATOR_RANGE, 6),
            "tap_ratio_max": round(1.0 + REGULATOR_RANGE, 6),
            "capacity": 0.0,
            "expcap": round(rating, 6),
            "expmod": 1,
            "overnight_capcost": round(usd_each / rating, 6),
            "economic_life": life,
            "fixed_om_cost": round(coym * usd_each / rating, 6),
        }
        if discrete:
            reg["tap_steps"] = REGULATOR_STEPS
        if integer:
            reg["integer_expmod"] = True
        lines.append(reg)


def _add_capacitors(
    planning: dict[str, Any],
    count: int,
    module_mvar: float,
    modules: int,
    usd_per_mvar: float,
    life: float,
    coym: float,
    *,
    integer: bool,
) -> None:
    """Switched capacitor banks at the *count* buses farthest from the
    slack (modules of *module_mvar*, one switching step per module)."""
    dist, _ = _distances(planning)
    system = planning["system"]
    caps = system.setdefault("capacitor_array", [])
    for bname in sorted(dist, key=lambda k: -dist[k])[:count]:
        cap: dict[str, Any] = {
            "uid": len(caps) + 1,
            "name": f"cap_{bname}",
            "bus": bname,
            "q_step": module_mvar,
            "switched": True,
            "integer_steps": integer,
            "capacity": 0.0,
            "expcap": module_mvar,
            "expmod": modules,
            "annual_capcost": round(
                usd_per_mvar * (crf(_rate(planning), life) + coym), 6
            ),
        }
        if integer:
            cap["integer_expmod"] = True
        caps.append(cap)


def _rate(planning: dict[str, Any]) -> float:
    return float(planning["simulation"].get("annual_discount_rate", 0.0))


def add_hosting_candidates(
    planning: dict[str, Any],
    *,
    buses: list[str] | None = None,
    module_mw: float = 0.1,
    max_modules: int = 200,
    integer: bool = False,
) -> dict[str, Any]:
    """Zero-cost PV candidates: the LP builds PV up to the hosting limit."""
    system = planning["system"]
    nblocks = len(planning["simulation"]["block_array"])
    shape = [
        max(0.0, 1.0 - ((h + 0.5 - 12.5) / 6.0) ** 2) if nblocks == 24 else 1.0
        for h in range(nblocks)
    ]
    gens = system["generator_array"]
    profiles = system.setdefault("generator_profile_array", [])
    for bname in buses or [_feeder_end(planning)]:
        g: dict[str, Any] = {
            "uid": len(gens) + 1,
            "name": f"pv_host_{bname}",
            "bus": bname,
            "type": "pv",
            "gcost": 0.0,
            "capacity": 0.0,
            "expcap": module_mw,
            "expmod": max_modules,
            "annual_capcost": 1e-3,
        }
        if integer:
            g["integer_expmod"] = True
        gens.append(g)
        profiles.append(
            {
                "uid": len(profiles) + 1,
                "name": f"{g['name']}_profile",
                "generator": g["name"],
                "profile": [[[round(v, 6) for v in shape]]],
            }
        )
    system["name"] = f"{system['name']}_hosting"
    return planning


#: Classes and arrays whose candidates the LP pre-screening can drop.
_CANDIDATE_ARRAYS = (
    ("Line", "line_array"),
    ("Battery", "battery_array"),
    ("Generator", "generator_array"),
    ("Capacitor", "capacitor_array"),
)


def _is_candidate(elem: dict[str, Any]) -> bool:
    cap = elem.get("capacity")
    return "expcap" in elem and isinstance(cap, (int, float)) and cap <= 0.0


def lp_build_fractions(
    planning: dict[str, Any], results_dir: str | Path
) -> dict[str, float]:
    """Built fraction ``capainst / (expcap * expmod)`` of every candidate
    (zero-capacity element with ``expcap``) in an LP solution."""
    from gtopt_shared.case_reader import TimeGrid  # noqa: PLC0415
    from gtopt_shared.results_reader import GtoptResults  # noqa: PLC0415

    res = GtoptResults(results_dir, TimeGrid.from_planning(planning))
    out: dict[str, float] = {}
    for cls, arr in _CANDIDATE_ARRAYS:
        has = res.has(cls, "capainst_sol")
        for e in planning["system"].get(arr, []):
            if not _is_candidate(e):
                continue
            built = (
                float(res.stage_of(cls, "capainst_sol", e.get("uid")).max())
                if has
                else 0.0
            )
            full = float(e["expcap"]) * float(e.get("expmod", 1) or 1)
            out[str(e["name"])] = built / full if full > 0.0 else 0.0
    return out


def shortlist_candidates(
    planning: dict[str, Any],
    fractions: dict[str, float],
    *,
    threshold: float = 0.05,
    hops: int = 1,
    keep_reactive: bool = False,
) -> list[str]:
    """LP pre-screening: keep the candidates the LP builds to at least
    *threshold* of their size, plus every line candidate within *hops*
    line sections of one of them; drop the rest from *planning*.

    Returns the names dropped.  Non-line candidates (BESS, PV,
    capacitors) are kept or dropped on their own fraction only.
    *keep_reactive* keeps every capacitor and regulator (tap) candidate
    whatever its fraction: the LP relaxation of the replacement /
    candidate drop rows can hold the voltage band without reactive
    support, so their LP fraction is no guide.
    """
    system = planning["system"]
    keep = {n for n, f in fractions.items() if f >= threshold}
    if keep_reactive:
        keep |= {
            str(e["name"])
            for e in system.get("capacitor_array", [])
            if _is_candidate(e)
        }
        keep |= {
            str(e["name"])
            for e in system.get("line_array", [])
            if _is_candidate(e) and ("tap_steps" in e or "tap_ratio_min" in e)
        }
    # bus adjacency over all lines, for the line-candidate neighbourhood
    adj: dict[str, set[str]] = {}
    for ln in system.get("line_array", []):
        a, b = str(ln["bus_a"]), str(ln["bus_b"])
        adj.setdefault(a, set()).add(b)
        adj.setdefault(b, set()).add(a)
    near: set[str] = set()
    for ln in system.get("line_array", []):
        if str(ln["name"]) in keep:
            near |= {str(ln["bus_a"]), str(ln["bus_b"])}
    for _ in range(max(hops, 0)):
        near |= {v for u in list(near) for v in adj.get(u, ())}
    dropped: list[str] = []
    for _, arr in _CANDIDATE_ARRAYS:
        elems = system.get(arr)
        if not elems:
            continue
        kept = []
        for e in elems:
            name = str(e["name"])
            if not _is_candidate(e) or name in keep:
                kept.append(e)
            elif (
                arr == "line_array"
                and hops > 0
                and (str(e["bus_a"]) in near and str(e["bus_b"]) in near)
            ):
                kept.append(e)
            else:
                dropped.append(name)
        system[arr] = kept
    gone = set(dropped)
    if system.get("generator_profile_array"):
        system["generator_profile_array"] = [
            pr
            for pr in system["generator_profile_array"]
            if str(pr.get("generator")) not in gone
        ]
    return dropped


_EXPANSION_KEYS = (
    "expcap",
    "expmod",
    "integer_expmod",
    "annual_capcost",
    "capmax",
    "annual_derating",
    "replaces",
)


def build_all_candidates(planning: dict[str, Any]) -> dict[str, Any]:
    """Copy of *planning* with every candidate built: a replacement line
    takes the place of the line it replaces, other candidates become
    existing elements at their full size (``expcap * expmod``), and
    expandable elements (transformer upgrades) get all their modules.

    Building everything is an integer point of the expansion MIP, so a
    feasible result proves the MIP feasible (discrete taps stay).
    """
    out = copy.deepcopy(planning)
    system = out["system"]
    for _, arr in _CANDIDATE_ARRAYS:
        elems = system.get(arr)
        if not elems:
            continue
        replaced = {
            str(e["replaces"])
            for e in elems
            if _is_candidate(e) and e.get("replaces") is not None
        }
        kept = []
        for e in elems:
            if str(e["name"]) in replaced:
                continue
            if "expcap" in e:  # candidate or expandable element: full size
                e = dict(e)
                cap = e.get("capacity")
                base = float(cap) if isinstance(cap, (int, float)) else 0.0
                e["capacity"] = base + float(e["expcap"]) * float(
                    e.get("expmod", 1) or 1
                )
                for key in _EXPANSION_KEYS:
                    e.pop(key, None)
            kept.append(e)
        system[arr] = kept
    return out


def feasible_shortlist(  # pylint: disable=too-many-arguments
    planning: dict[str, Any],
    fractions: dict[str, float],
    is_feasible: Callable[[dict[str, Any]], bool],
    *,
    threshold: float = 0.05,
    hops: int = 1,
    keep_reactive: bool = True,
    max_hops: int = 4,
) -> tuple[dict[str, Any], list[str], int]:
    """Shortlist that never hands an infeasible MIP.

    Shortlists a copy of *planning* (see :func:`shortlist_candidates`)
    and checks it with *is_feasible* on :func:`build_all_candidates`
    (one LP).  While it fails, the neighbourhood grows one hop at a time
    up to *max_hops*, then the full candidate set is returned.  An
    infeasible full set is returned as is (the case itself cannot hold
    the band).

    Returns ``(planning, dropped names, hops used)``; hops = -1 for the
    full set.
    """
    for h in range(hops, max(hops, max_hops) + 1):
        short = copy.deepcopy(planning)
        dropped = shortlist_candidates(
            short,
            fractions,
            threshold=threshold,
            hops=h,
            keep_reactive=keep_reactive,
        )
        if not dropped or is_feasible(build_all_candidates(short)):
            return short, dropped, h
    return copy.deepcopy(planning), [], -1
