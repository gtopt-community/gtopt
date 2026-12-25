"""Build a gtopt JSON planning from a parsed PSS/E case.

The output schema matches the multi-bus reference cases under
``cases/bat_4b`` and ``cases/ieee_14b`` — three top-level keys
``options`` / ``simulation`` / ``system`` — so ``gtopt --lp-only``
ingests it directly.

A PSS/E ``.raw`` is a single power-flow snapshot, so the planning is a
**single stage / single block / single scenario** DC OPF:

* every in-service PSS/E bus becomes a gtopt ``Bus`` (referenced by the
  synthetic name ``b<number>``);
* branches and transformers become ``Line`` entries carrying the
  per-unit reactance (3-winding transformers expand to a synthetic star
  bus + three lines);
* generators become zero-information-cost ``Generator`` entries — PSS/E
  has no economic data, so a single configurable ``gcost`` is applied;
* loads become ``Demand`` entries with the total active power
  ``PL + IP·VM + YP·VM²`` (ZIP parts at the solved bus voltage) as an
  inline ``lmax``; negative loads become fixed zero-cost injections.

``use_kirchhoff = true`` turns this into a proper DC OPF; gtopt
auto-pins one reference bus per electrical island, so no slack handling
is required here.
"""

from __future__ import annotations

import logging
from typing import Any

from gtopt_shared.json_planning import (  # noqa: F401  pylint: disable=unused-import
    write_planning,  # re-exported for back-compat
)

from gtopt_shared.ratings import log_ratings
from gtopt_shared.system_builder import demand, element, generator
from gtopt_shared.time_grid import TimeGrid

from .entities import BUS_TYPE_SLACK, BusSpec, PsseCase
from .overlay import GenCost, GenKey, LineKey, split_segments
from .raw_parser import floor_reactance, rating_to_tmax


logger = logging.getLogger(__name__)


# Synthetic-bus numbering for 3-winding transformer star points.  Real
# PSS/E bus numbers top out well below this offset, so star buses never
# collide with them.
_STAR_BUS_OFFSET = 9_000_000
#: Public name (the stability network case numbers stars the same way).
STAR_BUS_OFFSET = _STAR_BUS_OFFSET

# Single-snapshot block duration [h].  With one block, ``lmax`` in MW
# equals the energy over the block and the objective is $/h.
_BLOCK_HOURS = 1.0


def bus_ref(number: int) -> str:
    """Default gtopt bus reference name for a PSS/E bus number."""
    return f"b{number}"


def build_bus_names(
    buses: list[BusSpec], codes: dict[str, str] | None
) -> dict[int, str]:
    """Build the ``bus number -> gtopt reference name`` map.

    Without a Nomenclatura table every bus is named ``b<number>``.  With
    one, the PSS/E bus name's prefix is expanded to a human-readable form
    (``AGU-230`` -> ``Aguacapa-230``); collisions are disambiguated by
    appending the bus number so references stay unique.
    """
    if not codes:
        return {b.number: bus_ref(b.number) for b in buses}

    from .aux_data import expand_bus_name  # pylint: disable=import-outside-toplevel

    names: dict[int, str] = {}
    seen: dict[str, int] = {}
    for b in buses:
        label = expand_bus_name(b.name, codes)
        if label in seen:
            label = f"{label}_{b.number}"
        seen[label] = b.number
        names[b.number] = label
    return names


def _ref(names: dict[int, str], number: int) -> str:
    """Reference name for a bus number (falls back to ``b<number>``)."""
    return names.get(number, bus_ref(number))


def build_options(
    *,
    use_single_bus: bool,
    demand_fail_cost: float | None,
    scale_objective: float,
) -> dict[str, Any]:
    """Top-level ``options`` block (DC OPF defaults).

    ``demand_fail_cost`` unset leaves gtopt's default (1000) in force.
    """
    options: dict[str, Any] = {
        "annual_discount_rate": 0.0,
        "output_format": "csv",
        "output_compression": "uncompressed",
        "model_options": {
            "use_single_bus": use_single_bus,
            "use_kirchhoff": not use_single_bus,
            "demand_fail_cost": demand_fail_cost,
            "scale_objective": scale_objective,
        },
    }
    if demand_fail_cost is None:
        del options["model_options"]["demand_fail_cost"]
    return options


def build_simulation() -> dict[str, Any]:
    """Single stage / block / scenario ``simulation`` block."""
    return TimeGrid(1, block_hours=int(_BLOCK_HOURS)).simulation()


