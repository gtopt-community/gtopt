"""Reservoirs without a volume state between stages (``--daily-cycle-reservoirs``).

A pond that turbines its usable volume in less than one day has no use for
a volume carried from month to month or from week to week: its level closes
inside every stage (end = start).  One default for ``plp2gtopt``,
``plexos2gtopt`` and ``gtopt_daily``.

With load blocks (``plp2gtopt``, ``gtopt_daily``) the pond starts every
stage with the initial volume of PLP and ends it with the same one (owner
decision 2026-12-26), so its level is a known one and not a free choice of
the LP.  It is not a state; the cuts do not carry a coefficient on it.  The
PCP week of ``plexos2gtopt`` keeps a free start (:func:`drop_volume_state`).

A daily cycle needs blocks that follow a day: a chronological stage or a
typical day.  With any other load blocks (:func:`plain_block_stages`) the
ponds stay reservoirs with a volume state, as in PLP, and the converter says
so with a large warning (:func:`state_reservoirs_warning`).
"""

from __future__ import annotations

import argparse
import logging
from collections.abc import Collection, Iterable, Mapping, MutableMapping, Sequence
from typing import Any

_LOG = logging.getLogger(__name__)

#: Default ``--daily-cycle-reservoirs`` (owner decision 2026-12-24):
#: PANGUE holds 14.4 hm3 of usable volume, about 0.3 days at full turbine
#: flow, so a volume state between stages has no meaning.  Its spill is
#: free by block (``spill_profile`` auto): the one spill flow per stage is
#: for reservoirs with a state variable.  PEHUENCHE (owner decision
#: 2026-12-25) holds 27.1 hm3, 24.6 h at full turbine flow; its spill goes
#: to COLBUN.
DEFAULT_DAILY_CYCLE_RESERVOIRS = "PANGUE,PEHUENCHE"

#: River of a cyclic reservoir whose source model gives its spill no way to
#: the reservoir below: the PEHUENCHE spill goes to COLBUN (owner decision
#: 2026-12-06; ``plp2gtopt --pehuenche-spill-route direct``).
SPILL_RIVER_JUNCTIONS = {"PEHUENCHE": "COLBUN"}

#: Fields that only have a meaning with a volume state.
STATE_FIELDS = ("efin", "efin_cost")


def reservoir_key(name: str) -> str:
    """Table key of a reservoir name: upper case, no ``CL_`` prefix."""
    key = name.strip().upper()
    return key[3:] if key.startswith("CL_") else key


def daily_cycle_names(text: str | None) -> frozenset[str]:
    """Keys of a ``NAME[,NAME...]|none`` option; unset = the default."""
    names = DEFAULT_DAILY_CYCLE_RESERVOIRS if text is None else text
    return frozenset(
        reservoir_key(n)
        for n in names.split(",")
        if n.strip() and n.strip().lower() != "none"
    )


def _number(value: Any) -> float | None:
    """*value* as a float; ``None`` for a schedule or an unset field."""
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    return float(value)


def clip_initial_volume(
    reservoir: MutableMapping[str, Any], emin: Any = None, emax: Any = None
) -> None:
    """Bring ``eini`` into ``[emin, emax]`` [hm3], in place, with a warning.

    The limits are those of *reservoir* unless given (a converter whose
    ``emin`` / ``emax`` fields name a schedule).  A limit that is not a
    number does not clip: gtopt applies the band of each stage.
    """
    eini = _number(reservoir.get("eini"))
    if eini is None:
        return
    low = _number(reservoir.get("emin") if emin is None else emin)
    high = _number(reservoir.get("emax") if emax is None else emax)
    volume = eini if high is None else min(eini, high)
    volume = volume if low is None else max(volume, low)
    if volume != eini:
        _LOG.warning(
            "cyclic reservoir %s: initial volume %g hm3 outside [%s, %s] hm3, "
            "%g hm3 used",
            reservoir.get("name"),
            eini,
            low,
            high,
            volume,
        )
        reservoir["eini"] = volume


