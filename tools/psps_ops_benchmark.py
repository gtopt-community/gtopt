#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Optimal power shutoff (PSPS) benchmark: Rhodes-Ntaimo-Roald OPS in gtopt.

Source: N. Rhodes, L. Ntaimo, L. Roald, "Balancing Wildfire Risk and Power
Outages Through Optimized Power Shut-Offs", IEEE TPWRS 36(4), 2021, DOI
10.1109/TPWRS.2020.3046796 (preprint arXiv:2004.07156).  The authors'
reference implementation and test networks are
https://github.com/WISPO-POP/PowerModelsWildfire.jl (MIT-style licence;
case5 / case14 base networks from PGLib-OPF, CC BY 4.0; RTS-GMLC from
NREL), fetched at a pinned commit, never vendored.

The OPS problem (``build_ops`` in ``src/prob/ops.jl``, DC power flow)

    max (1-α) Σ_d x_d w_d D_d  −  α [ Σ_l R_l z_l + Σ_g R_g z_g
                                     + Σ_i R_i z_i + Σ_d R_d x_d ] + const
    z_i ≥ z_l, z_g, x_d   for every line / generator / load at bus i
    z_g P_min ≤ p_g ≤ z_g P_max;  |f_l| ≤ T_l z_l;  KVL big-M on z_l

(D_d in per unit of baseMVA, x_d ∈ [0, 1], z binary) is mapped onto gtopt
term by term, divided by α and priced at ``K`` $ per unit of risk:

  line     ``LineCommitment`` with ``status_cost = K·R_l`` ($/h while closed)
  gen      ``Commitment`` with ``noload_cost = K·R_g``, ``pmin`` = P_min
  bus      integer ``DecisionVariable`` ``zb<i>`` (cost ``K·R_i``, power
           cost type) and ``UserConstraint`` rows z_l, z_g ≤ z_i,
           load_d ≤ D_d·z_i
  load     ``Demand.fcost = K·((1-α)/α·w/baseMVA − R_d/D_d)``: the value of a
           served MWh net of the load's own risk; a non-positive value
           means the load is never served (``lmax = 0``)

PowerModels' DC model uses ``b = −x/(r²+x²)`` and ignores taps / shifts, so
each line gets the reactance ``(r²+x²)/x``.  Generation is free (OPS has no
energy cost).  Components without risk data default to ``power_risk =
base_risk = 0.1`` exactly as ``build_ops`` does.

Reference values: the PowerModelsWildfire test suite (``test/ops.jl``)
asserts the DC OPS optimum of three networks -- total risk
(``calc_total_risk``, which counts every bus as energised) and served load
(``calc_load``, per unit) plus the branch statuses.  ``RTS_GMLC_risk`` has
no published optimum for its public risk data (the paper's Table I was
computed on a different risk scale), so it is solved and reported only.

Golden comparison (``--golden``): ``tools/psps_ops_golden.jl`` runs the
reference implementation itself on every test network (RTS-GMLC
included) and dumps the risk, ``calc_load``, served MW and the per-load /
generator / bus / branch statuses; ``--golden psps_ops_golden.json``
compares all of them, at the cases' own risk weights or at ``--alpha``.
Statuses of elements whose risk is zero are not compared (their value is
an alternative optimum unless it changes the served load).

Usage::

    python tools/psps_ops_benchmark.py --case case5_risk_sys2 --out c.json
    python tools/psps_ops_benchmark.py --case all --gtopt build/standalone/gtopt \\
        --work-dir /tmp/psps --check
    python tools/psps_ops_benchmark.py --case RTS_GMLC_risk --alpha 0.01 0.15 \\
        --gtopt build/standalone/gtopt --work-dir /tmp/psps
    python tools/psps_ops_benchmark.py --case all --gtopt build/standalone/gtopt \\
        --work-dir /tmp/psps --golden psps_ops_golden.json