def build_buses(
    buses: list[BusSpec], names: dict[int, str]
) -> tuple[list[dict[str, Any]], set[int]]:
    """Map in-service buses to gtopt ``bus_array`` entries.

    Returns ``(bus_array, live_bus_numbers)`` where ``live_bus_numbers``
    is the set of bus numbers that survived (isolated buses dropped) —
    used to filter dangling generator / load / line references.

    Every swing bus (``IDE = 3``) is a gtopt reference bus
    (``reference_theta = 0``; PSS/E has one per island), so the DC
    angles are anchored as in the pp2gtopt output.
    """
    bus_array: list[dict[str, Any]] = []
    live: set[int] = set()
    for bus in buses:
        if bus.is_isolated:
            continue
        entry: dict[str, Any] = {"uid": bus.number, "name": _ref(names, bus.number)}
        if bus.ide == BUS_TYPE_SLACK:
            entry["reference_theta"] = 0
        bus_array.append(entry)
        live.add(bus.number)
    if not any("reference_theta" in b for b in bus_array) and bus_array:
        logger.warning(
            "PSS/E case has no swing bus (IDE = 3): no reference bus written"
        )
    return bus_array, live


def build_generators(
    case: PsseCase,
    live: set[int],
    names: dict[int, str],
    *,
    gcost: float,
    pss_names: dict[int, str] | None = None,
    merit_rank: dict[str, int] | None = None,
    gcost_step: float = 1.0,
    gen_costs: dict[GenKey, GenCost] | None = None,
) -> tuple[list[dict[str, Any]], int, int]:
    """Map in-service generators to gtopt ``generator_array`` entries.

    Generators with ``pmax <= 0`` (e.g. synchronous condensers) or on a
    dropped bus are skipped.

    When an LDM merit order is supplied (``merit_rank`` keyed by
    upper-cased PSS/E bus name), a matched generator gets
    ``gcost + rank * gcost_step`` so the DC OPF dispatches in merit
    order; unmatched generators are placed after the whole merit list
    (``gcost + len(merit) * gcost_step``).  Without a merit order every
    generator gets the uniform ``gcost``.

    A ``gen_costs`` overlay (see :mod:`psse2gtopt.overlay`) overrides the
    cost and, optionally, ``pmax`` of the listed units.  A unit with a
    multi-segment curve is split into one generator per segment on the
    same bus (``g<bus>_<id>``, ``g<bus>_<id>_s2``, ...), which represents a
    convex piecewise-linear cost exactly in the LP.

    Returns ``(generator_array, n_merit_matched, n_total)``.
    """
    merit_rank = merit_rank or {}
    gen_costs = gen_costs or {}
    pss_names = pss_names or {}
    unmatched_cost = gcost + len(merit_rank) * gcost_step

    out: list[dict[str, Any]] = []
    matched = 0
    uid = 1
    for gen in case.gens:
        if gen.status != 1 or gen.bus not in live or gen.pmax <= 0.0:
            continue
        if merit_rank:
            rank = merit_rank.get(pss_names.get(gen.bus, "").upper())
            if rank is None:
                g_cost = unmatched_cost
            else:
                g_cost = gcost + rank * gcost_step
                matched += 1
        else:
            g_cost = gcost
        pmax = gen.pmax
        blocks: list[tuple[float, float]] = [(pmax, g_cost)]
        overlay = gen_costs.get((gen.bus, gen.ident.strip()))
        if overlay is not None:
            if overlay.pmax is not None:
                pmax = overlay.pmax
            if pmax <= 0.0:
                continue
            blocks = (
                split_segments(overlay.segments, pmax)
                if overlay.segments
                else [(pmax, g_cost)]
            )
        pmin = max(0.0, min(gen.pmin, pmax))
        base = f"g{gen.bus}_{gen.ident}".strip()
        # the RAW machine base [MVA] is the unit's rated power (the
        # planning-side source of truth; the DYR-sidecar H pairs with it)
        rated = gen.mbase if gen.mbase > 0.0 else None
        for k, (width, cost) in enumerate(blocks):
            out.append(
                generator(
                    uid,
                    base if k == 0 else f"{base}_s{k + 1}",
                    _ref(names, gen.bus),
                    pmin=min(pmin, width) if k == 0 else 0.0,
                    pmax=width,
                    gcost=cost,
                    capacity=width,
                    rated_power=rated if k == 0 else None,
                )
            )
            uid += 1
    return out, matched, len(out)


def _load_mw(case: PsseCase) -> list[tuple[Any, float]]:
    """In-service loads with their total active power at the solved voltage.

    Uses :meth:`LoadSpec.active_mw` with the bus ``VM`` (``1.0`` when the
    bus is unknown or has no solved voltage), so constant-current and
    constant-admittance loads count as PSS/E reports them.
    """
    vm = {b.number: (b.vm if b.vm > 0.0 else 1.0) for b in case.buses}
    return [
        (load, load.active_mw(vm.get(load.bus, 1.0)))
        for load in case.loads
        if load.status == 1
    ]


