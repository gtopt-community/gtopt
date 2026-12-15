#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Compare gtopt bus LMPs with the AC-OPF reference (acopf_reference.jl).

usage: python compare_lmp.py acopf_lmp.csv LABEL=OUTDIR [LABEL=OUTDIR ...]

For each gtopt output directory: the mean absolute percentage error
(MAPE) of the bus LMPs (`Bus/balance_dual`, block 1, any output layout) against
the AC-OPF LMPs, the max absolute error and the LMP range; the DC-OPF
reference (lossless, PowerModels) is listed as `dcopf (ref)`.
"""

import csv
import sys
from pathlib import Path

# gtopt_shared of THIS checkout (cases/<case>/ -> <checkout>/scripts).
_SCRIPTS = Path(__file__).resolve().parents[2] / "scripts"
if (_SCRIPTS / "gtopt_shared").is_dir() and str(_SCRIPTS) not in sys.path:
    sys.path.insert(0, str(_SCRIPTS))

from gtopt_shared import output_reader  # pylint: disable=wrong-import-position


def read_ref(path: Path) -> tuple[dict[int, float], dict[int, float]]:
    ac, dc = {}, {}
    with path.open(encoding="utf-8") as f:
        for r in csv.DictReader(f):
            ac[int(r["bus"])] = float(r["lmp_ac"])
            dc[int(r["bus"])] = float(r["lmp_dc"])
    return ac, dc


def read_gtopt(out: Path) -> dict[int, float]:
    """Block-1 LMPs ``{bus uid: $/MWh}`` of one gtopt output directory, in
    any output layout (``per_scene`` / ``per_phase``, CSV or Parquet)."""
    df = output_reader.read_stream_pandas(out, "Bus/balance_dual", block=1)
    if df is None:
        raise FileNotFoundError(f"Bus/balance_dual not found under {out}")
    return {
        int(u): float(v)
        for u, v in zip(df["uid"], df["value"].fillna(0.0), strict=True)
    }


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
