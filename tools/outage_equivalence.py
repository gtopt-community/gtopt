#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Equivalence check of ``Line.scenario_in_service`` (per-scenario outages).

A stochastic run whose scenarios open different sets of lines must give,
scenario by scenario, the same dispatch, flows, unserved load and bus
prices as separate deterministic runs of the same network with those
lines removed (or opened with ``in_service = 0``).  Three checks:

(a) operation:  stochastic vs. deterministic runs, per scenario
    (generation, line flows, unserved load, bus duals) and
    ``obj_stoch = Σ_s p_s · obj_s``;
(b) investment: the stochastic expansion (shared across scenarios) is
    fixed as installed capacity and each scenario re-run on its own:
    same per-scenario operation and ``obj_stoch = capex + Σ_s p_s · opex_s``
    (integer-module Garver, ``cases/invest_garver_6b/invest_garver_mip``;
    ``--candidate-kvl plain|disjunctive``);
(c) zero rating: on a meshed case, ``tmax = 0`` (the old DLR-zero
    workaround) keeps the line's KVL row, so it differs from opening.

Cases (``--case``): ``garver`` (``cases/invest_garver_6b``), ``ieee24``
(``cases/ieee_24b_rts``), ``rts_gmlc`` (the RTS-GMLC MATPOWER network
shipped with PowerModelsWildfire, see ``psps_ops_benchmark.py``; DC OPF
with the linearised ``gencost``) and ``ldf_tiny``
(``cases/ldf_tiny``, LinDistFlow feeder).  Outage sets are picked from
the base run: scenario 2 opens the most loaded line, scenario 3 the
second, scenario 4 the third in the first half of the blocks only.

