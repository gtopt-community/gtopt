# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit audit: generator Pmax / Pmin, hydro production factor, batteries.

Case values are the gtopt fields as converted (``pmax`` is the largest
stage value of the schedule the converter wrote, i.e. the base
overwritten by maintenance; a PLP efficiency curve is never a pmax).
Generators matched to the same Infotécnica central form a group: fuel
or configuration variants of one unit count once (the largest), units
``U1``/``U2`` add up.  Classes: ``OK``, ``DIFF_PMAX``, ``DIFF_PMIN``,
``DIFF_PF``, ``DIFF_BAT``, ``DIFF_AUX`` (the difference is the station
service: the case is gross where net is expected, or deducts it twice),
``NO_MATCH``; the other members of a group
are ``GROUPED`` (the group is compared on its lead, the largest one).
"""

from __future__ import annotations

import math
import re
from collections import defaultdict
from dataclasses import dataclass
from typing import Any

from gtopt_check_system._case import CaseBattery, CaseGenerator, SystemCase
from gtopt_check_system._cne import CneIndex
from gtopt_check_system._names import (
    CentralMatcher,
    case_keys,
    case_tech,
    fuel_class,
    nrm,
)
from gtopt_check_system._reference import RefBess, Reference
from gtopt_check_system._verdict import (
    CASE_WRONG,
    INFOTEC_SUSPECT,
    Opinion,
    agrees,
    battery_plausible,
    hydro_plausible,
    rel_err,
)


@dataclass
class UnitOptions:
    """Tolerances (relative)."""

    pmax_tol: float = 0.10
    pmin_tol: float = 0.20
    pf_tol: float = 0.15
    bat_tol: float = 0.10
    missing_min_mw: float = 1.0
    #: tight tolerance above the gross maximum: a unit cannot inject more
    #: than its gross capacity, while a value below the net is usually a
    #: declared/derated limit (``pmax_tol``).
    pmax_over_tol: float = 0.03


_UNIT_TOKEN = re.compile(r"(?:TG|TV)\d*[A-Z]?|(?:U|BL)\d+|\d{1,2}")


def unit_tokens(name: str) -> frozenset[str]:
    """Unit identifiers in a generator name (``ATA-TG1A+TG1B+TV1C`` ->
    TG1A, TG1B, TV1C; ``X_U2`` -> U2; ``ANGAMOS_1`` -> 1)."""
    return frozenset(
        p for p in re.split(r"[_\-+\s]", name.upper()) if _UNIT_TOKEN.fullmatch(p)
    )


def group_pmax(gens: list[CaseGenerator], attr: str = "pmax") -> float | None:
    """Capacity of a group of generators of one plant.

    Members that share a unit (their unit tokens intersect, or one has
    none: fuel / configuration variants such as ``KELAR-TG1`` and
    ``KELAR-TG1+TG2+TV``) are alternatives and count once (the largest);
    members on disjoint units (``U1`` / ``U2``, the two blocks of a
    combined cycle) add up.  ``attr``: ``pmax`` (largest stage value),
    ``pmax_first`` or ``capacity`` (the converter's nameplate)."""
    vals = [(unit_tokens(g.name), getattr(g, attr)) for g in gens]
    vals = [(t, v) for t, v in vals if v is not None]
    if not vals:
        return None
    parent = list(range(len(vals)))

    def find(i: int) -> int:
        while parent[i] != i:
            parent[i] = parent[parent[i]]
            i = parent[i]
        return i

    for i, (ti, _) in enumerate(vals):
        for j in range(i):
            tj = vals[j][0]
            if not ti or not tj or ti & tj:
                parent[find(i)] = find(j)
    best: dict[int, float] = defaultdict(float)
    for i, (_, v) in enumerate(vals):
        best[find(i)] = max(best[find(i)], v)
    return sum(best.values())


def _fmt(v: float | None, nd: int = 3) -> Any:
    return "" if v is None else round(v, nd)


class _PeerUnits:
    def __init__(self, peer: SystemCase, matcher: CentralMatcher) -> None:
        self.label = f"peer:{peer.source_format}"
        self.groups: dict[str, list[CaseGenerator]] = defaultdict(list)
        self.pf: dict[str, float] = {}
        pf_by_gen = {t.generator: t.production_factor for t in peer.turbines}
        for g in peer.generators:
            cs, _, conf = matcher.match(g.name, case_tech(g.type, g.name), g.pmax)
            if len(cs) == 1 and conf != "ambiguous":
                self.groups[cs[0]].append(g)
        for c, gens in self.groups.items():
            pfs = [v for g in gens if (v := pf_by_gen.get(g.name))]
            if pfs:
                self.pf[c] = max(pfs)
        self.bat = {b.name: b for b in peer.batteries}

    def pmax(self, central: str) -> float | None:
        gens = self.groups.get(central)
        return group_pmax(gens) if gens else None


def audit_units(
    case: SystemCase,
    ref: Reference,
    opts: UnitOptions | None = None,
    peer: SystemCase | None = None,
    cne: CneIndex | None = None,
    energy: dict[str, float] | None = None,
) -> list[dict[str, Any]]:
    """Rows: one per case generator, one per battery, one per
    Infotécnica central missing from the case."""
    opts = opts or UnitOptions()
    matcher = CentralMatcher(ref)
    pu = _PeerUnits(peer, matcher) if peer else None
    energy = energy or {}
    has_uc = any(g.commitment_pmin is not None for g in case.generators)
    pf_by_gen = {t.generator: t.production_factor for t in case.turbines}
    groups: dict[str, list[CaseGenerator]] = defaultdict(list)
    rows: list[dict[str, Any]] = []
    for g in case.generators:
        if g.name.endswith("_LOAD"):
            continue
        tech = case_tech(g.type, g.name)
        cs, method, conf = matcher.match(g.name, tech, g.pmax)
        row: dict[str, Any] = {
            "element_class": "Generator",
            "element": g.name,
            "uid": g.uid,
            "bus": g.bus,
            "type": g.type,
            "tech": tech,
            "aux_class": fuel_class(g.type, g.name),
            "pmax": _fmt(g.pmax),
            "pmax_first": _fmt(g.pmax_first),
            "pmin": _fmt(g.pmin),
            "commitment_pmin": _fmt(g.commitment_pmin),
            "production_factor": _fmt(pf_by_gen.get(g.name), 4),
            "energy_share": _fmt(energy.get(g.name), 5),
            "infotec_central": " | ".join(cs),
            "match_method": method,
            "match_confidence": conf,
            "class": "NO_MATCH" if not cs or conf == "ambiguous" else "OK",
            "flags": "",
            "verdict": "",
            "confidence": "",
            "sources_against_case": "",
            "sources_for_case": "",
            "notes": "",
        }
        if not (g.pmax or 0) > 0:
            row["flags"] = "NO_POWER"
        if len(cs) == 1 and conf != "ambiguous":
            groups[cs[0]].append(g)
            row["_central"] = cs[0]
        if cne and row["class"] == "NO_MATCH":
            p = cne.lookup(case_keys(g.name), battery=False)
            if p:
                row["notes"] = (
                    f"CNE project {p.project} ({p.sheet}, {p.mw_net} MW net, {p.connection})"
                )
                row["cne_mw"] = _fmt(p.mw_installed or p.mw_net)
        rows.append(row)
    leads = {
        c: max(gs, key=lambda g: (g.capacity or 0, g.pmax or 0)).name
        for c, gs in groups.items()
    }
    for row in rows:
        c = row.pop("_central", None)
        if not c:
            continue
        if leads[c] == row["element"]:
            _compare_group(row, c, groups[c], ref, opts, pu, has_uc, pf_by_gen, energy)
        else:
            row.update(
                {
                    "class": "GROUPED",
                    "group_lead": leads[c],
                    "notes": f"compared as part of the group of {leads[c]}",
                }  # fmt: skip
            )
    rows += _batteries(case, ref, opts, pu, cne)
    rows += _missing(ref, groups, opts)
    return rows


def _compare_group(
    row: dict[str, Any],
    central: str,
    gens: list[CaseGenerator],
    ref: Reference,
    opts: UnitOptions,
    pu: _PeerUnits | None,
    has_uc: bool,
    pf_by_gen: dict[str, float | None],
    energy: dict[str, float],
) -> None:
    rc = ref.centrals[central]
    gp = group_pmax(gens)
    gcap = group_pmax(gens, "capacity")
    gross, net = rc.pmax, rc.pnet
    net_bad = bool(gross and net and net < gross * (1.0 - AUX_MAX))
    if net_bad:  # station service of > AUX_MAX: the net field is not a net
        net = None
    peer_p = pu.pmax(central) if pu else None
    row.update(
        group=";".join(g.name for g in gens) if len(gens) > 1 else "",
        group_pmax=_fmt(gp),
        group_capacity=_fmt(gcap),
        group_energy_share=_fmt(sum(energy.get(g.name, 0.0) for g in gens), 5),
        ref_units=len(rc.units),
        ref_pmax_gross=_fmt(gross),
        ref_pmax_net=_fmt(net),
        ref_pmax_net_raw=_fmt(rc.pnet) if net_bad else "",
        ref_pmin_unit=_fmt(rc.pmin_unit),
        ref_pmin_sum=_fmt(rc.pmin_sum),
        peer_pmax=_fmt(peer_p),
    )
    classes, flags, verdicts = [], [], []
    if net_bad:
        flags.append("INFOTEC_NET_IMPLAUSIBLE")
    g = next(x for x in gens if x.name == row["element"])
    if gp and gross > 0:
        # pmax may be derated below the nameplate (profiles, maintenance,
        # water); only the nameplate (capacity, else pmax) is held to
        # the net capacity, and nothing may exceed the gross maximum.
        top = max(v for v in (gp, gcap) if v is not None)
        base = gcap  # without a nameplate field, a low pmax is availability
        lo = (net or gross) * (1.0 - opts.pmax_tol)
        hi = gross * (1.0 + opts.pmax_over_tol)
        row["err_pmax"] = _fmt(
            rel_err(top if top > hi or base is None else base, gross)
        )
        over, under = top > hi, base is not None and base < lo
        row["mw_diff"] = _fmt(
            top - gross if over else (base - (net or gross) if under and base else 0.0)
        )
        alt = rc.pmax_per_machine
        if over and alt and agrees(top, alt, opts.pmax_tol):
            # Infotécnica gives one machine's rating on a grouped record
            # (``TER TRAPEN (U1-U50)``: 1.62 MW, the plant 50 x 1.62)
            classes.append("DIFF_PMAX")
            flags.append("INFOTEC_PER_MACHINE_VALUE")
            row["ref_pmax_grouped"] = _fmt(alt)
            verdicts.append(("pmax", (INFOTEC_SUSPECT, "", ["grouped-record"])))
        elif over or under:
            classes.append("DIFF_PMAX")
            flags.append("PMAX_OVER_NOMINAL" if over else "NAMEPLATE_UNDER_NET")
            val, refv = (top, gross) if over else (base, net or gross)
            # above the gross with no explanation (per-machine record,
            # variants counted once, aux: between net and gross is
            # DIFF_AUX) is physically implausible: the likelier case error
            op = Opinion(
                val,
                {"infotecnica": refv, pu.label if pu else "peer": peer_p},
                # x2 and beyond is rather a wrong reference record (unit,
                # per-machine, homonym) than an impossible case value
                case_plausible=False if over and top <= 2.0 * gross else None,
            )
            verdicts.append(("pmax", op.verdict(opts.pmax_tol)))
            if over and len({t for x in gens if (t := unit_tokens(x.name))}) > 1:
                flags.append("UNITS_COUNTED_TWICE?")
        elif gp < lo:
            flags.append("DERATED")
        # a renewable's pmax schedule without a nameplate is availability
        if not classes and (base or row["tech"] not in ("solar", "wind", "hydro")):
            _aux_check(row, gens, base or top, gross, net, classes, flags)
    pmin = g.commitment_pmin if g.commitment_pmin is not None else g.pmin
    if pmin and g.pmax is not None and pmin > g.pmax + 1e-6:
        classes.append("DIFF_PMIN")
        flags.append("PMIN_GT_PMAX")
        verdicts.append(("pmin", (CASE_WRONG, "medium", ["plausibility"])))
    elif pmin and pmin > 0 and rc.pmin_sum > 0:
        if not (
            agrees(pmin, rc.pmin_unit, opts.pmin_tol)
            or agrees(pmin, rc.pmin_sum, opts.pmin_tol)
        ):
            classes.append("DIFF_PMIN")
            op = Opinion(pmin, {"infotecnica": rc.pmin_unit})
            verdicts.append(("pmin", op.verdict(opts.pmin_tol)))
    elif has_uc and row["tech"] == "thermal" and rc.pmin_sum > 0 and not pmin:
        classes.append("DIFF_PMIN")
        flags.append("PMIN_MISSING")
        verdicts.append(
            ("pmin", Opinion(0.0, {"infotecnica": rc.pmin_unit}).verdict(opts.pmin_tol))
        )
    pf = pf_by_gen.get(g.name)
    pq = ref.turbines.get(central)
    if pf == 1.0:
        # PLP-style "flow in MW": the waterways carry equivalent MW,
        # so the factor is a unit convention, not a turbine property.
        flags.append("PF_UNIT_CONVENTION")
    elif pf and pq:
        ref_pf = pq[0] / pq[1]
        row.update(ref_pf=_fmt(ref_pf, 4), err_pf=_fmt(rel_err(pf, ref_pf)))
        if agrees(pf, ref_pf, opts.pf_tol) is False:
            classes.append("DIFF_PF")
            op = Opinion(
                pf,
                {
                    "infotecnica": ref_pf,
                    pu.label if pu else "peer": pu.pf.get(central) if pu else None,
                },
            )
            op.case_plausible, op.infotec_plausible = (
                hydro_plausible(pf),
                hydro_plausible(ref_pf),
            )
            verdicts.append(("production_factor", op.verdict(opts.pf_tol)))
    row["class"] = ";".join(dict.fromkeys(classes)) or "OK"
    row["flags"] = ";".join(x for x in [row["flags"], *flags] if x)
    _set_verdict(row, verdicts)


#: Auxiliary share (1 - net / gross) below which gross and net are alike.
AUX_MIN = 0.01
#: A net below ``(1 - AUX_MAX) x gross`` is not a station-service
#: deduction (PMGD solar sheets with 0.8 MW net of a 9 MW plant): the
#: Infotécnica net is ignored and flagged ``INFOTEC_NET_IMPLAUSIBLE``.
AUX_MAX = 0.5


def _aux_check(
    row: dict[str, Any],
    gens: list[CaseGenerator],
    value: float,
    gross: float,
    net: float | None,
    classes: list[str],
    flags: list[str],
) -> None:
    """Which definition the case uses (net of station service or gross)
    and whether the case models the auxiliaries twice or not at all.

    gtopt injects ``(1 - lossfactor) x generation`` into the bus, so the
    case's net capacity is ``pmax x (1 - lossfactor)``.  A case whose net
    capacity sits nearer the Infotécnica gross than the net value did
    not deduct the auxiliaries (``DIFF_AUX`` / ``AUX_NOT_DEDUCTED``); one
    nearer ``net x (1 - aux)`` deducted them twice (pmax already net and
    a lossfactor on top: ``AUX_DOUBLE_COUNTED``).  Either way the
    difference is explained, not a Pmax error."""
    lf = max((g.lossfactor or 0.0 for g in gens), default=0.0)
    row["case_lossfactor"] = _fmt(lf) if lf else ""
    if not net or net >= gross:
        return
    share = 1.0 - net / gross
    row["ref_aux_share"] = _fmt(share, 4)
    v_net = value * (1.0 - lf)
    row["case_aux_share"] = _fmt(1.0 - v_net / gross, 4)
    if share < AUX_MIN:
        return
    cands = {"gross": gross, "net": net, "net_twice": net * (1.0 - share)}
    dist = {k: abs(math.log(v_net / v)) for k, v in cands.items()}
    best = min(dist, key=lambda k: dist[k])
    if dist[best] > max(share / 2.0, 0.005):
        best = "neither"  # farther than half the auxiliary gap from all
    elif best == "net_twice" and lf == 0:
        best = "below_net"
    row["case_definition"] = best
    if best == "gross":
        classes.append("DIFF_AUX")
        flags.append("AUX_NOT_DEDUCTED")
    elif best == "net_twice" and lf > 0:
        classes.append("DIFF_AUX")
        flags.append("AUX_DOUBLE_COUNTED")


def aux_summary(rows: list[dict[str, Any]]) -> list[str]:
    """Markdown: auxiliary share by technology (Infotécnica gross vs
    net, and the case) and the case definition counts."""
    acc: dict[str, list[tuple[float, float, str]]] = defaultdict(list)
    for r in rows:
        if r.get("ref_aux_share") not in (None, "") and r.get("case_aux_share") != "":
            acc[r.get("aux_class") or "other"].append(
                (
                    float(r["ref_aux_share"]),
                    float(r["case_aux_share"]),
                    str(r.get("case_definition") or "-"),
                )  # fmt: skip
            )
    if not acc:
        return []
    out = ["## Auxiliary consumption (station service)", "",
           "| technology | n | Infotécnica aux p50 | p90 | case aux p50 "
           "| case = net | case = gross | aux twice | below net | neither |",
           "|---|---|---|---|---|---|---|---|---|---|"]  # fmt: skip
    for cls, vals in sorted(acc.items()):
        ref = sorted(v[0] for v in vals)
        case = sorted(v[1] for v in vals)
        d = [v[2] for v in vals]
        out.append(
            f"| {cls} | {len(vals)} | {100 * ref[len(ref) // 2]:.1f} % "
            f"| {100 * ref[min(len(ref) - 1, int(0.9 * len(ref)))]:.1f} % "
            f"| {100 * case[len(case) // 2]:.1f} % | {d.count('net')} "
            f"| {d.count('gross')} | {d.count('net_twice')} "
            f"| {d.count('below_net')} | {d.count('neither')} |"
        )
    return out + [""]


def _set_verdict(
    row: dict[str, Any], verdicts: list[tuple[str, tuple[str, str, list[str]]]]
) -> None:
    # pylint: disable-next=import-outside-toplevel
    from gtopt_check_system.lines import _set_verdict as setv

    setv(row, verdicts)


def _bess_index(ref: Reference) -> dict[str, list[RefBess]]:
    idx: dict[str, list[RefBess]] = defaultdict(list)
    for b in ref.bess:
        site = re.sub(r"^S/E\s+", "", b.substation)
        words = nrm(re.sub(r"\([^)]*\)", " ", site))
        for k in (words, words.replace(" ", "")):
            idx[k].append(b)
    return idx


def _batteries(
    case: SystemCase,
    ref: Reference,
    opts: UnitOptions,
    pu: _PeerUnits | None,
    cne: CneIndex | None,
) -> list[dict[str, Any]]:
    """Batteries matched to the Infotécnica BESS of one site are compared
    as a group (a site may hold several banks / project stages)."""
    idx = _bess_index(ref)
    rows = []
    sites: dict[str, list[tuple[CaseBattery, dict[str, Any]]]] = defaultdict(list)
    for b in case.batteries:
        keys = case_keys(b.name)
        key = next((k for k in keys if idx.get(k)), None)
        row = _battery_row(b, case)
        rows.append(row)
        if key is not None:
            sites[key].append((b, row))
        else:
            cp = cne.lookup(keys, battery=True) if cne else None
            csrc: dict[str, tuple[float | None, float | None]] = (
                {"cne": (cp.mw_net, cp.mwh)} if cp else {}
            )
            if cp:
                row.update(cne_project=cp.project, cne_mw=_fmt(cp.mw_net), cne_mwh=_fmt(cp.mwh),
                           match_method="CNE BESS table", match_confidence="medium")  # fmt: skip
            _peer_battery(row, b, pu, csrc)
            _compare_battery(row, [b], csrc, opts)
    for key, members in sites.items():
        hits = list({h.ident or id(h): h for h in idx[key]}.values())
        p = sum(h.p_mw or 0 for h in hits) or None
        e = sum(h.e_mwh or 0 for h in hits) or None
        lead_b, lead = max(members, key=lambda t: t[0].pmax_discharge or 0)
        sources: dict[str, tuple[float | None, float | None]] = {"infotecnica": (p, e)}
        lead.update(
            infotec_bess="; ".join(h.name for h in hits),
            ref_p_mw=_fmt(p),
            ref_e_mwh=_fmt(e),
            ref_eff_discharge=_fmt(hits[0].eff_discharge),
            match_method="Infotécnica compensador activo at S/E " + hits[0].substation,
            match_confidence="medium",
            group=";".join(b.name for b, _ in members) if len(members) > 1 else "",
        )
        _peer_battery(lead, lead_b, pu, sources)
        _compare_battery(lead, [b for b, _ in members], sources, opts)
        for _b, row in members:
            if row is not lead:
                row.update({"class": "GROUPED", "group_lead": lead_b.name})
    return rows


def _peer_battery(
    row: dict[str, Any],
    b: CaseBattery,
    pu: _PeerUnits | None,
    sources: dict[str, tuple[float | None, float | None]],
) -> None:
    if pu and b.name in pu.bat:
        pb = pu.bat[b.name]
        sources[pu.label] = (pb.pmax_discharge, pb.emax)
        row.update(peer_p_mw=_fmt(pb.pmax_discharge), peer_e_mwh=_fmt(pb.emax))


def _battery_row(b: CaseBattery, case: SystemCase) -> dict[str, Any]:
    eph = (b.emax / b.pmax_discharge) if b.emax and b.pmax_discharge else None
    return {
        "element_class": "Battery",
        "element": b.name,
        "uid": b.uid,
        "bus": b.bus,
        "type": "battery",
        "tech": "battery",
        "pmax": _fmt(b.pmax_discharge),
        "pmax_charge": _fmt(b.pmax_charge),
        "emax": _fmt(b.emax),
        "e_over_p_h": _fmt(eph, 2),
        "efficiency": _fmt(b.output_efficiency),
        "class": "NO_MATCH",
        "flags": "",
        "verdict": "",
        "confidence": "",
        "sources_against_case": "",
        "sources_for_case": "",
        "notes": "",
        "source_format": case.source_format,
    }


def _compare_battery(
    row: dict[str, Any],
    group: list[CaseBattery],
    sources: dict[str, tuple[float | None, float | None]],
    opts: UnitOptions,
) -> None:
    flags = []
    pg = sum(b.pmax_discharge or 0 for b in group) or None
    eg = sum(b.emax or 0 for b in group) or None
    eff = group[0].output_efficiency
    if battery_plausible(pg, eg, eff) is False:
        flags.append("IMPLAUSIBLE_E_P_OR_EFF")
    ref = sources.get("infotecnica") or sources.get("cne")
    row["flags"] = ";".join(flags)
    if ref is None:
        return
    verdicts = []
    for i, (fld, val) in enumerate((("pmax_discharge", pg), ("emax", eg))):
        refv = ref[i]
        if agrees(val, refv, opts.bat_tol) is False:
            first = "infotecnica" if "infotecnica" in sources else "cne"
            vals = {first: refv}
            vals.update({k: v[i] for k, v in sources.items() if k != first})
            op = Opinion(val, vals)
            op.case_plausible = battery_plausible(pg, eg)
            op.infotec_plausible = battery_plausible(ref[0], ref[1])
            verdicts.append((fld, op.verdict(opts.bat_tol)))
            row[f"err_{fld}"] = _fmt(rel_err(val, refv))
    row["class"] = "DIFF_BAT" if verdicts else "OK"
    if verdicts:
        row["mw_diff"] = _fmt((pg or 0) - (ref[0] or 0))
    _set_verdict(row, verdicts)


def _missing(
    ref: Reference, groups: dict[str, list[CaseGenerator]], opts: UnitOptions
) -> list[dict[str, Any]]:
    rows = []
    for name, rc in sorted(ref.centrals.items()):
        if name in groups or rc.pmax < opts.missing_min_mw:
            continue
        rows.append(
            {
                "element_class": "InfotecnicaCentral",
                "element": name,
                "tech": rc.units[0].kind if rc.units else "",
                "ref_units": len(rc.units),
                "ref_pmax_gross": _fmt(rc.pmax),
                "ref_pmax_net": _fmt(rc.pnet),
                "class": "NO_MATCH",
                "flags": "MISSING_IN_CASE",
                "notes": "Infotécnica central without a matched case generator "
                "(may be aggregated under another name, or matched ambiguously)",
            }
        )
    return rows


def unit_corrections(
    rows: list[dict[str, Any]], case: SystemCase
) -> list[dict[str, Any]]:
    """Parameter-correction rows of ``case_wrong`` generators / batteries."""
    out = []
    for r in rows:
        if r.get("verdict") != CASE_WRONG:
            continue
        fields = dict(
            f.split(":") for f in str(r.get("verdict_fields", "")).split(";") if f
        )
        for fld, verdict in fields.items():
            if verdict != CASE_WRONG:
                continue
            new = {
                "pmax": r.get("ref_pmax_gross")
                if "OVER" in r.get("flags", "")
                else r.get("ref_pmax_net") or r.get("ref_pmax_gross"),
                "pmin": r.get("ref_pmin_unit"),
                "production_factor": r.get("ref_pf"),
                "pmax_discharge": r.get("ref_p_mw") or r.get("cne_mw"),
                "emax": r.get("ref_e_mwh") or r.get("cne_mwh"),
            }.get(fld)
            cur = {
                "pmax": r.get("group_capacity") or r.get("group_pmax") or r.get("pmax"),
                "pmin": r.get("commitment_pmin") or r.get("pmin"),
                "production_factor": r.get("production_factor"),
                "pmax_discharge": r.get("pmax"),
                "emax": r.get("emax"),
            }.get(fld)
            out.append(
                {
                    "element_class": r["element_class"],
                    "element": r.get("group") or r["element"],
                    "uid": r.get("uid", ""),
                    "field": fld,
                    "from_value": cur,
                    "to_value": new if new not in (None, "") else "",
                    "unit": {"production_factor": "MW/(m3/s)", "emax": "MWh"}.get(
                        fld, "MW"
                    ),
                    "reason": f"{r['class']} {r.get('flags', '')}".strip()
                    + f"; Infotécnica {r.get('infotec_central') or r.get('infotec_bess', '')}",
                    "source": r.get("sources_against_case", ""),
                    "confidence": r.get("confidence", ""),
                    "source_format": case.source_format,
                }
            )
    return out
