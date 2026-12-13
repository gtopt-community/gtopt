#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Build an hourly AC-check case from a MATPOWER network (large benchmark).

Downloads `<case>.m` from MATPOWER 8.0 (github.com/MATPOWER/matpower,
data/) into a cache directory, loads it with pandapower (the pi branch
model), solves the base power flow and writes a multi-block DC Kirchhoff
dispatch whose every block the AC check can validate:

- buses (base kV, shunts, the reference bus, 0.94-1.06 p.u. limits),
  in-service branches (R, X, charging B, taps; MATPOWER RATE_A as the
  MVA rating, or 110 % of the base flow, at least 40 MW, when RATE_A is
  0), no unit commitment;
- one generator per in-service MATPOWER `mpc.gen` row, read from the
  original `.m` tables (not from pandapower's ext_grid / gen / sgen
  split): PMAX, the average incremental cost of its `mpc.gencost`
  curve over [PMIN, PMAX] as the linear cost, Q range, and the V
  set-point when the unit sits on a PV / reference bus (a unit on a PQ
  bus is a PQ unit, as in MATPOWER).  PMIN is 0 by default: the case
  has no commitment and its loads run at 30-50 % of the MATPOWER peak,
  below the sum of the units' PMIN (`--pmin mpc` keeps it);
- a bus with negative Pd (an injection) is a fixed-output unit;
- one stage per day of 24 one-hour blocks (`--days`): every bus load at
  its MATPOWER Pd / Qd x the normalized RTS-GMLC area-1 day-ahead load
  shape (from ../ac_check_rts_gmlc/make_case.py, downloaded on demand);
- ac_check = report, ac_check_blocks = all.

The data is not redistributed.

usage: python make_case.py --case case_ACTIVSg2000 [--days 7] [--pmin zero|mpc]
       [--out F]
