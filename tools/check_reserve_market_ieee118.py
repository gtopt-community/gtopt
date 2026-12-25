#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Large integration test: a reserve-market day on IEEE 118.

Builds a 24-hour day on ``cases/ieee_118b`` (DC OPF, monolithic) with a
synthetic SSCC layer, solves it under both clearing rules and checks the
market outputs.  Everything added is synthetic:

* hourly load = the case load times a daily profile;
* commitments (pmin 30 %, no-load and start-up costs) on the units of
  200 MW and more;
* one reserve zone (up 4 %, down 2 % of the peak load) with provisions
  (20 % of pmax each direction) on every unit;
* a ``rules: "cen"`` book: CPF+ / CPF- (gamma 0.8), eight business groups,
  technologies by cost (coal / ccgt / ocgt with caps theta), offers on
  the five CEN blocks for two thirds of the units, priced from theta by
  fixed fractions (two decimals), some above the non-pivotal cap
  theta + delta (always removed) and an operator delta of 0.5.

Checks per clearing rule (``hard_priority`` and ``cap_penalty``, the
settlement on):

* the solve is optimal;
* the audit has one row per offer; every offer above theta + delta is
  removed, every kept offer is at or below its cap;
* every stage-2 award is between 0 and the offered capacity, its payment
  is price x gamma x MW x hours;
* the bidder MW never exceeds the requirement, and equals the sum of the
  awards of its (service, hour).