"""

from __future__ import annotations

import argparse
import csv
import json
import re
import subprocess
import sys
import urllib.request
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

PINNED_SHA = "b6ea428f61220ade7677122e5247e2ffd1d950df"
REPO_URL = "https://raw.githubusercontent.com/WISPO-POP/PowerModelsWildfire.jl"
DATA_URL = f"{REPO_URL}/{PINNED_SHA}/test/networks/{{name}}.m"
DEFAULT_RISK = 0.1  # build_ops default power_risk / base_risk
DEFAULT_ALPHA = 0.5  # build_ops default risk_weight
RISK_PRICE = 1000.0  # K: $ per unit of wildfire risk (per hour)

CASES = ("case5_risk_sys1", "case5_risk_sys2", "case14_risk", "RTS_GMLC_risk")


@dataclass(frozen=True)
class Reference:
    """OPS optimum asserted by PowerModelsWildfire ``test/ops.jl``."""

    total_risk: float
    load_pu: float
    branch_status: dict[int, int] = field(default_factory=dict)


REFERENCE = {
    "case5_risk_sys1": Reference(24.6, 10.0, dict.fromkeys(range(1, 7), 0)),
    "case5_risk_sys2": Reference(24.5, 7.0, {1: 0, 2: 0, 3: 0, 4: 0, 5: 1, 6: 0}),
    # case14: 0.59 pu served at bus 3 (x = 0.626); the published 0.369533
    # is calc_load after update_data!, i.e. Σ x²·pd = 0.59 · 0.626.
    "case14_risk": Reference(
        38.16263269, 0.369533, {**dict.fromkeys(range(1, 21), 0), 3: 1}
    ),
}

_BUS_COLS = ("bus_i", "type", "pd", "qd")
_GEN_COLS = ("bus", "pg", "qg", "qmax", "qmin", "vg", "mbase", "status", "pmax", "pmin")
_BRANCH_COLS = (
    "fbus",
    "tbus",
    "r",
    "x",
    "b",
    "rate_a",
    "rate_b",
    "rate_c",
    "ratio",
    "angle",
    "status",
)


@dataclass
class Network:
    """The DC-relevant part of a PowerModelsWildfire MATPOWER case."""

    base_mva: float
    risk_weight: float | None
    buses: list[dict[str, float]]
    gens: list[dict[str, float]]
    branches: list[dict[str, float]]


def _strip(line: str) -> str:
    return line.split("%", 1)[0].strip().rstrip(";").strip()


def _matrix(text: str, name: str) -> list[list[float]] | None:
    m = re.search(
        r"^\s*mpc\." + re.escape(name) + r"\s*=\s*\[(.*?)^\s*\]",
        text,
        re.DOTALL | re.MULTILINE,
    )
    if m is None:
        return None
    rows = []
    for raw in m.group(1).splitlines():
        line = _strip(raw)
        if line:
            rows.append([float(v) for v in line.split()])
    return rows


def _scalar(text: str, name: str) -> float | None:
    m = re.search(
        r"^\s*mpc\." + re.escape(name) + r"\s*=\s*([-+0-9.eE]+)", text, re.MULTILINE
    )
    return float(m.group(1)) if m else None


def _with_risk(
    rows: list[list[float]], cols: tuple[str, ...], risk: list[list[float]] | None
) -> list[dict[str, float]]:
    if risk is not None and len(risk) != len(rows):
        raise ValueError(f"risk table has {len(risk)} rows, expected {len(rows)}")
    out = []
    for i, row in enumerate(rows):
        rec = dict(zip(cols, row))
        if risk is not None:
            rec["power_risk"], rec["base_risk"] = risk[i][0], risk[i][1]
        else:
            rec["power_risk"] = rec["base_risk"] = DEFAULT_RISK
        out.append(rec)
    return out


def parse_matpower(text: str) -> Network:
    """Parse the bus / gen / branch matrices and their ``*_risk`` tables."""
    bus = _matrix(text, "bus")
    gen = _matrix(text, "gen")
    branch = _matrix(text, "branch")
    if bus is None or gen is None or branch is None:
        raise ValueError("mpc.bus / mpc.gen / mpc.branch missing")
    return Network(
        base_mva=_scalar(text, "baseMVA") or 100.0,
        risk_weight=_scalar(text, "risk_weight"),
        buses=_with_risk(bus, _BUS_COLS, _matrix(text, "bus_risk")),
        gens=_with_risk(gen, _GEN_COLS, _matrix(text, "gen_risk")),
        branches=_with_risk(branch, _BRANCH_COLS, _matrix(text, "branch_risk")),
    )


def active_elements(net: Network) -> tuple[list[int], list[int], list[int]]:
    """1-based indices of the in-service buses, generators and branches."""
    buses = [i + 1 for i, b in enumerate(net.buses) if int(b["type"]) != 4]
    alive = {int(net.buses[i - 1]["bus_i"]) for i in buses}
    gens = [
        k + 1
        for k, g in enumerate(net.gens)
        if g["status"] > 0 and int(g["bus"]) in alive
    ]
    branches = [
        k + 1
        for k, br in enumerate(net.branches)
        if br["status"] > 0 and int(br["fbus"]) in alive and int(br["tbus"]) in alive
    ]
    return buses, gens, branches


def loads(net: Network) -> list[dict[str, float]]:
    """PowerModels loads: one per in-service bus with ``pd`` or ``qd`` != 0."""
    out = []
    for b in net.buses:
        if int(b["type"]) == 4 or not (b["pd"] or b["qd"]):
            continue
        out.append(
            {
                "bus": int(b["bus_i"]),
                "pd": b["pd"],
                "power_risk": DEFAULT_RISK,
                "base_risk": DEFAULT_RISK,
            }
        )
    return out


def dc_reactance(r: float, x: float) -> float:
    """Reactance whose ``1/x`` equals PowerModels' DC susceptance ``x/(r²+x²)``."""
    if not x:
        raise ValueError("zero-reactance branch")
    return (r * r + x * x) / x