def drop_volume_state(
    reservoir: MutableMapping[str, Any],
    *,
    daily_cycle: bool = True,
    emin: Any = None,
    emax: Any = None,
) -> None:
    """Close the level of *reservoir* inside every stage, in place.

    ``daily_cycle = True`` is for load-block stages: gtopt then scales the
    balance to one day.  ``eini`` stays, inside ``[emin, emax]``
    (:func:`clip_initial_volume`): every stage starts and ends there.

    A chronological stage (the PCP week) needs ``False``: the cycle is the
    whole stage, with real time steps, and ``eini`` goes, so the start
    level is free.
    """
    reservoir["daily_cycle"] = daily_cycle
    reservoir["use_state_variable"] = False
    for key in STATE_FIELDS:
        reservoir.pop(key, None)
    if daily_cycle:
        clip_initial_volume(reservoir, emin, emax)
    else:
        reservoir.pop("eini", None)


def add_daily_cycle_argument(
    parser: argparse._ActionsContainer, help_text: str
) -> None:
    """Add ``--daily-cycle-reservoirs`` with the shared default."""
    parser.add_argument(
        "--daily-cycle-reservoirs",
        dest="daily_cycle_reservoirs",
        default=DEFAULT_DAILY_CYCLE_RESERVOIRS,
        metavar="NAME[,NAME...]|none",
        help=help_text,
    )


#: Values of ``--typical-day-reservoir``.  gtopt knows the last three;
#: ``auto`` is resolved here (:func:`resolve_auto_bounds`), never written.
AUTO_BOUNDS = "auto"
PERIODIC_BOUNDS = (AUTO_BOUNDS, "first_last", "last", "none")

#: Longest stage [days] whose first and last day both hold the volume limits
#: under ``auto``: they are a large part of a week, a small one of a month.
SHORT_STAGE_DAYS = 10.0

#: Largest volume a plant can move in one day, as a fraction of the useful
#: volume, for the limits inside a typical day not to matter.
SMALL_DAY_FRACTION = 0.01

_HM3_PER_M3S_DAY = 0.0864
_DAY_HOURS = 24.0


def parse_reservoir_bounds(items: Iterable[str] | None) -> dict[str, str]:
    """``NAME=MODE`` options as ``{reservoir key: mode}``."""
    out: dict[str, str] = {}
    for item in items or ():
        name, sep, mode = item.partition("=")
        mode = mode.strip().lower()
        if not (sep and name.strip()) or mode not in PERIODIC_BOUNDS:
            raise ValueError(
                f"--typical-day-reservoir {item!r}: expected NAME=MODE with MODE "
                f"one of {', '.join(PERIODIC_BOUNDS)}"
            )
        out[reservoir_key(name)] = mode
    return out


def day_volume_is_small(central: Mapping[str, Any]) -> bool:
    """True when a day at full output moves < 1 % of the useful volume.

    ``pmax`` [MW] / ``efficiency`` [MW/(m3/s)] is the plant flow; a central
    without these data is not small.
    """
    rate = float(central.get("efficiency") or 0.0)
    flow = float(central.get("pmax") or 0.0) / rate if rate > 0.0 else 0.0
    useful = float(central.get("emax") or 0.0) - float(central.get("emin") or 0.0)
    return 0.0 < flow * _HM3_PER_M3S_DAY < SMALL_DAY_FRACTION * useful


def _stage_hours(
    stage: Mapping[str, Any], blocks: Sequence[Mapping[str, Any]]
) -> float:
    """Length [h] of *stage*: the sum of its block durations."""
    first = int(stage.get("first_block", 0))
    count = int(stage.get("count_block", -1))
    last = len(blocks) if count < 0 else first + count
    return sum(float(b["duration"]) for b in blocks[first:last])


def _is_typical_day(stage: Mapping[str, Any]) -> bool:
    """True when the blocks of *stage* are one period that repeats."""
    return bool(stage.get("period_hours")) and stage.get("periodic") is not False


