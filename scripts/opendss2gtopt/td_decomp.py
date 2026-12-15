# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""T&D decomposition of a mixed DC / LinDistFlow gtopt planning: the model.

A *mixed* planning (``network_model = "lindistflow"`` with
``ldf_voltage_max``) has a DC transmission zone and LinDistFlow
distribution zones joined by boundary branches.  :func:`split` cuts it
into

* a **master**: the DC buses, the lines between them and the elements
  on them, plus, per *port* (a DC bus that feeds a distribution group),
  a signed head-flow column ``P = td_imp.load - td_exp.generation``
  (import > 0, export < 0) and one value-function column ``alpha`` per
  subproblem (or per subproblem and scenario group);
* **subproblems**: one per head (``group_by = "head"``: every
  distribution component fed from the same DC bus) or per component
  (``"component"``).  Each holds its distribution buses, the boundary
  branches, a copy of every port bus, and the elements on them.

Coupling.  The head flow of each port is **pinned** in the subproblem
(:func:`pin_sub`): a generator ``td_imp`` with ``pmin = pmax = P+`` and
a sink ``td_exp`` (``Demand.sink_price = 0``) with ``lmin = lmax = P-``.
Complete recourse comes from a ``td_def`` generator (shortfall, priced
at ``deficit_cost``) and a ``td_spill`` sink (surplus, priced at
``spill_cost``); both default to ``demand_fail_cost`` (an energy value).
The subproblem value ``V(P)`` is then convex polyhedral in LP and its
slope in ``P_t`` is ``-lambda_t w_t`` (``lambda`` the port bus balance
dual, ``w`` the block weight) for either sign of ``P``.

Investments.  ``d_invest = "sub"`` keeps the distribution candidates in
the subproblems (integer: LP-relaxation or strengthened cuts, then a
final MIP).  ``d_invest = "master"`` moves them to the master as
decision variables (one per candidate, in modules, integer when the
candidate is) whose value is pinned in the subproblem by a raw equality
row on ``capainst``; the subproblem is then an LP for every master point
and the cuts carry the row duals as slopes.

