# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Write the N-1 validation cases and their independent reference goldens.

Every case is a directory under ``cases/`` with one gtopt planning JSON
per variant, ``expected.json`` (read by ``tools/check_expected_values.py``)
and ``reference/<variant>_*.csv``.  The reference values come from
``tools/n1_reference.py`` (numpy PTDF / angle copies + HiGHS), never from
gtopt.  Literature cases (Part A of the validation plan) and synthetic
cases of the Chilean norm NTSyCS (Part B), plus N-1 transmission
expansion (TEP) cases:

=============================  ==============================================
directory                      content
=============================  ==============================================
``n1_textbook``                3-bus LODF example, PJM 5-bus (Li & Bo 2010)
``n1_ieee14``                  IEEE 14-bus, all non-islanding branch outages
``n1_rts24``                   RTS-96 area 1 (RTS-GMLC v0.2.3), fetched
``ntsycs_ste_15min``           Art. 5-30: STE vs LTE vs normal post-ctg rating
``ntsycs_erst_list``           Título 6-5: explicit list vs all branches
``ntsycs_double_circuit``      double-circuit trunk, ERST transfer limit
``ntsycs_radial_island``       radial load pocket: islanding skipped
``ntsycs_sd_replacement``      exogenous SD_* limit vs endogenous N-1
``ntsycs_hard_soft``           infeasible N-1: hard error vs soft penalty
``tep_n1_garver``              Garver 6-bus N-1 TEP (Silva et al. 2005)
``tep_n1_binato``              IEEE 24 / South 46 N-1 TEP, fetched
``tep_n1_second_circuit``      second circuit built only for N-1
=============================  ==============================================

usage: python tools/n1_cases.py [--case NAME ...] [--fetch] [--check]
       [--summary] [--root DIR]

