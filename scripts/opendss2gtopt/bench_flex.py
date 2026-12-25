# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""TSO-DSO flexibility region of a Baran-Wu feeder with daily PV and load.

Data: G. C. Kryonidis, "Hourly generation and consumption data for
estimating flexibility at the TSO-DSO interface", IEEE DataPort
doi:10.21227/bphb-a466 (CC BY 4.0): one ``Input Data.mat`` per network
with 24 h of load (``Pload``/``Qload`` [W]/[VAr] per bus) and PV
(``Pgen`` [W] and the rating ``Pgen_rated`` per unit, at the buses of
``hashmap_pv``; the 44-bus file has ``Pmax`` and ``Pgen`` per bus).
The networks are not in the dataset: the 33- and 69-bus ones are the
Baran & Wu feeders (IEEE TPWRD 4(2) and 4(1), 1989), read here from
MATPOWER's ``case33bw`` / ``case69`` (:mod:`mpdist2gtopt.matpower`).
The 44-bus network (Kryonidis et al., IEEE TSTE 11(2) 2020) is not
public: only its profiles load.

**Flexibility region.**  The set of interface exchanges ``(P, Q)`` at
the substation (TSO -> DSO positive) the distribution system can reach
in an hour by re-dispatching its flexible resources -- here the PV
inverters: active curtailment down to zero and reactive power inside
the inverter capability ``P^2 + Q^2 <= S^2`` (gtopt ``s_rating_pu``,
a polygon) -- under LinDistFlow, the bus voltage band and (optionally)
line ratings.  The region is convex (an LP projection), so it is
recovered by its **support points**: for every direction ``theta`` the
LP maximises ``cos(theta) P + sin(theta) Q`` and the optimal interface
exchange is a boundary point; their convex hull is an inner
approximation that converges as the number of directions grows.

gtopt prices active power only, so the direction objective uses one
priced device per term at the slack bus:

* ``tso_import`` (Generator, ``Q`` = 0) and ``tso_export`` (an export
  sink Demand) carry the interface ``P`` at ``-/+ cos(theta) K``;