def plain_block_stages(
    simulation: Mapping[str, Any], day_order: Collection[int] = ()
) -> list[int]:
    """Uids of the active stages whose blocks do not follow a day.

    A stage follows a day when it is chronological, a typical day
    (``period_hours``) or in *day_order*: the uids that the caller knows to
    have their blocks in clock order without the mark.  A stage of up to one
    day repeats nothing and does not count, unless no stage follows a day.
    """
    blocks = simulation["block_array"]
    plain: list[int] = []
    short: list[int] = []
    found = False
    for stage in simulation["stage_array"]:
        if not stage.get("active", 1):
            continue
        uid = int(stage["uid"])
        if stage.get("chronological") or _is_typical_day(stage) or uid in day_order:
            found = True
        elif _stage_hours(stage, blocks) <= _DAY_HOURS + 1e-9:
            short.append(uid)
        else:
            plain.append(uid)
    return plain if found else sorted(plain + short)


def state_reservoirs_warning(
    names: Iterable[str], stages: Sequence[int], remedy: str
) -> str:
    """The large warning of ponds that keep a volume state (PLP mode)."""
    shown = ", ".join(map(str, stages[:5])) + (", ..." if len(stages) > 5 else "")
    line = "*" * 72
    return "\n".join(
        (
            "",
            line,
            f"*** WARNING: {', '.join(names)}: NOT CYCLIC, volume state as in PLP",
            "***",
            f"*** Reason: {len(stages)} stage(s) (uid {shown}) have load blocks that",
            "*** are neither chronological nor a typical day, so no block follows",
            "*** the one before it and a daily cycle has no meaning.",
            "*** --daily-cycle-reservoirs is not applied: initial and final volume,",
            "*** spill and cut coefficients are those of any other reservoir.",
            f"*** {remedy}",
            line,
        )
    )


def stage_bounds(simulation: Mapping[str, Any]) -> list[str]:
    """``auto`` as one ``Reservoir.periodic_bounds`` name per active stage.

    ``first_last`` on a periodic stage of up to 10 repetitions of its typical
    day (a PLP week), ``last`` on a longer one, ``""`` (no effect) on a stage
    that repeats nothing.
    """
    blocks = simulation["block_array"]
    out: list[str] = []
    for stage in simulation["stage_array"]:
        if not stage.get("active", 1):
            continue
        if not _is_typical_day(stage):
            out.append("")
            continue
        days = _stage_hours(stage, blocks) / float(stage["period_hours"])
        short = days <= SHORT_STAGE_DAYS + 1e-9
        out.append("first_last" if short else "last")
    return out


def has_volume_state(reservoir: Mapping[str, Any]) -> bool:
    """False for a cyclic reservoir: its limits hold in every block."""
    return not reservoir.get("daily_cycle") and (
        reservoir.get("use_state_variable") is not False
    )


def resolve_auto_bounds(
    system: Mapping[str, Any], simulation: Mapping[str, Any]
) -> list[str]:
    """Replace ``periodic_bounds = auto`` by one name per stage, in place.

    A list is always the result of this rule and a single name a choice, so
    a tool that changes the stages (``gtopt_daily``) can apply the rule again.
    Returns the names of the reservoirs that changed.
    """
    marked = [
        r
        for r in system.get("reservoir_array", [])
        if r.get("periodic_bounds") == AUTO_BOUNDS
    ]
    if marked:
        names = stage_bounds(simulation)
        for reservoir in marked:
            if any(names):
                reservoir["periodic_bounds"] = list(names)
            else:
                del reservoir["periodic_bounds"]
    return [str(r["name"]) for r in marked]


def refresh_auto_bounds(planning: Mapping[str, Any]) -> list[str]:
    """Apply the ``auto`` rule again after the stages of a case changed.

    Reservoirs with a list, and those with no value when the case sets no
    ``model_options.reservoir_periodic_bounds``, get the names of the new
    stages; a single name is a choice and stays.
    """
    model = planning.get("options", {}).get("model_options", {})
    if not model.get("periodic_storage"):
        return []
    rule = "reservoir_periodic_bounds" not in model
    system = planning["system"]
    for reservoir in system.get("reservoir_array", []):
        bounds = reservoir.get("periodic_bounds")
        if not has_volume_state(reservoir):
            reservoir.pop("periodic_bounds", None)
        elif isinstance(bounds, list) or (rule and bounds is None):
            reservoir["periodic_bounds"] = AUTO_BOUNDS
    return resolve_auto_bounds(system, planning["simulation"])