``--check`` regenerates into a temporary directory and compares with the
committed files (the reference generator is reproducible); ``--fetch``
also writes the cases whose source data are downloaded (not
redistributed).  CSV files are written with the ``csv`` module only.
"""

from __future__ import annotations

# Reference solver: flat, explicit model builders read best as one function.
# pylint: disable=too-many-instance-attributes,too-many-locals,too-many-arguments
# pylint: disable=too-many-positional-arguments,too-many-branches
# pylint: disable=too-many-statements,too-many-lines
import argparse
import csv
import dataclasses
import importlib.util
import json
import math
import os
import sys
import tempfile
import urllib.request
from collections.abc import Callable, Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import numpy as np
import scipy

sys.path.insert(0, str(Path(__file__).resolve().parent))

# pylint: disable=wrong-import-position,wrong-import-order
import n1_reference as ref
from gtopt_shared.committed_csv import (
    csv_stem,
    read_csv_dicts,
    resolve_csv_path,
    store_for_commit,
)
from n1_reference import Contingency, FlowLimit, Gen, Line, Load, Network

REPO = Path(__file__).resolve().parent.parent
CASES = REPO / "cases"
RTS_URL = (
    "https://raw.githubusercontent.com/GridMod/RTS-GMLC/v0.2.3/RTS_Data/SourceData/"
)
CACHE = Path.home() / ".cache" / "gtopt"


@dataclass(frozen=True)
class Variant:
    """One gtopt run of a case and how the reference solves it.

    ``contingencies`` is what the reference enforces; ``listed`` what is
    written to ``contingency_array`` (default: the same).  ``expect`` is
    ``optimal``, ``infeasible`` (hard N-1 infeasible) or ``error`` (gtopt
    must refuse the input).  ``redispatch`` selects the corrective
    "with rescheduling" TEP variant of the literature.
    """

    key: str
    net: Network
    contingencies: tuple[Contingency, ...] = ()
    listed: tuple[Contingency, ...] | None = None
    mode: str = "preventive"
    rating: str = "ste"
    penalty: float | None = None
    auto: str | None = None
    islanding: str | None = None
    limits: tuple[FlowLimit, ...] = ()
    expect: str = "optimal"
    redispatch: bool = False
    audit: tuple[Contingency, ...] = ()
    note: str = ""
    published: float | None = None
    # Set: a benchmark, not a test.  Solved only with ``--benchmark``;
    # otherwise expected.json carries this record (published values,
    # partial bounds) with ``"expect": "benchmark"`` and no JSON is
    # written, so no ctest / pytest ever solves it.
    benchmark: dict[str, Any] | None = None


@dataclass(frozen=True)
class Case:
    """A case directory: variants plus whether its data are fetched."""

    directory: str
    variants: tuple[Variant, ...]
    fetched: bool = False


# ── helpers ────────────────────────────────────────────────────────────


def n1_all(net: Network, skip_islanding: bool = True) -> tuple[Contingency, ...]:
    """One contingency per line (``ctg_<line>``), optionally non-islanding only."""
    out = []
    for ln in net.lines:
        if skip_islanding and ref.n_islands(net, (ln.name,)) != 1:
            continue
        out.append(Contingency(f"ctg_{ln.name}", (ln.name,)))
    return tuple(out)


def ctg(*lines: str) -> Contingency:
    """Contingency named after its lines."""
    return Contingency("ctg_" + "+".join(lines), tuple(lines))


def _uids(names: Sequence[str]) -> dict[str, int]:
    return {n: i + 1 for i, n in enumerate(names)}


def planning_json(v: Variant) -> dict[str, Any]:
    """gtopt planning JSON of a variant (``contingency_array`` of
    docs/input-data.md §3.37)."""
    net = v.net
    mo: dict[str, Any] = {
        "use_single_bus": False,
        "use_kirchhoff": True,
        "line_losses_mode": "none",
        "scale_objective": 1,
        "demand_fail_cost": net.voll,
    }
    if any(ln.candidate for ln in net.lines):
        mo["candidate_line_kvl_disjunctive"] = True
    if v.mode != "off":
        mo["contingency_mode"] = v.mode
        mo["contingency_rating"] = v.rating
        if v.auto:
            mo["contingency_auto"] = v.auto
        if v.penalty is not None:
            mo["contingency_penalty"] = v.penalty
        if v.islanding:
            mo["contingency_islanding"] = v.islanding
    bus_uid = _uids(net.buses)
    system: dict[str, Any] = {
        "name": v.key,
        "bus_array": [
            {
                "uid": bus_uid[b],
                "name": b,
                **({"reference_theta": 0} if b == net.ref else {}),
            }
            for b in net.buses
        ],
        "generator_array": [
            {
                "uid": i + 1,
                "name": g.name,
                "bus": g.bus,
                "pmin": g.pmin,
                "pmax": g.pmax,
                "gcost": g.cost,
                "capacity": g.pmax,
            }
            for i, g in enumerate(net.gens)
        ],
        "demand_array": [
            {"uid": i + 1, "name": d.name, "bus": d.bus, "lmax": [[d.p]]}
            for i, d in enumerate(net.loads)
        ],
        "line_array": [
            _line_json(i + 1, ln, v.mode != "off") for i, ln in enumerate(net.lines)
        ],
    }
    listed = v.contingencies if v.listed is None else v.listed
    if v.mode != "off" and listed:
        system["contingency_array"] = [
            {"uid": i + 1, "name": c.name, "lines": list(c.lines)}
            for i, c in enumerate(listed)
        ]
    if v.limits:
        system["user_constraint_array"] = [
            {"uid": i + 1, "name": lim.name, "expression": _expression(lim)}
            for i, lim in enumerate(v.limits)
        ]
    return {
        "options": {
            "annual_discount_rate": 0.0,
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": mo,
        },
        "simulation": {
            "block_array": [{"uid": 1, "duration": net.duration}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": system,
    }


def _line_json(uid: int, ln: Line, n1: bool) -> dict[str, Any]:
    """Line JSON; the N-1-only fields (emergency ratings, ``monitored``)
    only when N-1 is on, so the N-1-off variants parse with a gtopt that
    has no N-1 (every JSON under cases/ is run by case_lp_only_*)."""
    out: dict[str, Any] = {
        "uid": uid,
        "name": ln.name,
        "bus_a": ln.a,
        "bus_b": ln.b,
        "reactance": ln.x,
        "tmax_ab": ln.rate,
        "tmax_ba": ln.rate,
    }
    if n1 and ln.lte is not None:
        out["lte_rating_ab"] = out["lte_rating_ba"] = ln.lte
    if n1 and ln.ste is not None:
        out["ste_rating_ab"] = out["ste_rating_ba"] = ln.ste
    if n1 and not ln.monitored:
        out["monitored"] = False
    if ln.candidate:
        out.update(
            {
                "capacity": 0,
                "expcap": ln.rate,
                "expmod": 1,
                "integer_expmod": True,
                "annual_capcost": round(ln.cost / ln.rate, 12),
            }
        )
    return out


def _expression(lim: FlowLimit) -> str:
    """UserConstraint text; numbers in shortest round-trip form (``repr``),
    never ``:g`` (6 significant digits move the optimum)."""
    terms = " + ".join(
        (f"line('{n}').flow" if a == 1.0 else f"{float(a)!r} * line('{n}').flow")
        for n, a in lim.coefs
    )
    if lim.lo == -math.inf:
        return f"{terms} <= {float(lim.hi)!r}"
    if lim.hi == math.inf:
        return f"{terms} >= {float(lim.lo)!r}"
    return f"{float(lim.lo)!r} <= {terms} <= {float(lim.hi)!r}"


# ── reference solve ────────────────────────────────────────────────────


CROSS_TOL = 1e-7


@dataclass
class Solved:
    """Reference result of one variant plus its cross-checks."""

    variant: Variant
    result: ref.Result
    cross: dict[str, float]
    operation: ref.Result | None = None


def solve_variant(v: Variant, pandapower: bool = False) -> Solved:
    """Reference solution of a variant, cross-checked when possible.

    * PTDF formulation vs angle copies: same objective (``copies_gap``);
    * every post-contingency flow vs ``f_m + LODF_mk f_k`` (``lodf_err``);
    * optionally vs pandapower DC power flows (``pandapower_err``).
    """
    net = v.net
    ctgs = v.contingencies if v.mode != "off" else ()
    cross: dict[str, float] = {}
    if v.expect == "error":
        return Solved(v, ref.Result(case=v.key, status="error"), cross)
    if any(ln.candidate for ln in net.lines):
        res = ref.solve_copies(
            net,
            ctgs,
            v.rating,
            redispatch=v.redispatch,
            plan_unique=True,
            big_m=os.environ.get("N1_BIG_M", "span"),
        )
        if res.status == "optimal" and not v.redispatch:
            built = ref.drop_dead_islands(ref.build(net, res.built))
            names = {ln.name for ln in built.lines}
            chk = ref.solve_ptdf(
                built, [c for c in ctgs if set(c.lines) <= names], v.rating, unique=True
            )
            cross["operation_gap"] = abs(
                chk.objective
                + sum(ln.cost for ln in net.lines if res.built.get(ln.name))
                - res.objective
            )
            return Solved(v, res, cross, chk)
        return Solved(v, res, cross)
    res = ref.solve_ptdf(net, ctgs, v.rating, v.penalty, v.limits, unique=True)
    if res.status != "optimal":
        return Solved(v, res, cross)
    if v.penalty is None and not v.limits:
        alt = ref.solve_copies(net, ctgs, v.rating)
        cross["copies_gap"] = abs(alt.objective - res.objective)
    cross["lodf_err"] = _lodf_err(net, res, ctgs)
    if pandapower:
        pp = ref.pandapower_post_flows(net, res.gen, res.shed, ctgs)
        post = {(p.contingency, p.line): p.flow for p in res.post}
        err = max(
            [abs(pp[("", n)] - f) for n, f in res.flow.items()]
            + [abs(pp[k] - f) for k, f in post.items() if k in pp]
        )
        cross["pandapower_err"] = err
    return Solved(v, res, cross)


def _lodf_err(net: Network, res: ref.Result, ctgs: Sequence[Contingency]) -> float:
    """Max |post flow - (f_m + LODF_mk f_k)| over single-line outages."""
    single = [c for c in ctgs if len(c.lines) == 1]
    if not single:
        return 0.0
    dmat = ref.lodf(net)
    pos = {ln.name: i for i, ln in enumerate(net.lines)}
    err = 0.0
    for p in res.post:
        c = next((c for c in single if c.name == p.contingency), None)
        if c is None:
            continue
        k, m = pos[c.lines[0]], pos[p.line]
        err = max(
            err, abs(p.flow - (res.flow[p.line] + dmat[m, k] * res.flow[c.lines[0]]))
        )
    return err


# ── writers ────────────────────────────────────────────────────────────


def operation_result(s: Solved) -> ref.Result | None:
    """Result whose operation values are pinned: the LP itself, or for a
    TEP variant the fixed-plan N-1 LP (None for the corrective variant,
    whose per-state dispatch is not unique)."""
    if any(ln.candidate for ln in s.variant.net.lines):
        return s.operation
    return s.result


def flows_unique(res: ref.Result) -> bool:
    """Every base-case flow is the same on the whole optimal face."""
    return all(res.unique.get(f"flow:{n}", False) for n in res.flow)


def candidate_corridors(net: Network) -> dict[str, list[Line]]:
    """Candidate lines grouped by corridor ``a-b``."""
    groups: dict[str, list[Line]] = {}
    for ln in net.lines:
        if ln.candidate:
            groups.setdefault(f"{ln.a}-{ln.b}", []).append(ln)
    return groups


def built_per_corridor(net: Network, built: dict[str, int]) -> dict[str, int]:
    """Number of built candidates per corridor (only corridors with any)."""
    return {
        k: n
        for k, group in candidate_corridors(net).items()
        if (n := sum(built[ln.name] for ln in group))
    }


def expected_entry(s: Solved) -> dict[str, Any]:
    """``expected.json`` entry (tools/check_expected_values.py format)."""
    v, res = s.variant, s.result
    entry: dict[str, Any] = {"description": v.note, "expect": v.expect}
    if v.published is not None:
        entry["published_objective"] = v.published
    if res.status != "optimal":
        if v.expect == "optimal":
            raise RuntimeError(f"{v.key}: reference is {res.status}")
        return entry
    if v.expect != "optimal":
        raise RuntimeError(f"{v.key}: expected {v.expect}, reference is optimal")
    entry["objective"] = round(res.objective, 6)
    entry["rtol"] = 1e-6
    entry["atol"] = 1e-4
    checks: list[dict[str, Any]] = []
    gen_uid = _uids([g.name for g in v.net.gens])
    line_uid = _uids([ln.name for ln in v.net.lines])
    dem_uid = _uids([d.name for d in v.net.loads])
    op = operation_result(s)
    if op is not None:
        for name, val in op.gen.items():
            if op.unique.get(f"gen:{name}", False):
                checks.append(_chk("Generator/generation_sol", gen_uid[name], val))
        for name, val in op.shed.items():
            if op.unique.get(f"shed:{name}", False) and abs(val) > 1e-6:
                checks.append(_chk("Demand/fail_sol", dem_uid[name], val))
        for name, val in op.flow.items():
            # candidate circuits of one corridor are interchangeable
            if op.unique.get(f"flow:{name}", False) and not v.net.line(name).candidate:
                checks.append(_chk("Line/flow_sol", line_uid[name], val))
    if res.built:
        entry["plan_unique"] = res.unique.get("plan", False)
    if res.unique.get("plan", False):
        groups = candidate_corridors(v.net)
        # A lone candidate of its corridor is identifiable: pin its module.
        for lines in groups.values():
            if len(lines) == 1:
                checks.append(
                    _chk(
                        "Line/expmod_sol",
                        line_uid[lines[0].name],
                        res.built[lines[0].name],
                    )
                )
        entry["built_per_corridor"] = built_per_corridor(v.net, res.built)
    entry["checks"] = checks
    if op is not None and flows_unique(op):
        entry["binding"] = sorted(
            {f"{p.contingency}|{p.line}" for p in op.binding_pairs()}
        )
    if res.skipped:
        entry["skipped_islanding"] = res.skipped
    if res.penalty_cost:
        entry["penalty_cost"] = round(res.penalty_cost, 6)
    if v.audit:
        post = ref.check_dispatch(v.net, res.gen, res.shed, v.audit, v.rating)
        entry["n1_audit_max_violation_mw"] = round(max(p.violation for p in post), 6)
    # Pass/fail only (bit-level residuals differ between BLAS builds).
    bad = {
        k: val
        for k, val in s.cross.items()
        if val > CROSS_TOL * max(1.0, abs(res.objective))
    }
    if bad:
        raise RuntimeError(f"{v.key}: cross-check failed {bad}")
    entry["cross_checks"] = sorted(k for k in s.cross if k != "pandapower_err")
    return entry


def _chk(file: str, uid: int, value: float) -> dict[str, Any]:
    return {"file": file, "uid": uid, "stage": 1, "value": round(value, 6) + 0.0}


def write_reference_csvs(s: Solved, out_dir: Path) -> None:
    """``reference/<key>_dispatch.csv`` and ``_post_contingency.csv``.

    ``unique`` = 1 marks values that are the same on the whole optimal
    face (alternative optima of LPs and MILPs leave the others free, so
    ``--check`` compares only the unique rows).  TEP variants take the
    operation values from the fixed-plan N-1 LP and give the build
    decision per corridor.
    """
    res = s.result
    if res.status != "optimal":
        return
    out_dir.mkdir(parents=True, exist_ok=True)
    op = operation_result(s)
    src = op if op is not None else res
    uniq = op.unique if op is not None else {}
    rows: list[tuple[str, str, str, float, bool]] = [
        ("Generator", n, "generation", x, uniq.get(f"gen:{n}", False))
        for n, x in src.gen.items()
    ]
    rows += [
        ("Demand", n, "fail", x, uniq.get(f"shed:{n}", False))
        for n, x in src.shed.items()
    ]
    rows += [
        ("Line", n, "flow", x, uniq.get(f"flow:{n}", False))
        for n, x in src.flow.items()
    ]
    # Duals: unique for these cases (checked by finite differences in the
    # tests); compared with a tolerance.
    rows += [("Bus", n, "lmp", x, op is not None) for n, x in src.lmp.items()]
    if res.built:
        plan = res.unique.get("plan", False)
        rows += [
            ("Corridor", k, "built", float(n), plan)
            for k, n in built_per_corridor(s.variant.net, res.built).items()
        ]
    with (out_dir / f"{s.variant.key}_dispatch.csv").open(
        "w", newline="", encoding="utf-8"
    ) as fh:
        w = csv.writer(fh, lineterminator="\n")
        w.writerow(["element", "name", "field", "value", "unique"])
        for elem, name, fld, val, unq in rows:
            w.writerow([elem, name, fld, _fmt(val), int(unq)])
    post_unique = int(op is not None and flows_unique(op))
    with (out_dir / f"{s.variant.key}_post_contingency.csv").open(
        "w", newline="", encoding="utf-8"
    ) as fh:
        w = csv.writer(fh, lineterminator="\n")
        w.writerow(
            [
                "contingency",
                "line",
                "flow",
                "limit",
                "rating_used",
                "loading",
                "dual",
                "violation",
                "binding",
                "unique",
            ]
        )
        for p in src.post:
            w.writerow(
                [
                    p.contingency,
                    p.line,
                    _fmt(p.flow),
                    _fmt(p.limit),
                    p.rating_used,
                    _fmt(p.loading),
                    _fmt(p.dual),
                    _fmt(p.violation),
                    int(p.binding),
                    post_unique,
                ]
            )


def _fmt(x: float) -> str:
    """Stable text for goldens (6 decimals, no negative zero)."""
    v = round(float(x), 6)
    return f"{0.0 if v == 0 else v:.9f}".rstrip("0").rstrip(".")


def benchmark_entry(v: Variant) -> dict[str, Any]:
    """``expected.json`` record of a benchmark variant (never a test)."""
    entry: dict[str, Any] = {"description": v.note, "expect": "benchmark"}
    if v.published is not None:
        entry["published_objective"] = v.published
    entry.update(v.benchmark or {})
    return entry


def write_case(
    case: Case, root: Path, pandapower: bool = False, benchmark: bool = False
) -> list[Solved]:
    """Write every file of a case under ``root/<directory>``.

    Benchmark variants (``Variant.benchmark``) are solved only with
    ``benchmark=True``; otherwise only their record goes to expected.json.
    """
    out = root / case.directory
    out.mkdir(parents=True, exist_ok=True)
    expected: dict[str, Any] = {}
    solved = []
    for v in case.variants:
        if v.benchmark is not None and not benchmark:
            expected[v.key] = benchmark_entry(v)
            continue
        s = solve_variant(v, pandapower)
        solved.append(s)
        (out / f"{v.key}.json").write_text(
            json.dumps(planning_json(v), indent=1) + "\n", encoding="utf-8"
        )
        expected[v.key] = expected_entry(s)
        if v.benchmark is not None:
            expected[v.key] = {**benchmark_entry(v), "solved": expected[v.key]}
        write_reference_csvs(s, out / "reference")
    (out / "expected.json").write_text(
        json.dumps(expected, indent=1) + "\n", encoding="utf-8"
    )
    if (out / "reference").is_dir():
        (out / "reference" / "solver_versions.json").write_text(
            json.dumps(solver_versions(), indent=1) + "\n", encoding="utf-8"
        )
    checked = [s for s in solved if "pandapower_err" in s.cross]
    if checked:
        with (out / "reference" / "pandapower_check.csv").open(
            "w", newline="", encoding="utf-8"
        ) as fh:
            w = csv.writer(fh, lineterminator="\n")
            w.writerow(["variant", "max_abs_flow_diff_mw", "within_1e-6"])
            for s in checked:
                err = s.cross["pandapower_err"]
                w.writerow([s.variant.key, f"{err:.1e}", int(err < 1e-6)])
    # Committed CSVs >= 4 KiB are stored as .csv.zst (docs/input-data.md).
    for path in sorted(out.rglob("*.csv")):
        store_for_commit(path)
    return solved


# ── Part A: literature ─────────────────────────────────────────────────


def tri3() -> Network:
    """3-bus triangle, equal reactances: LODF of the 1-3 outage on 1-2 is 1.

    Only l1_2 has emergency ratings; l1_3 / l2_3 fall back to normal.
    """
    return Network(
        "tri3",
        ("b1", "b2", "b3"),
        (
            Line("l1_2", "b1", "b2", 0.1, 200.0, lte=250.0, ste=300.0),
            Line("l1_3", "b1", "b3", 0.1, 500.0),
            Line("l2_3", "b2", "b3", 0.1, 500.0),
        ),
        (Gen("g1", "b1", 600.0, cost=10.0), Gen("g2", "b2", 600.0, cost=50.0)),
        (Load("d3", "b3", 450.0),),
    )


def pjm5() -> Network:
    """PJM 5-bus (Li & Bo 2010) as MATPOWER/PowerModels ``case5``.

    rateA = rateB = rateC in the source, so normal = LTE = STE.
    """
    br = (
        ("l1_2", "b1", "b2", 0.0281, 400.0),
        ("l1_4", "b1", "b4", 0.0304, 426.0),
        ("l1_5", "b1", "b5", 0.0064, 426.0),
        ("l2_3", "b2", "b3", 0.0108, 426.0),
        ("l3_4", "b3", "b4", 0.0297, 426.0),
        ("l4_5", "b4", "b5", 0.0297, 240.0),
    )
    return Network(
        "pjm5",
        ("b1", "b2", "b3", "b4", "b5"),
        tuple(Line(n, a, b, x, r, lte=r, ste=r) for n, a, b, x, r in br),
        (
            Gen("alta", "b1", 40.0, cost=14.0),
            Gen("park_city", "b1", 170.0, cost=15.0),
            Gen("solitude", "b3", 520.0, cost=30.0),
            Gen("sundance", "b4", 200.0, cost=40.0),
            Gen("brighton", "b5", 600.0, cost=10.0),
        ),
        (Load("d2", "b2", 300.0), Load("d3", "b3", 300.0), Load("d4", "b4", 400.0)),
    )


def case_textbook() -> Case:
    """A1: hand-checkable 3-bus LODF example and the PJM 5-bus system."""
    t = tri3()
    p = pjm5()
    return Case(
        "n1_textbook",
        (
            Variant("tri3_base", t, mode="off", note="no N-1"),
            Variant("tri3_n1", t, n1_all(t), note="N-1 all lines, STE"),
            Variant(
                "pjm5_base", p, mode="off", note="no N-1 (= PowerModels DCP 17479.90)"
            ),
            Variant("pjm5_n1", p, n1_all(p), note="N-1 all lines (rate A = B = C)"),
        ),
    )


def _from_gtopt(path: Path, voll: float | None = None) -> Network:
    """Network of a single-block gtopt case (names, not uids)."""
    data = json.loads(path.read_text(encoding="utf-8"))
    sysd = data["system"]
    names = {b["uid"]: b["name"] for b in sysd["bus_array"]}

    def bus(v: Any) -> str:
        return str(names.get(v, v))

    return Network(
        str(sysd["name"]),
        tuple(b["name"] for b in sysd["bus_array"]),
        tuple(
            Line(
                ln["name"],
                bus(ln["bus_a"]),
                bus(ln["bus_b"]),
                ln["reactance"],
                ln["tmax_ab"],
            )
            for ln in sysd["line_array"]
        ),
        tuple(
            Gen(g["name"], bus(g["bus"]), g["pmax"], g.get("pmin", 0.0), g["gcost"])
            for g in sysd["generator_array"]
        ),
        tuple(
            Load(d["name"], bus(d["bus"]), d["lmax"][0][0])
            for d in sysd["demand_array"]
        ),
        voll
        if voll is not None
        else data["options"]["model_options"]["demand_fail_cost"],
    )


LTE_FACTOR = 1.10
STE_FACTOR = 1.25


def ieee14() -> Network:
    """``cases/ieee_14b_ori`` with synthetic LTE = 110 %, STE = 125 % ratings."""
    net = _from_gtopt(CASES / "ieee_14b_ori" / "ieee_14b_ori.json")
    return net.replace_lines(
        dataclasses.replace(ln, lte=ln.rate * LTE_FACTOR, ste=ln.rate * STE_FACTOR)
        for ln in net.lines
    )


def case_ieee14() -> Case:
    """A2: IEEE 14-bus, explicit list of every non-islanding branch outage."""
    net = ieee14()
    lst = n1_all(net)
    return Case(
        "n1_ieee14",
        (
            Variant("ieee14_base", net, mode="off", note="no N-1 (= ieee_14b_ori)"),
            *(
                Variant(
                    f"ieee14_n1_{r}", net, lst, rating=r, note=f"N-1 explicit list, {r}"
                )
                for r in ("ste", "lte", "normal")
            ),
            Variant(
                "ieee14_n1_auto",
                net,
                lst,
                listed=(),
                auto="lines",
                note="contingency_auto = lines: l7_8 islands bus 8 (skipped)",
            ),
        ),
    )


def _rts_rows(name: str, cache: Path) -> list[dict[str, str]]:
    cache.mkdir(parents=True, exist_ok=True)
    path = cache / name
    if not path.exists():
        with urllib.request.urlopen(RTS_URL + name, timeout=120) as resp:
            path.write_bytes(resp.read())
    with path.open(newline="", encoding="utf-8") as fh:
        return list(csv.DictReader(fh))


RTS_LOAD_FACTOR = 1.0
RTS_RATING_FACTOR = 0.8
RTS_TYPES = ("CT", "CC", "STEAM", "NUCLEAR", "HYDRO")


def rts24(
    cache: Path = CACHE / "n1_rts24",
    load_factor: float = RTS_LOAD_FACTOR,
    rating_factor: float = RTS_RATING_FACTOR,
) -> Network:
    """RTS-96 area 1 (buses 101-124) from RTS-GMLC v0.2.3 (fetched).

    Branch X and Cont / LTE / STE ratings as published; dispatchable
    units only (CT, CC, STEAM, NUCLEAR, HYDRO) at PMax with pmin 0 and
    the linear cost fuel price x HR_avg_0 + VOM; bus loads x
    ``load_factor``.
    """
    buses = [r for r in _rts_rows("bus.csv", cache) if r["Area"] == "1"]
    ids = {r["Bus ID"] for r in buses}
    lines = tuple(
        Line(
            r["UID"],
            r["From Bus"],
            r["To Bus"],
            float(r["X"]),
            round(float(r["Cont Rating"]) * rating_factor, 6),
            lte=round(float(r["LTE Rating"]) * rating_factor, 6),
            ste=round(float(r["STE Rating"]) * rating_factor, 6),
        )
        for r in _rts_rows("branch.csv", cache)
        if r["From Bus"] in ids and r["To Bus"] in ids
    )
    gens = []
    for r in _rts_rows("gen.csv", cache):
        if r["Bus ID"] not in ids or r["Unit Type"] not in RTS_TYPES:
            continue
        fuel = float(r["Fuel Price $/MMBTU"] or 0.0)
        heat = float(r["HR_avg_0"]) if r["HR_avg_0"] not in ("", "NA") else 0.0
        vom = float(r["VOM"]) if r["VOM"] not in ("", "NA") else 0.0
        gens.append(
            Gen(
                r["GEN UID"],
                r["Bus ID"],
                float(r["PMax MW"]),
                cost=round(fuel * heat / 1000.0 + vom, 4),
            )
        )
    loads = tuple(
        Load(
            f"d{r['Bus ID']}", r["Bus ID"], round(float(r["MW Load"]) * load_factor, 6)
        )
        for r in buses
        if float(r["MW Load"]) > 0
    )
    return Network(
        "rts24", tuple(r["Bus ID"] for r in buses), lines, tuple(gens), loads
    )


def case_rts24() -> Case:
    """A3: RTS-96 one area with the RTS-GMLC Cont / LTE / STE ratings."""
    net = rts24()
    lst = n1_all(net)
    return Case(
        "n1_rts24",
        (
            Variant("rts24_base", net, mode="off", note="no N-1"),
            *(
                Variant(
                    f"rts24_n1_{r}", net, lst, rating=r, note=f"N-1 explicit list, {r}"
                )
                for r in ("ste", "lte", "normal")
            ),
        ),
        fetched=True,
    )


# ── Part B: Chilean norm (NTSyCS), synthetic ───────────────────────────


def ring4() -> Network:
    """4-bus meshed ring: cheap north, load and expensive unit in the south."""
    return Network(
        "ring4",
        ("n", "e", "s", "w"),
        (
            Line("l_n_e", "n", "e", 0.10, 300.0, lte=330.0, ste=375.0),
            Line("l_e_s", "e", "s", 0.10, 300.0, lte=330.0, ste=375.0),
            Line("l_n_w", "n", "w", 0.15, 250.0, lte=275.0, ste=310.0),
            Line("l_w_s", "w", "s", 0.15, 250.0, lte=275.0, ste=310.0),
        ),
        (Gen("g_n", "n", 800.0, cost=20.0), Gen("g_s", "s", 600.0, cost=80.0)),
        (Load("d_e", "e", 50.0), Load("d_s", "s", 450.0)),
    )


def case_ste() -> Case:
    """B1 (Art. 5-30): STE post-contingency rating is cheaper than LTE / normal."""
    net = ring4()
    lst = n1_all(net)
    return Case(
        "ntsycs_ste_15min",
        (
            Variant("ste15_base", net, mode="off", note="no N-1"),
            *(
                Variant(
                    f"ste15_n1_{r}",
                    net,
                    lst,
                    rating=r,
                    note=f"N-1 all four circuits, contingency_rating = {r}",
                )
                for r in ("ste", "lte", "normal")
            ),
        ),
    )


def erst3() -> Network:
    """220 kV double trunk a-d (listed) plus a 66 kV loop a-e-d (not listed)."""
    return Network(
        "erst3",
        ("a", "d", "e"),
        (
            Line("t1_a_d", "a", "d", 0.05, 500.0, ste=450.0),
            Line("t2_a_d", "a", "d", 0.05, 500.0, ste=450.0),
            Line("tie66_a_e", "a", "e", 0.40, 60.0, ste=70.0),
            Line("tie66_d_e", "d", "e", 0.40, 60.0, ste=70.0),
        ),
        (
            Gen("g_a", "a", 900.0, cost=25.0),
            Gen("g_d", "d", 400.0, cost=75.0),
            Gen("g_e", "e", 100.0, cost=120.0),
        ),
        (Load("d_d", "d", 600.0), Load("d_e", "e", 100.0)),
    )


def case_erst() -> Case:
    """B2 (Título 6-5): only the operator's listed contingencies constrain."""
    net = erst3()
    listed = (ctg("t1_a_d"), ctg("t2_a_d"))
    return Case(
        "ntsycs_erst_list",
        (
            Variant("erst_base", net, mode="off", note="no N-1"),
            Variant(
                "erst_list",
                net,
                listed,
                note="explicit list (default contingency_auto = none): t1_a_d, t2_a_d",
            ),
            Variant(
                "erst_auto_lines",
                net,
                n1_all(net),
                listed=(),
                auto="lines",
                note="contingency_auto = lines: every branch, incl. the 66 kV ties",
            ),
        ),
    )


