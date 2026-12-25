# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Validation cases: multistage distribution expansion (DEP) workbooks.

Reads the input workbooks of M. Jooshaki, A. Abbaspour, M.
Fotuhi-Firuzabad, G. Muñoz-Delgado, J. Contreras, M. Lehtonen, J. M.
Arroyo, "Test data and results for reliability-oriented distribution
system expansion planning", IEEE DataPort, doi:10.21227/81n1-zp95
(CC BY 4.0): the 24-, 54-, 86- and 138-node systems of "An enhanced
MILP model for multistage reliability-constrained distribution network
expansion planning", IEEE Trans. Power Syst. 37(1) (2022) 118-131,
doi:10.1109/TPWRS.2021.3098065 (open access).

gtopt reproduces the paper's *network* planning problem without the
reliability terms (the paper's "simplified model", Table II):

* stages are years; the objective is eq. (1): annuities of the
  investments from the year after the build, operation discounted
  per year, and the last stage repeated forever (perpetuity).  With
  stage discount factors ``δ_t = (1+r)^-t`` (last stage
  ``(1+r)^-(T-1)/r``) an annual cost charged from the build stage on
  has present value ``1/(r(1+r)^(t-1))``, so the annuities enter as
  ``rr·C/(1+r)`` and the yearly operating costs of a built asset at
  face value: both match eq. (1) exactly;
* feeders: replaceable sections are ``Line.replaces`` alternatives,
  new sections parallel candidates (one user constraint makes the
  alternatives of a corridor exclusive, eq. (8)); the yearly operating
  cost of a new conductor (minus the replaced one's) is added to its
  annual cost, eq. (3);
* substations: one generator per existing transformer, one candidate
  generator per transformer alternative; the substation expansion cost
  is added to the alternative's annuity (only one alternative per
  substation over the horizon, eqs. (9)-(11), so the expansion and the
  transformer are built together); energy at ``pf·price`` per MVA-h;
* voltage law (24)-(25): ``V_i - V_j = α Z f / V_b²`` is LinDistFlow
  with ``r = αZ``, ``x = 0`` and no reactive flows
  (``w_i - w_j = 2 r P / V²``), the substations held at ``v_max``
  (the paper's substations sit in the same band; ``v_max`` is never
  worse for a drop that only falls away from the source).  The
  workbooks do not give the voltage band: ``--vband`` (default
  0.95-1.05 p.u.);
* radiality (30)-(36): ``ldf_radiality``; a node without load in some
  stage may stay out of the forest or carry transit flow, through a
  switchable tie to a powerless root of its own (see ``build``).

Known differences (model, not gtopt bugs): gtopt cannot switch a built
candidate or a replaced section off (``Line.switchable`` is for existing
fixed lines only), while the paper's eqs. (18)-(19) let every built
option be opened for reconfiguration; and the yearly operating cost of
a built feeder is paid even when it is switched off.

``python -m opendss2gtopt.bench_dep WORKBOOK -o DIR`` writes the case;
``--summarize OUT`` prints the cost split and the plan of a gtopt run.
"""

from __future__ import annotations

import argparse
import json
import math
import re
import sys
import zipfile
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from gtopt_shared import output_reader
from gtopt_shared.check_options import parse_args_checked
from gtopt_shared.safe_archive import check_zip

#: Table II of the paper (simplified model, M$) for the 24-node system,
#: and Table III (proposed model, with reliability) for the others.
PAPER: dict[str, dict[str, float]] = {
    "24": {"investment": 4.339, "operating": 191.736, "revenue_lost": 0.077},
    "54": {"investment": 2.079, "operating": 27.988, "revenue_lost": 0.021},
    "86": {"investment": 2.760, "operating": 440.477, "revenue_lost": 0.060},
    "138": {"investment": 3.271, "operating": 419.820, "revenue_lost": 0.059},
}
#: Which model each reference value comes from.
PAPER_MODEL = {
    "24": "simplified (no reliability terms), Table II",
    "54": "proposed (with reliability), Table III",
    "86": "proposed (with reliability), Table III",
    "138": "proposed (with reliability), Table III",
}
#: Fig. 3 of the paper (simplified model, 24 nodes): option-stage of every
#: build, keyed by the sorted node pair of the branch or "s<node>" for a
#: substation transformer (with its substation expansion).
PAPER_PLAN_24: dict[str, str] = {
    "1-21": "A2-T1",
    "1-5": "A1-T1",
    "1-9": "A1-T1",
    "10-23": "A2-T1",
    "3-23": "A2-T1",
    "4-9": "A1-T1",
    "7-23": "A2-T1",
    "s23": "A2-T1",
    "1-14": "A1-T2",
    "10-16": "A1-T2",
    "11-23": "A1-T2",
    "15-17": "A1-T2",
    "17-22": "A2-T2",
    "2-12": "A1-T2",
    "2-3": "A1-T2",
    "4-15": "A1-T2",
    "6-13": "A1-T2",
    "14-18": "A1-T3",
    "15-19": "A1-T3",
    "18-24": "A2-T3",
    "20-24": "A1-T3",
    "4-16": "A1-T3",
    "7-8": "A2-T3",
    "8-22": "A1-T3",
    "s21": "A1-T3",
    "s22": "A1-T3",
    "s24": "A1-T3",
}
#: 54 nodes: the workbook does not list the existing branches; these 17
#: (9 fixed + 8 replaceable in the paper, which does not say which) are
#: the unlabelled branches of stage 1 in Fig. 2 of the results file.
EXISTING_54 = (1, 2, 3, 4, 5, 6, 7, 8, 10, 16, 17, 19, 20, 21, 24, 27, 28)

#: Uid offset of the auxiliary buses of the switch emulation.
AUX_UID = 100000
#: Resistance [Ω] of the emulated switch (a voltage drop below 1e-5 p.u.).
SWITCH_OHM = 1.0e-4
#: Uid offset of the powerless roots of the optional (load-free) nodes.
OPT_UID = 200000
#: Rating [MVA] of the line to an optional node's root (it carries no flow).
OPT_RATING = 1.0

#: Fill colours of the branch rows in the 86- and 138-node workbooks.
_FILL_KIND = {"FFFFFF00": "fixed", "FF92D050": "new", "theme:4": "replaceable"}


@dataclass
class Conductor:
    """A feeder conductor: rating [MVA], impedance [Ω/km], investment
    cost [$/km] and yearly operating cost [$/yr]."""

    cap: float
    z: float
    cost_km: float = 0.0
    opex: float = 0.0


@dataclass
class Substation:
    """Initial capacity [MVA], expansion cost [$], life [yr] (None:
    infinite)."""

    node: int
    cap0: float
    exp_cost: float
    life: float | None


@dataclass
class Transformer:
    """A transformer alternative: capacity [MVA], investment [$],
    yearly maintenance [$/yr], life [yr]."""

    cap: float
    cost: float
    maint: float
    life: float | None


@dataclass
class DepData:  # pylint: disable=too-many-instance-attributes
    """One DEP workbook, parsed."""

    kv: float = 0.0
    pf: float = 0.0
    rate: float = 0.0
    #: branch id -> (from, to, length km)
    branches: dict[int, tuple[int, int, float]] = field(default_factory=dict)
    #: branch id -> "fixed" | "replaceable" | "new" (from the workbook)
    kind: dict[int, str] = field(default_factory=dict)
    #: existing conductor per existing branch id (or one for all: key 0)
    existing: dict[int, Conductor] = field(default_factory=dict)
    repl_alts: list[Conductor] = field(default_factory=list)
    new_alts: list[Conductor] = field(default_factory=list)
    feeder_life: float = 25.0
    substations: list[Substation] = field(default_factory=list)
    transformers: list[Transformer] = field(default_factory=list)
    #: load levels: (fraction of peak, hours)
    levels: list[tuple[float, float]] = field(default_factory=list)
    #: substation node (0 = every substation) -> price per level [$/MWh]
    prices: dict[int, list[float]] = field(default_factory=dict)
    #: load node -> peak per stage [MVA, after the unit scaling]
    peaks: dict[int, list[float]] = field(default_factory=dict)
    #: branch ids switchable in normal operation (None: all, as in the
    #: 24-node system of the paper)
    switchable: set[int] | None = None
    load_scale: float = 1.0

    @property
    def stages(self) -> int:
        """Number of planning stages (years)."""
        return len(next(iter(self.peaks.values()), []))


def _num(v: Any) -> float | None:
    if v is None or isinstance(v, bool):
        return None
    try:
        return float(v)
    except (TypeError, ValueError):
        return None


def _life(v: Any) -> float | None:
    """A life time in years; ``Inf`` (or blank) is infinite (None)."""
    x = _num(v)
    return x if x is not None and math.isfinite(x) else None


def _ids(text: Any) -> set[int]:
    return {int(t) for t in re.findall(r"\d+", str(text or ""))}


def crf(rate: float, life: float | None) -> float:
    """Capital recovery factor (perpetuity ``rate`` for an infinite
    life)."""
    if life is None:
        return rate
    g = (1.0 + rate) ** life
    return rate * g / (g - 1.0)


def _fill_kind(cell: Any) -> str | None:
    fill = cell.fill
    if not fill or fill.fill_type != "solid":
        return None
    fg = fill.fgColor
    key = f"theme:{fg.theme}" if fg.type == "theme" else str(fg.rgb)
    return _FILL_KIND.get(key)


def _rows(ws: Any) -> list[list[Any]]:
    return [[c.value for c in r] for r in ws.iter_rows()]


def _parse_network(ws: Any, d: DepData) -> None:
    for r in ws.iter_rows():
        vals = [c.value for c in r]
        if len(vals) > 9 and isinstance(vals[8], str):
            key, val = vals[8].strip().lower(), vals[9]
            if key == "base voltage":
                d.kv = float(re.findall(r"[\d.]+", str(val))[0])
            elif key == "network power factor":
                d.pf = float(val)
            elif key == "interest rate":
                d.rate = float(val)
            elif key == "switchable branches":
                d.switchable = _ids(val)
        bid, a, b, ln = (_num(v) for v in (vals + [None] * 4)[:4])
        if bid is None or a is None or b is None or ln is None:
            continue
        d.branches[int(bid)] = (int(a), int(b), ln)
        kind = _fill_kind(r[0])
        if kind:
            d.kind[int(bid)] = kind


def _sections(rows: list[list[Any]]) -> dict[str, list[list[float | None]]]:
    """Numeric rows under each title row of a sheet (lower-cased)."""
    out: dict[str, list[list[float | None]]] = {}
    title = ""
    for r in rows:
        cells = [c for c in r if c is not None]
        if not cells:
            continue
        if len(cells) == 1 and isinstance(cells[0], str):
            title = cells[0].strip().lower()
            out.setdefault(title, [])
            continue
        nums = [_num(c) for c in r]
        if sum(v is not None for v in nums) >= 3 and title:
            out[title].append(nums)
    return out


def _conductors(rows: list[list[float | None]]) -> list[Conductor]:
    return [
        Conductor(
            cap=float(r[1] or 0),
            z=float(r[2] or 0),
            cost_km=float(r[3] or 0),
            opex=float(r[4] or 0),
        )
        for r in rows
    ]


def _parse_feeders(rows: list[list[Any]], d: DepData) -> None:
    sec = _sections(rows)
    for title, kind in (
        ("fixed branches", "fixed"),
        ("reinforcable feeders (initial state)", "replaceable"),
    ):
        for r in sec.get(title, []):
            bid = int(r[0] or 0)
            d.kind[bid] = kind
            d.existing[bid] = Conductor(
                cap=float(r[1] or 0), z=float(r[2] or 0), opex=float(r[3] or 0)
            )
    for r in sec.get("existing branches", []):
        d.existing[0] = Conductor(
            cap=float(r[1] or 0), z=float(r[2] or 0), opex=float(r[3] or 0)
        )
    d.repl_alts = _conductors(sec.get("alternatives for reinforcing feeders", []))
    d.new_alts = _conductors(sec.get("alternatives for constructing new feeders", []))
    for r in rows:
        for c in r:
            m = re.search(
                r"useful life of all feeders are assumed to be (\d+)",
                str(c or "").lower(),
            )
            if m:
                d.feeder_life = float(m.group(1))


def _parse_substations(rows: list[list[Any]], d: DepData) -> None:
    alts = False
    for r in rows:
        if r and isinstance(r[0], str) and "alternatives" in r[0].lower():
            alts = True
            continue
        node = _num(r[0]) if r else None
        if node is None or len(r) < 5:
            continue
        if alts:
            d.transformers.append(
                Transformer(
                    cap=float(r[1]),
                    cost=float(r[3]),
                    maint=float(r[4]),
                    life=_life(r[5] if len(r) > 5 else None),
                )
            )
        else:
            d.substations.append(
                Substation(
                    node=int(node),
                    cap0=float(r[1]),
                    exp_cost=float(r[3]),
                    life=_life(r[4]),
                )
            )


def _parse_load(rows: list[list[Any]], d: DepData, load_unit: str) -> None:
    head: list[Any] = rows[1] if len(rows) > 1 else []
    price_cols = [j for j in range(10, len(head)) if head[j]]
    for r in rows:
        lvl, frac, hours = (_num(r[j]) if len(r) > j else None for j in (7, 8, 9))
        if lvl is None or frac is None or hours is None:
            continue
        if any(_num(v) is not None for v in r[4:7]):
            continue  # a peak-load row of more than 3 years, not a level
        d.levels.append((frac, hours))
        for j in price_cols:
            m = re.search(r"substation\s+(\d+)", str(head[j]).lower())
            d.prices.setdefault(int(m.group(1)) if m else 0, []).append(float(r[j]))
    # peak loads: the rows after the "Node | Year" header, up to the next title
    n_years = 0
    in_block = False
    for r in rows:
        first = r[0] if r else None
        if isinstance(first, str):
            low = first.lower()
            if low.startswith("nodal peak load"):
                in_block = True
            elif in_block and low != "node":
                break
            continue
        if not in_block:
            continue
        if first is None:
            years = [v for v in r[1:] if _num(v) is not None]
            if years and not n_years:
                while n_years + 1 < len(r) and _num(r[n_years + 1]) is not None:
                    n_years += 1
            continue
        node = _num(first)
        vals = [_num(v) for v in r[1 : 1 + n_years]]
        if node is None or not n_years or any(v is None for v in vals):
            continue
        d.peaks[int(node)] = [float(v or 0.0) for v in vals]
    peak = max((max(v) for v in d.peaks.values()), default=0.0)
    if load_unit == "kW" or (load_unit == "auto" and peak > 100.0):
        d.load_scale = 1e-3
    for node, mw in d.peaks.items():
        d.peaks[node] = [v * d.load_scale for v in mw]


def parse(path: Path, load_unit: str = "auto") -> DepData:
    """Read a DEP workbook (sheet layout of the 81n1-zp95 dataset)."""
    import openpyxl  # pylint: disable=import-outside-toplevel

    with zipfile.ZipFile(path) as zf:
        check_zip(zf)
    wb = openpyxl.load_workbook(path, data_only=True)  # fills need full mode
    d = DepData()
    _parse_network(wb.worksheets[0], d)
    names = {ws.title.strip().lower(): ws for ws in wb.worksheets}
    _parse_feeders(_rows(names["feeders"]), d)
    _parse_substations(_rows(names["substations"]), d)
    _parse_load(_rows(names["load"]), d, load_unit)
    if not d.branches or not d.levels or not d.peaks or not d.substations:
        raise RuntimeError(
            f"{path}: not a DEP workbook (branches, levels, "
            "loads or substations missing)"
        )
    return d


def classify(
    d: DepData,
    existing: set[int] | None = None,
    replaceable: set[int] | None = None,
) -> dict[int, str]:
    """Kind of every branch: the workbook's, or *existing* (fixed unless
    in *replaceable*), the others new."""
    if existing is None:
        if not d.kind:
            raise RuntimeError(
                "the workbook does not mark the existing branches: pass --existing"
            )
        return {b: d.kind.get(b, "new") for b in d.branches}
    repl = replaceable or set()
    return {
        b: ("replaceable" if b in repl else "fixed") if b in existing else "new"
        for b in d.branches
    }


def discount_factors(rate: float, stages: int) -> list[float]:
    """Stage weights reproducing eq. (1): ``(1+r)^-t``, the last stage
    with the perpetuity ``(1+r)^-(T-1)/r``."""
    out = [(1.0 + rate) ** -t for t in range(1, stages)]
    out.append((1.0 + rate) ** -(stages - 1) / rate)
    return out


def _bus(n: int) -> str:
    return f"n{n}"


def build(  # pylint: disable=too-many-locals,too-many-statements,too-many-branches
    d: DepData,
    kinds: dict[int, str],
    *,
    name: str = "dep",
    vband: tuple[float, float] = (0.95, 1.05),
    radiality: bool = True,
    alternatives: int | None = None,
    fail_cost: float = 1.0e5,
    switch_emulation: bool = True,
) -> dict[str, Any]:
    """The gtopt planning: one stage per year, one block per load level.

    *alternatives* keeps the first K conductor options (the paper's A3,
    A4 of the 24-node system only lower the failure rate).

    *switch_emulation*: ``Line.switchable`` is for existing fixed lines
    only, while the paper lets a switchable section be opened after it
    is built or replaced, eqs. (18)-(19).  A switchable new or
    replaceable section ``a-b`` is then built as ``a-x`` (the existing
    conductor and the options, as usual) in series with an existing
    switchable line ``x-b`` of negligible impedance through an auxiliary
    bus ``x`` (uid ``AUX_UID + branch``): opening ``x-b`` takes the
    section out of service.  The radiality rows count ``x``, which is
    always reached through ``x-b`` or a built ``a-x``."""
    r = d.rate
    n_st = d.stages
    n_lv = len(d.levels)
    subs = {s.node for s in d.substations}
    disc = discount_factors(r, n_st)
    rr_f = crf(r, d.feeder_life)
    nodes = sorted({n for a, b, _ in d.branches.values() for n in (a, b)} | subs)
    buses: list[dict[str, Any]] = []
    for n in nodes:
        el: dict[str, Any] = {"uid": n, "name": _bus(n), "voltage": d.kv}
        if n in subs:
            el["reference_voltage"] = vband[1]
        else:
            el["vmin_pu"] = vband[0]
            el["vmax_pu"] = vband[1]
        buses.append(el)
    lines: list[dict[str, Any]] = []
    # Optional nodes: the paper's radiality (30)-(36) counts only the
    # connected nodes, so a node without load may be left out or used as
    # a transit node.  gtopt's spanning forest reaches every bus; a node
    # without load in some stage gets its own powerless root through a
    # switchable line: closed while the node is out of the network
    # (no flow: the root injects nothing), open when it is connected.
    for n in nodes:
        if n in subs or min(d.peaks.get(n, [0.0])) > 0:
            continue
        root = OPT_UID + n
        buses.append(
            {
                "uid": root,
                "name": _bus(root),
                "voltage": d.kv,
                "reference_voltage": vband[1],
            }
        )
        lines.append(
            {
                "uid": len(lines) + 1,
                "name": f"opt{n}",
                "bus_a": _bus(root),
                "bus_b": _bus(n),
                "voltage": d.kv,
                "resistance": SWITCH_OHM,
                "reactance": 0.0,
                "tmax_ab": OPT_RATING,
                "tmax_ba": OPT_RATING,
                "switchable": True,
            }
        )
    ucs: list[dict[str, Any]] = []
    last = f"for(stage = {n_st}, block = {(n_st - 1) * n_lv + 1})"

    def conductor(bid: int) -> Conductor:
        return d.existing.get(bid) or d.existing[0]

    def candidate(
        bid: int, k: int, c: Conductor, base_opex: float, end: int, **extra: Any
    ) -> dict[str, Any]:
        a, _, ln = d.branches[bid]
        annual = rr_f * c.cost_km * ln / (1.0 + r) + c.opex - base_opex
        return {
            "uid": len(lines) + 1,
            "name": f"l{bid}_A{k}",
            "bus_a": _bus(a),
            "bus_b": _bus(end),
            "voltage": d.kv,
            "resistance": round(c.z * ln, 10),
            "reactance": 0.0,
            "type": "candidate",
            "capacity": 0.0,
            "expcap": c.cap,
            "expmod": 1,
            "capmax": c.cap,
            "integer_expmod": True,
            "annual_capcost": annual / c.cap,
            **extra,
        }

    keep = slice(0, alternatives)
    for bid in sorted(d.branches):
        a, b, ln = d.branches[bid]
        kind = kinds[bid]
        switch = d.switchable is None or bid in d.switchable
        end = b
        if switch and kind != "fixed" and switch_emulation:
            end = AUX_UID + bid
            buses.append(
                {
                    "uid": end,
                    "name": _bus(end),
                    "voltage": d.kv,
                    "vmin_pu": vband[0],
                    "vmax_pu": vband[1],
                }
            )
            opts = d.new_alts[keep] if kind == "new" else d.repl_alts[keep]
            rating = max(
                [c.cap for c in opts] + [conductor(bid).cap if kind != "new" else 0.0]
            )
            lines.append(
                {
                    "uid": len(lines) + 1,
                    "name": f"sw{bid}",
                    "bus_a": _bus(end),
                    "bus_b": _bus(b),
                    "voltage": d.kv,
                    "resistance": SWITCH_OHM,
                    "reactance": 0.0,
                    "tmax_ab": rating,
                    "tmax_ba": rating,
                    "switchable": True,
                }
            )
        if kind in ("fixed", "replaceable"):
            c = conductor(bid)
            el = {
                "uid": len(lines) + 1,
                "name": f"l{bid}",
                "bus_a": _bus(a),
                "bus_b": _bus(end),
                "voltage": d.kv,
                "resistance": round(c.z * ln, 10),
                "reactance": 0.0,
                "tmax_ab": c.cap,
                "tmax_ba": c.cap,
            }
            if kind == "fixed" and switch:
                el["switchable"] = True
            lines.append(el)
            if kind == "replaceable":
                for k, alt in enumerate(d.repl_alts[keep], start=1):
                    lines.append(
                        candidate(bid, k, alt, c.opex, end, replaces=f"l{bid}")
                    )
        else:
            names = []
            for k, alt in enumerate(d.new_alts[keep], start=1):
                lines.append(candidate(bid, k, alt, 0.0, end))
                names.append(lines[-1])
            if len(names) > 1:
                terms = " + ".join(
                    f"{1.0 / el['expcap']:.10g} * line('{el['name']}').capainst"
                    for el in names
                )
                ucs.append(
                    {
                        "uid": len(ucs) + 1,
                        "name": f"one_option_l{bid}",
                        "constraint_type": "raw",
                        "expression": f"{terms} <= 1, {last}",
                    }
                )
    gens: list[dict[str, Any]] = []
    for s in d.substations:
        price = d.prices.get(s.node) or d.prices[0]
        gcost = [[d.pf * p for p in price] for _ in range(n_st)]
        if s.cap0 > 0:
            gens.append(
                {
                    "uid": len(gens) + 1,
                    "name": f"s{s.node}",
                    "bus": _bus(s.node),
                    "pmin": 0.0,
                    "pmax": s.cap0,
                    "capacity": s.cap0,
                    "gcost": gcost,
                }
            )
        alts = []
        for k, tr in enumerate(d.transformers, start=1):
            annual = (crf(r, s.life) * s.exp_cost + crf(r, tr.life) * tr.cost) / (
                1.0 + r
            ) + tr.maint
            gens.append(
                {
                    "uid": len(gens) + 1,
                    "name": f"s{s.node}_A{k}",
                    "bus": _bus(s.node),
                    "pmin": 0.0,
                    "gcost": gcost,
                    "capacity": 0.0,
                    "expcap": tr.cap,
                    "expmod": 1,
                    "capmax": tr.cap,
                    "integer_expmod": True,
                    "annual_capcost": annual / tr.cap,
                }
            )
            alts.append(gens[-1])
        if len(alts) > 1:
            terms = " + ".join(
                f"{1.0 / g['expcap']:.10g} * generator('{g['name']}').capainst"
                for g in alts
            )
            ucs.append(
                {
                    "uid": len(ucs) + 1,
                    "name": f"one_transformer_s{s.node}",
                    "constraint_type": "raw",
                    "expression": f"{terms} <= 1, {last}",
                }
            )
    demands = [
        {
            "uid": i + 1,
            "name": f"d{n}",
            "bus": _bus(n),
            "lmax": [[p * f for f, _ in d.levels] for p in d.peaks[n]],
        }
        for i, n in enumerate(sorted(n for n in d.peaks if max(d.peaks[n]) > 0))
    ]
    blocks = [
        {"uid": t * n_lv + j + 1, "duration": h}
        for t in range(n_st)
        for j, (_, h) in enumerate(d.levels)
    ]
    stages = [
        {
            "uid": t + 1,
            "first_block": t * n_lv,
            "count_block": n_lv,
            "discount_factor": disc[t],
        }
        for t in range(n_st)
    ]
    system: dict[str, Any] = {
        "name": name,
        "bus_array": buses,
        "line_array": lines,
        "generator_array": gens,
        "demand_array": demands,
    }
    if ucs:
        system["user_constraint_array"] = ucs
    return {
        "options": {
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": False,
                "use_kirchhoff": True,
                "use_line_losses": False,
                "network_model": "lindistflow",
                "mva_polygon_sides": 4,
                "ldf_radiality": radiality,
                "demand_fail_cost": fail_cost,
                "scale_objective": 1000,
            },
        },
        "simulation": {
            "annual_discount_rate": 0.0,
            "block_array": blocks,
            "stage_array": stages,
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": system,
    }


def _stage_values(out: Path, cls: str, stem: str) -> dict[int, dict[int, float]]:
    """``{uid: {stage: value}}`` of a stage-level output stream."""
    res: dict[int, dict[int, float]] = {}
    df = output_reader.read_stream_pandas(out, f"{cls}/{stem}")
    if df is None:
        return res
    for uid, stage, value in zip(df["uid"], df["stage"], df["value"], strict=True):
        v = float(value)
        res.setdefault(int(uid), {})[int(stage)] = 0.0 if math.isnan(v) else v
    return res


def _block_values(out: Path, cls: str, stem: str) -> dict[int, dict[int, float]]:
    """``{uid: {block: value}}`` of a block-level output stream."""
    res: dict[int, dict[int, float]] = {}
    df = output_reader.read_stream_pandas(out, f"{cls}/{stem}")
    if df is None:
        return res
    for uid, block, value in zip(df["uid"], df["block"], df["value"], strict=True):
        v = float(value)
        blk = res.setdefault(int(uid), {})
        blk[int(block)] = blk.get(int(block), 0.0) + (0.0 if math.isnan(v) else v)
    return res


def _build_stage(caps: dict[int, float]) -> int | None:
    return next((t for t in sorted(caps) if caps[t] > 1e-6), None)


def summarize(  # pylint: disable=too-many-locals
    case: dict[str, Any], d: DepData, out: Path
) -> dict[str, Any]:
    """Cost split of a gtopt run in the terms of eq. (1) (M$) and the
    plan as ``{asset: "A<k>-T<t>"}``."""
    r = d.rate
    sysd = case["system"]
    stages = case["simulation"]["stage_array"]
    disc = [float(s["discount_factor"]) for s in stages]
    stage_of_block = {}
    for s in stages:
        for j in range(int(s["count_block"])):
            stage_of_block[int(s["first_block"]) + j + 1] = int(s["uid"])
    dur = {
        int(b["uid"]): float(b["duration"]) for b in case["simulation"]["block_array"]
    }
    cap_l = _stage_values(out, "Line", "capainst_sol")
    cap_g = _stage_values(out, "Generator", "capainst_sol")
    gen = _block_values(out, "Generator", "generation_sol")
    fail = _block_values(out, "Demand", "fail_sol")
    plan: dict[str, str] = {}
    inv = 0.0
    opex = 0.0
    for el, caps in [(ln, cap_l) for ln in sysd["line_array"]] + [
        (g, cap_g) for g in sysd["generator_array"]
    ]:
        if "annual_capcost" not in el:
            continue
        t = _build_stage(caps.get(int(el["uid"]), {}))
        if t is None:
            continue
        stem, alt = el["name"].rsplit("_A", 1)
        if "bus_a" in el:
            a, b, _ = d.branches[int(stem[1:])]
            key = f"{min(a, b)}-{max(a, b)}"
        else:
            key = stem
        plan[key] = f"A{alt}-T{t}"
        # value charged by gtopt from stage t on == eq. (1) value
        yearly = float(el["annual_capcost"]) * float(el["expcap"])
        inv_part, op_part = _split_annual(el, d, yearly)
        pv_from_t = sum(disc[t - 1 :])
        inv += inv_part * pv_from_t
        opex += op_part * pv_from_t
    energy = 0.0
    for g in sysd["generator_array"]:
        gc = g["gcost"]
        for b, x in gen.get(int(g["uid"]), {}).items():
            st = stage_of_block[b]
            j = b - int(stages[st - 1]["first_block"]) - 1
            energy += gc[st - 1][j] * x * dur[b] * disc[st - 1]
    unserved = sum(x * dur[b] for v in fail.values() for b, x in v.items())
    table = {
        "investment": inv / 1e6,
        "operating_energy": energy / 1e6,
        "operating_assets": opex / 1e6,
        "operating": (energy + opex) / 1e6,
    }
    table["total"] = table["investment"] + table["operating"]
    del r
    return {"table": table, "plan": plan, "unserved_mwh": unserved}


def _split_annual(el: dict[str, Any], d: DepData, yearly: float) -> tuple[float, float]:
    """Split an annual cost into its annuity (investment) and yearly
    operating parts, as the builder composed it."""
    if "bus_a" in el:
        bid = int(el["name"][1:].split("_A")[0])
        k = int(el["name"].rsplit("_A", 1)[1])
        repl = "replaces" in el
        alt = (d.repl_alts if repl else d.new_alts)[k - 1]
        base = (d.existing.get(bid) or d.existing[0]).opex if repl else 0.0
        op = alt.opex - base
    else:
        k = int(el["name"].rsplit("_A", 1)[1])
        op = d.transformers[k - 1].maint
    return yearly - op, op


def existing_opex(d: DepData, kinds: dict[int, str]) -> float:
    """Present value [M$] of the yearly cost of the existing feeders (a
    constant of eq. (3), not in the gtopt objective)."""
    yearly = sum(
        (d.existing.get(b) or d.existing[0]).opex
        for b, k in kinds.items()
        if k != "new"
    )
    return yearly * sum(discount_factors(d.rate, d.stages)) / 1e6


def _ints(text: str | None) -> set[int] | None:
    return None if text is None else _ids(text)


def main(argv: list[str] | None = None) -> int:
    """CLI entry point."""
    ap = argparse.ArgumentParser(prog="opendss2gtopt-bench-dep", description=__doc__)
    ap.add_argument("workbook", type=Path, help="DataPort 81n1-zp95 input workbook")
    ap.add_argument(
        "-o",
        "--output",
        type=Path,
        required=True,
        help="output directory (writes <name>.json)",
    )
    ap.add_argument("--name", default="dep", help="case name (default: %(default)s)")
    ap.add_argument(
        "--system",
        choices=sorted(PAPER),
        help="paper system of the workbook (reference values and, for 54, "
        "the existing branches of Fig. 2)",
    )
    ap.add_argument("--existing", help="comma list of existing branch ids")
    ap.add_argument(
        "--replaceable",
        help="comma list of replaceable existing branch ids ('all' = every "
        "existing branch)",
    )
    ap.add_argument("--vband", default="0.95,1.05", help="vmin,vmax [p.u.]")
    ap.add_argument("--alternatives", type=int, help="keep the first K options")
    ap.add_argument(
        "--load-unit",
        choices=("auto", "MW", "kW"),
        default="auto",
        help="unit of the workbook's peak loads; auto: kW when the largest "
        "peak exceeds 100 (default: %(default)s)",
    )
    ap.add_argument(
        "--no-radiality",
        action="store_true",
        help="drop the radiality constraint (ldf_radiality)",
    )
    ap.add_argument(
        "--no-switch-emulation",
        action="store_true",
        help="do not let built or replaced switchable sections be opened",
    )
    ap.add_argument("--summarize", type=Path, help="gtopt output dir")
    args = parse_args_checked(ap, argv)
    d = parse(args.workbook, args.load_unit)
    existing = _ints(args.existing)
    if existing is None and args.system == "54":
        existing = set(EXISTING_54)
    repl: set[int] | None
    if args.replaceable == "all":
        repl = set(existing or ())
    else:
        repl = _ints(args.replaceable)
    kinds = classify(d, existing, repl)
    args.output.mkdir(parents=True, exist_ok=True)
    case_path = args.output / f"{args.name}.json"
    if args.summarize:
        case = json.loads(case_path.read_text(encoding="utf-8"))
        summ = summarize(case, d, args.summarize)
        _print_summary(summ, existing_opex(d, kinds), args.system)
        return 0
    lo, hi = (float(x) for x in args.vband.split(","))
    case = build(
        d,
        kinds,
        name=args.name,
        vband=(lo, hi),
        radiality=not args.no_radiality,
        alternatives=args.alternatives,
        switch_emulation=not args.no_switch_emulation,
    )
    case_path.write_text(json.dumps(case, indent=1), encoding="utf-8")
    counts = {
        k: sum(1 for v in kinds.values() if v == k)
        for k in ("fixed", "replaceable", "new")
    }
    print(
        f"{case_path}: {d.stages} stages x {len(d.levels)} levels, "
        f"{len(d.peaks)} load nodes, branches {counts}, "
        f"load scale {d.load_scale:g}"
    )
    return 0


def _print_summary(summ: dict[str, Any], const_opex: float, system: str | None) -> None:
    tab = summ["table"]
    ref = PAPER.get(system or "")
    print("item (M$)            gtopt" + ("      paper" if ref else ""))
    rows = [
        ("investment", tab["investment"], ref and ref["investment"]),
        ("operating", tab["operating"] + const_opex, ref and ref["operating"]),
    ]
    for k, v, p in rows:
        print(f"{k:18s} {v:9.3f}" + (f" {p:10.3f}" if p else ""))
    total = tab["investment"] + tab["operating"] + const_opex
    print(
        f"{'inv + op':18s} {total:9.3f}"
        + (f" {ref['investment'] + ref['operating']:10.3f}" if ref else "")
    )
    print(
        f"  of which energy {tab['operating_energy']:.3f}, built assets "
        f"{tab['operating_assets']:.3f}, existing feeders {const_opex:.3f}"
    )
    print(f"unserved energy: {summ['unserved_mwh']:.3f} MWh")
    if system:
        print(f"reference: {PAPER_MODEL[system]}")
    print("plan:", ", ".join(f"{k} {v}" for k, v in sorted(summ["plan"].items())))
    if system == "24":
        same = sum(1 for k, v in summ["plan"].items() if PAPER_PLAN_24.get(k) == v)
        print(f"Fig. 3 builds matched: {same} of {len(PAPER_PLAN_24)}")


if __name__ == "__main__":  # pragma: no cover
    sys.exit(main())