``--days N`` (N > 1) builds an N-day horizon with a **per-day book**:
every offer carries ``day`` (the market's auction-day index), the units
that bid and the price fractions rotate from day to day, and the checks
use the offers in scope on each day (audit rows per day, prices by
day).

``--case-dir`` runs the same checks on an external case that already has
a ``ReserveMarket`` (any case directory with an offer book); the
synthetic layer is then not added.

``--base`` builds the synthetic day on another network of the same
layout (e.g. ``cases/ieee_57b/ieee_57b.json``, the reduced tier of the
fast gate) and ``--any-solver`` runs it on the solver gtopt picks
(``$GTOPT_SOLVER`` or the priority default) instead of requiring CPLEX.
A small network is not a small MIP for every solver: on the IEEE 57 day
HiGHS finds the optimum early but proves the bound slowly, so the ctest
reduced tier pins ``GTOPT_SOLVER=cplex`` instead.

Exit 0 = pass, 1 = check failed, 2 = run / input error, 77 = skipped
(no CPLEX plugin: the case is a MIP and these checks run on CPLEX only).
"""

from __future__ import annotations

import argparse
import csv
import json
import os
import shutil
import subprocess
import sys
from collections import defaultdict
from pathlib import Path

import gtopt_result_stream

TOL = 1e-5
REPO = Path(__file__).resolve().parent.parent
IEEE118 = REPO / "cases" / "ieee_118b" / "ieee_118b.json"
PROFILE = [0.62, 0.58, 0.56, 0.55, 0.57, 0.63, 0.72, 0.82, 0.90, 0.95,
           0.98, 1.00, 0.99, 0.97, 0.95, 0.94, 0.96, 1.00, 0.99, 0.95,
           0.90, 0.82, 0.73, 0.66]  # fmt: skip
THETA = {"coal": 4.5, "ccgt": 5.0, "ocgt": 7.0}
DELTA = 0.5
FRACTIONS = [0.55, 0.70, 0.85, 1.05, 0.60]  # per CEN block; 1.05 > theta
CEN_BLOCKS = ["B1", "B2", "B3", "B4", "B5"]


def technology(gcost: float) -> str:
    if gcost < 25.0:
        return "coal"
    if gcost < 40.0:
        return "ccgt"
    return "ocgt"


def build_case(rule: str, days: int = 1, base: Path = IEEE118) -> dict:
    """``base`` (IEEE 118) + 24 h x ``days`` + the synthetic market layer.

    With ``days`` > 1 the book is per day: each offer has ``day``, and
    the bidders and prices differ between days.
    """
    planning = json.loads(base.read_text())
    opts = planning["options"]
    opts["method"] = "monolithic"
    opts.pop("cascade_options", None)
    opts["model_options"] = {
        "use_single_bus": False,
        "use_kirchhoff": True,
        "scale_objective": 1000,
        "demand_fail_cost": 1000,
    }
    opts["reserve_market_options"] = {
        "clearing_rule": rule,
        "delta_array": [
            {"service": s, "block": b, "delta": DELTA}
            for s in ("CPF+", "CPF-")
            for b in CEN_BLOCKS
        ],
    }
    planning["simulation"] = {
        "block_array": [{"uid": h + 1, "duration": 1} for h in range(24 * days)],
        "stage_array": [{"uid": 1, "first_block": 0, "count_block": 24 * days}],
        "scenario_array": [{"uid": 1}],
    }
    system = planning["system"]
    peak = 0.0
    for d in system["demand_array"]:
        base = float(d["lmax"][0][0])
        d["lmax"] = [[round(base * f, 3) for f in PROFILE * days]]
        peak += base
    gens = system["generator_array"]
    system["commitment_array"] = [
        {
            "uid": i + 1,
            "name": f"uc_{g['name']}",
            "generator": g["name"],
            "pmin": round(0.3 * g["pmax"], 3),
            "noload_cost": round(2.0 * g["pmax"], 1),
            "startup_cost": round(10.0 * g["pmax"], 1),
        }
        for i, g in enumerate(x for x in gens if x["pmax"] >= 200.0)
    ]
    system["reserve_zone_array"] = [
        {
            "uid": 1,
            "name": "sen",
            "urreq": round(0.04 * peak, 1),
            "drreq": round(0.02 * peak, 1),
            "urcost": 5000,
            "drcost": 5000,
        }
    ]
    system["reserve_provision_array"] = [
        {
            "uid": g["uid"],
            "name": f"rp_{g['name']}",
            "generator": g["name"],
            "reserve_zones": ["sen"],
            "urmax": round(0.2 * g["pmax"], 3),
            "drmax": round(0.2 * g["pmax"], 3),
            "ur_provision_factor": 1,
            "dr_provision_factor": 1,
        }
        for g in gens
    ]
    configs = []
    capacities = []
    offers = []
    for k, g in enumerate(gens):
        tech = technology(float(g["gcost"]))
        cfg = f"c_{g['name']}"
        configs.append(
            {
                "name": cfg,
                "participant": f"p_{g['name']}",
                "generator": g["name"],
                "technology": tech,
            }
        )
        for svc, share in (("CPF+", 0.15), ("CPF-", 0.10)):
            capacities.append(
                {
                    "configuration": cfg,
                    "service": svc,
                    "max_mw": round(share * g["pmax"], 1),
                }
            )
        for day in range(days):
            if (k + day) % 3 == 2:
                continue  # one unit in three does not bid (rotates by day)
            for b, block in enumerate(CEN_BLOCKS):
                for svc in ("CPF+", "CPF-"):
                    frac = FRACTIONS[(b + k + day) % len(FRACTIONS)]
                    if k % 11 == 0 and b == 3:
                        frac = 1.5  # above theta + delta: always removed
                    offer = {
                        "configuration": cfg,
                        "service": svc,
                        "block": block,
                        "price": round(THETA[tech] * frac, 2),
                    }
                    if days > 1:
                        offer["day"] = day
                    offers.append(offer)
    system["reserve_market_array"] = [
        {
            "uid": 1,
            "name": "sscc118",
            "rules": "cen",
            "auction_day": "synthetic",
            "bases_version": "synthetic",
            "service_array": [
                {"name": "CPF+", "reserve_zone": "sen", "direction": "up"},
                {
                    "name": "CPF-",
                    "reserve_zone": "sen",
                    "direction": "dn",
                    "gamma": 0.8,
                },
            ],
            "participant_array": [
                {"name": f"p_{g['name']}", "group": f"G{k % 8}"}
                for k, g in enumerate(gens)
            ],
            "configuration_array": configs,
            "capacity_array": capacities,
            "theta_array": [
                {"technology": t, "service": s, "theta": th}
                for t, th in THETA.items()
                for s in ("CPF+", "CPF-")
            ],
            "offer_array": offers,
        }
    ]
    return planning


def read_rows(path: Path) -> list[dict[str, str]]:
    with path.open(newline="") as fh:
        return list(csv.DictReader(fh))


def find_table(stem: Path) -> Path | None:
    """``<stem>.parquet`` or ``<stem>.csv`` (the market tables follow
    ``output_format``), whichever exists."""
    for ext in (".parquet", ".csv"):
        cand = stem.with_name(stem.name + ext)
        if cand.exists():
            return cand
    return None


def read_table(path: Path) -> list[dict[str, str]]:
    """Rows of a Parquet or CSV table as ``{column: text}``."""
    if path.suffix == ".parquet":
        # pylint: disable-next=import-outside-toplevel
        import pyarrow.parquet as pq

        return [
            {k: "" if v is None else str(v) for k, v in row.items()}
            for row in pq.read_table(path).to_pylist()
        ]
    return read_rows(path)


def has_output(out: Path, stem: str) -> bool:
    """True when stream ``ReserveMarket/<stem>`` exists, in any layout."""
    return gtopt_result_stream.has_stream(out, f"ReserveMarket/{stem}")


def long_values(out: Path, stem: str) -> dict[tuple[int, int], float]:
    """``{(block, uid): value}`` of stream ``ReserveMarket/<stem>``.

    Every scene / phase shard of either ``output_partition`` layout (CSV
    or Parquet) is read, through ``gtopt_shared.output_reader``; ``{}``
    when the stream is absent.
    """
    return gtopt_result_stream.block_uid_values(out, f"ReserveMarket/{stem}")


CEN_HOURS = [(0, 6), (6, 10), (10, 17), (17, 21), (21, 24)]


def market_blocks(market: dict) -> list[tuple[str, float, float]]:
    """Offer blocks ``(name, start_hour, end_hour)`` of a market."""
    if market.get("rules") == "cen":
        return [(n, lo, hi) for n, (lo, hi) in zip(CEN_BLOCKS, CEN_HOURS)]
    blocks = market.get("block_array") or [{"name": "ALL"}]
    return [
        (b["name"], float(b.get("start_hour", 0)), float(b.get("end_hour", 24)))
        for b in blocks
    ]


def offer_block(blocks: list[tuple[str, float, float]], hour: int) -> str:
    """Offer block of a 1-h model block starting at ``hour`` (clock hours)."""
    for name, lo, hi in blocks:
        if lo <= hour % 24 < hi:
            return name
    return ""


def time_scope(planning: dict) -> bool:
    """``reserve_market_options.offer_time_scope`` (default true)."""
    rmo = planning.get("options", {}).get("reserve_market_options", {})
    return bool(rmo.get("offer_time_scope", True))


def offer_day(offer: dict, scoped: bool) -> int | None:
    """Auction day of an offer (None = every day)."""
    day = offer.get("day")
    return int(day) if scoped and day is not None else None


def check_audit(
    audit: list[dict[str, str]], market: dict, label: str, scoped: bool = True
) -> list[str]:
    fails: list[str] = []
    days = {r["day"] for r in audit}
    offers = market.get("offer_array", [])
    expected = sum(
        1 for d in days for o in offers if offer_day(o, scoped) in (None, int(d))
    )
    if len(audit) != expected:
        fails.append(
            f"{label}: audit rows {len(audit)} != offers in scope {expected} "
            f"over {len(days)} day(s)"
        )
    for r in audit:
        if r["day"] not in days:
            continue
        offer_rows = [
            o
            for o in offers
            if o["configuration"] == r["configuration"]
            and o["service"] == r["service"]
            and o["block"] == r["block"]
            and offer_day(o, scoped) in (None, int(r["day"]))
        ]
        if len(offer_rows) != 1:
            fails.append(f"{label}: audit row without its scoped offer: {r}")
    for r in audit:
        price = float(r["price"])
        if r["decision"] == "kept" and price > float(r["cap"]) + TOL:
            fails.append(f"{label}: kept offer above its cap: {r}")
        if price > float(r["vmres"]) + TOL and r["decision"] == "kept":
            fails.append(f"{label}: offer above VMres kept: {r}")
    return fails


def check_outputs(out: Path, planning: dict, label: str) -> list[str]:
    """Return the list of failures of one solved run."""
    status = read_rows(out / "solution.csv")
    if not status or status[0].get("status_name") != "optimal":
        return [f"{label}: solve not optimal ({status[:1]})"]
    fails: list[str] = []
    for market in planning["system"].get("reserve_market_array", []):
        name = market["name"]
        audit_path = find_table(out / "ReserveMarket" / f"{name}_offer_audit")
        if audit_path is None:
            fails.append(f"{label}: missing {name}_offer_audit.(parquet|csv)")
            continue
        scoped = time_scope(planning)
        fails += check_audit(read_table(audit_path), market, label, scoped)
        start_hour = float(market.get("start_hour", 0.0))

        services = market["service_array"]
        configs = market["configuration_array"]
        gamma = [float(s.get("gamma", 1.0)) for s in services]
        avail: dict[tuple[str, str, int | None], float] = {
            (
                c["configuration"],
                c["service"],
                offer_day(c, scoped),
            ): float(c["max_mw"]) - float(c.get("limitation", 0.0))
            for c in market.get("capacity_array", [])
        }
        price: dict[tuple[str, str, str, int | None], float] = {
            (
                o["configuration"],
                o["service"],
                o["block"],
                offer_day(o, scoped),
            ): float(o["price"])
            for o in market.get("offer_array", [])
        }
        stems = ("award_sol", "payment_sol", "bidder_mw_sol", "requirement_sol")
        if not all(has_output(out, stem) for stem in stems):
            fails.append(f"{label}: settlement outputs missing")
            continue
        award = long_values(out, "award_sol")
        pay = long_values(out, "payment_sol")
        bidder_mw = long_values(out, "bidder_mw_sol")
        req = long_values(out, "requirement_sol")
        blocks = market_blocks(market)
        sums: dict[tuple[int, int], float] = defaultdict(float)
        for (block, uid), mw in award.items():
            ci, si = divmod(uid - 1, len(services))
            cfg = configs[ci]["name"]
            svc = services[si]["name"]
            where = f"{cfg}/{svc} block {block}"
            day = int((start_hour + block - 1) // 24)
            if mw < -TOL:
                fails.append(f"{label}: negative award {mw} {where}")
            cap = avail.get((cfg, svc, day), avail.get((cfg, svc, None), 0.0))
            if mw > cap + TOL:
                fails.append(f"{label}: award {mw} above the offer {where}")
            ob = offer_block(blocks, int(start_hour) + block - 1)
            b = price.get((cfg, svc, ob, day), price.get((cfg, svc, ob, None)))
            if b is None and mw > TOL:
                fails.append(
                    f"{label}: award {mw} without an offer of day {day} {where}"
                )
            expected = (b or 0.0) * gamma[si] * mw
            got = pay.get((block, uid), 0.0)
            if abs(got - expected) > 1e-4 * max(1.0, abs(expected)):
                fails.append(f"{label}: payment {got} != {expected} {where}")
            sums[(block, si + 1)] += mw
        for (block, suid), w in bidder_mw.items():
            r = req.get((block, suid), 0.0)
            if w > r + 1e-4:
                fails.append(f"{label}: bidder MW {w} > requirement {r}")
            s = sums.get((block, suid), 0.0)
            if abs(s - w) > 1e-4 * max(1.0, w):
                fails.append(
                    f"{label}: sum of awards {s} != bidder MW {w} "
                    f"(block {block}, service {services[suid - 1]['name']})"
                )
    return fails


def run_gtopt(
    gtopt: str, planning: dict, work: Path, label: str, any_solver: bool = False
) -> Path:
    work.mkdir(parents=True, exist_ok=True)
    case = work / f"{label}.json"
    case.write_text(json.dumps(planning))
    out = work / f"out_{label}"
    if out.exists():
        shutil.rmtree(out)
    cmd = [
        gtopt,
        str(case),
        "--output-directory",
        str(out),
        "--set",
        "solver_options.deterministic_parallel=true",
    ]
    env = dict(os.environ)
    if not any_solver:
        env.setdefault("GTOPT_SOLVER", "cplex")
    proc = subprocess.run(
        cmd, cwd=work, env=env, capture_output=True, text=True, check=False
    )
    if proc.returncode != 0:
        sys.stderr.write(proc.stdout[-4000:] + proc.stderr[-4000:])
        raise RuntimeError(f"{label}: gtopt exited {proc.returncode}")
    return out


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--gtopt", required=True)
    ap.add_argument("--work-dir", required=True, type=Path)
    ap.add_argument(
        "--case-dir",
        type=Path,
        help="external case with a ReserveMarket (planning JSON inside)",
    )
    ap.add_argument(
        "--days",
        type=int,
        default=1,
        help="synthetic horizon in days; > 1 = a per-day (scoped) book",
    )
    ap.add_argument(
        "--base",
        type=Path,
        default=IEEE118,
        help="network the synthetic day is built on (default: IEEE 118)",
    )
    ap.add_argument(
        "--any-solver",
        action="store_true",
        help="run on the solver gtopt picks instead of requiring CPLEX "
        "(for a small --base)",
    )
    args = ap.parse_args(argv)

    if not args.any_solver:
        solver = os.environ.get("GTOPT_SOLVER", "cplex")
        listed = subprocess.run(
            [args.gtopt, "--solvers"], capture_output=True, text=True, check=False
        )
        if solver not in (listed.stdout + listed.stderr):
            print(f"SKIP: solver '{solver}' not available")
            return 77
        if solver != "cplex" and os.environ.get("GTOPT_LARGE_MIP_ANY_SOLVER") != "1":
            print(
                "SKIP: the IEEE 118 market day is a large MIP and runs with "
                "CPLEX only (GTOPT_LARGE_MIP_ANY_SOLVER=1 forces "
                f"'{solver}')"
            )
            return 77

    try:
        fails: list[str] = []
        if args.case_dir:
            jsons = sorted(args.case_dir.glob("*.json"))
            if not jsons:
                print(f"no planning JSON in {args.case_dir}", file=sys.stderr)
                return 2
            planning = json.loads(jsons[0].read_text())
            if not planning.get("system", {}).get("reserve_market_array"):
                print("the case has no ReserveMarket", file=sys.stderr)
                return 2
            out = args.work_dir / "out_case"
            subprocess.run(
                [
                    args.gtopt,
                    str(jsons[0]),
                    "--output-directory",
                    str(out),
                ],
                cwd=args.case_dir,
                check=True,
            )
            fails += check_outputs(out, planning, "case")
        else:
            for rule in ("hard_priority", "cap_penalty"):
                planning = build_case(rule, args.days, args.base)
                label = rule if args.days == 1 else f"{rule}_{args.days}d"
                out = run_gtopt(
                    args.gtopt, planning, args.work_dir, label, args.any_solver
                )
                fails += check_outputs(out, planning, label)
    except (OSError, RuntimeError, subprocess.CalledProcessError) as exc:
        print(f"run error: {exc}", file=sys.stderr)
        return 2
    for f in fails:
        print("FAIL:", f)
    print("PASS" if not fails else f"{len(fails)} failure(s)")
    return 0 if not fails else 1


if __name__ == "__main__":
    sys.exit(main())