"""

import argparse
import importlib.util
import json
import urllib.request
from pathlib import Path

import numpy as np
import pandapower as pp
from pandapower.pypower.idx_brch import (
    BR_B,
    BR_R,
    BR_STATUS,
    BR_X,
    F_BUS,
    PF,
    PT,
    QF,
    QT,
    RATE_A,
    T_BUS,
    TAP,
)
from pandapower.pypower.idx_bus import BASE_KV, BS, BUS_I, BUS_TYPE, NONE, PD, QD
from pandapower.pypower.idx_cost import COST, MODEL, NCOST, POLYNOMIAL, PW_LINEAR
from pandapower.pypower.idx_gen import (
    GEN_BUS,
    GEN_STATUS,
    PMAX,
    PMIN,
    QMAX,
    QMIN,
    VG,
)

HERE = Path(__file__).parent
URL = "https://raw.githubusercontent.com/MATPOWER/matpower/8.0/data/{}.m"


def rts_load_shape(cache: Path, days: int, start_day: int) -> list[float]:
    spec = importlib.util.spec_from_file_location(
        "rts_case", HERE.parent / "ac_check_rts_gmlc" / "make_case.py"
    )
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    load = [mod.num(r["1"]) for r in mod.fetch(cache)["load.csv"]]
    peak = max(load)
    first = (start_day - 1) * 24
    return [v / peak for v in load[first : first + days * 24]]


def fetch_case(name: str, cache: Path) -> Path:
    cache.mkdir(parents=True, exist_ok=True)
    path = cache / f"{name}.m"
    if not path.exists():
        with urllib.request.urlopen(URL.format(name), timeout=120) as resp:
            path.write_bytes(resp.read())
    return path


def read_mpc(path: Path) -> dict:
    """The original MATPOWER tables of *path* (bus numbers - 1, as pandapower).

    pandapower's ``from_mpc`` reads the same tables and keeps the MATPOWER
    bus number - 1 as the bus index, so these rows map onto ``net.bus``
    without any search.  The gen / gencost rows are the source of truth
    for the units (pandapower splits them into ext_grid / gen / sgen and
    its power-flow ``_ppc`` nets the sgens into the bus loads).
    """
    # pylint: disable-next=import-outside-toplevel
    from pandapower.converter.matpower.from_mpc import _m2ppc

    return _m2ppc(str(path))


def unit_cost(cost_row: np.ndarray, pmin: float, pmax: float) -> float:
    """Average incremental cost [$/MWh] of a gencost row over [pmin, pmax].

    ``(C(pmax) - C(pmin)) / (pmax - pmin)`` of the polynomial (model 2,
    = c1 + c2 (pmin + pmax) for a quadratic) or piecewise-linear (model
    1) curve; the derivative at ``pmin`` when the range is empty.
    """
    model, ncost = int(cost_row[MODEL]), int(cost_row[NCOST])
    coef = np.asarray(cost_row[COST:], dtype=float)
    if model == PW_LINEAR:
        xs, ys = coef[0 : 2 * ncost : 2], coef[1 : 2 * ncost : 2]

        def curve(p: float) -> float:
            return float(np.interp(p, xs, ys))

    elif model == POLYNOMIAL:
        poly = coef[:ncost]

        def curve(p: float) -> float:
            return float(np.polyval(poly, p))

    else:
        raise ValueError(f"unknown MATPOWER gencost model {model}")
    hi = pmax if pmax > pmin else pmin + 1e-3
    return (curve(hi) - curve(pmin)) / (hi - pmin)


def build(args: argparse.Namespace) -> dict:
    shape = rts_load_shape(args.rts_cache, args.days, args.start_day)
    return build_case(
        fetch_case(args.case, args.cache), args.case, shape, pmin_mode=args.pmin
    )


def build_case(  # pylint: disable=too-many-locals,too-many-statements
    path: Path, case: str, shape: list[float], pmin_mode: str = "zero"
) -> dict:
    """The gtopt case of MATPOWER file *path*, loads x *shape* (24 h per day)."""
    # pp2gtopt's MATPOWER loader (pandapower, phase-shift sign fixed)
    from pp2gtopt.convert import load_network  # pylint: disable=import-outside-toplevel

    if pmin_mode not in ("zero", "mpc"):
        raise ValueError(f"pmin_mode must be zero or mpc, not {pmin_mode!r}")
    days = len(shape) // 24
    mpc = read_mpc(path)
    net = load_network(path)
    pp.runpp(net, trafo_model="pi", calculate_voltage_angles=True, init="dc")
    ppc = net._ppc  # pylint: disable=protected-access
    # pandapower bus index (= MATPOWER bus - 1) -> row of the power-flow ppc
    pd2ppc = net._pd2ppc_lookups["bus"]  # pylint: disable=protected-access
    bus, br = ppc["bus"], ppc["branch"]
    base = ppc["baseMVA"]
    nb = bus.shape[0]
    slack = int(np.where(bus[:, BUS_TYPE] == 3)[0][0])

    def row_of(mpc_bus: float) -> int:
        """Power-flow ppc row of a MATPOWER bus (-1: absent or isolated)."""
        idx = int(mpc_bus)
        row = int(pd2ppc[idx]) if 0 <= idx < len(pd2ppc) else -1
        return row if 0 <= row < nb and bus[row, BUS_TYPE] != NONE else -1

    def by_day(values: list[float]) -> list[list[float]]:
        return [values[d * 24 : (d + 1) * 24] for d in range(days)]

    buses = []
    for i in range(nb):
        b = {"uid": i + 1, "name": f"b{i + 1}", "voltage": float(bus[i, BASE_KV])}
        b.update(vmin_pu=0.94, vmax_pu=1.06)
        if i == slack:
            b["reference_theta"] = 0
        if bus[i, BS] != 0:
            b["shunt_q"] = float(bus[i, BS])
        buses.append(b)
    lines = []
    for k in range(br.shape[0]):
        if br[k, BR_STATUS].real == 0:
            continue
        f, t = int(br[k, F_BUS].real), int(br[k, T_BUS].real)
        kv = float(bus[f, BASE_KV])
        zb = kv * kv / base
        flow = max(
            abs(complex(br[k, PF].real, br[k, QF].real)),
            abs(complex(br[k, PT].real, br[k, QT].real)),
        )
        rate = float(br[k, RATE_A].real)
        rating = round(rate if rate > 0 else max(1.1 * flow, 40.0), 1)
        ln = {
            "uid": k + 1,
            "name": f"l{f + 1}_{t + 1}_{k + 1}",
            "bus_a": f + 1,
            "bus_b": t + 1,
            "voltage": kv,
            "resistance": round(float(br[k, BR_R].real) * zb, 6),
            "reactance": round(float(br[k, BR_X].real) * zb, 6),
            "tmax_ab": 3 * rating,
            "tmax_ba": 3 * rating,
            "smax": rating,
        }
        if br[k, BR_B].real != 0:
            ln["shunt_q"] = round(float(br[k, BR_B].real) * base, 6)
        tap = br[k, TAP].real
        if tap not in (0.0, 1.0):
            ln["tap_ratio"] = float(tap)
        lines.append(ln)
    mgen, mbus = mpc["gen"], mpc["bus"]
    gencost = mpc["gencost"]
    gens = []
    for g in range(mgen.shape[0]):
        r = row_of(mgen[g, GEN_BUS])
        if mgen[g, GEN_STATUS] <= 0 or r < 0:
            continue
        pmax, pmin = float(mgen[g, PMAX]), float(mgen[g, PMIN])
        unit = {
            "uid": g + 1,
            "name": f"g{g + 1}",
            "bus": r + 1,
            "pmin": pmin if pmin_mode == "mpc" else 0,
            "pmax": pmax,
            "gcost": round(unit_cost(gencost[g], pmin, pmax), 4),
            "qmin": float(mgen[g, QMIN]),
            "qmax": float(mgen[g, QMAX]),
        }
        if bus[r, BUS_TYPE] in (2, 3):  # PV / reference bus: V set-point
            unit["vset"] = float(mgen[g, VG])
        gens.append(unit)
    dems = []
    for i in range(mbus.shape[0]):
        r = row_of(mbus[i, BUS_I])
        p, q = float(mbus[i, PD]), float(mbus[i, QD])
        if r < 0 or (p == 0 and q == 0):
            continue
        if p < 0:  # a negative load: a fixed injection, scaled like loads
            inj = by_day([round(-p * s, 3) for s in shape])
            gens.append(
                {
                    "uid": mgen.shape[0] + i + 1,
                    "name": f"inj{r + 1}",
                    "bus": r + 1,
                    "pmin": inj,
                    "pmax": inj,
                    "gcost": 0,
                    "qmin": -q,
                    "qmax": -q,
                }
            )
            continue
        dems.append(
            {
                "uid": r + 1,
                "name": f"d{r + 1}",
                "bus": r + 1,
                "lmax": by_day([round(p * s, 3) for s in shape]),
                "qload": by_day([round(q * s, 3) for s in shape]),
            }
        )
    n = days * 24
    return {
        "options": {
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": False,
                "use_kirchhoff": True,
                "scale_objective": 1000,
                "demand_fail_cost": 10000,
                "ac_check": "report",
                "ac_check_blocks": "all",
            },
        },
        "simulation": {
            "annual_discount_rate": 0.0,
            "block_array": [{"uid": i + 1, "duration": 1} for i in range(n)],
            "stage_array": [
                {"uid": d + 1, "first_block": d * 24, "count_block": 24}
                for d in range(days)
            ],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {
            "name": f"ac_check_{case}",
            "bus_array": buses,
            "generator_array": gens,
            "demand_array": dems,
            "line_array": lines,
        },
    }


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--case", default="case_ACTIVSg2000")
    ap.add_argument("--days", type=int, default=7)
    ap.add_argument("--start-day", type=int, default=1)
    ap.add_argument("--cache", type=Path, default=Path.home() / ".cache/gtopt/matpower")
    ap.add_argument(
        "--rts-cache", type=Path, default=Path.home() / ".cache/gtopt/rts_gmlc_ac"
    )
    ap.add_argument(
        "--pmin",
        choices=("zero", "mpc"),
        default="zero",
        help="unit minimum output: 0 (no commitment, default) or MATPOWER PMIN",
    )
    ap.add_argument("--out", type=Path, default=None)
    args = ap.parse_args()
    out = args.out or HERE / f"ac_check_{args.case}.json"
    case = build(args)
    out.write_text(json.dumps(case, indent=1) + "\n", encoding="utf-8")
    sysm = case["system"]
    print(
        f"{out}: {len(sysm['bus_array'])} buses, {len(sysm['line_array'])} "
        f"branches, {len(sysm['generator_array'])} units, "
        f"{len(case['simulation']['block_array'])} blocks"
    )


if __name__ == "__main__":
    main()