def corridor(
    weak_x: float = 0.3,
    weak_rate: float = 120.0,
    weak_ste: float = 140.0,
    m_gen: float = 0.0,
    pocket: bool = False,
) -> Network:
    """North-south double-circuit trunk plus a weak parallel path via m."""
    buses = ("n", "m", "s", *(("p",) if pocket else ()))
    lines = [
        Line("c1_n_s", "n", "s", 0.04, 700.0, lte=800.0, ste=900.0),
        Line("c2_n_s", "n", "s", 0.04, 700.0, lte=800.0, ste=900.0),
        Line("w_n_m", "n", "m", weak_x, weak_rate, ste=weak_ste),
        Line("w_m_s", "m", "s", weak_x, weak_rate, ste=weak_ste),
    ]
    loads = [Load("d_s", "s", 1200.0)]
    if pocket:
        lines.append(Line("r_s_p", "s", "p", 0.2, 100.0, ste=110.0))
        loads.append(Load("d_p", "p", 80.0))
    gens = [Gen("g_n", "n", 1500.0, cost=20.0), Gen("g_s", "s", 1000.0, cost=90.0)]
    if m_gen:
        gens.append(Gen("pv_m", "m", m_gen, cost=0.0))
    return Network("corridor", buses, tuple(lines), tuple(gens), tuple(loads))