def to_gtopt(  # pylint: disable=too-many-locals
    net: Network,
    alpha: float,
    *,
    name: str = "ops",
    kirchhoff_mode: str = "node_angle",
    risk_price: float = RISK_PRICE,
) -> dict[str, Any]:
    """gtopt planning JSON of the DC OPS problem at risk weight ``alpha``."""
    if not 0.0 < alpha < 1.0:
        raise ValueError(f"alpha must be in (0, 1), got {alpha}")
    load_value = (1.0 - alpha) / alpha / net.base_mva  # risk units per MWh
    bus_ids, gen_ids, br_ids = active_elements(net)
    bus_no = {i: int(net.buses[i - 1]["bus_i"]) for i in bus_ids}

    buses = [{"uid": bus_no[i], "name": f"b{bus_no[i]}"} for i in bus_ids]
    zb = [
        {
            "uid": bus_no[i],
            "name": f"zb{bus_no[i]}",
            "lower_bound": 0,
            "upper_bound": 1,
            "integer": True,
            "cost": risk_price * net.buses[i - 1]["power_risk"],
            "cost_type": "power",
        }
        for i in bus_ids
    ]
    constraints: list[dict[str, Any]] = []

    def link(uid_base: int, expr: str, tag: str) -> None:
        constraints.append(
            {"uid": uid_base + len(constraints), "name": tag, "expression": expr}
        )

    generators, commitments = [], []
    for k in gen_ids:
        g = net.gens[k - 1]
        pmax = max(g["pmax"], 0.0)
        generators.append(
            {
                "uid": k,
                "name": f"g{k}",
                "bus": int(g["bus"]),
                "gcost": 0.0,
                "pmin": 0.0,
                "pmax": pmax,
                "capacity": pmax,
            }
        )
        commitments.append(
            {
                "uid": k,
                "name": f"uc{k}",
                "generator": f"g{k}",
                "pmin": max(g["pmin"], 0.0),
                "noload_cost": risk_price * g["power_risk"],
                "relax": False,
            }
        )
        link(
            1,
            f"commitment('uc{k}').status <= "
            f"decision_variable('zb{int(g['bus'])}').value",
            f"zg{k}",
        )

    lines, line_commitments = [], []
    for k in br_ids:
        br = net.branches[k - 1]
        rate = br["rate_a"] if br["rate_a"] > 0 else 1.0e4
        lines.append(
            {
                "uid": k,
                "name": f"l{k}",
                "bus_a": int(br["fbus"]),
                "bus_b": int(br["tbus"]),
                "reactance": dc_reactance(br["r"], br["x"]) / net.base_mva,
                "tmax_ab": rate,
                "tmax_ba": rate,
            }
        )
        line_commitments.append(
            {
                "uid": k,
                "name": f"lc{k}",
                "line": f"l{k}",
                "status_cost": risk_price * br["power_risk"],
            }
        )
        for end in ("fbus", "tbus"):
            link(
                1,
                f"line_commitment('lc{k}').status <= "
                f"decision_variable('zb{int(br[end])}').value",
                f"zl{k}_{end[0]}",
            )

    demands = []
    for d in loads(net):
        fcost = (
            risk_price * (load_value - d["power_risk"] / d["pd"])
            if d["pd"] > 0
            else 0.0
        )
        served = d["pd"] if fcost > 0.0 else 0.0
        demands.append(
            {
                "uid": d["bus"],
                "name": f"d{d['bus']}",
                "bus": d["bus"],
                "lmax": served,
                "fcost": max(fcost, 0.0),
            }
        )
        if served > 0.0:
            link(
                1,
                f"demand('d{d['bus']}').load <= "
                f"{served:.10g} * decision_variable('zb{d['bus']}').value",
                f"zd{d['bus']}",
            )

    return {
        "options": {
            "annual_discount_rate": 0.0,
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": False,
                "use_kirchhoff": True,
                "kirchhoff_mode": kirchhoff_mode,
                "demand_fail_cost": 0.0,
                "scale_objective": 1000,
                "continuous_phases": "none",
            },
        },
        "simulation": {
            "block_array": [{"uid": 1, "duration": 1}],
            "stage_array": [
                {"uid": 1, "first_block": 0, "count_block": 1, "chronological": True}
            ],
            "scenario_array": [{"uid": 1}],
        },
        "system": {
            "name": name,
            "bus_array": buses,
            "generator_array": generators,
            "commitment_array": commitments,
            "demand_array": demands,
            "line_array": lines,
            "line_commitment_array": line_commitments,
            "decision_variable_array": zb,
            "user_constraint_array": constraints,
        },
    }