Exit status 0 when every check passes.
"""

from __future__ import annotations

import argparse
import copy
import csv
import json
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(Path(__file__).resolve().parent))

import psps_ops_benchmark as ops  # pylint: disable=wrong-import-position

CASE_FILES = {
    "garver": REPO / "cases/invest_garver_6b/invest_garver_lp.json",
    "ieee24": REPO / "cases/ieee_24b_rts/ieee_24b_rts.json",
    "ldf_tiny": REPO / "cases/ldf_tiny/ldf_tiny.json",
}
# Check (b) runs on the integer-module Garver variant.  With continuous
# modules and ``candidate_line_kvl_disjunctive`` a fractional build relaxes
# the candidate's KVL row (|θa − θb − x·f| ≤ M·(1 − C/C_max)): the
# stochastic optimum may use a partly built line with a loose KVL row,
# which a fixed plain line with full KVL cannot reproduce.  With integer
# modules every candidate is either built (exact KVL) or not, so freezing
# the plan reproduces the stochastic model exactly under both candidate
# KVL forms (``--candidate-kvl``).
INVEST_CASE_FILE = REPO / "cases/invest_garver_6b/invest_garver_mip.json"
CANDIDATE_KVL = ("plain", "disjunctive")
CASES = ("garver", "ieee24", "rts_gmlc", "ldf_tiny")
HOURS_PER_YEAR = 8760.0
INVEST_TOL = 1e-5  # check (b): installed MW come back with 8 significant digits
COMPARED = (
    ("Generator", "generation_sol"),
    ("Line", "flow_sol"),
    ("Demand", "fail_sol"),
    ("Bus", "balance_dual"),
)
EXPANSION_KEYS = ("expcap", "expmod", "annual_capcost", "capmax")

Values = dict[tuple[int, int, int, int], float]  # (scenario, stage, block, uid)


# ── case building ──────────────────────────────────────────────────────


def _linear_cost(row: list[float]) -> float:
    """Average marginal cost [$/MWh] of a MATPOWER ``gencost`` row."""
    model, ncost = int(row[0]), int(row[3])
    if model == 1:  # piecewise linear: (p, f) points
        pts = row[4 : 4 + 2 * ncost]
        p0, f0, p1, f1 = pts[0], pts[1], pts[-2], pts[-1]
        return (f1 - f0) / (p1 - p0) if p1 != p0 else 0.0
    coeffs = row[4 : 4 + ncost]  # polynomial, highest order first
    return coeffs[-2] if ncost >= 2 else 0.0


def rts_gmlc_case(m_file: Path) -> dict[str, Any]:
    """DC OPF of the RTS-GMLC MATPOWER network (gtopt JSON)."""
    text = m_file.read_text(encoding="utf-8")
    net = ops.parse_matpower(text)
    gencost = ops._matrix(text, "gencost") or []  # pylint: disable=protected-access
    bus_ids, gen_ids, br_ids = ops.active_elements(net)
    buses = [
        {
            "uid": int(net.buses[i - 1]["bus_i"]),
            "name": f"b{int(net.buses[i - 1]['bus_i'])}",
        }
        for i in bus_ids
    ]
    gens = []
    for k in gen_ids:
        g = net.gens[k - 1]
        gens.append(
            {
                "uid": k,
                "name": f"g{k}",
                "bus": f"b{int(g['bus'])}",
                "pmin": 0.0,
                "pmax": g["pmax"],
                "capacity": g["pmax"],
                "gcost": round(_linear_cost(gencost[k - 1]), 6) if gencost else 0.0,
            }
        )
    demands = [
        {
            "uid": n + 1,
            "name": f"d{ld['bus']}",
            "bus": f"b{ld['bus']}",
            "lmax": [[ld["pd"]]],
        }
        for n, ld in enumerate(ops.loads(net))
        if ld["pd"] > 0
    ]
    lines = []
    for k in br_ids:
        br = net.branches[k - 1]
        rate = br["rate_a"] or 9999.0
        lines.append(
            {
                "uid": k,
                "name": f"l{k}",
                "bus_a": f"b{int(br['fbus'])}",
                "bus_b": f"b{int(br['tbus'])}",
                "reactance": ops.dc_reactance(br["r"], br["x"]) / net.base_mva,
                "tmax_ab": rate,
                "tmax_ba": rate,
            }
        )
    return {
        "options": {
            "model_options": {
                "use_single_bus": False,
                "use_kirchhoff": True,
                "scale_objective": 1000,
                "demand_fail_cost": 1000,
            }
        },
        "simulation": {
            "block_array": [{"uid": 1, "duration": 1}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {
            "name": "rts_gmlc_dc",
            "bus_array": buses,
            "generator_array": gens,
            "demand_array": demands,
            "line_array": lines,
        },
    }


def load_case(name: str, m_file: Path | None) -> dict[str, Any]:
    """The base (single-scenario) case."""
    if name == "rts_gmlc":
        if m_file is None:
            raise ValueError("rts_gmlc needs --rts-file (or network access)")
        return rts_gmlc_case(m_file)
    return json.loads(CASE_FILES[name].read_text(encoding="utf-8"))


def normalise(case: dict[str, Any], kirchhoff_mode: str | None) -> dict[str, Any]:
    """Monolithic CSV run; ``kirchhoff_mode`` set unless LinDistFlow."""
    case = copy.deepcopy(case)
    opts = case.setdefault("options", {})
    opts.pop("cascade_options", None)
    opts["method"] = "monolithic"
    opts["output_format"] = "csv"
    opts["output_compression"] = "uncompressed"
    mo = opts.setdefault("model_options", {})
    mo["use_single_bus"] = False
    mo["use_kirchhoff"] = True
    if kirchhoff_mode and mo.get("network_model") != "lindistflow":
        mo["kirchhoff_mode"] = kirchhoff_mode
    sim = case["simulation"]
    sim["scenario_array"] = [{"uid": 1, "probability_factor": 1}]
    tie_break(case)
    return case


TIE_EPS = 1e-4  # $/MWh per uid: removes exact cost ties between units


def tie_break(case: dict[str, Any]) -> None:
    """Make the optimum unique: distinct generator and curtailment costs.

    Units with equal ``gcost`` (or demands sharing ``demand_fail_cost``)
    give alternative optima, and two solves may return different vertices
    with the same objective.  The same perturbation goes into the
    stochastic and the deterministic runs, so the comparison stays exact.
    """
    sys_ = case["system"]
    for g in sys_.get("generator_array", []):
        if isinstance(g.get("gcost", 0.0), (int, float)):
            g["gcost"] = float(g.get("gcost", 0.0)) + TIE_EPS * int(g["uid"])
    dfc = float(case["options"]["model_options"].get("demand_fail_cost", 1000.0))
    for d in sys_.get("demand_array", []):
        if "fcost" not in d:
            d["fcost"] = dfc + TIE_EPS * int(d["uid"])


def freeze_investment(
    case: dict[str, Any],
    installed: dict[int, float] | None,
    keep_unbuilt: bool = False,
) -> dict[str, Any]:
    """Drop expansion data; ``installed`` (uid → MW) becomes ``capacity``.

    Lines left with no capacity are removed (candidates never built),
    unless ``keep_unbuilt``: gtopt keeps the KVL row of an unbuilt
    candidate line under Kirchhoff (a zero-rated tie), so the fixed runs
    of check (b) keep them to reproduce the stochastic model exactly.
    """
    case = copy.deepcopy(case)
    for arr in ("line_array", "generator_array", "battery_array"):
        for elem in case["system"].get(arr, []):
            has_exp = any(k in elem for k in EXPANSION_KEYS)
            for k in EXPANSION_KEYS:
                elem.pop(k, None)
            if installed is not None and arr == "line_array" and has_exp:
                cap = float(installed.get(int(elem["uid"]), elem.get("capacity", 0.0)))
                elem["capacity"] = cap
                # Without expansion data ``capacity`` no longer creates the
                # capacity column that bounds the flow; the rating does.
                for key in ("tmax_ab", "tmax_ba"):
                    if isinstance(elem.get(key, cap), (int, float)):
                        elem[key] = min(float(elem.get(key, cap)), cap)
    if keep_unbuilt:
        return case
    case["system"]["line_array"] = [
        ln for ln in case["system"]["line_array"] if ln.get("capacity", 1.0) > 0.0
    ]
    return case


def invest_base(
    raw: dict[str, Any], mode: str, candidate_kvl: str
) -> tuple[dict[str, Any], bool]:
    """Check (b) base case and whether its fixed runs keep unbuilt lines.

    ``candidate_kvl = "plain"`` (the gtopt default) keeps the KVL row of
    an unbuilt candidate line (a zero-rated tie), so the fixed runs keep
    those lines; ``"disjunctive"`` drops the row of an unbuilt candidate
    (no flow, no KVL), so the fixed runs remove them.
    """
    if candidate_kvl not in CANDIDATE_KVL:
        raise ValueError(f"candidate_kvl must be one of {CANDIDATE_KVL}")
    base = normalise(raw, mode)
    disjunctive = candidate_kvl == "disjunctive"
    base["options"]["model_options"]["candidate_line_kvl_disjunctive"] = disjunctive
    return base, not disjunctive


def stage_blocks(case: dict[str, Any]) -> list[int]:
    """Number of blocks of each stage."""
    return [int(st.get("count_block", 1)) for st in case["simulation"]["stage_array"]]


def total_hours(case: dict[str, Any]) -> float:
    return sum(float(b.get("duration", 1.0)) for b in case["simulation"]["block_array"])


@dataclass
class Outage:
    """Lines opened in one scenario; ``partial`` = first half of each stage only."""

    lines: list[str] = field(default_factory=list)
    partial: bool = False


def _replicate_stb(obj: Any, n: int) -> None:
    """Replicate single-scenario 3-level inline schedules to ``n`` scenarios."""
    if isinstance(obj, dict):
        for k, v in obj.items():
            if (
                isinstance(v, list)
                and len(v) == 1
                and isinstance(v[0], list)
                and v[0]
                and isinstance(v[0][0], list)
            ):
                obj[k] = [copy.deepcopy(v[0]) for _ in range(n)]
            else:
                _replicate_stb(v, n)
    elif isinstance(obj, list):
        for v in obj:
            _replicate_stb(v, n)


def _flag(nblocks: list[int], out: bool, partial: bool) -> list[list[int]]:
    """(stage, block) 0/1 matrix of one scenario."""
    rows = []
    for nb in nblocks:
        half = max(1, nb // 2)
        rows.append([0 if out and (not partial or b < half) else 1 for b in range(nb)])
    return rows


def stochastic(case: dict[str, Any], outages: list[Outage]) -> dict[str, Any]:
    """One scenario per outage set, equal probability."""
    case = copy.deepcopy(case)
    n = len(outages)
    case["simulation"]["scenario_array"] = [
        {"uid": s + 1, "probability_factor": 1.0 / n} for s in range(n)
    ]
    _replicate_stb(case["system"], n)
    nb = stage_blocks(case)
    for ln in case["system"]["line_array"]:
        if not any(ln["name"] in o.lines for o in outages):
            continue
        ln["scenario_in_service"] = [
            _flag(nb, ln["name"] in o.lines, o.partial) for o in outages
        ]
    return case


def deterministic(
    case: dict[str, Any], outage: Outage, scenario_uid: int, how: str
) -> dict[str, Any]:
    """Single-scenario run of one outage set: ``remove`` or ``in_service``."""
    case = copy.deepcopy(case)
    case["simulation"]["scenario_array"] = [
        {"uid": scenario_uid, "probability_factor": 1}
    ]
    nb = stage_blocks(case)
    if how == "remove":
        case["system"]["line_array"] = [
            ln for ln in case["system"]["line_array"] if ln["name"] not in outage.lines
        ]
    else:
        for ln in case["system"]["line_array"]:
            if ln["name"] in outage.lines:
                ln["in_service"] = _flag(nb, True, outage.partial)
    return case


def zero_rating(case: dict[str, Any], lines: list[str]) -> dict[str, Any]:
    """The workaround: the line stays in the network with a zero rating."""
    case = copy.deepcopy(case)
    for ln in case["system"]["line_array"]:
        if ln["name"] in lines:
            ln["tmax_ab"] = 0.0
            ln["tmax_ba"] = 0.0
            ln.pop("capacity", None)
    return case


# ── running and reading ────────────────────────────────────────────────


@dataclass
class Run:
    obj: float
    values: dict[str, Values]


def _read(path: Path) -> Values:
    out: Values = {}
    with path.open(newline="") as fh:
        for row in csv.DictReader(fh):
            key = (
                int(row["scenario"]),
                int(row["stage"]),
                int(row["block"]),
                int(row["uid"]),
            )
            out[key] = float(row["value"])
    return out


def _files(out: Path, cls: str, stem: str) -> list[Path]:
    return sorted((out / cls).glob(f"{stem}*.csv")) if (out / cls).is_dir() else []


def run(case: dict[str, Any], path: Path, gtopt: Path, solver: str | None) -> Run:
    """Solve ``case`` (written to ``path``) and read the compared outputs."""
    path = path.resolve()
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(case, indent=1), encoding="utf-8")
    out = path.parent / f"output_{path.stem}"
    cmd = [str(gtopt), str(path), "-d", str(out)]
    if solver:
        cmd += ["--solver", solver]
    proc = subprocess.run(cmd, check=False, cwd=path.parent, stdout=subprocess.DEVNULL)
    if proc.returncode != 0 or not (out / "solution.csv").exists():
        raise SolveError(f"{path.name}: gtopt exit {proc.returncode}")
    with (out / "solution.csv").open(newline="") as fh:
        rows = list(csv.DictReader(fh))
    if any(r["status_name"] != "optimal" for r in rows):
        raise SolveError(f"{path.name}: not optimal")
    values: dict[str, Values] = {}
    for cls, stem in (*COMPARED, ("Line", "capainst_sol")):
        merged: Values = {}
        for f in _files(out, cls, stem):
            merged.update(_read(f))
        values[f"{cls}.{stem}"] = merged
    return Run(obj=sum(float(r["obj_value"]) for r in rows), values=values)


def top_lines(base: Run, case: dict[str, Any], k: int) -> list[str]:
    """Names of the ``k`` lines with the largest |flow| in ``base`` (k < 0: all)."""
    peak: dict[int, float] = {}
    for (_, _, _, uid), v in base.values["Line.flow_sol"].items():
        peak[uid] = max(peak.get(uid, 0.0), abs(v))
    names = {int(ln["uid"]): ln["name"] for ln in case["system"]["line_array"]}
    ranked = sorted((u for u in peak if u in names), key=lambda u: -peak[u])
    return [names[u] for u in (ranked if k < 0 else ranked[:k])]


class SolveError(RuntimeError):
    """gtopt failed or returned a non-optimal status."""


def feasible_outages(
    base: dict[str, Any], closed: Run, k: int, wd: Path, args: argparse.Namespace
) -> list[str]:
    """The ``k`` most loaded lines whose removal leaves a feasible case.

    A radial LinDistFlow feeder cut at a loaded line leaves an island with
    reactive load and no reactive source (reactive load is not
    curtailable), which is infeasible in both the stochastic and the
    deterministic run; such lines are skipped.
    """
    picked: list[str] = []
    for ln in top_lines(closed, base, -1):
        if len(picked) == k:
            break
        probe = deterministic(base, Outage([ln]), 1, "remove")
        try:
            run(probe, wd / f"probe_{ln}.json", args.gtopt, args.solver)
        except SolveError:
            continue
        picked.append(ln)
    return picked


# ── comparison ─────────────────────────────────────────────────────────


@dataclass
class Report:
    lines: list[str] = field(default_factory=list)
    failures: int = 0

    def ok(self, cond: bool, msg: str) -> None:
        self.lines.append(("PASS " if cond else "FAIL ") + msg)
        if not cond:
            self.failures += 1


def _close(a: float, b: float, tol: float) -> bool:
    return abs(a - b) <= tol * max(1.0, abs(a), abs(b))


def compare_scenario(
    stoch: Run, det: Run, scen: int, tol: float, skip: tuple[str, ...] = ()
) -> list[str]:
    """Mismatches of scenario ``scen`` of ``stoch`` vs. the run ``det``."""
    bad = []
    for cls, stem in COMPARED:
        key = f"{cls}.{stem}"
        if key in skip:
            continue
        sv = {k[1:]: v for k, v in stoch.values[key].items() if k[0] == scen}
        dv = {k[1:]: v for k, v in det.values[key].items()}
        for idx in sorted(set(sv) | set(dv)):
            a, b = sv.get(idx, 0.0), dv.get(idx, 0.0)
            if not _close(a, b, tol):
                bad.append(f"{key}{idx}: stoch {a:.6g} vs det {b:.6g}")
    return bad


def check_operation(  # pylint: disable=too-many-locals
    name: str, base: dict[str, Any], mode: str, args: argparse.Namespace, rep: Report
) -> None:
    """(a): per-scenario equivalence of the stochastic outage run."""
    wd: Path = args.work_dir / name / mode
    closed = run(base, wd / "closed.json", args.gtopt, args.solver)
    top = feasible_outages(base, closed, 3, wd, args)
    outages = [Outage()] + [Outage([ln]) for ln in top[:2]]
    if len(top) > 2:
        outages.append(Outage([top[2]], partial=True))
    stoch = run(stochastic(base, outages), wd / "stoch.json", args.gtopt, args.solver)
    expected = 0.0
    p = 1.0 / len(outages)
    for s, outage in enumerate(outages, start=1):
        hows = ("in_service",) if outage.partial else ("remove", "in_service")
        for how in hows:
            det = run(
                deterministic(base, outage, s, how),
                wd / f"det_s{s}_{how}.json",
                args.gtopt,
                args.solver,
            )
            bad = compare_scenario(stoch, det, s, args.tol)
            rep.ok(
                not bad,
                f"{name}/{mode} (a) s{s} {outage.lines or 'none'}"
                f"{' partial' if outage.partial else ''} vs {how}: "
                + (f"{len(bad)} mismatches, e.g. {bad[0]}" if bad else "identical"),
            )
            if how == hows[0]:
                expected += p * det.obj
    rep.ok(
        _close(stoch.obj, expected, args.tol),
        f"{name}/{mode} (a) obj stoch {stoch.obj:.10g} vs Σ p·obj_s {expected:.10g}",
    )
    if name != "ldf_tiny" and top:
        zero = run(
            zero_rating(base, [top[0]]), wd / "zero.json", args.gtopt, args.solver
        )
        opened = run(
            deterministic(base, Outage([top[0]]), 1, "remove"),
            wd / "open1.json",
            args.gtopt,
            args.solver,
        )
        diff = compare_scenario(zero, opened, 1, args.tol)
        rep.ok(
            bool(diff) and not _close(zero.obj, opened.obj, args.tol),
            f"{name}/{mode} (c) {top[0]} tmax=0 obj {zero.obj:.10g} vs opened "
            f"{opened.obj:.10g} ({len(diff)} differing values)",
        )


def check_investment(  # pylint: disable=too-many-locals
    name: str, raw: dict[str, Any], mode: str, args: argparse.Namespace, rep: Report
) -> None:
    """(b): fix the stochastic expansion, re-run each scenario separately."""
    wd: Path = args.work_dir / name / mode / f"invest_{args.candidate_kvl}"
    base, keep_unbuilt = invest_base(raw, mode, args.candidate_kvl)
    tag = f"{name}/{mode}/{args.candidate_kvl}"
    frozen0 = freeze_investment(base, None)
    closed = run(frozen0, wd / "closed.json", args.gtopt, args.solver)
    top = top_lines(closed, frozen0, 2)
    outages = [Outage()] + [Outage([ln]) for ln in top]
    stoch = run(stochastic(base, outages), wd / "stoch.json", args.gtopt, args.solver)
    installed: dict[int, float] = {}
    for (_, _, _, uid), v in stoch.values["Line.capainst_sol"].items():
        installed[uid] = max(installed.get(uid, 0.0), v)
    capex = 0.0
    years = total_hours(base) / HOURS_PER_YEAR
    for ln in base["system"]["line_array"]:
        uid = int(ln["uid"])
        if "annual_capcost" in ln and uid in installed:
            built = installed[uid] - float(ln.get("capacity", 0.0))
            capex += float(ln["annual_capcost"]) * built * years
    fixed = freeze_investment(base, installed, keep_unbuilt=keep_unbuilt)
    expected = capex
    for s, outage in enumerate(outages, start=1):
        det = run(
            deterministic(fixed, outage, s, "in_service"),
            wd / f"fixed_s{s}.json",
            args.gtopt,
            args.solver,
        )
        # Prices are not compared: with the investment free they carry its
        # marginal cost, with it fixed they are the operational prices.
        # The installed MW are re-read from the CSV output (8 significant
        # digits), so the fixed runs differ from the stochastic optimum by
        # that rounding (~1e-6 relative): compare at INVEST_TOL.
        bad = compare_scenario(
            stoch, det, s, max(args.tol, INVEST_TOL), skip=("Bus.balance_dual",)
        )
        rep.ok(
            not bad,
            f"{tag} (b) s{s} {outage.lines or 'none'} fixed investment: "
            + (f"{len(bad)} mismatches, e.g. {bad[0]}" if bad else "identical"),
        )
        expected += det.obj / len(outages)
    built_mw = sum(
        installed.get(int(ln["uid"]), 0.0) - float(ln.get("capacity", 0.0))
        for ln in base["system"]["line_array"]
        if "annual_capcost" in ln
    )
    rep.ok(
        _close(stoch.obj, expected, max(args.tol, INVEST_TOL)),
        f"{tag} (b) obj stoch {stoch.obj:.10g} vs capex {capex:.10g} "
        f"+ Σ p·opex_s = {expected:.10g} (built {built_mw:.6g} MW)",
    )


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n", maxsplit=1)[0])
    parser.add_argument("--case", choices=(*CASES, "all"), default="all")
    parser.add_argument(
        "--kirchhoff-mode", nargs="*", default=["node_angle", "cycle_basis"]
    )
    parser.add_argument(
        "--candidate-kvl",
        choices=CANDIDATE_KVL,
        default="plain",
        help="check (b): candidate-line KVL form "
        "(candidate_line_kvl_disjunctive false / true)",
    )
    parser.add_argument("--gtopt", type=Path, default=Path("gtopt"))
    parser.add_argument("--solver", default=None)
    parser.add_argument("--work-dir", type=Path, default=Path("outage_equivalence"))
    parser.add_argument(
        "--rts-file",
        type=Path,
        default=None,
        help="RTS_GMLC_risk.m (default: fetched, pinned)",
    )
    parser.add_argument(
        "--cache-dir", type=Path, default=Path.home() / ".cache/gtopt/psps_ops"
    )
    parser.add_argument("--tol", type=float, default=1e-6)
    args = parser.parse_args(argv)

    names = CASES if args.case == "all" else (args.case,)
    rep = Report()
    for name in names:
        m_file = args.rts_file
        if name == "rts_gmlc" and m_file is None:
            m_file = ops.fetch("RTS_GMLC_risk", args.cache_dir)
        raw = load_case(name, m_file)
        modes = ["lindistflow"] if name == "ldf_tiny" else args.kirchhoff_mode
        for mode in modes:
            km = None if name == "ldf_tiny" else mode
            base = normalise(raw, km)
            if name == "garver":
                invest_raw = json.loads(INVEST_CASE_FILE.read_text(encoding="utf-8"))
                check_investment(name, invest_raw, mode, args, rep)
                base = freeze_investment(base, _garver_lp_plan())
            check_operation(name, base, mode, args, rep)
    print("\n".join(rep.lines))
    print(f"{len(rep.lines) - rep.failures}/{len(rep.lines)} checks passed")
    return 1 if rep.failures else 0


def _garver_lp_plan() -> dict[int, float]:
    """Installed MW per line of the published Garver LP plan (golden run)."""
    out: dict[int, float] = {}
    for f in sorted(
        (REPO / "cases/invest_garver_6b/golden/lp/Line").glob("capainst_sol*.csv")
    ):
        for (_, _, _, uid), v in _read(f).items():
            out[uid] = max(out.get(uid, 0.0), v)
    return out


if __name__ == "__main__":
    sys.exit(main())