* ``tso_q_inj`` / ``tso_q_abs`` (Generators with a fixed power factor
  ``+/- PF_Q`` (``Q = +/- R P``, ``R`` = ``tan(acos PF_Q)`` ~ 1000)
  carry the interface ``Q`` at ``-/+ sin(theta) K`` per MVAr.

Their tiny active power ``Q / R`` is part of the interface ``P``
reported (it is real exchange), and a small ``EPS`` cost on every
device stops simultaneous import/export.  The series losses are priced
at ``LOSS_THERMAL_COST_USD`` > ``K``: the piecewise loss model is a relaxation
(loss >= its secants), and in a direction that pays for import the LP
would otherwise fill it with phantom losses.  Reactive series losses
are left out for the same reason (they have no cost hook).  These are optimisation
devices for the sweep, not physical elements; the feeder itself is
untouched.
"""

from __future__ import annotations

import argparse
import json
import math
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from gtopt_shared.json_planning import write_planning

NETWORKS = {33: "case33bw", 69: "case69"}
#: Value scale of the direction objective [$/MWh] and the anti-circulation
#: cost [$/MWh].
K_USD = 10.0
EPS_USD = 0.01
#: Price of the series losses [$/MWh]: above every bus dual of the sweep
#: (about ``K``), so a negatively priced direction cannot burn energy in
#: the relaxed piecewise losses (phantom losses).  The real losses keep
#: their value; the support points move inwards by at most the loss
#: difference between dispatches.
LOSS_THERMAL_COST_USD = 3.0 * K_USD
#: Power factor of the reactive pricing devices (``Q = R P``).
PF_Q = 0.001
VBAND = (0.95, 1.05)
SLACK_PU = 1.0


@dataclass
class Profiles:
    """24 h of load and PV of one network ([MW], [MVAr])."""

    nbus: int
    pload: list[list[float]]  # [hour][bus index 0..nbus-1]
    qload: list[list[float]]
    #: PV units: (bus number 1-based, rating [MW], 24 h output [MW])
    pv: list[tuple[int, float, list[float]]] = field(default_factory=list)

    @property
    def hours(self) -> int:
        """Number of hourly blocks."""
        return len(self.pload)


def read_mat(path: Path) -> Profiles:
    """Read one ``Input Data.mat`` of the dataset (W -> MW)."""
    import scipy.io  # noqa: PLC0415  # pylint: disable=import-outside-toplevel

    m = scipy.io.loadmat(str(path))
    pload = [[float(v) / 1e6 for v in row] for row in m["Pload"]]
    qload = [[float(v) / 1e6 for v in row] for row in m["Qload"]]
    prof = Profiles(nbus=len(pload[0]), pload=pload, qload=qload)
    pgen = m["Pgen"]
    if "hashmap_pv" in m:
        buses = [int(b) for b in m["hashmap_pv"].ravel()]
        rated = [float(v) / 1e6 for v in m["Pgen_rated"].ravel()]
        for j, (bus, s) in enumerate(zip(buses, rated, strict=True)):
            prof.pv.append((bus, s, [float(r[j]) / 1e6 for r in pgen]))
    else:  # 44-bus layout: per-bus Pmax and Pgen columns
        for j, s_w in enumerate(m["Pmax"].ravel()):
            if float(s_w) > 0.0:
                prof.pv.append(
                    (j + 1, float(s_w) / 1e6, [float(r[j]) / 1e6 for r in pgen])
                )
    return prof


def _pf(p: list[float], q: list[float]) -> float | None:
    """Constant lagging power factor of a load from its day totals."""
    sp, sq = sum(p), sum(q)
    if sp <= 0.0 or sq <= 0.0:
        return None
    return round(sp / math.hypot(sp, sq), 9)


def build_flex_planning(  # pylint: disable=too-many-locals
    case: Any,
    prof: Profiles,
    *,
    theta: float,
    vband: tuple[float, float] = VBAND,
    rating_mva: float | None = None,
    pv_q: bool = True,
    loss_segments: int = 16,
) -> dict[str, Any]:
    """The gtopt LinDistFlow planning of one sweep direction *theta* [rad].

    *case* is an :class:`mpdist2gtopt.matpower.MpCase` whose bus ids are
    1..n in the profile column order.
    """
    if prof.nbus != len(case.buses):
        raise ValueError(
            f"profiles have {prof.nbus} buses, network {case.name} {len(case.buses)}"
        )
    slack = case.slack
    nh = prof.hours
    total_s = max(
        sum(math.hypot(p, q) for p, q in zip(pr, qr, strict=True))
        for pr, qr in zip(prof.pload, prof.qload, strict=True)
    ) + sum(s for _, s, _ in prof.pv)
    envelope = round(1.2 * total_s, 6)
    buses: list[dict[str, Any]] = []
    for b in case.buses:
        bus: dict[str, Any] = {
            "uid": b.bus_id,
            "name": f"b{b.bus_id}",
            "voltage": b.base_kv,
        }
        if b.bus_id == slack.bus_id:
            bus |= {"reference_theta": 0, "reference_voltage": SLACK_PU}
        else:
            bus |= {"vmin_pu": vband[0], "vmax_pu": vband[1]}
        buses.append(bus)
    lines = []
    for br in case.branches:
        if not br.in_service:  # the Baran-Wu ties stay open
            continue
        line: dict[str, Any] = {
            "uid": br.index,
            "name": f"l{br.index}",
            "bus_a": f"b{br.f_bus}",
            "bus_b": f"b{br.t_bus}",
            "voltage": slack.base_kv,
            "resistance": br.r_ohm,
            "reactance": br.x_ohm,
        }
        if rating_mva:
            line["tmax_ab"] = line["tmax_ba"] = rating_mva
        else:
            line["loss_envelope"] = envelope
        lines.append(line)
    demands: list[dict[str, Any]] = []
    for j, b in enumerate(case.buses):
        p = [round(prof.pload[h][j], 9) for h in range(nh)]
        if max(p) <= 0.0:
            continue
        dem: dict[str, Any] = {
            "uid": len(demands) + 1,
            "name": f"d{b.bus_id}",
            "bus": f"b{b.bus_id}",
            "lmax": [p],
        }
        pf = _pf(p, [prof.qload[h][j] for h in range(nh)])
        if pf is not None:
            dem["power_factor"] = pf
        demands.append(dem)
    c, s = math.cos(theta), math.sin(theta)
    big = round(2.0 * envelope, 6)
    ratio = math.tan(math.acos(PF_Q))
    slack_bus = f"b{slack.bus_id}"
    demands.append(
        {
            "uid": len(demands) + 1,
            "name": "tso_export",
            "type": "export",
            "bus": slack_bus,
            "lmax": [[big] * nh],
            "sink_price": round(-c * K_USD - EPS_USD, 9),
        }
    )
    gens: list[dict[str, Any]] = [
        {
            "uid": 1,
            "name": "tso_import",
            "type": "import",
            "bus": slack_bus,
            "pmin": 0.0,
            "pmax": big,
            "qmin": 0.0,
            "qmax": 0.0,
            "gcost": round(-c * K_USD + EPS_USD, 9),
        },
        {
            "uid": 2,
            "name": "tso_q_inj",
            "bus": slack_bus,
            "pmin": 0.0,
            "pmax": round(big / ratio, 9),
            "power_factor": PF_Q,
            "gcost": round((-s * K_USD + EPS_USD) * ratio, 6),
        },
        {
            "uid": 3,
            "name": "tso_q_abs",
            "bus": slack_bus,
            "pmin": 0.0,
            "pmax": round(big / ratio, 9),
            "power_factor": -PF_Q,
            "gcost": round((s * K_USD + EPS_USD) * ratio, 6),
        },
    ]
    profiles = []
    for k, (pv_bus, rated, out) in enumerate(prof.pv, start=1):
        gen: dict[str, Any] = {
            "uid": len(gens) + 1,
            "name": f"pv{k}",
            "type": "pv",
            "bus": f"b{pv_bus}",
            "pmin": 0.0,
            "capacity": rated,
            "gcost": 0.0,
        }
        if pv_q:
            gen["s_rating_pu"] = 1.0
        gens.append(gen)
        profiles.append(
            {
                "uid": k,
                "name": f"pv{k}_profile",
                "generator": f"pv{k}",
                "profile": [[[round(min(1.0, v / rated), 9) for v in out]]],
            }
        )
    return {
        "options": {
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": False,
                "use_kirchhoff": True,
                "network_model": "lindistflow",
                "line_losses_mode": "piecewise",
                "loss_segments": loss_segments,
                "loss_thermal_cost": LOSS_THERMAL_COST_USD,
                "demand_fail_cost": 10000.0,
                "scale_objective": 1000,
            },
        },
        "simulation": {
            "block_array": [{"uid": h + 1, "duration": 1} for h in range(nh)],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": nh}],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {
            "name": f"flex_{case.name}",
            "bus_array": buses,
            "line_array": lines,
            "generator_array": gens,
            "demand_array": demands,
            "generator_profile_array": profiles,
        },
    }


def directions(n: int) -> list[float]:
    """*n* equally spaced sweep angles [rad], starting at +P."""
    if n < 3:
        raise ValueError("need at least 3 directions")
    return [2.0 * math.pi * k / n for k in range(n)]


def interface_points(
    out: Path, nblocks: int, export_uid: int
) -> list[tuple[float, float]]:
    """``(P, Q)`` [MW, MVAr] TSO -> DSO per block of one solved sweep run.

    *export_uid* is the uid of the ``tso_export`` sink Demand.
    """
    from gtopt_shared import output_reader  # noqa: PLC0415  # pylint: disable=import-outside-toplevel

    gen = output_reader.read_stream_pandas(out, "Generator/generation_sol")
    dem = output_reader.read_stream_pandas(out, "Demand/load_sol")
    ratio = math.tan(math.acos(PF_Q))
    p = [0.0] * nblocks
    q = [0.0] * nblocks
    if gen is not None:
        for b, u, v in zip(gen["block"], gen["uid"], gen["value"], strict=True):
            i, uid, val = int(b) - 1, int(u), float(v)
            if uid in (1, 2, 3):
                p[i] += val
            if uid == 2:
                q[i] += ratio * val
            elif uid == 3:
                q[i] -= ratio * val
    if dem is not None:
        for b, u, v in zip(dem["block"], dem["uid"], dem["value"], strict=True):
            if int(u) == export_uid:
                p[int(b) - 1] -= float(v)
    return list(zip(p, q, strict=True))


def hull(points: list[tuple[float, float]]) -> list[tuple[float, float]]:
    """Convex hull (counter-clockwise, Andrew's monotone chain)."""
    pts = sorted(set((round(x, 9), round(y, 9)) for x, y in points))
    if len(pts) <= 2:
        return pts

    def cross(
        o: tuple[float, float], a: tuple[float, float], b: tuple[float, float]
    ) -> float:
        return (a[0] - o[0]) * (b[1] - o[1]) - (a[1] - o[1]) * (b[0] - o[0])

    lower: list[tuple[float, float]] = []
    for p in pts:
        while len(lower) >= 2 and cross(lower[-2], lower[-1], p) <= 0:
            lower.pop()
        lower.append(p)
    upper: list[tuple[float, float]] = []
    for p in reversed(pts):
        while len(upper) >= 2 and cross(upper[-2], upper[-1], p) <= 0:
            upper.pop()
        upper.append(p)
    return lower[:-1] + upper[:-1]


def area(poly: list[tuple[float, float]]) -> float:
    """Polygon area (shoelace) [MW x MVAr]."""
    n = len(poly)
    return 0.5 * abs(
        sum(
            poly[i][0] * poly[(i + 1) % n][1] - poly[(i + 1) % n][0] * poly[i][1]
            for i in range(n)
        )
    )


def summarize(points: dict[float, list[tuple[float, float]]]) -> list[dict[str, Any]]:
    """Per-hour region: P/Q ranges, hull vertices and area."""
    nblocks = len(next(iter(points.values())))
    rows = []
    for h in range(nblocks):
        pts = [pq[h] for pq in points.values()]
        poly = hull(pts)
        rows.append(
            {
                "hour": h + 1,
                "p_min_mw": min(p for p, _ in pts),
                "p_max_mw": max(p for p, _ in pts),
                "q_min_mvar": min(q for _, q in pts),
                "q_max_mvar": max(q for _, q in pts),
                "area_mw_mvar": area(poly),
                "hull": [[round(p, 6), round(q, 6)] for p, q in poly],
            }
        )
    return rows


def sweep(  # pylint: disable=too-many-arguments
    case: Any,
    prof: Profiles,
    work: Path,
    *,
    gtopt: str,
    n_dirs: int = 16,
    solver: str = "highs",
    **build_kw: Any,
) -> list[dict[str, Any]]:
    """Solve every direction with gtopt and summarise the regions."""
    points: dict[float, list[tuple[float, float]]] = {}
    for k, theta in enumerate(directions(n_dirs)):
        run = work / f"dir{k:03d}"
        planning = build_flex_planning(case, prof, theta=theta, **build_kw)
        case_json = write_planning(planning, run / "flex.json")
        out = run / "out"
        proc = subprocess.run(  # noqa: S603 - argument list, no shell
            [gtopt, str(case_json), "-d", str(out), "--solver", solver],
            capture_output=True,
            text=True,
            check=False,
        )
        (run / "gtopt.log").write_text(proc.stdout + proc.stderr, encoding="utf-8")
        if proc.returncode != 0:
            raise RuntimeError(
                f"gtopt failed for direction {k}: see {run / 'gtopt.log'}"
            )
        export_uid = next(
            int(d["uid"])
            for d in planning["system"]["demand_array"]
            if d["name"] == "tso_export"
        )
        points[theta] = interface_points(out, prof.hours, export_uid)
    return summarize(points)


def _load_case(n: int, cache: Path) -> Any:
    from mpdist2gtopt.matpower import load_case  # noqa: PLC0415  # pylint: disable=import-outside-toplevel

    if n not in NETWORKS:
        raise ValueError(f"no public network for the {n}-bus profiles")
    return load_case(NETWORKS[n], cache)


def main(argv: list[str] | None = None) -> int:
    """CLI: ``build`` one direction's case, or ``sweep`` all of them."""
    ap = argparse.ArgumentParser(
        prog="python -m opendss2gtopt.bench_flex",
        description="TSO-DSO flexibility region (IEEE DataPort bphb-a466).",
    )
    ap.add_argument("cmd", choices=("build", "sweep", "info"))
    ap.add_argument("--mat", type=Path, required=True, help="'Input Data.mat'")
    ap.add_argument("--buses", type=int, choices=(33, 44, 69), required=True)
    ap.add_argument(
        "--cache", type=Path, default=Path.home() / ".cache" / "gtopt" / "matpower"
    )
    ap.add_argument("-o", "--output", type=Path, required=True)
    ap.add_argument("--theta-deg", type=float, default=0.0, help="build: direction")
    ap.add_argument("--directions", type=int, default=16)
    ap.add_argument("--vmin", type=float, default=VBAND[0])
    ap.add_argument("--vmax", type=float, default=VBAND[1])
    ap.add_argument("--rating-mva", type=float, default=None)
    ap.add_argument("--no-pv-q", action="store_true", help="PV at unity pf")
    ap.add_argument("--gtopt", default="gtopt")
    ap.add_argument("--solver", default="highs")
    args = ap.parse_args(argv)
    try:
        prof = read_mat(args.mat)
        if args.cmd == "info":
            info = {
                "buses": prof.nbus,
                "hours": prof.hours,
                "pv_units": len(prof.pv),
                "pv_rated_mw": sum(s for _, s, _ in prof.pv),
                "peak_load_mw": max(sum(r) for r in prof.pload),
                "peak_pv_mw": max(
                    sum(o[h] for _, _, o in prof.pv) for h in range(prof.hours)
                ),
            }
            args.output.write_text(json.dumps(info, indent=1) + "\n", encoding="utf-8")
            return 0
        case = _load_case(args.buses, args.cache)
        kw = {
            "vband": (args.vmin, args.vmax),
            "rating_mva": args.rating_mva,
            "pv_q": not args.no_pv_q,
        }
        if args.cmd == "build":
            write_planning(
                build_flex_planning(
                    case, prof, theta=math.radians(args.theta_deg), **kw
                ),
                args.output,
            )
            return 0
        rows = sweep(
            case,
            prof,
            args.output,
            gtopt=args.gtopt,
            n_dirs=args.directions,
            solver=args.solver,
            **kw,
        )
    except (FileNotFoundError, ValueError, RuntimeError, KeyError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    (args.output / "flex_region.json").write_text(
        json.dumps(rows, indent=1) + "\n", encoding="utf-8"
    )
    for r in rows:
        print(
            f"h{r['hour']:02d} P [{r['p_min_mw']:8.3f}, {r['p_max_mw']:8.3f}] MW"
            f"  Q [{r['q_min_mvar']:8.3f}, {r['q_max_mvar']:8.3f}] MVAr"
            f"  area {r['area_mw_mvar']:8.3f} MW.MVAr"
        )
    return 0


if __name__ == "__main__":  # pragma: no cover
    sys.exit(main())