# ── Output reading ──────────────────────────────────────────────────────


def _read_values(path: Path) -> dict[int, float]:
    """``{uid: value}`` of a single-block gtopt CSV output (long format)."""
    with path.open(newline="") as fh:
        return {int(row["uid"]): float(row["value"]) for row in csv.DictReader(fh)}


def _find(out: Path, cls: str, stem: str) -> Path:
    """The ``<stem>.csv`` (or per-(scene, phase) ``<stem>_s0_p0.csv``) output."""
    for cand in (out / cls / f"{stem}.csv", out / cls / f"{stem}_s0_p0.csv"):
        if cand.exists():
            return cand
    raise FileNotFoundError(f"{cls}/{stem}.csv not found under {out}")


@dataclass
class Result:  # pylint: disable=too-many-instance-attributes
    """OPS solution metrics in PowerModelsWildfire units."""

    status: str
    total_risk: float
    load_pu: float
    branch_status: dict[int, int]
    line_risk: float
    lines_open: int
    #: What PowerModelsWildfire's ``calc_load`` returns after
    #: ``update_data!(case, solution)``: the solution overwrites each
    #: load's ``pd`` with the served power ``x·pd`` and its ``status``
    #: with ``x``, so ``Σ pd·status = Σ x²·pd``.  Equal to ``load_pu``
    #: when every load is all-or-nothing; the published ``test/ops.jl``
    #: assertions hold this quantity.
    calc_load_pu: float = 0.0
    served_mw: float = 0.0
    #: Served fraction x of each load, keyed by PowerModels load index.
    load_status: dict[int, float] = field(default_factory=dict)
    gen_status: dict[int, int] = field(default_factory=dict)
    #: Bus energisation z_i (``zb<i>`` decision variables), by bus number.
    bus_status: dict[int, int] = field(default_factory=dict)