def build_demands(
    case: PsseCase, live: set[int], names: dict[int, str]
) -> list[dict[str, Any]]:
    """Map in-service positive loads to gtopt ``demand_array`` entries.

    The demand is the total active load ``PL + IP·VM + YP·VM²`` at the
    solved bus voltage (constant-power, -current and -admittance parts).
    Negative loads are handled by :func:`build_load_injections`.
    """
    out: list[dict[str, Any]] = []
    uid = 1
    for load, p_mw in _load_mw(case):
        if load.bus not in live or p_mw <= 0.0:
            continue
        out.append(
            demand(
                uid,
                f"d{load.bus}_{load.ident}".strip(),
                _ref(names, load.bus),
                lmax=[[p_mw]],
            )
        )
        uid += 1
    return out


def build_load_injections(
    case: PsseCase, live: set[int], names: dict[int, str], *, first_uid: int
) -> list[dict[str, Any]]:
    """Map in-service negative loads to fixed zero-cost generators.

    PSS/E cases often represent HVDC terminals or external equivalents as
    negative loads.  They are kept as fixed injections
    (``pmin = pmax = −P``, ``gcost = 0``) named ``inj<bus>_<id>`` so the
    power balance of the snapshot is preserved.
    """
    out: list[dict[str, Any]] = []
    uid = first_uid
    for load, p_mw in _load_mw(case):
        if load.bus not in live or p_mw >= 0.0:
            continue
        out.append(
            generator(
                uid,
                f"inj{load.bus}_{load.ident}".strip(),
                _ref(names, load.bus),
                pmin=-p_mw,
                pmax=-p_mw,
                gcost=0.0,
                capacity=-p_mw,
            )
        )
        uid += 1
    return out


def _line(
    uid: int,
    name: str,
    bus_a: int,
    bus_b: int,
    reactance: float,
    tmax: float | None,
    names: dict[int, str],
) -> dict[str, Any]:
    """Build one gtopt ``line_array`` entry (symmetric tmax; ``None`` = none)."""
    return element(
        "line_array",
        uid,
        name,
        bus_a=_ref(names, bus_a),
        bus_b=_ref(names, bus_b),
        reactance=floor_reactance(reactance),
        tmax_ab=tmax,
        tmax_ba=tmax,
    )


def build_lines(
    case: PsseCase,
    live: set[int],
    names: dict[int, str],
    *,
    rating_set: str = "A",
    line_limits: dict[LineKey, float] | None = None,
) -> tuple[list[dict[str, Any]], list[dict[str, Any]]]:
    """Map branches + transformers to gtopt ``line_array`` entries.

    3-winding transformers expand to a synthetic star bus plus three
    lines using the star-equivalent reactances
    ``Z1 = ½(X12 + X31 − X23)`` etc.

    A ``line_limits`` overlay keyed by ``(from, to, ckt)`` replaces the
    RAW rating of the listed branches and two-winding transformers.

    Returns ``(line_array, extra_bus_array)`` — ``extra_bus_array``
    holds the synthetic star buses created for 3-winding transformers.
    """
    limits = line_limits or {}

    def _rate(a: int, b: int, ckt: str, raw_rating: float) -> float | None:
        return rating_to_tmax(limits.get((a, b, ckt.strip()), raw_rating))

    lines: list[dict[str, Any]] = []
    extra_buses: list[dict[str, Any]] = []
    uid = 1

    for br in case.branches:
        if br.status != 1 or br.from_bus not in live or br.to_bus not in live:
            continue
        lines.append(
            _line(
                uid,
                f"l{br.from_bus}_{br.to_bus}_{br.ckt}".strip(),
                br.from_bus,
                br.to_bus,
                br.x,
                _rate(br.from_bus, br.to_bus, br.ckt, br.rating(rating_set)),
                names,
            )
        )
        uid += 1

    star_idx = 0
    for tr in case.transformers:
        if tr.status == 0:
            continue
        if tr.windings == 2:
            if tr.bus_i not in live or tr.bus_j not in live:
                continue
            lines.append(
                _line(
                    uid,
                    f"t{tr.bus_i}_{tr.bus_j}_{tr.ckt}".strip(),
                    tr.bus_i,
                    tr.bus_j,
                    tr.x12,
                    _rate(tr.bus_i, tr.bus_j, tr.ckt, tr.winding_rating(1, rating_set)),
                    names,
                )
            )
            uid += 1
            continue

        # 3-winding: build a star equivalent.
        if tr.bus_i not in live or tr.bus_j not in live or tr.bus_k not in live:
            continue
        z1 = 0.5 * (tr.x12 + tr.x31 - tr.x23)
        z2 = 0.5 * (tr.x12 + tr.x23 - tr.x31)
        z3 = 0.5 * (tr.x23 + tr.x31 - tr.x12)
        star_num = _STAR_BUS_OFFSET + star_idx
        star_idx += 1
        extra_buses.append({"uid": star_num, "name": _ref(names, star_num)})
        # STAT 4 / 2 / 3: only winding 1 / 2 / 3 is out of service
        for end_bus, zx, winding, out_code in (
            (tr.bus_i, z1, 1, 4),
            (tr.bus_j, z2, 2, 2),
            (tr.bus_k, z3, 3, 3),
        ):
            if tr.status == out_code:
                continue
            lines.append(
                _line(
                    uid,
                    f"t{tr.bus_i}_{tr.bus_j}_{tr.bus_k}_{tr.ckt}_w{end_bus}".strip(),
                    end_bus,
                    star_num,
                    zx,
                    rating_to_tmax(tr.winding_rating(winding, rating_set)),
                    names,
                )
            )
            uid += 1

    log_ratings(logger, "psse2gtopt", (ln.get("tmax_ab") for ln in lines))
    return lines, extra_buses


