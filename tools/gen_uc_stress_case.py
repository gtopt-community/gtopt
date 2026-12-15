#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Generate a user-constraint (PAMPL) stress case from cases/ieee_118b.

Builds a single-stage, single-scenario monolithic case with ``--blocks``
chronological 1-hour blocks and ``--constraints`` user constraints written
to a ``.pampl`` file, cycling over several constraint shapes:

* ``corridor``  -- sum of 4-8 explicit line flows <= cap
* ``zone``      -- sum of 3-8 explicit generator outputs <= cap
* ``ramp``      -- generation - generation_prev <= R (time coupling)
* ``filter``    -- sum(generator(all : bus >= a and bus <= b)) <= cap
* ``balance``   -- sum(demand(...).load) - sum(generator(...)) <= cap
* ``total``     -- sum(generator(all).generation) <= cap (54 terms)

Used to profile PAMPL parse / resolution / LP row emission (time vs
number of constraints and blocks).  Every constraint is loose (never
binding at the optimum) so the LP stays feasible.

Usage::

    python tools/gen_uc_stress_case.py --constraints 10000 --blocks 24 \\
        --out ~/tmp/uc_stress/c10k_b24
    gtopt ~/tmp/uc_stress/c10k_b24/uc_stress.json --lp-only
"""

from __future__ import annotations

import argparse
import json
import random
from pathlib import Path

KINDS = ("corridor", "zone", "ramp", "filter", "balance", "total")


def _names(items: list[dict]) -> list[str]:
    return [str(it["name"]) for it in items]


def _quoted(names: list[str]) -> str:
    return ", ".join(f"'{n}'" for n in names)


def _constraint(kind: str, idx: int, sys: dict, rng: random.Random) -> str:
    gens = _names(sys["generator_array"])

    if kind == "corridor":
        sel = rng.sample(_names(sys["line_array"]), rng.randint(4, 8))
        body = f"sum(line({_quoted(sel)}).flow) <= 1e5"
    elif kind == "zone":
        sel = rng.sample(gens, rng.randint(3, 8))
        body = f"sum(generator({_quoted(sel)}).generation) <= 1e5"
    elif kind == "ramp":
        g = rng.choice(gens)
        body = f"generator('{g}').generation - generator('{g}').generation_prev <= 1e5"
    elif kind == "filter":
        lo = rng.randint(1, len(sys["bus_array"]) - 10)
        hi = lo + rng.randint(5, 30)
        body = f"sum(generator(all : bus >= {lo} and bus <= {hi}).generation) <= 1e5"
    elif kind == "balance":
        sd = rng.sample(_names(sys["demand_array"]), rng.randint(3, 8))
        sg = rng.sample(gens, rng.randint(2, 5))
        body = (
            f"sum(demand({_quoted(sd)}).load) - "
            f"sum(generator({_quoted(sg)}).generation) <= 1e5"
        )
    else:  # total
        body = "sum(generator(all).generation) <= 1e6"
    return f"constraint uc_{kind}_{idx}:\n  {body};\n"


def main() -> None:
    """Parse arguments and write the stress case."""
    ap = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    ap.add_argument("--base", default="cases/ieee_118b/ieee_118b.json")
    ap.add_argument("--constraints", type=int, default=1000)
    ap.add_argument("--blocks", type=int, default=24)
    ap.add_argument(
        "--kinds",
        default=",".join(KINDS),
        help="comma-separated subset of: " + ", ".join(KINDS),
    )
    ap.add_argument(
        "--phases",
        type=int,
        default=1,
        help="split the blocks over this many stages, one SDDP phase each "
        "(one LP cell per phase; default 1 = single monolithic cell)",
    )
    ap.add_argument("--seed", type=int, default=12345)
    ap.add_argument("--out", required=True)
    args = ap.parse_args()

    kinds = [k for k in args.kinds.split(",") if k]
    for k in kinds:
        if k not in KINDS:
            ap.error(f"unknown kind {k!r}")
    rng = random.Random(args.seed)

    with open(args.base, encoding="utf-8") as fh:
        case = json.load(fh)
    sys = case["system"]
    nb = args.blocks
    case["options"] = {
        "method": "monolithic",
        "output_format": "csv",
        "output_compression": "uncompressed",
        "model_options": {
            "use_single_bus": False,
            "use_kirchhoff": True,
            "scale_objective": 1000,
            "demand_fail_cost": 1000,
        },
    }
    nph = args.phases
    if nph < 1 or nb % nph != 0:
        ap.error("--phases must be >= 1 and divide --blocks")
    per = nb // nph
    case["simulation"] = {
        "block_array": [{"uid": b + 1, "duration": 1} for b in range(nb)],
        "stage_array": [
            {
                "uid": t + 1,
                "first_block": t * per,
                "count_block": per,
                "active": 1,
                "chronological": True,
            }
            for t in range(nph)
        ],
        "scenario_array": [{"uid": 1, "probability_factor": 1}],
    }
    if nph > 1:
        case["options"]["method"] = "sddp"
        case["simulation"]["phase_array"] = [
            {"uid": t + 1, "first_stage": t, "count_stage": 1} for t in range(nph)
        ]
    # Flat (scalar) demands so any block count works.
    for dem in sys["demand_array"]:
        lmax = dem.get("lmax")
        while isinstance(lmax, list):
            lmax = lmax[0]
        dem["lmax"] = lmax

    out = Path(args.out).expanduser()
    out.mkdir(parents=True, exist_ok=True)
    if args.constraints > 0:
        parts = [
            _constraint(kinds[i % len(kinds)], i + 1, sys, rng)
            for i in range(args.constraints)
        ]
        (out / "uc_stress.pampl").write_text("".join(parts), encoding="utf-8")
        sys["user_constraint_file"] = "uc_stress.pampl"
    sys["name"] = f"uc_stress_c{args.constraints}_b{nb}_p{nph}"
    with open(out / "uc_stress.json", "w", encoding="utf-8") as fh:
        json.dump(case, fh, indent=1)


if __name__ == "__main__":
    main()