def evaluate(net: Network, out: Path) -> Result:  # pylint: disable=too-many-locals
    """Risk / served load of a solved case, computed as ``calc_total_risk``.

    ``calc_total_risk`` reads the bus ``bus_type`` (never updated from the
    solution), so every in-service bus contributes its full risk.
    """
    with (out / "solution.csv").open(newline="") as fh:
        status = next(csv.DictReader(fh))["status_name"]
    bus_ids, gen_ids, br_ids = active_elements(net)
    u_line = _read_values(_find(out, "LineCommitment", "status_sol"))
    u_gen = _read_values(_find(out, "Commitment", "status_sol"))
    served = _read_values(_find(out, "Demand", "load_sol"))
    z_bus = _read_values(_find(out, "DecisionVariable", "value_sol"))

    risk = sum(
        net.buses[i - 1]["power_risk"] + net.buses[i - 1]["base_risk"] for i in bus_ids
    )
    gen_status = {}
    for k in gen_ids:
        g = net.gens[k - 1]
        gen_status[k] = round(u_gen.get(k, 0.0))
        risk += g["power_risk"] * gen_status[k] + g["base_risk"]
    line_risk = 0.0
    branch_status = {}
    for k in br_ids:
        br = net.branches[k - 1]
        z = round(u_line.get(k, 0.0))
        branch_status[k] = z
        line_risk += br["power_risk"] * z
        risk += br["power_risk"] * z + br["base_risk"]
    load_pu = 0.0
    calc_load_pu = 0.0
    load_status = {}
    for idx, d in enumerate(loads(net), start=1):
        x = served.get(int(d["bus"]), 0.0) / d["pd"] if d["pd"] > 0 else 0.0
        load_status[idx] = x
        risk += d["power_risk"] * x + d["base_risk"]
        load_pu += x * d["pd"] / net.base_mva
        calc_load_pu += x * x * d["pd"] / net.base_mva
    return Result(
        status=status,
        total_risk=risk,
        load_pu=load_pu,
        branch_status=branch_status,
        line_risk=line_risk,
        lines_open=sum(1 for z in branch_status.values() if not z),
        calc_load_pu=calc_load_pu,
        served_mw=load_pu * net.base_mva,
        load_status=load_status,
        gen_status=gen_status,
        bus_status={
            int(net.buses[i - 1]["bus_i"]): round(
                z_bus.get(int(net.buses[i - 1]["bus_i"]), 0.0)
            )
            for i in bus_ids
        },
    )


def check(
    result: Result, ref: Reference, tol: float, tied: frozenset[int] = frozenset()
) -> list[str]:
    """Mismatches between a gtopt result and the published reference.

    ``tied``: branches with zero power risk; their status does not move
    the objective unless it changes the served load, so either value is
    an alternative optimum and is not compared.
    """
    errors = []
    if result.status != "optimal":
        errors.append(f"status {result.status}")
    if abs(result.total_risk - ref.total_risk) > tol:
        errors.append(f"total risk {result.total_risk:.6f} != {ref.total_risk}")
    if abs(result.calc_load_pu - ref.load_pu) > tol:
        errors.append(f"calc_load {result.calc_load_pu:.6f} pu != {ref.load_pu}")
    for k, z in ref.branch_status.items():
        if k in tied:
            continue
        if result.branch_status.get(k) != z:
            errors.append(f"branch {k} status {result.branch_status.get(k)} != {z}")
    return errors


def load_golden(path: Path) -> dict[str, dict[str, dict[str, Any]]]:
    """``{case: {alpha key: result}}`` of a ``psps_ops_golden.jl`` dump."""
    data = json.loads(path.read_text(encoding="utf-8"))
    return data["cases"]


def golden_key(alpha: float | None) -> str:
    """The golden's result key: ``default`` or Julia's ``string(alpha)``."""
    return "default" if alpha is None else repr(float(alpha))


def zero_risk(net: Network) -> dict[str, frozenset[int]]:
    """Elements whose status costs nothing (alternative optima), per kind."""
    bus_ids, gen_ids, br_ids = active_elements(net)
    return {
        "branch": frozenset(k for k in br_ids if not net.branches[k - 1]["power_risk"]),
        "gen": frozenset(k for k in gen_ids if not net.gens[k - 1]["power_risk"]),
        "bus": frozenset(
            int(net.buses[i - 1]["bus_i"])
            for i in bus_ids
            if not net.buses[i - 1]["power_risk"]
        ),
    }


