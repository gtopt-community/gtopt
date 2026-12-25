# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Multi-year VAD as an SDDP / cascade problem (phase = year).

``opendss2gtopt --study vad`` writes a peak-day case: one stage of 24
hourly blocks.  :func:`expand_years` turns it into a multi-year case
whose PHASES are the horizon years: every year holds the typical days
(one stage each, ``blocks_per_day`` blocks whose duration is the day's
weight in days/yr), the demand grows ``growth_rate`` per year, and the
stage ``discount_factor`` makes every day of year ``y`` discount at
``(1 + rate)^-y``.  Installed capacity (``capainst`` / ``capacost``) is
an SDDP state variable across phases, so ``method = "sddp"`` or
``"cascade"`` solves the expansion year by year; without the phase
array (``phases=False``) the same case is the monolithic reference.

:func:`prune_laterals` is the radial reduction for a cascade level: it
keeps the buses whose downstream peak load is at least
``keep_fraction`` of the feeder load (the trunk; always closed towards
the source) and moves every element of a pruned lateral to the trunk
bus it hangs from.  Kept lines and every element keep their ``uid``,
so the inherited cuts' state keys resolve unchanged.  For a lossless
LinDistFlow level the pruned case is an exact RELAXATION of the full
one (the trunk flows and voltages are unchanged; the lateral line
limits, voltage limits and candidates disappear), so its cuts can be
inherited forever.  With losses it is a relaxation while the flows
run downstream (the lateral losses vanish from the trunk load).

