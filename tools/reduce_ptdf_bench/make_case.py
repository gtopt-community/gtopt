#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""IEEE 39 day case of the reduction-equivalent bench.
Network: pandapower's ``case39`` (the MATPOWER New England case: T. Athay,
R. Podmore, S. Virmani, IEEE Trans. PAS-98(2):573-584, 1979,
doi:10.1109/TPAS.1979.319407; ratings of MATPOWER's case39), converted by
pp2gtopt, lossless DC (``--line-losses-mode none``).  24 stages of one
1 h block each (one stage per hour: ``Line.phase_shift_deg`` is a per-stage
schedule, so the loop shifts can follow the hour).

MATPOWER gives every unit the same cost, so the dispatch would be
arbitrary; the bench uses a SYNTHETIC merit order [USD/MWh] (cheapest:
Bus 38, the most expensive: G 01 at Bus 39, so the Bus 39 injection moves
across the day): ``COST`` below.  The hourly load is ``SHAPE`` x the case's
6254.23 MW (peak 1.08 at hour 18), every load scaled alike.

Writes ``<out>/ieee39_day.json`` with its input directory and
``<out>/groups.csv``, the fixed 18-bus partition of gtopt-stability's
``cases/ieee39_reduced_projection`` (9 HV groups + the 9 generator buses
30-38).  ``--split-bus3`` gives the 19-bus variant with Bus 3 on its own:
line 2-3 (500 MW) binds every hour of the full case INSIDE group G2,
which no equivalent of the 18-bus partition can represent.

    python3 make_case.py OUT_DIR [--split-bus3]
"""

from __future__ import annotations

import csv
import json
import subprocess
import sys
from pathlib import Path

BASE_LOAD_MW = 6254.23
SHAPE = (
    0.72, 0.69, 0.67, 0.66, 0.67, 0.71, 0.78, 0.86, 0.92, 0.95, 0.97, 0.98,
    0.97, 0.96, 0.95, 0.95, 0.97, 1.02, 1.08, 1.07, 1.02, 0.94, 0.85, 0.77,
)  # fmt: skip
#: synthetic merit order by unit bus [USD/MWh]
COST = {
    38: 16.0, 30: 18.0, 35: 20.0, 32: 22.0, 37: 24.0,
    33: 26.0, 36: 28.0, 34: 30.0, 31: 34.0, 39: 38.0,
}  # fmt: skip
GROUPS = {
    39: (1, 9, 39),
    2: (2, 3, 25),
    6: (4, 5, 6, 7, 8),
    10: (10, 11, 12, 13),
    14: (14, 15),
    16: (16, 17, 18, 21, 24),
    19: (19, 20),
    22: (22, 23),
    26: (26, 27, 28, 29),
}
GEN_BUSES = tuple(range(30, 39))


def main(argv: list[str]) -> int:
    """Build the case and the partition under ``argv[0]``."""
    split = "--split-bus3" in argv
    argv = [a for a in argv if a != "--split-bus3"]
    if len(argv) != 1:
        print(__doc__, file=sys.stderr)
        return 2
    out = Path(argv[0]).resolve()
    out.mkdir(parents=True, exist_ok=True)
    import pandapower as pp
    import pandapower.networks as pn

    pp.to_json(pn.case39(), str(out / "case39_pp.json"))
    with (out / "day.csv").open("w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(["hour", "load@all"])
        for h, s in enumerate(SHAPE):
            w.writerow([h, round(s * BASE_LOAD_MW, 3)])
    case = out / "ieee39_day.json"
    subprocess.run(
        [
            sys.executable,
            "-m",
            "pp2gtopt",
            "-f",
            str(out / "case39_pp.json"),
            "--profiles",
            str(out / "day.csv"),
            "--hours",
            "0:24",
            "--stage-hours",
            "1",
            "--line-losses-mode",
            "none",
            "-o",
            str(case),
        ],
        check=True,
        cwd=out,
    )
    data = json.loads(case.read_text(encoding="utf-8"))
    for g in data["system"]["generator_array"]:
        g["gcost"] = COST[int(g["bus"])]
    data["options"]["output_format"] = "parquet"
    data["options"]["output_compression"] = "zstd"
    case.write_text(json.dumps(data, indent=1) + "\n", encoding="utf-8")
    with (out / "groups.csv").open("w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(["bus", "group"])
        for rep, members in GROUPS.items():
            for b in members:
                w.writerow([b, "G3" if split and b == 3 else f"G{rep}"])
        for b in GEN_BUSES:
            w.writerow([b, f"G{b}"])
    print(case)
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