def check_golden(  # pylint: disable=too-many-locals,too-many-arguments
    result: Result,
    golden: dict[str, Any],
    tol: float,
    tied: dict[str, frozenset[int]] | None = None,
    *,
    risks: dict[str, dict[int, float]] | None = None,
    notes: list[str] | None = None,
) -> list[str]:
    """Mismatches between a gtopt result and the reference implementation.

    Compares ``total_risk``, ``calc_load``, served MW, every load's served
    fraction and every branch / generator / bus status; ``tied`` lists,
    per kind (``branch``, ``gen``, ``bus``), elements with zero power risk
    whose status is not compared.

    With ``risks`` (:func:`element_risks`) and a ``notes`` list, status
    differences of a kind whose energised elements carry the same multiset
    of power risks as the golden's (e.g. one of two identical parallel
    circuits, or of two identical units, closed instead of the other) are
    an alternative optimum of equal objective: they go to ``notes`` rather
    than the errors.  Risk, calc_load and served load are always strict.
    """
    tied = tied or {}
    errors = []
    if result.status != "optimal":
        errors.append(f"status {result.status}")
    if golden.get("termination_status", "OPTIMAL") != "OPTIMAL":
        errors.append(f"golden status {golden['termination_status']}")
    for what, got, want, scale in (
        ("total risk", result.total_risk, golden["total_risk"], 1.0),
        ("calc_load", result.calc_load_pu, golden["calc_load"], 1.0),
        ("served MW", result.served_mw, golden["served_mw"], 100.0),
    ):
        if abs(got - float(want)) > tol * scale:
            errors.append(f"{what} {got:.6f} != {float(want):.6f}")
    for idx, x in golden.get("load_status", {}).items():
        got_x = result.load_status.get(int(idx))
        if got_x is None or abs(got_x - float(x)) > tol:
            errors.append(f"load {idx} served {got_x} != {float(x):.6f}")
    for kind, got_map in (
        ("branch", result.branch_status),
        ("gen", result.gen_status),
        ("bus", result.bus_status),
    ):
        skip = tied.get(kind, frozenset())
        diff = [
            f"{kind} {k} status {got_map.get(int(k))} != {round(float(z))}"
            for k, z in golden.get(f"{kind}_status", {}).items()
            if int(k) not in skip and got_map.get(int(k)) != round(float(z))
        ]
        if not diff:
            continue
        risk = (risks or {}).get(kind)
        if risk is not None and notes is not None:
            want = {
                int(k) for k, z in golden[f"{kind}_status"].items() if round(z)
            } - skip
            have = {k for k, z in got_map.items() if z} - skip
            if sorted(risk.get(k, 0.0) for k in want) == sorted(
                risk.get(k, 0.0) for k in have
            ):
                notes.append(
                    f"{kind}: {len(diff)} statuses differ, same energised risk "
                    f"(alternative optimum): " + "; ".join(diff)
                )
                continue
        errors.extend(diff)
    return errors


def element_risks(net: Network) -> dict[str, dict[int, float]]:
    """``power_risk`` of every active branch / generator / bus, per kind."""
    bus_ids, gen_ids, br_ids = active_elements(net)
    return {
        "branch": {k: net.branches[k - 1]["power_risk"] for k in br_ids},
        "gen": {k: net.gens[k - 1]["power_risk"] for k in gen_ids},
        "bus": {
            int(net.buses[i - 1]["bus_i"]): net.buses[i - 1]["power_risk"]
            for i in bus_ids
        },
    }


# ── CLI ─────────────────────────────────────────────────────────────────


def fetch(name: str, cache_dir: Path) -> Path:
    """The pinned test network, downloaded into ``cache_dir`` once."""
    if name not in CASES:
        raise ValueError(f"unknown case {name!r}")
    cache_dir.mkdir(parents=True, exist_ok=True)
    local = cache_dir / f"{PINNED_SHA[:12]}_{name}.m"
    if not (local.exists() and local.stat().st_size > 0):
        with urllib.request.urlopen(DATA_URL.format(name=name)) as resp:
            local.write_bytes(resp.read())
    return local


def solve(
    case: dict[str, Any], json_path: Path, gtopt: Path, solver: str | None
) -> Path:
    """Write ``case`` to ``json_path`` and run gtopt; returns the output dir."""
    json_path = json_path.resolve()
    json_path.parent.mkdir(parents=True, exist_ok=True)
    json_path.write_text(json.dumps(case, indent=1), encoding="utf-8")
    out = json_path.with_suffix("")
    out = out.parent / f"output_{out.name}"
    cmd = [str(gtopt), str(json_path), "-d", str(out)]
    if solver:
        cmd += ["--solver", solver]
    subprocess.run(cmd, check=True, cwd=json_path.parent)
    return out


