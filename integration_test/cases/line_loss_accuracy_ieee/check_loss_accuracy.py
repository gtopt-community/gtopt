# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Loss and LMP accuracy of `tangent_signed_flow` PWL shapes on IEEE 118 / 300.

usage: check_loss_accuracy.py --gtopt GTOPT --case {case118,case300}
                              [--pwl secant,centered] [--work DIR]

Solves the rated MATPOWER case (``<case>_rated.json``) with
``line_losses_mode = tangent_signed_flow``, ``loss_segments = 8`` and each
``line_losses_pwl`` shape, then checks against the bands measured in
docs/methods/line-loss-tsf-lower-bound.md:

- LP loss (generation - load + unserved) in % of the load;
- LP loss / c*f^2 at the LP's own flows (``c = R/V^2``): ``secant``
  over-books the quadratic, ``centered`` books it within c*w^2/8 per line;
- MAPE of the bus duals against the AC-OPF LMPs (``<case>_acopf_lmp.csv``,
  PowerModels polar AC-OPF + Ipopt, see README.md).

Exit 0 when every check passes, 1 otherwise.
"""

from __future__ import annotations

import argparse
import csv
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

import pyarrow.csv as pacsv

HERE = Path(__file__).resolve().parent

# (case, pwl) -> {metric: (lo, hi)}.  Measured with HiGHS 1.16:
#   case118 secant   2.07 % / 1.08 / 0.38 %   centered 1.97 % / 1.02 / 0.38 %
#   case300 secant   1.35 % / 1.05 / 1.10 %   centered 1.29 % / 1.01 / 1.07 %
BANDS: dict[tuple[str, str], dict[str, tuple[float, float]]] = {
    ("case118", "secant"): {
        "loss_pct": (1.95, 2.20),
        "loss_over_quad": (1.04, 1.12),
        "mape_pct": (0.25, 0.55),
    },
    ("case118", "centered"): {
        "loss_pct": (1.85, 2.10),
        "loss_over_quad": (0.98, 1.05),
        "mape_pct": (0.25, 0.55),
    },
    ("case300", "secant"): {
        "loss_pct": (1.28, 1.42),
        "loss_over_quad": (1.02, 1.09),
        "mape_pct": (0.90, 1.30),
    },
    ("case300", "centered"): {
        "loss_pct": (1.22, 1.36),
        "loss_over_quad": (0.98, 1.04),
        "mape_pct": (0.90, 1.30),
    },
}


def read_block1(out: Path, cls: str, stem: str) -> dict[int, float]:
    """Sum of ``value`` per uid at block 1 over the ``<stem>*.csv`` files."""
    vals: dict[int, float] = {}
    for path in sorted((out / cls).glob(f"{stem}*.csv")):
        with path.open(encoding="utf-8") as f:
            for row in csv.DictReader(f):
                if int(row["block"]) == 1:
                    uid = int(row["uid"])
                    vals[uid] = vals.get(uid, 0.0) + float(row["value"])
    return vals


def solve(gtopt: str, base: dict, pwl: str, work: Path) -> Path:
    case = json.loads(json.dumps(base))
    mo = case["options"]["model_options"]
    mo.update(
        {
            "line_losses_mode": "tangent_signed_flow",
            "loss_segments": 8,
            "line_losses_pwl": pwl,
        }
    )
    out = work / pwl
    out.mkdir(parents=True, exist_ok=True)
    cfg = out / "case.json"
    cfg.write_text(json.dumps(case), encoding="utf-8")
    cmd = [
        gtopt,
        "-s",
        str(cfg),
        "--set",
        f"output_directory={out}",
        "--set",
        f"input_directory={out}",
        "--set",
        "solver_options.deterministic_parallel=true",
    ]
    proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
    if proc.returncode != 0:
        sys.stderr.write(proc.stdout[-4000:] + proc.stderr[-4000:])
        raise RuntimeError(f"gtopt failed ({proc.returncode}) for pwl={pwl}")
    return out


def metrics(base: dict, out: Path, ref: dict[int, float]) -> dict[str, float]:
    system = base["system"]
    load = sum(d["lmax"] for d in system["demand_array"])
    gen = read_block1(out, "Generator", "generation_sol")
    fail = read_block1(out, "Demand", "fail_sol")
    flow = read_block1(out, "Line", "flow_sol")
    lmp = read_block1(out, "Bus", "balance_dual")
    lp_loss = sum(gen.values()) - load + sum(fail.values())
    quad = sum(
        ln["resistance"] / ln["voltage"] ** 2 * flow.get(ln["uid"], 0.0) ** 2
        for ln in system["line_array"]
    )
    keys = [k for k, v in ref.items() if k in lmp and abs(v) > 1e-6]
    if not keys:
        raise RuntimeError("no bus duals matched the AC-OPF reference")
    mape = 100.0 * sum(abs(lmp[k] - ref[k]) / abs(ref[k]) for k in keys) / len(keys)
    return {
        "loss_pct": 100.0 * lp_loss / load,
        "loss_over_quad": lp_loss / quad if quad > 0.0 else float("nan"),
        "mape_pct": mape,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--gtopt", required=True)
    ap.add_argument("--case", required=True, choices=("case118", "case300"))
    ap.add_argument("--pwl", default="secant,centered")
    ap.add_argument("--work", type=Path, default=None)
    args = ap.parse_args()

    # Plain JSON: committed JSON below 1 MiB stays plain (docs/input-data.md).
    with open(HERE / f"{args.case}_rated.json", encoding="utf-8") as f:
        base = json.load(f)
    # Committed CSVs >= 4 KiB are .csv.zst (docs/input-data.md); pyarrow
    # decompresses by extension.
    ref_csv = HERE / f"{args.case}_acopf_lmp.csv"
    if not ref_csv.exists():
        ref_csv = ref_csv.with_name(ref_csv.name + ".zst")
    ref_table = pacsv.read_csv(ref_csv)
    ref = {
        int(b): float(v)
        for b, v in zip(
            ref_table["bus"].to_pylist(),
            ref_table["lmp_ac"].to_pylist(),
            strict=True,
        )
    }

    work = args.work or Path(
        tempfile.mkdtemp(prefix=f"loss_acc_{args.case}_", dir=os.environ.get("TMPDIR"))
    )
    failures = 0
    got_all: dict[str, dict[str, float]] = {}
    for pwl in args.pwl.split(","):
        got = metrics(base, solve(args.gtopt, base, pwl, work), ref)
        got_all[pwl] = got
        for name, (lo, hi) in BANDS[(args.case, pwl)].items():
            ok = lo <= got[name] <= hi
            failures += 0 if ok else 1
            print(
                f"{args.case} {pwl:8s} {name:15s} {got[name]:8.4f} "
                f"in [{lo}, {hi}] {'ok' if ok else 'FAIL'}"
            )
    # centered sits below secant: same rows, each lowered by c*w^2/8.
    if {"secant", "centered"} <= got_all.keys():
        ok = got_all["centered"]["loss_pct"] < got_all["secant"]["loss_pct"]
        failures += 0 if ok else 1
        print(f"{args.case} centered loss < secant loss {'ok' if ok else 'FAIL'}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