def corridor_transfer_limit(net: Network, rating: str = "ste") -> dict[str, float]:
    """ERST-style hand calculation of the N-1 north-south transfer limit.

    A transfer T from n to s splits by the PTDF of each path.  For every
    (outage k, monitored m) the post-contingency flow is
    ``T * H^(k)_m(n->s)``, so ``T_max = min R_m / |H^(k)_m(n->s)|``.  With
    two equal circuits of reactance x in parallel with a path of total
    reactance X_w: the surviving circuit carries ``X_w / (x + X_w)`` of T.
    """
    idx = {b: i for i, b in enumerate(net.buses)}
    out: dict[str, float] = {}
    for k in ("c1_n_s", "w_n_m"):
        hk = ref.ptdf(net, (k,))
        for m, ln in enumerate(net.lines):
            if ln.name == k or ln.name.startswith("r_"):
                continue
            share = abs(hk[m, idx["n"]] - hk[m, idx["s"]])
            if share > 1e-12:
                limit, _used = ref.post_rating(ln, rating)
                out[f"{k}|{ln.name}"] = limit / share
    return out


def case_double_circuit() -> Case:
    """B3: double-circuit trunk; N-1 = one circuit out (Art. 5-30)."""
    net = corridor()
    lst = (ctg("c1_n_s"), ctg("c2_n_s"), ctg("w_n_m"), ctg("w_m_s"))
    return Case(
        "ntsycs_double_circuit",
        (
            Variant("dc_base", net, mode="off", note="no N-1"),
            Variant(
                "dc_n1_ste",
                net,
                lst,
                note="N-1, STE: transfer = hand-computed ERST limit",
            ),
        ),
    )


