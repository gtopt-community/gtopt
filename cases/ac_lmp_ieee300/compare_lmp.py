#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Compare gtopt bus LMPs with the AC-OPF reference (acopf_reference.jl).

usage: python compare_lmp.py acopf_lmp.csv LABEL=OUTDIR [LABEL=OUTDIR ...]

For each gtopt output directory: the mean absolute percentage error
(MAPE) of the bus LMPs (`Bus/balance_dual_s0_p0.csv`, block 1) against
the AC-OPF LMPs, the max absolute error and the LMP range; the DC-OPF
reference (lossless, PowerModels) is listed as `dcopf (ref)`.
"""

import csv
import sys
from pathlib import Path


def read_ref(path: Path) -> tuple[dict[int, float], dict[int, float]]:
    ac, dc = {}, {}
    with path.open(encoding="utf-8") as f:
        for r in csv.DictReader(f):
            ac[int(r["bus"])] = float(r["lmp_ac"])
            dc[int(r["bus"])] = float(r["lmp_dc"])
    return ac, dc


def read_gtopt(out: Path) -> dict[int, float]:
    lmp = {}
    with (out / "Bus" / "balance_dual_s0_p0.csv").open(encoding="utf-8") as f:
        for r in csv.DictReader(f):
            if int(r["block"]) == 1:
                lmp[int(r["uid"])] = float(r["value"])
    return lmp


def stats(lmp: dict[int, float], ref: dict[int, float]) -> tuple[float, ...]:
    keys = [k for k in ref if k in lmp and abs(ref[k]) > 1e-6]
    err = [abs(lmp[k] - ref[k]) for k in keys]
    mape = 100.0 * sum(e / abs(ref[k]) for e, k in zip(err, keys)) / len(keys)
    vals = [lmp[k] for k in keys]
    return mape, max(err), min(vals), max(vals), float(len(keys))


def main() -> None:
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    ac, dc = read_ref(Path(sys.argv[1]))
    print(
        f"{'model':28s} {'MAPE %':>8s} {'max err':>9s} {'LMP min':>9s} {'LMP max':>9s}"
    )
    rows = [("acopf (ref)", ac), ("dcopf (ref)", dc)]
    for arg in sys.argv[2:]:
        label, _, out = arg.partition("=")
        rows.append((label, read_gtopt(Path(out))))
    for label, lmp in rows:
        mape, emax, lo, hi, _ = stats(lmp, ac)
        print(f"{label:28s} {mape:8.3f} {emax:9.3f} {lo:9.3f} {hi:9.3f}")


if __name__ == "__main__":
    main()