:func:`cascade_options` writes the ``cascade_options`` of a preset
(see :data:`CASCADE_PRESETS`).
"""

from __future__ import annotations

import argparse
import json
import logging
from collections import defaultdict
from pathlib import Path
from typing import Any
from gtopt_shared.check_options import parse_args_checked

logger = logging.getLogger(__name__)

HOURS_PER_YEAR = 8760.0

#: (name, weight [days/yr], load level, flatten) of the default days.
DEFAULT_DAYS: tuple[tuple[str, float, float, float], ...] = (
    ("peak", 30.0, 1.0, 0.0),
    ("normal", 335.0, 0.75, 0.3),
)

#: Level model options of the cascade presets.  The lossless relaxation
#: levels also set ``lossless = true`` (no fictitious electrical / network
#: losses: battery efficiencies and standing losses, converters; water
#: losses such as seepage stay); the levels that keep the line losses
#: (``ldf_lp``, ``mip``) get the case's ``lossless`` in
#: :func:`cascade_options` (``false`` unless the case is lossless).
TRANSPORT_LP = {
    "network_model": "dc",
    "use_kirchhoff": False,
    "line_losses_mode": "none",
    "continuous_phases": "all",
    "lossless": True,
}
LDF_LOSSLESS_LP = {
    "network_model": "lindistflow",
    "use_kirchhoff": True,
    "line_losses_mode": "none",
    "continuous_phases": "all",
    "lossless": True,
}
# Level model options are cumulative (each level merges onto the
# previous level's effective options), so the finer levels restate
# every option a coarser level changed (``lossless`` included: stated by
# :func:`cascade_options`).
LDF_LP = {
    "network_model": "lindistflow",
    "use_kirchhoff": True,
    "line_losses_mode": "adaptive",
    "continuous_phases": "all",
}
FULL_MIP = {
    "network_model": "lindistflow",
    "use_kirchhoff": True,
    "line_losses_mode": "adaptive",
    "continuous_phases": "none",
}

#: preset -> [(level name, model options, uses the reduced system)].
CASCADE_PRESETS: dict[str, list[tuple[str, dict[str, Any], bool]]] = {
    "lp-mip": [("ldf_lp", LDF_LP, False), ("mip", FULL_MIP, False)],
    "lossless-mip": [
        ("ldf_lossless_lp", LDF_LOSSLESS_LP, False),
        ("mip", FULL_MIP, False),
    ],
    "transport-mip": [("transport_lp", TRANSPORT_LP, False), ("mip", FULL_MIP, False)],
    "three": [
        ("transport_lp", TRANSPORT_LP, False),
        ("ldf_lossless_lp", LDF_LOSSLESS_LP, False),
        ("mip", FULL_MIP, False),
    ],
    "reduced-mip": [
        ("reduced_lossless_lp", LDF_LOSSLESS_LP, True),
        ("mip", FULL_MIP, False),
    ],
}


def _aggregate(row: list[float], nblk: int) -> list[float]:
    if len(row) % nblk:
        raise ValueError(f"{len(row)} hourly values do not split into {nblk} blocks")
    k = len(row) // nblk
    return [sum(row[i * k : (i + 1) * k]) / k for i in range(nblk)]


def _day_row(row: list[float], level: float, flatten: float) -> list[float]:
    mean = sum(row) / len(row)
    return [round(level * ((1.0 - flatten) * v + flatten * mean), 9) for v in row]


def expand_years(  # pylint: disable=too-many-arguments,too-many-locals
    planning: dict[str, Any],
    *,
    years: int = 5,
    growth_rate: float = 0.03,
    days: tuple[tuple[str, float, float, float], ...] = DEFAULT_DAYS,
    blocks_per_day: int = 12,
    phases: bool = True,
) -> dict[str, Any]:
    """Peak-day VAD planning -> ``years`` x typical days (in place).

    The year-1 demand is the case's peak-day demand; year ``y`` (0-based)
    scales it by ``(1 + growth_rate)^y``.  The discount rate is the
    case's ``simulation.annual_discount_rate``.  With ``phases`` every
    year is one phase (SDDP / cascade); without, the case has one phase
    (monolithic reference).
    """
    sim = planning["simulation"]
    if len(sim.get("stage_array", [])) != 1:
        raise ValueError("expand_years needs the one-stage peak-day case")
    if years < 1 or not days:
        raise ValueError("expand_years needs years >= 1 and at least one day")
    total = sum(d[1] for d in days)
    if abs(total - 365.0) > 1e-6:
        raise ValueError(f"typical-day weights sum to {total} days, not 365")
    rate = float(sim.get("annual_discount_rate", 0.0) or 0.0)
    blocks: list[dict[str, Any]] = []
    stages: list[dict[str, Any]] = []
    phase_array: list[dict[str, Any]] = []
    t0 = 0.0
    for y in range(years):
        first_stage = len(stages)
        for name, weight, _, _ in days:
            first = len(blocks)
            for _ in range(blocks_per_day):
                blocks.append(
                    {"uid": len(blocks) + 1, "duration": weight * 24.0 / blocks_per_day}
                )
            stage: dict[str, Any] = {
                "uid": len(stages) + 1,
                "name": f"y{y + 1}_{name}",
                "first_block": first,
                "count_block": blocks_per_day,
                "active": 1,
                "period_hours": 24.0,
                "chronological": True,
            }
            # gtopt discounts a stage by (1+r)^(-t/8760) of its start
            # hour t; correct every day of year y to (1+r)^-y.
            corr = (1.0 + rate) ** (t0 / HOURS_PER_YEAR - y)
            if abs(corr - 1.0) > 1e-12:
                stage["discount_factor"] = corr
            stages.append(stage)
            t0 += 24.0 * weight
        phase_array.append(
            {
                "uid": y + 1,
                "name": f"y{y + 1}",
                "first_stage": first_stage,
                "count_stage": len(days),
            }
        )
    sim["block_array"] = blocks
    sim["stage_array"] = stages
    if phases:
        sim["phase_array"] = phase_array
    else:
        sim.pop("phase_array", None)
    seq = [((1.0 + growth_rate) ** y, d) for y in range(years) for d in days]
    system = planning["system"]
    for dem in system.get("demand_array", []):
        lmax = dem.get("lmax")
        if isinstance(lmax, list):
            row = _aggregate([float(v) for v in lmax[0]], blocks_per_day)
            dem["lmax"] = [_day_row(row, lv * d[2], d[3]) for lv, d in seq]
        elif lmax is not None:
            dem["lmax"] = [
                [round(float(lmax) * lv * d[2], 9)] * blocks_per_day for lv, d in seq
            ]
    for prof in system.get("generator_profile_array", []):
        row = _aggregate([float(v) for v in prof["profile"][0][0]], blocks_per_day)
        prof["profile"] = [[row for _ in seq]]
    return planning


def _peak(lmax: Any) -> float:
    if isinstance(lmax, list):
        return max((max(r) for r in lmax if r), default=0.0)
    return float(lmax or 0.0)


def prune_laterals(planning: dict[str, Any], keep_fraction: float) -> dict[str, str]:
    """Prune the laterals of a radial case (in place; see module doc).

    Returns the map pruned bus -> trunk bus it was merged into.  The
    source bus and its neighbours are always kept.
    """
    if not 0.0 <= keep_fraction <= 1.0:
        raise ValueError("keep_fraction must be in [0, 1]")
    system = planning["system"]
    if not system.get("generator_array"):
        raise ValueError("prune_laterals needs the source generator")
    root = str(system["generator_array"][0]["bus"])
    adj: dict[str, set[str]] = defaultdict(set)
    for ln in system["line_array"]:
        a, b = str(ln["bus_a"]), str(ln["bus_b"])
        adj[a].add(b)
        adj[b].add(a)
    parent: dict[str, str | None] = {root: None}
    order = [root]
    head = 0
    while head < len(order):  # breadth-first from the source
        u = order[head]
        head += 1
        for v in sorted(adj[u]):
            if v not in parent:
                parent[v] = u
                order.append(v)
    down: dict[str, float] = defaultdict(float)
    for dem in system.get("demand_array", []):
        down[str(dem["bus"])] += _peak(dem.get("lmax"))
    for u in reversed(order):
        p = parent[u]
        if p is not None:
            down[p] += down[u]
    total = down[root]
    keep = {
        u
        for u in order
        if parent[u] is None
        or parent[u] == root
        or down[u] >= keep_fraction * total - 1e-12
    }
    attach: dict[str, str] = {}
    for u in order:
        p = parent[u]
        attach[u] = u if u in keep or p is None else attach[p]
    by_name = {str(b["name"]): b for b in system["bus_array"]}
    for name, bus in by_name.items():
        q = bus.get("shunt_q")
        if name not in keep and name in attach and isinstance(q, (int, float)) and q:
            tgt = by_name[attach[name]]
            tgt["shunt_q"] = round(float(tgt.get("shunt_q") or 0.0) + float(q), 9)
    system["bus_array"] = [
        b
        for b in system["bus_array"]
        if str(b["name"]) in keep or str(b["name"]) not in attach
    ]
    system["line_array"] = [
        ln
        for ln in system["line_array"]
        if str(ln["bus_a"]) in keep and str(ln["bus_b"]) in keep
    ]
    for arr in ("demand_array", "generator_array", "battery_array", "capacitor_array"):
        for elem in system.get(arr, []):
            bus = str(elem.get("bus"))
            if bus in attach:
                elem["bus"] = attach[bus]
    return {u: a for u, a in attach.items() if u != a}


def cascade_options(
    preset: str,
    *,
    reduced_file: str | None = None,
    max_iterations: int = 60,
    inherit: int = -1,
    lossless: bool = False,
) -> dict[str, Any]:
    """``options.cascade_options`` of *preset* (:data:`CASCADE_PRESETS`).

    Every level states ``model_options.lossless`` (levels inherit
    ``model_options`` cumulatively): ``true`` on the lossless relaxation
    levels, *lossless* (the case's value, ``false`` by default) on the
    levels that keep the line losses.
    """
    if preset not in CASCADE_PRESETS:
        raise ValueError(f"unknown cascade preset '{preset}'")
    levels: list[dict[str, Any]] = []
    for name, mo, reduced in CASCADE_PRESETS[preset]:
        lv: dict[str, Any] = {
            "name": name,
            "model_options": {"lossless": lossless, **mo},
        }
        if reduced:
            if not reduced_file:
                raise ValueError(f"preset '{preset}' needs a reduced system file")
            lv["system_file"] = reduced_file
        if levels:
            lv["transition"] = {"inherit_optimality_cuts": inherit}
        levels.append(lv)
    return {
        "sddp_options": {"max_iterations": max_iterations * len(levels)},
        "level_array": levels,
    }


def sddp_options(max_iterations: int = 60, tol: float = 1e-3) -> dict[str, Any]:
    """Deterministic SDDP (Benders) options for the multi-year VAD case."""
    return {
        "max_iterations": max_iterations,
        "min_iterations": 2,
        "convergence_mode": "gap_only",
        "convergence_tol": tol,
        "stationary_tol": 0.0,
        "integer_cuts_mode": "strengthened",
        "apertures": [],
    }


def make_parser() -> argparse.ArgumentParser:
    """Parser of ``opendss2gtopt-vad-cascade``."""
    p = argparse.ArgumentParser(
        prog="opendss2gtopt-vad-cascade",
        description="Multi-year (phase = year) VAD case for monolithic, "
        "SDDP or cascade runs, from an `opendss2gtopt --study vad` peak-day "
        "case.",
    )
    p.add_argument("input", type=Path, help="peak-day VAD planning JSON")
    p.add_argument("-o", "--output", type=Path, required=True, help="output JSON")
    p.add_argument("--years", type=int, default=5)
    p.add_argument("--growth-rate", type=float, default=0.03)
    p.add_argument("--blocks-per-day", type=int, default=12)
    p.add_argument(
        "--method",
        choices=("monolithic", "sddp", "cascade"),
        default="cascade",
        help="monolithic writes one phase; sddp / cascade one phase per year",
    )
    p.add_argument("--cascade", choices=tuple(CASCADE_PRESETS), default="lossless-mip")
    p.add_argument("--max-iterations", type=int, default=60)
    p.add_argument(
        "--keep-fraction",
        type=float,
        default=0.05,
        help="reduced presets: keep buses with at least this share of the "
        "feeder load downstream (default: 0.05)",
    )
    return p


def main(argv: list[str] | None = None) -> int:
    """CLI entry point."""
    args = parse_args_checked(make_parser(), argv)
    planning = json.loads(args.input.read_text(encoding="utf-8"))
    expand_years(
        planning,
        years=args.years,
        growth_rate=args.growth_rate,
        blocks_per_day=args.blocks_per_day,
        phases=args.method != "monolithic",
    )
    opts = planning.setdefault("options", {})
    args.output.parent.mkdir(parents=True, exist_ok=True)
    if args.method != "monolithic":
        opts["method"] = args.method
        opts["sddp_options"] = sddp_options(args.max_iterations)
    if args.method == "cascade":
        reduced_file = None
        if any(r for _, _, r in CASCADE_PRESETS[args.cascade]):
            reduced = json.loads(json.dumps(planning))
            merged = prune_laterals(reduced, args.keep_fraction)
            red_path = args.output.with_name(args.output.stem + "_reduced.json")
            red_path.write_text(json.dumps(reduced, indent=1), encoding="utf-8")
            reduced_file = str(red_path.resolve())
            logger.info("pruned %d lateral buses -> %s", len(merged), red_path)
        opts["cascade_options"] = cascade_options(
            args.cascade,
            reduced_file=reduced_file,
            max_iterations=args.max_iterations,
            lossless=bool(opts.get("model_options", {}).get("lossless", False)),
        )
    args.output.write_text(json.dumps(planning, indent=1), encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