def case_radial() -> Case:
    """B4: a radial line to a load pocket is an islanding contingency."""
    net = corridor(pocket=True)
    meshed = (ctg("c1_n_s"), ctg("c2_n_s"), ctg("w_n_m"), ctg("w_m_s"))
    with_radial = (*meshed, ctg("r_s_p"))
    return Case(
        "ntsycs_radial_island",
        (
            Variant(
                "radial_listed_skip",
                net,
                with_radial,
                note="r_s_p listed: islanding -> skipped with a warning (default)",
            ),
            Variant(
                "radial_not_listed",
                net,
                meshed,
                note="r_s_p not listed: same result as the skipped case",
            ),
            Variant(
                "radial_listed_error",
                net,
                with_radial,
                islanding="error",
                expect="error",
                note="contingency_islanding = error: gtopt must refuse the case",
            ),
        ),
    )


def sd_limit(net: Network) -> FlowLimit:
    """Exogenous SD_* row: corridor flow c1 + c2 <= T_SD, from the ERST calc.

    After the loss of one of two equal circuits the other carries
    ``(1 + LODF) f`` with ``f`` the pre-contingency flow per circuit, so
    ``f_c1 + f_c2 <= 2 STE / (1 + LODF_{c2,c1})``.
    """
    dmat = ref.lodf(net)
    pos = {ln.name: i for i, ln in enumerate(net.lines)}
    lodf_c = dmat[pos["c2_n_s"], pos["c1_n_s"]]
    ste = ref.post_rating(net.line("c2_n_s"), "ste")[0]
    total = round(2.0 * ste / (1.0 + lodf_c), 6)
    return FlowLimit("SD_corridor_n_s", (("c1_n_s", 1.0), ("c2_n_s", 1.0)), hi=total)


