# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""eulv116_ldf3ph: gtopt's coupled three-phase LinDistFlow against OpenDSS.

usage: check_opendss.py --gtopt GTOPT [--tol 0.002] [--work DIR]

Solves ``eulv116_ldf3ph.json`` (``ldf_phase_model = coupled``), reads
``Bus/vsq_sol`` and compares sqrt(w) at the phase bus of every load
(``<bus>_<a|b|c>``) with the OpenDSS phase-to-neutral voltage in
``reference_opendss.csv``.  Exit 0 when max |dV| <= --tol at every
block (default 2e-3 p.u.), 1 otherwise.
"""

from __future__ import annotations

import argparse
import csv
import json
import math
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
CASE = HERE / "eulv116_ldf3ph.json"
REFERENCE = HERE / "reference_opendss.csv"
PHASES = "abc"


def read_vsq(out: Path) -> dict[tuple[int, int], float]:
    """(block, bus uid) -> w from the Bus/vsq_sol CSV files."""
    vals: dict[tuple[int, int], float] = {}
    files = sorted((out / "Bus").glob("vsq_sol*.csv"))
    if not files:
        raise FileNotFoundError(f"no Bus/vsq_sol*.csv under {out}")
    for path in files:
        with path.open(encoding="utf-8", newline="") as fh:
            for row in csv.DictReader(fh):
                vals[(int(row["block"]), int(row["uid"]))] = float(row["value"])
    return vals


def compare(vsq: dict[tuple[int, int], float]) -> dict[int, tuple[float, float]]:
    """block -> (max |dV|, mean dV) over the loads."""
    planning = json.loads(CASE.read_text(encoding="utf-8"))
    uid = {b["name"]: int(b["uid"]) for b in planning["system"]["bus_array"]}
    errs: dict[int, list[float]] = {}
    with REFERENCE.open(encoding="utf-8", newline="") as fh:
        for row in csv.DictReader(fh):
            block = int(row["block"])
            bus = f"{row['bus'].lower()}_{PHASES[int(row['node']) - 1]}"
            w = vsq[(block, uid[bus])]
            errs.setdefault(block, []).append(math.sqrt(w) - float(row["v_pu"]))
    return {b: (max(abs(e) for e in v), sum(v) / len(v)) for b, v in errs.items()}


def main(argv: list[str] | None = None) -> int:
    """CLI entry point."""
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n", 1)[0])
    ap.add_argument("--gtopt", required=True, help="gtopt binary")
    ap.add_argument("--tol", type=float, default=2e-3, help="max |dV| [p.u.]")
    ap.add_argument("--work", type=Path, default=None, help="output dir")
    args = ap.parse_args(argv)
    with tempfile.TemporaryDirectory(prefix="eulv116_ldf3ph-") as tmp:
        out = args.work or Path(tmp)
        proc = subprocess.run(
            [args.gtopt, str(CASE), "-d", str(out)],
            cwd=HERE,
            check=False,
            capture_output=True,
            text=True,
        )
        if proc.returncode != 0:
            print(proc.stdout[-4000:], proc.stderr[-4000:], sep="\n")
            print(f"FAIL: gtopt exited {proc.returncode}")
            return 1
        stats = compare(read_vsq(out))
    ok = True
    for block, (max_abs, mean) in sorted(stats.items()):
        status = "ok" if max_abs <= args.tol else "FAIL"
        ok = ok and max_abs <= args.tol
        print(
            f"block {block}: max|dV| = {max_abs:.5f} p.u., "
            f"mean dV = {mean:+.5f} p.u. (tol {args.tol:g}) {status}"
        )
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