User constraints that mix zones (an investment budget) are split: the
distribution share of a ``<=`` row becomes a resource ``B`` (``d_invest
= "sub"``: a master column, pinned in the subproblem) or stays in the
master on the candidate copies (``"master"``).
"""

from __future__ import annotations

import copy
import math
import re
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

BIG = 1.0e5
HOURS_PER_YEAR = 8760.0
IMP = "td_imp"
EXP = "td_exp"
DEF = "td_def"
SPILL = "td_spill"
#: Element arrays placed by their ``bus`` key.
BUS_ARRAYS = ("generator_array", "demand_array", "battery_array")
#: Profile arrays placed by the element they reference.
PROFILE_ARRAYS = {
    "generator_profile_array": ("generator", "generator_array"),
    "demand_profile_array": ("demand", "demand_array"),
}
KIND_ARRAY = {"line": "line_array", "generator": "generator_array"}
GROUP_BY = ("head", "component")
D_INVEST = ("sub", "master")
CUT_FORMS = ("compact", "accumulator")

_TERM = re.compile(
    r"^\s*([+-]?\s*[0-9.eE+-]+)\s*\*\s*(line|generator|demand|battery)"
    r"\('([^']+)'\)\.(\w+)\s*$"
)
_REF = re.compile(r"(line|generator|demand|battery)\('([^']+)'\)")


@dataclass
class TdOptions:  # pylint: disable=too-many-instance-attributes
    """Decomposition options (model and algorithm)."""

    signed_head: bool = True
    group_by: str = "head"
    d_invest: str = "sub"
    #: blocks per scenario group (alpha per subproblem and group);
    #: None = one alpha per subproblem
    scenario_blocks: int | None = None
    cut_form: str = "compact"
    spill_cost: float | None = None
    deficit_cost: float | None = None
    #: $ per $ of overspend of a subproblem's budget share (elastic,
    #: complete recourse when e.g. radiality forces an investment)
    budget_penalty: float = 1.0e3

    def check(self) -> None:
        """Reject unknown option values."""
        if self.group_by not in GROUP_BY:
            raise ValueError(f"group_by must be one of {GROUP_BY}")
        if self.d_invest not in D_INVEST:
            raise ValueError(f"d_invest must be one of {D_INVEST}")
        if self.cut_form not in CUT_FORMS:
            raise ValueError(f"cut_form must be one of {CUT_FORMS}")
        if self.scenario_blocks is not None and self.scenario_blocks < 1:
            raise ValueError("scenario_blocks must be >= 1")


@dataclass
class Candidate:
    """An expandable element (line or generator) of a distribution group."""

    kind: str  # "line" | "generator"
    name: str
    expcap: float
    expmod: float
    integer: bool
    annual_capcost: float

    @property
    def dv(self) -> str:
        """Name of the master copy (modules)."""
        return f"x_{self.kind}_{self.name}"


@dataclass
class Port:
    """A DC bus feeding a subproblem."""

    bus: str

    def imp(self, sub: str) -> str:
        """Master import sink of this port of *sub*."""
        return f"{IMP}_{sub}_{self.bus}"

    def exp(self, sub: str) -> str:
        """Master export generator of this port of *sub*."""
        return f"{EXP}_{sub}_{self.bus}"


@dataclass
class Sub:  # pylint: disable=too-many-instance-attributes
    """A distribution subproblem (one head group or one component)."""

    name: str
    ports: list[Port]
    planning: dict[str, Any]
    candidates: list[Candidate] = field(default_factory=list)
    #: name of the budget-share rows (resource B per row) in the sub
    resources: list[str] = field(default_factory=list)
    #: D buses and edges for the radiality check: (bus_a, bus_b, line)
    buses: list[str] = field(default_factory=list)


@dataclass
class Cut:
    """``alpha_{sub,g} >= value + sum_t s_t (P_t - p_t) + sum_j r_j (y_j - y0_j)``.

    ``slope[port][t]`` and ``point[port][t]`` over all blocks (zero
    outside the group); ``rslope``/``rpoint`` over named master columns
    (resources ``B_<sub>_<row>`` and candidate copies ``x_...``).
    """

    value: float
    point: dict[str, list[float]]
    slope: dict[str, list[float]]
    rpoint: dict[str, float] = field(default_factory=dict)
    rslope: dict[str, float] = field(default_factory=dict)

    def rhs(self) -> float:
        """Constant of the cut row ``alpha - s.P - r.y >= rhs``."""
        return (
            self.value
            - sum(
                s * p
                for port, sl in self.slope.items()
                for s, p in zip(sl, self.point[port])
            )
            - sum(r * self.rpoint[k] for k, r in self.rslope.items())
        )

    def eval(self, p: dict[str, list[float]], y: dict[str, float]) -> float:
        """Cut value at master point (*p*, *y*)."""
        return (
            self.value
            + sum(
                s * (a - b)
                for port, sl in self.slope.items()
                for s, a, b in zip(sl, p[port], self.point[port])
            )
            + sum(r * (y[k] - self.rpoint[k]) for k, r in self.rslope.items())
        )


@dataclass
class Split:  # pylint: disable=too-many-instance-attributes
    """The master and the subproblems of a mixed planning."""

    master: dict[str, Any]
    subs: list[Sub]
    nblocks: int
    weights: list[float]
    groups: list[list[int]]  # block indices of each scenario group
    years: float  # stage hours / 8760 (capacity cost factor)
    master_budget_rows: list[str] = field(default_factory=list)


# ── helpers ─────────────────────────────────────────────────────────────


def _next_uid(arr: list[dict[str, Any]]) -> int:
    return max((int(e["uid"]) for e in arr), default=0) + 1


def _num(x: float) -> str:
    """Fixed-point literal (PAMPL takes no exponent notation)."""
    return f"{x:.10f}"


def block_weights(planning: dict[str, Any]) -> list[float]:
    """Objective weight ``duration * probability * discount`` per block."""
    sim = planning["simulation"]
    scen = sim.get("scenario_array") or [{}]
    if len(scen) != 1:
        raise ValueError("the T&D decomposition needs one scenario")
    prob = float(scen[0].get("probability_factor", 1.0))
    rate = float(sim.get("annual_discount_rate") or 0.0)
    blocks = sim["block_array"]
    stages = sim.get("stage_array") or [{"first_block": 0, "count_block": len(blocks)}]
    out = [0.0] * len(blocks)
    t0 = 0.0
    for st in stages:
        f, n = int(st.get("first_block", 0)), int(st.get("count_block", len(blocks)))
        df = (1.0 + rate) ** (-t0 / HOURS_PER_YEAR) * float(
            st.get("discount_factor", 1.0)
        )
        for b in range(f, f + n):
            dur = float(blocks[b].get("duration", 1.0))
            out[b] = dur * prob * df
            t0 += dur
    return out


def stage_rows(planning: dict[str, Any], values: list[float]) -> list[list[float]]:
    """A per-block profile (all blocks) as ``[stage][block]`` rows."""
    nb = len(planning["simulation"]["block_array"])
    if len(values) != nb:
        raise ValueError(f"profile has {len(values)} values, the case {nb} blocks")
    rows = []
    for st in planning["simulation"]["stage_array"]:
        f, n = int(st["first_block"]), int(st["count_block"])
        rows.append([round(float(v), 9) for v in values[f : f + n]])
    return rows


def dc_buses(planning: dict[str, Any]) -> set[str]:
    """Names of the DC-zone buses of a mixed planning."""
    mo = planning["options"]["model_options"]
    if mo.get("network_model") != "lindistflow" or mo.get("ldf_voltage_max") is None:
        raise ValueError(
            "the T&D split needs a mixed planning: network_model = "
            "'lindistflow' with ldf_voltage_max"
        )
    vmax = float(mo["ldf_voltage_max"])
    out = set()
    for b in planning["system"]["bus_array"]:
        nm = b.get("network_model")
        if nm == "dc" or (nm is None and float(b.get("voltage", 0.0)) > vmax):
            out.add(str(b["name"]))
    return out


def _bus_name(ref: Any, by_uid: dict[int, str]) -> str:
    if isinstance(ref, int):
        return by_uid[ref]
    s = str(ref)
    if s.startswith("uid:"):
        return by_uid[int(s[4:])]
    return s


class _UF:
    def __init__(self) -> None:
        self.p: dict[str, str] = {}

    def find(self, a: str) -> str:
        self.p.setdefault(a, a)
        while self.p[a] != a:
            self.p[a] = self.p[self.p[a]]
            a = self.p[a]
        return a

    def union(self, a: str, b: str) -> None:
        self.p[self.find(a)] = self.find(b)


def candidate_of(kind: str, el: dict[str, Any]) -> Candidate | None:
    """The expansion data of *el*, or None when it is not expandable."""
    if "expcap" not in el or "annual_capcost" not in el:
        return None
    for key in ("expcap", "expmod", "annual_capcost"):
        if isinstance(el.get(key), (list, str)):
            raise ValueError(f"{kind} '{el['name']}': scheduled {key} unsupported")
    return Candidate(
        kind=kind,
        name=str(el["name"]),
        expcap=float(el["expcap"]),
        expmod=float(el.get("expmod", 1.0)),
        integer=bool(el.get("integer_expmod", False)),
        annual_capcost=float(el["annual_capcost"]),
    )


@dataclass
class _UcSplit:
    """A user constraint cut into its zone shares."""

    uc: dict[str, Any]
    rhs: float
    sense: str
    terms: list[tuple[float, str, str, str]]  # coef, kind, name, attr
    tail: str


def _parse_uc(uc: dict[str, Any]) -> _UcSplit | None:
    """``c1 * kind('a').attr + ... <= rhs, for(...)`` or None."""
    expr = str(uc.get("expression", ""))
    m = re.match(r"^(.*?)(<=|>=)\s*([0-9.eE+-]+)\s*(,.*)?$", expr.strip(), re.S)
    if not m:
        return None
    lhs, sense, rhs, tail = m.group(1), m.group(2), float(m.group(3)), m.group(4)
    terms = []
    for raw in re.split(r"\s\+\s", lhs):
        t = _TERM.match(raw)
        if not t:
            return None
        terms.append(
            (float(t.group(1).replace(" ", "")), t.group(2), t.group(3), t.group(4))
        )
    return _UcSplit(uc=uc, rhs=rhs, sense=sense, terms=terms, tail=tail or "")


# ── replication (scaling studies) ───────────────────────────────────────

#: size fields scaled by 1/k in a replicated distribution element
_SIZE = {
    "line_array": ("tmax_ab", "tmax_ba", "capacity", "capmax", "expcap"),
    "generator_array": ("pmin", "pmax", "capacity", "capmax", "expcap", "qmin", "qmax"),
    "demand_array": ("lmin", "lmax", "capacity", "capmax", "expcap", "qmin", "qmax"),
    "battery_array": ("emin", "emax", "capacity", "capmax", "expcap"),
}
#: impedance fields scaled by k (same voltage drop at 1/k the flow)
_IMPEDANCE = ("resistance", "reactance")


def _scaled(v: Any, f: float) -> Any:
    if isinstance(v, bool) or v is None:
        return v
    if isinstance(v, (int, float)):
        return float(v) * f
    if isinstance(v, list):
        return [_scaled(x, f) for x in v]
    return v  # a file / profile reference: left as is


def replicate_distribution(planning: dict[str, Any], k: int) -> dict[str, Any]:
    """Copy of a mixed *planning* with every distribution element
    replicated *k* times at its transmission head, each copy at ``1/k``
    the power (loads, ratings, capacities, DG) and ``k`` times the
    impedance.  Every copy is the original in a ``1/k`` per-unit base:
    same voltages, same plan, ``1/k`` of the cost, so the optimum is
    unchanged while the distribution part grows ``k``-fold (a scaling
    study).  Copy ``j > 0`` names carry the suffix ``_k<j>``."""
    if k < 1:
        raise ValueError("k must be >= 1")
    pl = copy.deepcopy(planning)
    if k == 1:
        return pl
    system = pl["system"]
    dc = dc_buses(pl)
    by_uid = {int(b["uid"]): str(b["name"]) for b in system["bus_array"]}
    dbus = {str(b["name"]) for b in system["bus_array"]} - dc
    f = 1.0 / k

    def cname(name: str, j: int) -> str:
        return name if j == 0 else f"{name}_k{j}"

    def bus_of(ref: Any, j: int) -> str:
        name = _bus_name(ref, by_uid)
        return cname(name, j) if name in dbus else name

    renamed: dict[str, set[str]] = {}  # array -> replicated element names

    def grow(arr: str, is_d: Any, fix: Any) -> None:
        if arr not in system:
            return
        items = system[arr]
        nxt = max((int(e["uid"]) for e in items), default=0) + 1
        out = []
        for e in items:
            if not is_d(e):
                out.append(e)
                continue
            renamed.setdefault(arr, set()).add(str(e["name"]))
            for j in range(k):
                c = copy.deepcopy(e)
                if j:
                    c["uid"] = nxt
                    nxt += 1
                c["name"] = cname(str(e["name"]), j)
                fix(c, j)
                out.append(c)
        system[arr] = out

    def fix_bus(b: dict[str, Any], j: int) -> None:
        del b, j

    grow("bus_array", lambda b: str(b["name"]) in dbus, fix_bus)

    def line_is_d(ln: dict[str, Any]) -> bool:
        return bool(
            {_bus_name(ln["bus_a"], by_uid), _bus_name(ln["bus_b"], by_uid)} & dbus
        )

    def fix_line(ln: dict[str, Any], j: int) -> None:
        ln["bus_a"], ln["bus_b"] = bus_of(ln["bus_a"], j), bus_of(ln["bus_b"], j)
        for key in _SIZE["line_array"]:
            if key in ln:
                ln[key] = _scaled(ln[key], f)
        for key in _IMPEDANCE:
            if key in ln:
                ln[key] = _scaled(ln[key], float(k))
        if ln.get("replaces"):
            ln["replaces"] = cname(str(ln["replaces"]), j)

    grow("line_array", line_is_d, fix_line)
    for arr in ("generator_array", "demand_array", "battery_array"):

        def at_d(e: dict[str, Any]) -> bool:
            return "bus" in e and _bus_name(e["bus"], by_uid) in dbus

        def fix_el(e: dict[str, Any], j: int, arr: str = arr) -> None:
            e["bus"] = bus_of(e["bus"], j)
            for key in _SIZE[arr]:
                if key in e:
                    e[key] = _scaled(e[key], f)

        grow(arr, at_d, fix_el)
    # profiles follow their element (per-unit values: no scaling)
    for parr, key, earr in (
        ("generator_profile_array", "generator", "generator_array"),
        ("demand_profile_array", "demand", "demand_array"),
    ):
        names = renamed.get(earr, set())
        uid_name = {
            int(e["uid"]): str(e["name"]) for e in planning["system"].get(earr, [])
        }

        def prof_is_d(
            pr: dict[str, Any],
            key: str = key,
            names: Any = names,
            uid_name: Any = uid_name,
        ) -> bool:
            return _elem_name(pr[key], uid_name) in names

        def fix_prof(
            pr: dict[str, Any], j: int, key: str = key, uid_name: Any = uid_name
        ) -> None:
            pr[key] = cname(_elem_name(pr[key], uid_name), j)

        grow(parr, prof_is_d, fix_prof)
    # coupling rows: a term on a replicated element becomes the sum over
    # its copies (same coefficient: a copy's capacity is 1/k)
    for uc in system.get("user_constraint_array", []):
        expr = str(uc.get("expression", ""))

        def rep(m: re.Match[str]) -> str:
            kind, name, attr = m.group(2), m.group(3), m.group(4)
            if name not in renamed.get(f"{kind}_array", set()):
                return m.group(0)
            coef = m.group(1)
            return " + ".join(
                f"{coef} * {kind}('{cname(name, j)}').{attr}" for j in range(k)
            )

        uc["expression"] = re.sub(
            r"([0-9.eE+-]+)\s*\*\s*(line|generator|demand|battery)"
            r"\('([^']+)'\)\.(\w+)",
            rep,
            expr,
        )
    return pl


def _elem_name(ref: Any, uid_name: dict[int, str]) -> str:
    if isinstance(ref, int):
        return uid_name[ref]
    s = str(ref)
    if s.startswith("uid:"):
        return uid_name[int(s[4:])]
    return s


# ── split ───────────────────────────────────────────────────────────────


def split(  # pylint: disable=too-many-locals,too-many-branches,too-many-statements
    planning: dict[str, Any],
    opt: TdOptions,
    *,
    base_dir: Path | None = None,
) -> Split:
    """Cut a mixed T&D planning into a master and subproblems."""
    opt.check()
    system = planning["system"]
    by_uid = {int(b["uid"]): str(b["name"]) for b in system["bus_array"]}
    dc = dc_buses(planning)
    if not dc:
        raise ValueError("no DC bus: nothing to use as the master")
    lines = system.get("line_array", [])
    uf = _UF()
    d_buses = [str(b["name"]) for b in system["bus_array"] if str(b["name"]) not in dc]
    for b in d_buses:
        uf.find(b)
    boundary: list[tuple[str, str]] = []  # (dc bus, d bus)
    for ln in lines:
        a, b = _bus_name(ln["bus_a"], by_uid), _bus_name(ln["bus_b"], by_uid)
        if a not in dc and b not in dc:
            uf.union(a, b)
        elif (a in dc) != (b in dc):
            boundary.append((a, b) if a in dc else (b, a))
    comp_ports: dict[str, set[str]] = {}
    for port, d in boundary:
        comp_ports.setdefault(uf.find(d), set()).add(port)
    # group the components: by head (shared port) or one per component
    gf = _UF()
    for comp, cports in comp_ports.items():
        gf.find(comp)
        if opt.group_by == "head":
            for p in cports:
                gf.union(comp, "port:" + p)
    groups: dict[str, list[str]] = {}
    for b in d_buses:
        comp = uf.find(b)
        if comp not in comp_ports:
            raise ValueError(f"distribution bus '{b}' has no path to a DC bus")
        groups.setdefault(gf.find(comp), []).append(b)
    zone: dict[str, str] = {b: "" for b in dc}  # bus -> sub name ("" = master)
    subs_buses: dict[str, list[str]] = {}
    for _, members in sorted(groups.items(), key=lambda kv: sorted(kv[1])[0]):
        ports = sorted(
            {p for p, d in boundary if d in set(members)},
        )
        name = f"h_{'_'.join(ports)}" if opt.group_by == "head" else f"c_{members[0]}"
        if name in subs_buses:
            name = f"{name}_{len(subs_buses)}"
        subs_buses[name] = members
        for b in members:
            zone[b] = name

    nb = len(planning["simulation"]["block_array"])
    weights = block_weights(planning)
    if opt.scenario_blocks:
        if nb % opt.scenario_blocks:
            raise ValueError(
                f"{nb} blocks are not a multiple of scenario_blocks "
                f"{opt.scenario_blocks}"
            )
        sgroups = [
            list(range(k, k + opt.scenario_blocks))
            for k in range(0, nb, opt.scenario_blocks)
        ]
    else:
        sgroups = [list(range(nb))]
    hours = sum(
        float(b.get("duration", 1.0)) for b in planning["simulation"]["block_array"]
    )
    years = hours / HOURS_PER_YEAR

    def skeleton() -> dict[str, Any]:
        pl = {k: copy.deepcopy(v) for k, v in planning.items() if k != "system"}
        if base_dir is not None:
            opts = pl.setdefault("options", {})
            idir = opts.get("input_directory")
            if idir and not Path(idir).is_absolute():
                opts["input_directory"] = str((base_dir / idir).resolve())
        pl["system"] = {"name": system.get("name", "td")}
        return pl

    master = skeleton()
    master["system"]["name"] = f"{system.get('name', 'td')}_master"
    sub_pl = {n: skeleton() for n in subs_buses}
    for n, pl in sub_pl.items():
        pl["system"]["name"] = n
        mo = pl["options"]["model_options"]
        for k in ("ac_check", "ldf_ac_check", "ac_check_lindistflow"):
            mo.pop(k, None)
    mo_m = master["options"]["model_options"]
    for k in ("ac_check", "ldf_ac_check", "ac_check_lindistflow", "ldf_radiality"):
        mo_m.pop(k, None)
    # cuts are built from the written head flows and duals: a cut slope
    # at the recourse price (1e7 $/MW per block) turns float32 output
    # rounding (6e-8 relative) into tens of $ of cut error
    for pl in (master, *sub_pl.values()):
        pl["options"]["output_precision"] = "full"

    def put(pl: dict[str, Any], key: str, el: dict[str, Any]) -> None:
        pl["system"].setdefault(key, []).append(copy.deepcopy(el))

    # buses
    sub_ports: dict[str, list[str]] = {
        n: sorted({p for p, d in boundary if zone[d] == n}) for n in subs_buses
    }
    for b in system["bus_array"]:
        name = str(b["name"])
        z = zone[name]
        if z:
            put(sub_pl[z], "bus_array", b)
        else:
            put(master, "bus_array", b)
            for n, sports in sub_ports.items():
                if name in sports:
                    put(sub_pl[n], "bus_array", b)
                    hb = sub_pl[n]["system"]["bus_array"][-1]
                    hb["network_model"] = "dc"
                    hb["reference_theta"] = 0.0
    if not any("reference_theta" in b for b in master["system"]["bus_array"]):
        master["system"]["bus_array"][0]["reference_theta"] = 0.0
    # lines
    cands: dict[str, list[Candidate]] = {n: [] for n in subs_buses}
    elem_zone: dict[tuple[str, str], str] = {}
    for ln in lines:
        a, b = _bus_name(ln["bus_a"], by_uid), _bus_name(ln["bus_b"], by_uid)
        z = zone[b] if zone[a] == "" else zone[a]
        elem_zone[("line", str(ln["name"]))] = z
        put(master if not z else sub_pl[z], "line_array", ln)
        c = candidate_of("line", ln)
        if z and c:
            cands[z].append(c)
    # bus elements
    for key in BUS_ARRAYS:
        kind = key.removesuffix("_array")
        for el in system.get(key, []):
            z = zone[_bus_name(el["bus"], by_uid)]
            elem_zone[(kind, str(el["name"]))] = z
            put(master if not z else sub_pl[z], key, el)
            c = candidate_of(kind, el)
            if z and c:
                if kind != "generator":
                    raise ValueError(f"expandable {kind} '{el['name']}' unsupported")
                cands[z].append(c)
    for key, (ref, arr) in PROFILE_ARRAYS.items():
        names = {str(e["name"]): e for e in system.get(arr, [])}
        by_uid_el = {int(e["uid"]): str(e["name"]) for e in system.get(arr, [])}
        kind = arr.removesuffix("_array")
        for el in system.get(key, []):
            r = el[ref]
            nm = by_uid_el[r] if isinstance(r, int) else str(r)
            if nm not in names:
                raise KeyError(f"{key}: unknown {ref} '{nm}'")
            z = elem_zone[(kind, nm)]
            put(master if not z else sub_pl[z], key, el)
    for key, arr in system.items():
        if not isinstance(arr, list) or not arr:
            continue
        known = (
            {"bus_array", "line_array", "user_constraint_array"}
            | set(BUS_ARRAYS)
            | set(PROFILE_ARRAYS)
        )
        if key not in known:
            raise ValueError(f"system.{key} is not supported by the T&D split")

    # user constraints
    budget_rows: list[str] = []
    resources: dict[str, list[str]] = {n: [] for n in subs_buses}
    for uc in system.get("user_constraint_array", []):
        refs = set(_REF.findall(str(uc.get("expression", ""))))
        zones = {elem_zone.get(r, "?") for r in refs}
        if "?" in zones:
            raise ValueError(
                f"user constraint '{uc['name']}' references unknown elements"
            )
        if len(zones) <= 1:
            z = next(iter(zones), "")
            put(master if not z else sub_pl[z], "user_constraint_array", uc)
            continue
        parsed = _parse_uc(uc)
        if parsed is None or parsed.sense != "<=":
            raise ValueError(
                f"user constraint '{uc['name']}' couples zones and is not a "
                "'c * kind(name).attr + ... <= rhs' row"
            )
        master_terms = []
        for coef, kind, nm, attr in parsed.terms:
            z = elem_zone[(kind, nm)]
            if not z:
                master_terms.append(f"{_num(coef)} * {kind}('{nm}').{attr}")
            elif opt.d_invest == "master":
                c = next(c for c in cands[z] if c.kind == kind and c.name == nm)
                if attr != "capainst":
                    raise ValueError(f"'{uc['name']}': only capainst terms move")
                master_terms.append(
                    f"{_num(coef * c.expcap)} * decision_variable('{c.dv}').value"
                )
        if opt.d_invest == "sub":
            for z in sorted({elem_zone[(k, n)] for _, k, n, _ in parsed.terms} - {""}):
                res = resource_name(z, str(uc["name"]))
                resources[z].append(str(uc["name"]))
                master_terms.append(f"decision_variable('{res}').value")
                dvs = master["system"].setdefault("decision_variable_array", [])
                dvs.append(
                    {
                        "uid": _next_uid(dvs),
                        "name": res,
                        "scope": "phase",
                        "lower_bound": 0.0,
                        "upper_bound": parsed.rhs,
                        "cost": 0.0,
                    }
                )
                sub_terms = [
                    f"{_num(coef)} * {kind}('{nm}').{attr}"
                    for coef, kind, nm, attr in parsed.terms
                    if elem_zone[(kind, nm)] == z
                ]
                sucs = sub_pl[z]["system"].setdefault("user_constraint_array", [])
                dur1 = float(
                    planning["simulation"]["block_array"][0].get("duration", 1.0)
                )
                sucs.append(
                    {
                        "uid": _next_uid(sucs),
                        "name": str(uc["name"]),
                        "constraint_type": "raw",
                        # soft rows are weighted by the block duration
                        "penalty": opt.budget_penalty / dur1,
                        "expression": " + ".join(sub_terms)
                        + f" <= {parsed.rhs:.6f}{parsed.tail}",
                    }
                )
        new = copy.deepcopy(uc)
        new["expression"] = (
            " + ".join(master_terms) + f" <= {parsed.rhs:.6f}{parsed.tail}"
        )
        put(master, "user_constraint_array", new)
        budget_rows.append(str(uc["name"]))

    subs = [
        Sub(
            name=n,
            ports=[Port(p) for p in sub_ports[n]],
            planning=sub_pl[n],
            candidates=cands[n],
            resources=resources[n],
            buses=members,
        )
        for n, members in subs_buses.items()
    ]
    out = Split(
        master=master,
        subs=subs,
        nblocks=nb,
        weights=weights,
        groups=sgroups,
        years=years,
        master_budget_rows=budget_rows,
    )
    if opt.d_invest == "master":
        _move_candidates(out)
    elif len(sgroups) > 1:
        if any(s.candidates or s.resources for s in subs):
            raise ValueError(
                "scenario multicut needs subproblems without here-and-now "
                "decisions: use d_invest = 'master' (the investments then "
                "are master columns) or no scenario_blocks"
            )
    _add_head_elements(out, opt)
    return out


def resource_name(sub: str, row: str) -> str:
    """Master column of the distribution share of coupling row *row*."""
    return f"B_{sub}_{row}"


def alpha_name(sub: str, group: int, ngroups: int) -> str:
    """Value-function column of *sub* (and scenario group)."""
    return f"alpha_{sub}" if ngroups == 1 else f"alpha_{sub}_g{group + 1}"


def _move_candidates(sp: Split) -> None:
    """``d_invest = "master"``: candidate copies in the master, zero
    capacity cost in the subproblems (their capacity is pinned)."""
    dvs = sp.master["system"].setdefault("decision_variable_array", [])
    for s in sp.subs:
        for c in s.candidates:
            dv: dict[str, Any] = {
                "uid": _next_uid(dvs),
                "name": c.dv,
                "scope": "phase",
                "lower_bound": 0.0,
                "upper_bound": c.expmod,
                "cost": c.annual_capcost * c.expcap * sp.years,
            }
            if c.integer:
                dv["integer"] = True
            dvs.append(dv)
            arr = s.planning["system"][KIND_ARRAY[c.kind]]
            el = next(e for e in arr if str(e["name"]) == c.name)
            el["annual_capcost"] = 0.0


def _add_head_elements(sp: Split, opt: TdOptions) -> None:
    """Master head-flow columns and alpha; subproblem port elements."""
    msys = sp.master["system"]
    gens = msys.setdefault("generator_array", [])
    dems = msys.setdefault("demand_array", [])
    dvs = msys.setdefault("decision_variable_array", [])
    fail = float(sp.master["options"]["model_options"].get("demand_fail_cost", 1000.0))
    spill = opt.spill_cost if opt.spill_cost is not None else fail
    deficit = opt.deficit_cost if opt.deficit_cost is not None else fail
    for s in sp.subs:
        for port in s.ports:
            dems.append(
                {
                    "uid": _next_uid(dems),
                    "name": port.imp(s.name),
                    "bus": port.bus,
                    "lmax": BIG,
                    "sink_price": 0.0,
                }
            )
            if opt.signed_head:
                gens.append(
                    {
                        "uid": _next_uid(gens),
                        "name": port.exp(s.name),
                        "bus": port.bus,
                        "pmin": 0.0,
                        "pmax": BIG,
                        "gcost": 0.0,
                    }
                )
            ssys = s.planning["system"]
            sg = ssys.setdefault("generator_array", [])
            sd = ssys.setdefault("demand_array", [])
            for name, cost in ((IMP, 0.0), (DEF, deficit)):
                sg.append(
                    {
                        "uid": _next_uid(sg),
                        "name": f"{name}_{port.bus}",
                        "bus": port.bus,
                        "pmin": 0.0,
                        "pmax": BIG if name == DEF else 0.0,
                        "gcost": cost,
                    }
                )
            for name, price in ((EXP, 0.0), (SPILL, -spill)):
                sd.append(
                    {
                        "uid": _next_uid(sd),
                        "name": f"{name}_{port.bus}",
                        "bus": port.bus,
                        "lmin": 0.0,
                        "lmax": BIG if name == SPILL else 0.0,
                        "sink_price": price,
                    }
                )
        for g in range(len(sp.groups)):
            dvs.append(
                {
                    "uid": _next_uid(dvs),
                    "name": alpha_name(s.name, g, len(sp.groups)),
                    "scope": "phase",
                    "lower_bound": 0.0,
                    "cost": 1.0,
                }
            )


# ── subproblem variants ─────────────────────────────────────────────────


def _slice(value: Any, idx: list[int], nb: int) -> Any:
    """Restrict a ``[stage][block]`` (or ``[scenario][stage][block]``)
    schedule with one stage (and scenario) to the blocks *idx*."""
    if (
        isinstance(value, list)
        and len(value) == 1
        and isinstance(value[0], list)
        and len(value[0]) == nb
        and not isinstance(value[0][0], list)
    ):
        return [[value[0][i] for i in idx]]
    if (
        isinstance(value, list)
        and len(value) == 1
        and isinstance(value[0], list)
        and len(value[0]) == 1
        and isinstance(value[0][0], list)
    ):
        return [_slice(value[0], idx, nb)]
    if isinstance(value, list):
        raise ValueError("scenario groups need single-stage [[...]] schedules")
    if isinstance(value, str):
        raise ValueError("scenario groups need inline schedules (no input files)")
    return value


def slice_blocks(planning: dict[str, Any], idx: list[int]) -> dict[str, Any]:
    """Copy of a single-stage planning restricted to the blocks *idx*."""
    sim = planning["simulation"]
    if len(sim["stage_array"]) != 1:
        raise ValueError("scenario groups need a single-stage planning")
    nb = len(sim["block_array"])
    pl = copy.deepcopy(planning)
    if idx == list(range(nb)):
        return pl
    blocks = [copy.deepcopy(sim["block_array"][i]) for i in idx]
    for k, b in enumerate(blocks):
        b["uid"] = k + 1
    pl["simulation"]["block_array"] = blocks
    pl["simulation"]["stage_array"][0]["first_block"] = 0
    pl["simulation"]["stage_array"][0]["count_block"] = len(blocks)
    for arr in pl["system"].values():
        if not isinstance(arr, list):
            continue
        for el in arr:
            for k, v in list(el.items()):
                if k in ("uid", "name") or not isinstance(v, list):
                    continue
                el[k] = _slice(v, idx, nb)
    return pl


def pin_sub(  # pylint: disable=too-many-arguments
    sp: Split,
    sub: Sub,
    p_hat: dict[str, list[float]],
    *,
    group: int = 0,
    resources: dict[str, float] | None = None,
    x_hat: dict[str, float] | None = None,
) -> dict[str, Any]:
    """The subproblem of *sub* with its head flows pinned at *p_hat*
    (blocks of scenario group *group*), its budget shares at
    *resources* and (``d_invest = "master"``) its candidates at *x_hat*
    modules."""
    idx = sp.groups[group]
    pl = slice_blocks(sub.planning, idx)
    ssys = pl["system"]
    for port in sub.ports:
        p = [float(p_hat[port.bus][i]) for i in idx]
        g = next(e for e in ssys["generator_array"] if e["name"] == f"{IMP}_{port.bus}")
        imp = [max(v, 0.0) for v in p]
        g["pmin"] = stage_rows(pl, imp)
        g["pmax"] = stage_rows(pl, imp)
        d = next(e for e in ssys["demand_array"] if e["name"] == f"{EXP}_{port.bus}")
        exp = [max(-v, 0.0) for v in p]
        d["lmin"] = stage_rows(pl, exp)
        d["lmax"] = stage_rows(pl, exp)
    ucs = ssys.setdefault("user_constraint_array", [])
    for row in sub.resources:
        uc = next(u for u in ucs if u["name"] == row)
        val = float((resources or {})[resource_name(sub.name, row)])
        uc["expression"] = re.sub(
            r"<=\s*[0-9.eE+-]+", f"<= {val:.6f}", str(uc["expression"]), count=1
        )
    if x_hat is not None:
        add_pins(pl, sub, x_hat)
    return pl


def add_pins(pl: dict[str, Any], sub: Sub, x_hat: dict[str, float]) -> None:
    """Pin every candidate of *sub* at *x_hat* modules (raw rows)."""
    ucs = pl["system"].setdefault("user_constraint_array", [])
    for c in sub.candidates:
        # the master's integer tolerance leaves e.g. -1e-6 modules: snap
        m = min(max(float(x_hat[c.dv]), 0.0), c.expmod)
        if c.integer:
            m = float(round(m))
        ucs.append(
            {
                "uid": _next_uid(ucs),
                "name": pin_row(c),
                "constraint_type": "raw",
                "expression": f"{c.kind}('{c.name}').capainst = "
                f"{m * c.expcap:.9f}, for(stage = 1, block = 1)",
            }
        )


def pin_row(c: Candidate) -> str:
    """Name of the subproblem row pinning the capacity of *c*."""
    return f"pin_{c.kind}_{c.name}"


def priced_sub(
    sp: Split,
    sub: Sub,
    prices: dict[str, list[float]],
    *,
    group: int = 0,
    resource_prices: dict[str, float] | None = None,
    x_hat: dict[str, float] | None = None,
) -> dict[str, Any]:
    """The subproblem (blocks of scenario group *group*) with free head
    flows priced at *prices* [$/MWh, all blocks]
    (imports bought, exports sold) and its budget shares free, priced at
    *resource_prices* [$ per unit]: the inner problem of the Lagrangian
    dual / strengthened cut.  No recourse elements are needed."""
    idx = sp.groups[group]
    pl = slice_blocks(sub.planning, idx)
    ssys = pl["system"]
    for port in sub.ports:
        pr = stage_rows(pl, [float(prices[port.bus][i]) for i in idx])
        g = next(e for e in ssys["generator_array"] if e["name"] == f"{IMP}_{port.bus}")
        g["pmin"] = 0.0
        g["pmax"] = BIG
        g["gcost"] = pr
        d = next(e for e in ssys["demand_array"] if e["name"] == f"{EXP}_{port.bus}")
        d["lmin"] = 0.0
        d["lmax"] = BIG
        d["sink_price"] = pr
        for arr, nm in (("generator_array", DEF), ("demand_array", SPILL)):
            ssys[arr] = [e for e in ssys[arr] if e["name"] != f"{nm}_{port.bus}"]
    if sub.resources:
        dvs = ssys.setdefault("decision_variable_array", [])
        ucs = ssys.setdefault("user_constraint_array", [])
        for row in sub.resources:
            rname = resource_name(sub.name, row)
            dvs.append(
                {
                    "uid": _next_uid(dvs),
                    "name": rname,
                    "scope": "phase",
                    "lower_bound": 0.0,
                    "cost": float((resource_prices or {}).get(rname, 0.0)),
                }
            )
            uc = next(u for u in ucs if u["name"] == row)
            uc["expression"] = re.sub(
                r"<=\s*[0-9.eE+-]+",
                f"- decision_variable('{rname}').value <= 0",
                str(uc["expression"]),
                count=1,
            )
    if x_hat is not None:
        add_pins(pl, sub, x_hat)
    return pl


# ── master ──────────────────────────────────────────────────────────────


def build_master(
    sp: Split,
    opt: TdOptions,
    cuts: dict[tuple[str, int], list[Cut]],
    *,
    box: dict[str, tuple[list[float], list[float]]] | None = None,
) -> dict[str, Any]:
    """The master planning with *cuts* (``(sub, group) -> cuts``) and an
    optional trust-region *box* ``port key -> (lo, hi)`` on the head
    flows (key ``<sub>/<bus>``)."""
    pl = copy.deepcopy(sp.master)
    msys = pl["system"]
    gens = {e["name"]: e for e in msys.get("generator_array", [])}
    dems = {e["name"]: e for e in msys.get("demand_array", [])}
    if box:
        for s in sp.subs:
            for port in s.ports:
                lo, hi = box[f"{s.name}/{port.bus}"]
                d = dems[port.imp(s.name)]
                d["lmin"] = stage_rows(pl, [max(v, 0.0) for v in lo])
                d["lmax"] = stage_rows(pl, [max(v, 0.0) for v in hi])
                if opt.signed_head:
                    g = gens[port.exp(s.name)]
                    g["pmin"] = stage_rows(pl, [max(-v, 0.0) for v in hi])
                    g["pmax"] = stage_rows(pl, [max(-v, 0.0) for v in lo])
    ucs = msys.setdefault("user_constraint_array", [])
    dvs = msys.setdefault("decision_variable_array", [])
    ng = len(sp.groups)
    if opt.d_invest == "master":
        for s in sp.subs:
            for row in radial_rows(s):
                row["uid"] = _next_uid(ucs)
                ucs.append(row)
    for s in sp.subs:
        for g in range(ng):
            alpha = alpha_name(s.name, g, ng)
            for k, cut in enumerate(cuts.get((s.name, g), [])):
                tag = f"{alpha}_k{k + 1}"
                if opt.cut_form == "compact":
                    ucs.append(_compact_cut(pl, s, alpha, tag, cut, opt))
                else:
                    _accumulator_cut(pl, s, alpha, tag, cut, opt, ucs, dvs)
    return pl


def _resource_terms(cut: Cut) -> str:
    return "".join(
        f" - {_num(r)} * decision_variable('{k}').value"
        for k, r in cut.rslope.items()
        if abs(r) > 0.0
    )


def _compact_cut(  # pylint: disable=too-many-arguments
    pl: dict[str, Any], s: Sub, alpha: str, tag: str, cut: Cut, opt: TdOptions
) -> dict[str, Any]:
    """One stage-scope row: per-block coefficient profiles in a sum."""
    if len(pl["simulation"]["stage_array"]) != 1:
        raise ValueError("cut_form = 'compact' needs a single-stage planning")
    expr = f"decision_variable('{alpha}').value"
    for port in s.ports:
        sl = cut.slope.get(port.bus)
        if sl is None or not any(abs(v) > 0.0 for v in sl):
            continue
        prof = "[" + ", ".join(_num(-v) for v in sl) + "]"
        neg = "[" + ", ".join(_num(v) for v in sl) + "]"
        expr += f" + sum{{b in stage}} {prof} * demand('{port.imp(s.name)}').load"
        if opt.signed_head:
            expr += (
                f" + sum{{b in stage}} {neg} * generator('{port.exp(s.name)}')"
                ".generation"
            )
    expr += _resource_terms(cut)
    return {
        "uid": _next_uid(pl["system"]["user_constraint_array"]),
        "name": tag,
        "constraint_type": "raw",
        "scope": "stage",
        "expression": f"{expr} >= {cut.rhs():.9f}",
    }


def _accumulator_cut(  # pylint: disable=too-many-arguments,too-many-positional-arguments
    pl: dict[str, Any],
    s: Sub,
    alpha: str,
    tag: str,
    cut: Cut,
    opt: TdOptions,
    ucs: list[dict[str, Any]],
    dvs: list[dict[str, Any]],
) -> None:
    """The per-block running-sum form (one row per block)."""
    blocks = pl["simulation"]["block_array"]
    acc = f"acc_{tag}"
    dvs.append(
        {
            "uid": _next_uid(dvs),
            "name": acc,
            "lower_bound": -1e12,
            "upper_bound": 1e12,
            "link": True,
            "block_state": True,
            "initial_value": 0.0,
        }
    )
    ref = f"decision_variable('{acc}').value"
    for t, blk in enumerate(blocks):
        terms = f"{ref} - prev({ref})"
        for port in s.ports:
            sl = cut.slope.get(port.bus, [0.0] * len(blocks))[t]
            if abs(sl) > 0.0:
                terms += f" - {_num(sl)} * demand('{port.imp(s.name)}').load"
                if opt.signed_head:
                    terms += (
                        f" + {_num(sl)} * generator('{port.exp(s.name)}').generation"
                    )
        ucs.append(
            {
                "uid": _next_uid(ucs),
                "name": f"{tag}_b{blk['uid']}",
                "constraint_type": "raw",
                "expression": f"{terms} = 0, for(block = {blk['uid']})",
            }
        )
    expr = f"decision_variable('{alpha}').value - {ref}" + _resource_terms(cut)
    ucs.append(
        {
            "uid": _next_uid(ucs),
            "name": tag,
            "constraint_type": "raw",
            "expression": f"{expr} >= {cut.rhs():.9f}, for(block = {blocks[-1]['uid']})",
        }
    )


def nogood_row(sub: Sub, x_hat: dict[str, float], k: int) -> dict[str, Any]:
    """Feasibility cut excluding the binary line plan *x_hat* of *sub*
    (radiality depends on the lines only: other candidates, e.g. DG
    generators, stay free)."""
    terms = []
    ones = 0
    lines = [c for c in sub.candidates if c.kind == "line"]
    for c in lines:
        if not (c.integer and c.expmod == 1.0):
            raise ValueError("a no-good cut needs binary candidates")
        if x_hat[c.dv] > 0.5:
            terms.append(f"- decision_variable('{c.dv}').value")
            ones += 1
        else:
            terms.append(f"+ decision_variable('{c.dv}').value")
    expr = " ".join(terms).lstrip("+ ")
    return {
        "uid": 0,
        "name": f"nogood_{sub.name}_{k}",
        "constraint_type": "raw",
        "expression": f"{expr} >= {1 - ones}, for(stage = 1, block = 1)",
    }


# ── topology checks ─────────────────────────────────────────────────────


def has_radiality(sub: Sub) -> bool:
    """Whether *sub* carries the ``ldf_radiality`` constraints."""
    mo = sub.planning.get("options", {}).get("model_options", {})
    return bool(mo.get("ldf_radiality", False))


def _is_candidate(ln: dict[str, Any]) -> bool:
    return bool(
        "expcap" in ln and "annual_capcost" in ln or ln.get("type") == "candidate"
    )


def radial_rows(sub: Sub) -> list[dict[str, Any]]:
    """Master rows implied by radiality for binary candidate copies
    (``d_invest = master``): the spanning-forest edge count
    ``sum x(new lines) = |buses| - |existing lines|`` (a replacement keeps
    the count) and ``sum x(incident) >= 1`` at every bus no existing line
    reaches.  Necessary conditions only; the no-good cuts close the rest."""
    if not has_radiality(sub) or not sub.candidates:
        return []
    lines = [c for c in sub.candidates if c.kind == "line"]
    if not lines or not all(c.integer and c.expmod == 1.0 for c in lines):
        return []  # DG and other non-line candidates do not change topology
    system = sub.planning["system"]
    by_uid = {int(b["uid"]): str(b["name"]) for b in system["bus_array"]}
    dv = {c.name: c.dv for c in sub.candidates if c.kind == "line"}
    existing = 0
    reached: set[str] = set()
    new: list[tuple[str, str, str]] = []
    for ln in system.get("line_array", []):
        a, b = _bus_name(ln["bus_a"], by_uid), _bus_name(ln["bus_b"], by_uid)
        name = str(ln["name"])
        if not _is_candidate(ln):
            existing += 1
            reached |= {a, b}
        elif not ln.get("replaces") and name in dv:
            new.append((dv[name], a, b))
    if not new:
        return []
    rows = []
    terms = " + ".join(f"decision_variable('{d}').value" for d, _, _ in new)
    rows.append(
        {
            "uid": 0,
            "name": f"radial_count_{sub.name}",
            "constraint_type": "raw",
            "expression": (
                f"{terms} = {len(sub.buses) - existing}, for(stage = 1, block = 1)"
            ),
        }
    )
    for bus in sub.buses:
        if bus in reached:
            continue
        inc = [d for d, a, b in new if bus in (a, b)]
        if inc:
            rows.append(
                {
                    "uid": 0,
                    "name": f"radial_reach_{sub.name}_{bus}",
                    "constraint_type": "raw",
                    "expression": " + ".join(
                        f"decision_variable('{d}').value" for d in inc
                    )
                    + " >= 1, for(stage = 1, block = 1)",
                }
            )
    return rows


def radial_plan(sp: Split, sub: Sub, built: dict[str, float]) -> bool:
    """Whether the in-service network of *sub* under the plan *built*
    (candidate name -> modules) is a spanning forest with one port per
    tree (the ``ldf_radiality`` condition)."""
    system = sub.planning["system"]
    lines = system.get("line_array", [])
    replaced = {
        str(ln["replaces"])
        for ln in lines
        if ln.get("replaces") and built.get(str(ln["name"]), 0.0) > 0.5
    }
    by_uid = {int(b["uid"]): str(b["name"]) for b in system["bus_array"]}
    edges: set[frozenset[str]] = set()
    for ln in lines:
        name = str(ln["name"])
        if _is_candidate(ln) and built.get(name, 0.0) <= 0.5:
            continue
        if name in replaced:
            continue
        a, b = _bus_name(ln["bus_a"], by_uid), _bus_name(ln["bus_b"], by_uid)
        edges.add(frozenset((a, b)))
    ports = {p.bus for p in sub.ports}
    uf = _UF()
    for b in list(sub.buses) + list(ports):
        uf.find(b)
    for e in edges:
        a, b = tuple(e)
        if uf.find(a) == uf.find(b):
            return False  # a cycle
        uf.union(a, b)
    roots: dict[str, int] = {}
    for p in ports:
        roots[uf.find(p)] = roots.get(uf.find(p), 0) + 1
    if any(v > 1 for v in roots.values()):
        return False
    return all(uf.find(b) in roots for b in sub.buses)


def size_of(planning: dict[str, Any]) -> dict[str, int]:
    """Element counts of a planning (master size report)."""
    sysd = planning["system"]
    ucs = sysd.get("user_constraint_array", [])
    return {
        "user_constraints": len(ucs),
        "decision_variables": len(sysd.get("decision_variable_array", [])),
        "expression_chars": sum(len(str(u.get("expression", ""))) for u in ucs),
    }


def isclose(a: float, b: float, rel: float) -> bool:
    """Relative closeness with an absolute floor of 1e-6."""
    return math.isclose(a, b, rel_tol=rel, abs_tol=1e-6)