def case_sd() -> Case:
    """B5: SD_* exogenous transfer limit vs endogenous N-1."""
    base = corridor()
    sd = sd_limit(base)
    lst = (ctg("c1_n_s"), ctg("c2_n_s"), ctg("w_n_m"), ctg("w_m_s"))
    pv = corridor(m_gen=300.0)
    strong = corridor(weak_x=0.08, weak_rate=300.0, weak_ste=340.0)
    out = []
    for tag, net, why in (
        ("op1", base, "operating point of the study: SD = N-1"),
        ("op2_pv_m", pv, "300 MW solar at m: SD misses the weak-path overload"),
        ("op3_reinforced", strong, "weak path reinforced: SD is conservative"),
    ):
        out.append(
            Variant(
                f"sd_{tag}_sd",
                net,
                mode="off",
                limits=(sd,),
                audit=lst,
                note=f"exogenous {sd.name} <= {sd.hi:g} MW; {why}",
            )
        )
        out.append(
            Variant(f"sd_{tag}_n1", net, lst, note=f"endogenous N-1 (STE); {why}")
        )
    return Case("ntsycs_sd_replacement", tuple(out))


def two_bus_mustrun() -> Network:
    """Must-run unit behind a double circuit whose STE cannot carry it."""
    return Network(
        "mustrun2",
        ("n", "s"),
        (
            Line("c1_n_s", "n", "s", 0.05, 200.0, lte=225.0, ste=250.0),
            Line("c2_n_s", "n", "s", 0.05, 200.0, lte=225.0, ste=250.0),
        ),
        (
            Gen("g_mr", "n", 400.0, pmin=300.0, cost=10.0),
            Gen("g_s", "s", 200.0, cost=50.0),
        ),
        (Load("d_s", "s", 400.0),),
    )


def case_hard_soft() -> Case:
    """B6: infeasible hard N-1 vs soft rows with ``contingency_penalty``."""
    net = two_bus_mustrun()
    lst = (ctg("c1_n_s"), ctg("c2_n_s"))
    return Case(
        "ntsycs_hard_soft",
        (
            Variant(
                "hs_hard",
                net,
                lst,
                expect="infeasible",
                note="hard rows: must-run 300 MW > STE 250 MW after one circuit trips",
            ),
            Variant(
                "hs_soft_100",
                net,
                lst,
                penalty=100.0,
                note="soft, 100 $/MWh: must-run at pmin, 2 x 50 MW violation",
            ),
            Variant(
                "hs_soft_10",
                net,
                lst,
                penalty=10.0,
                note="soft, 10 $/MWh: violating is cheaper than redispatch",
            ),
        ),
    )


# ── TEP with N-1 ───────────────────────────────────────────────────────


def _tep_module() -> Any:
    """``cases/tep_binato/make_cases.py`` (Garver data, thesis parser)."""
    path = CASES / "tep_binato" / "make_cases.py"
    spec = importlib.util.spec_from_file_location("tep_make_cases", path)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def tep_network(
    name: str,
    buses: Sequence[tuple[int, float, float | None, float]],
    corridors: Sequence[tuple[int, int, int, float, float, float, int]],
) -> tuple[Network, tuple[Contingency, ...]]:
    """Static DC TEP instance in the tep_binato convention + N-1 list.

    One 8760 h block, free generation, shedding at 1 per MWh: the
    objective is the investment cost in the units of the source.  The
    N-1 list has one contingency per corridor: its first circuit
    (existing if any, else the first candidate; candidates are built in
    order, so that is the loss of one circuit of the corridor).
    """
    lines: list[Line] = []
    ctgs: list[Contingency] = []
    for a, b, n0, x, rating, cost, n_add in corridors:
        names = []
        for k in range(1, n0 + 1):
            names.append(f"e{a}_{b}_{k}")
            lines.append(Line(names[-1], f"b{a}", f"b{b}", x, rating))
        for k in range(1, n_add + 1):
            names.append(f"c{a}_{b}_{k}")
            lines.append(
                Line(names[-1], f"b{a}", f"b{b}", x, rating, candidate=True, cost=cost)
            )
        if names:
            ctgs.append(Contingency(f"ctg_{a}_{b}", (names[0],)))
    gens = tuple(
        Gen(
            f"g{bus}",
            f"b{bus}",
            fixed if fixed is not None else gmax,
            pmin=fixed if fixed is not None else 0.0,
        )
        for bus, gmax, fixed, _ld in buses
        if gmax > 0
    )
    loads = tuple(Load(f"d{bus}", f"b{bus}", ld) for bus, _g, _f, ld in buses if ld > 0)
    net = Network(
        name,
        tuple(f"b{b[0]}" for b in buses),
        tuple(lines),
        gens,
        loads,
        voll=1.0,
        duration=8760.0,
    )
    return net, tuple(ctgs)