def build_planning(
    case: PsseCase,
    *,
    name: str,
    gcost: float = 10.0,
    gcost_step: float = 1.0,
    demand_fail_cost: float | None = None,
    scale_objective: float = 1000.0,
    single_bus: bool = False,
    rating_set: str = "A",
    nomenclatura: dict[str, str] | None = None,
    ldm_order: list[str] | None = None,
    gen_costs: dict[GenKey, GenCost] | None = None,
    line_limits: dict[LineKey, float] | None = None,
) -> dict[str, Any]:
    """Assemble the full gtopt planning dict from a parsed PSS/E case.

    Args:
        case: The parsed PSS/E case.
        name: Planning / system name.
        gcost: Base generation cost [$/MWh].  Uniform without an LDM
            merit order; the rank-0 cost with one (see ``ldm_order``).
        gcost_step: Per-merit-rank cost increment [$/MWh] (LDM mode).
        demand_fail_cost: Unserved-energy penalty [$/MWh].
        scale_objective: Objective scaling divisor for numerics.
        single_bus: When True, emit a copper-plate single-bus planning
            (no lines / reactances) — useful as a feasibility fallback.
        rating_set: Line/transformer rating set ``A`` (normal, default),
            ``B`` or ``C`` (emergency).
        nomenclatura: Optional ``code -> description`` map for
            human-readable bus names.
        ldm_order: Optional merit-ordered list of PSS/E unit codes (bus
            names) driving rank-based generation costs.
        gen_costs: Optional per-unit cost / ``pmax`` overlay
            (:func:`psse2gtopt.overlay.parse_gen_costs`).
        line_limits: Optional per-branch ``tmax`` overlay
            (:func:`psse2gtopt.overlay.parse_line_limits`).

    Returns:
        The planning dict ready for :func:`write_planning`.
    """
    names = build_bus_names(case.buses, nomenclatura)
    pss_names = {b.number: b.name.strip() for b in case.buses}
    merit_rank = {code.upper(): i for i, code in enumerate(ldm_order or [])}

    bus_array, live = build_buses(case.buses, names)
    gen_array, n_matched, n_gen = build_generators(
        case,
        live,
        names,
        gcost=gcost,
        pss_names=pss_names,
        merit_rank=merit_rank,
        gcost_step=gcost_step,
        gen_costs=gen_costs,
    )
    demand_array = build_demands(case, live, names)
    injections = build_load_injections(case, live, names, first_uid=len(gen_array) + 1)
    if injections:
        logger.info(
            "%d negative load(s) -> fixed injections (%.1f MW in total)",
            len(injections),
            sum(g["pmax"] for g in injections),
        )
    gen_array.extend(injections)
    if merit_rank:
        logger.info(
            "LDM merit costs: matched %d of %d generators (%d unmatched -> placed last)",
            n_matched,
            n_gen,
            n_gen - n_matched,
        )

    system: dict[str, Any] = {
        "name": name,
        "bus_array": bus_array,
        "generator_array": gen_array,
        "demand_array": demand_array,
    }

    if not single_bus:
        line_array, extra_buses = build_lines(
            case, live, names, rating_set=rating_set, line_limits=line_limits
        )
        bus_array.extend(extra_buses)
        system["line_array"] = line_array

    logger.info(
        "built planning '%s': %d buses, %d generators, %d demands, %d lines "
        "(single_bus=%s, rating_set=%s)",
        name,
        len(bus_array),
        len(gen_array),
        len(demand_array),
        len(system.get("line_array", [])),
        single_bus,
        rating_set,
    )

    return {
        "options": build_options(
            use_single_bus=single_bus,
            demand_fail_cost=demand_fail_cost,
            scale_objective=scale_objective,
        ),
        "simulation": build_simulation(),
        "system": system,
    }