def run_case(  # pylint: disable=too-many-locals
    name: str,
    net: Network,
    alpha: float,
    args: argparse.Namespace,
    alpha_arg: float | None = None,
) -> bool:
    """Convert (and solve / compare) one case at one α; True on a mismatch.

    ``alpha_arg``: the ``--alpha`` value (None for the case's own risk
    weight), which selects the golden result.
    """
    tag = f"{name}_a{alpha:g}_{args.kirchhoff_mode}"
    case = to_gtopt(net, alpha, name=tag, kirchhoff_mode=args.kirchhoff_mode)
    if args.out is not None:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(json.dumps(case, indent=1), encoding="utf-8")
    if args.gtopt is None or args.work_dir is None:
        return False
    res = evaluate(
        net, solve(case, args.work_dir / f"{tag}.json", args.gtopt, args.solver)
    )
    line = (
        f"{name} α={alpha:g}: risk {res.total_risk:.6f} "
        f"load {res.load_pu:.6f} pu (calc_load {res.calc_load_pu:.6f}), "
        f"lines open {res.lines_open}/{len(res.branch_status)} "
        f"(line risk {res.line_risk:g}), {res.status}"
    )
    tied = zero_risk(net)
    failed = False
    ref = REFERENCE.get(name) if args.alpha is None else None
    if ref is None and args.golden is None:
        print(line)
        return False
    if ref is not None:
        errors = check(res, ref, args.tol, tied["branch"])
        print(
            f"{line}; published risk {ref.total_risk} calc_load {ref.load_pu} "
            f"-> {'PASS' if not errors else 'FAIL'}"
        )
        for err in errors:
            print(f"  {err}")
        failed = bool(errors)
    if args.golden is not None:
        gold = args.golden.get(name, {}).get(golden_key(alpha_arg))
        if gold is None:
            print(f"{line}; no golden for {name} {golden_key(alpha_arg)}")
            return failed
        notes: list[str] = []
        errors = check_golden(
            res, gold, args.tol, tied, risks=element_risks(net), notes=notes
        )
        print(
            f"{line}; golden risk {gold['total_risk']:.6f} calc_load "
            f"{gold['calc_load']:.6f} served {gold['served_mw']:g} MW "
            f"-> {'PASS' if not errors else 'FAIL'}"
        )
        for err in errors:
            print(f"  {err}")
        for note in notes:
            print(f"  note: {note}")
        failed = failed or bool(errors)
    return failed


def main(argv: list[str] | None = None) -> int:
    """CLI entry point: convert, and with ``--gtopt`` solve and compare."""
    ap = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    ap.add_argument("--case", default="all", help=f"one of {CASES} or 'all'")
    ap.add_argument("--data", type=Path, default=None, help="local .m file")
    ap.add_argument(
        "--cache-dir", type=Path, default=Path.home() / ".cache/gtopt/psps_ops"
    )
    ap.add_argument(
        "--alpha",
        type=float,
        nargs="*",
        default=None,
        help="risk weight(s); default: the case's risk_weight, else 0.5",
    )
    ap.add_argument(
        "--kirchhoff-mode", choices=("node_angle", "cycle_basis"), default="node_angle"
    )
    ap.add_argument("--out", type=Path, default=None, help="write the case JSON")
    ap.add_argument("--gtopt", type=Path, default=None)
    ap.add_argument("--work-dir", type=Path, default=None)
    ap.add_argument("--solver", default=None)
    ap.add_argument("--tol", type=float, default=1e-4)
    ap.add_argument(
        "--golden",
        type=Path,
        default=None,
        help="psps_ops_golden.jl output: compare against the reference run",
    )
    args = ap.parse_args(argv)
    try:
        if args.golden is not None:
            args.golden = load_golden(args.golden)
    except (OSError, KeyError, json.JSONDecodeError) as exc:
        print(f"ERROR: golden: {exc}", file=sys.stderr)
        return 2

    if args.case != "all":
        names = [args.case]
    elif args.golden is not None:
        names = [n for n in CASES if n in REFERENCE or n in args.golden]
    else:
        names = list(REFERENCE)
    failures = 0
    try:
        for name in names:
            path = args.data if args.data is not None else fetch(name, args.cache_dir)
            net = parse_matpower(path.read_text(encoding="utf-8"))
            if args.alpha:
                for alpha in args.alpha:
                    failures += run_case(name, net, alpha, args, alpha)
            else:
                own = net.risk_weight if net.risk_weight is not None else DEFAULT_ALPHA
                failures += run_case(name, net, own, args)
    except (
        OSError,
        ValueError,
        KeyError,
        json.JSONDecodeError,
        subprocess.CalledProcessError,
    ) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 2
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