def case_tep_garver() -> Case:
    """Garver 6-bus N-1 TEP (Silva et al. 2005 via Trpovski & Hamacher)."""
    mod = _tep_module()
    corr = [(*c, mod.GARVER_MAX_ADD) for c in mod.GARVER_CORRIDORS]
    out = []
    for fixed in (True, False):
        bus = [(b, g, lv if fixed else None, ld) for b, g, lv, ld in mod.GARVER_BUSES]
        net, lst = tep_network("garver6", bus, corr)
        tag = "fixed" if fixed else "redisp"
        out.append(
            Variant(
                f"garver_{tag}_base",
                net,
                mode="off",
                published=200.0 if fixed else 110.0,
                note="no N-1 (Romero et al. 2002)",
            )
        )
        out.append(
            Variant(
                f"garver_{tag}_n1",
                net,
                lst,
                rating="normal",
                published=298.0 if fixed else 180.0,
                note="N-1 one circuit per corridor, preventive",
            )
        )
        if not fixed:
            out.append(
                Variant(
                    "garver_redisp_n1_corrective",
                    net,
                    lst,
                    rating="normal",
                    redispatch=True,
                    published=180.0,
                    note="N-1 with generation rescheduling per contingency "
                    "(Silva et al. 2005 model)",
                )
            )
    return Case("tep_n1_garver", tuple(out))


def case_tep_binato(cache: Path = CACHE / "tep_binato") -> Case:
    """IEEE 24 / South Brazil 46 N-1 TEP (thesis data, fetched)."""
    mod = _tep_module()
    text = mod.thesis_text(cache)
    out = []
    for name, title, pub in (
        ("ieee24", "Sistema IEEE de 24 Barras", (152.0, 441.0)),
        ("south46", "Sistema Sul Brasileiro de 46", (72.87, 213.0)),
    ):
        buses, corr = mod.parse_system(
            text, "Dados das Barras - " + title, "Dados dos Circuitos - " + title
        )
        fix = mod.LOAD_ERRATA.get(name, {})
        buses = [(b, g, f, fix.get(b, ld)) for b, g, f, ld in buses]
        net, lst = tep_network(name, buses, corr)
        out.append(
            Variant(
                f"{name}_base",
                net,
                mode="off",
                published=pub[0],
                note="no N-1, redispatch",
            )
        )
        out.append(
            Variant(
                f"{name}_n1_corrective",
                net,
                lst,
                rating="normal",
                redispatch=True,
                published=pub[1],
                note="N-1 with rescheduling per contingency",
                benchmark=BINATO_BENCHMARKS[name],
            )
        )
    return Case("tep_n1_binato", tuple(out), fetched=True)


# Exact N-1 corrective MILPs: too heavy for tests (owner decision,
# 2026-12-03).  Partial runs: CPLEX 22.1.1 (interactive optimizer via
# --backend cplex), gap 0, span big-M, stopped by hand.
BINATO_BENCHMARKS: dict[str, dict[str, Any]] = {
    "ieee24": {
        "published_note": (
            "441: Silva et al. 2005, genetic algorithm (upper bound); "
            "329 with a 120 % emergency rating (E. F. da Silva 2013)"
        ),
        "partial": {
            "status": "stopped, not optimal",
            "incumbent": 441.0,
            "best_bound": 394.8003,
            "gap_percent": 10.48,
            "nodes": 1913,
            "wall_minutes": 28,
            "solver": "CPLEX 22.1.1, 8 threads, mipgap 0",
        },
    },
    "south46": {
        "published_note": "213: Silva et al. 2005, genetic algorithm",
        "partial": {
            "status": "stopped at the root node, no N-1 feasible plan found",
            "incumbent": None,
            "best_bound": 136.9904,
            "gap_percent": 100.0,
            "nodes": 0,
            "wall_minutes": 22,
            "solver": "CPLEX 22.1.1, 4 threads, mipgap 0",
        },
    },
}


def second_circuit() -> Network:
    """Chilean-style trunk: one existing circuit, the second is a candidate."""
    return Network(
        "second_circuit",
        ("n", "m", "s"),
        (
            Line("e1_n_s", "n", "s", 0.04, 1000.0, lte=1050.0, ste=1100.0),
            Line(
                "c2_n_s",
                "n",
                "s",
                0.04,
                1000.0,
                lte=1050.0,
                ste=1100.0,
                candidate=True,
                cost=50.0e6,
            ),
            Line("w_n_m", "n", "m", 0.3, 120.0, ste=140.0),
            Line("w_m_s", "m", "s", 0.3, 120.0, ste=140.0),
        ),
        (Gen("g_n", "n", 1500.0, cost=20.0), Gen("g_s", "s", 1000.0, cost=90.0)),
        (Load("d_s", "s", 900.0),),
        voll=1000.0,
        duration=8760.0,
    )


def case_tep_second_circuit() -> Case:
    """Second circuit of an existing line, built only to satisfy N-1."""
    net = second_circuit()
    lst = (ctg("e1_n_s"), ctg("c2_n_s"), ctg("w_n_m"), ctg("w_m_s"))
    return Case(
        "tep_n1_second_circuit",
        (
            Variant(
                "sc_base",
                net,
                mode="off",
                note="no N-1: the second circuit is not built",
            ),
            Variant("sc_n1", net, lst, note="N-1 (STE): the second circuit is built"),
        ),
    )


CASE_BUILDERS: dict[str, Callable[[], Case]] = {
    "n1_textbook": case_textbook,
    "n1_ieee14": case_ieee14,
    "n1_rts24": case_rts24,
    "ntsycs_ste_15min": case_ste,
    "ntsycs_erst_list": case_erst,
    "ntsycs_double_circuit": case_double_circuit,
    "ntsycs_radial_island": case_radial,
    "ntsycs_sd_replacement": case_sd,
    "ntsycs_hard_soft": case_hard_soft,
    "tep_n1_garver": case_tep_garver,
    "tep_n1_binato": case_tep_binato,
    "tep_n1_second_circuit": case_tep_second_circuit,
}
FETCHED = ("n1_rts24", "tep_n1_binato")


def summary_lines(solved: Sequence[Solved]) -> list[str]:
    """Markdown table of the reference results of one case."""
    rows = [
        "| variant | status | objective | binding (ctg, line) | skipped | built |",
        "|---|---|---:|---|---|---|",
    ]
    for s in solved:
        r = s.result
        obj = f"{r.objective:,.4f}" if r.status == "optimal" else "—"
        bind = ", ".join(f"{p.contingency}/{p.line}" for p in r.binding_pairs()) or "—"
        built = ", ".join(k for k, b in r.built.items() if b) or "—"
        rows.append(
            f"| `{s.variant.key}` | {r.status} | {obj} | {bind} | "
            f"{', '.join(r.skipped) or '—'} | {built} |"
        )
    return rows


CHECK_RTOL = 1e-6
CHECK_ATOL = 1e-6
# Columns that are free when the row is not unique on the optimal face.
FREE_WHEN_NOT_UNIQUE = {
    "value",
    "flow",
    "loading",
    "dual",
    "violation",
    "binding",
}
INFO_FILES = {"reference/solver_versions.json"}


def _num(text: str) -> float | None:
    try:
        return float(text)
    except ValueError:
        return None


def _close(a: Any, b: Any) -> bool:
    """Structural equality with float tolerance."""
    if isinstance(a, bool) or isinstance(b, bool):
        return type(a) is type(b) and a == b
    if isinstance(a, (int, float)) and isinstance(b, (int, float)):
        return math.isclose(a, b, rel_tol=CHECK_RTOL, abs_tol=CHECK_ATOL)
    if isinstance(a, dict) and isinstance(b, dict):
        return a.keys() == b.keys() and all(_close(a[k], b[k]) for k in a)
    if isinstance(a, list) and isinstance(b, list):
        return len(a) == len(b) and all(map(_close, a, b))
    return bool(a == b)


def _csv_close(new: Path, old: Path) -> bool:
    a = read_csv_dicts(new)
    b = read_csv_dicts(old)
    if len(a) != len(b):
        return False
    for ra, rb in zip(a, b, strict=True):
        if ra.keys() != rb.keys():
            return False
        free = "0" in (ra.get("unique"), rb.get("unique"))
        for k, va in ra.items():
            if free and k in FREE_WHEN_NOT_UNIQUE:
                continue
            na, nb = _num(va), _num(rb[k])
            if na is None or nb is None:
                if va != rb[k]:
                    return False
            elif not math.isclose(na, nb, rel_tol=CHECK_RTOL, abs_tol=CHECK_ATOL):
                return False
    return True


def same_golden(new: Path, old: Path) -> bool:
    """A regenerated golden matches the committed one (with tolerances)."""
    if new.suffix == ".json":
        return _close(
            json.loads(new.read_text(encoding="utf-8")),
            json.loads(old.read_text(encoding="utf-8")),
        )
    if csv_stem(new) is not None:  # .csv or .csv.zst (size rule)
        return _csv_close(new, old)
    return new.read_bytes() == old.read_bytes()


def _compare_trees(new: Path, old: Path) -> list[str]:
    """Files that differ between a regenerated case and the committed one."""
    diffs = []
    for path in sorted(new.rglob("*")):
        rel = path.relative_to(new)
        if path.is_dir() or rel.as_posix() in INFO_FILES:
            continue
        other = old / rel
        stem = csv_stem(other)
        if not other.exists() and stem is not None:
            # The same CSV on the other side of the 4 KiB size rule.
            other = resolve_csv_path(stem.with_name(stem.name + ".csv"))
        if not other.exists():
            diffs.append(f"missing: {rel}")
        elif not same_golden(path, other):
            diffs.append(f"differs: {rel}")
    return diffs


def solver_versions() -> dict[str, str]:
    """Versions of the reference solver stack (written, never compared)."""
    out = {
        "python": sys.version.split()[0],
        "numpy": np.__version__,
        "scipy": scipy.__version__,
        "backend": os.environ.get("N1_REFERENCE_BACKEND")
        or ("highspy" if ref.HAVE_HIGHSPY else "scipy"),
    }
    if ref.highspy is not None:
        out["highs"] = str(ref.highspy.Highs().version())
    if out["backend"] == "cplex":
        out["cplex_threads"] = os.environ.get("N1_CPLEX_THREADS", "4")
        out["cplex_gap"] = "0"
    return out


def main(argv: list[str] | None = None) -> int:
    """CLI entry point."""
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--case", action="append", choices=sorted(CASE_BUILDERS))
    parser.add_argument(
        "--fetch",
        action="store_true",
        help="include the cases whose data are downloaded",
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="regenerate into a temp dir and diff with --root",
    )
    parser.add_argument("--summary", action="store_true", help="print result tables")
    parser.add_argument(
        "--pandapower",
        action="store_true",
        help="also cross-check flows with pandapower rundcpp",
    )
    parser.add_argument("--root", type=Path, default=CASES)
    parser.add_argument(
        "--backend",
        choices=("auto", "highspy", "scipy", "cplex"),
        default="auto",
        help="reference solver (auto = HiGHS; cplex for large MILPs)",
    )
    parser.add_argument(
        "--benchmark",
        action="store_true",
        help="also solve the benchmark variants (heavy MILPs, never tests)",
    )
    parser.add_argument(
        "--big-m",
        choices=ref.BIG_M_MODES,
        help="TEP disjunctive big-M (default span; shortest_path is tighter)",
    )
    parser.add_argument("--threads", type=int, help="CPLEX threads (default 4)")
    parser.add_argument(
        "--variant",
        action="append",
        help="only these variant keys (split long MILPs across jobs)",
    )
    args = parser.parse_args(argv)
    if args.backend != "auto":
        os.environ["N1_REFERENCE_BACKEND"] = args.backend
    if args.threads:
        os.environ["N1_CPLEX_THREADS"] = str(args.threads)
    if args.big_m:
        os.environ["N1_BIG_M"] = args.big_m
    names = args.case or [n for n in CASE_BUILDERS if args.fetch or n not in FETCHED]
    failures: list[str] = []
    for name in names:
        case = CASE_BUILDERS[name]()
        if args.variant:
            keep = tuple(v for v in case.variants if v.key in args.variant)
            case = dataclasses.replace(case, variants=keep)
        if args.check:
            with tempfile.TemporaryDirectory() as tmp:
                solved = write_case(case, Path(tmp), args.pandapower, args.benchmark)
                diffs = _compare_trees(
                    Path(tmp) / case.directory, args.root / case.directory
                )
                failures += [f"{name}: {d}" for d in diffs]
        else:
            solved = write_case(case, args.root, args.pandapower, args.benchmark)
        if args.summary:
            print(f"\n### {name}\n")
            print("\n".join(summary_lines(solved)))
            for s in solved:
                if s.cross:
                    print(f"  {s.variant.key}: {s.cross}")
    for f in failures:
        print(f"FAIL {f}", file=sys.stderr)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
