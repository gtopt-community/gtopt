# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Scenario event DSL.

One event per string, ``<time> <action> [<target>] [key=value ...]``::

    "10:00 trip ccgt"                 # unit trip (output -> 0, AGC/engine see it)
    "25:00 restore ccgt"              # back online at pmin
    "600 derate coal pmax=150"        # new pmax [MW]
    "15m line_trip l1_3"              # topology change (DC check)
    "20m line_restore l1_3"
    "5m load_step d2 mw=25"           # truth demand step (forecast unaware)
    "30m engine_outage duration=600"  # engine calls fail -> fallback
    "40m scada_freeze duration=60"    # measurements stale

Times: seconds (``600``, ``600s``), minutes (``10m`` / ``10min``),
``mm:ss`` or ``hh:mm:ss``, all from the scenario origin.  The ``dict``
form ``{"t": 600, "action": "trip", "target": "ccgt", ...}`` is
equivalent.
"""

from __future__ import annotations

import re
from dataclasses import dataclass, field
from typing import Any

#: action -> (needs a target, required parameters)
ACTIONS: dict[str, tuple[bool, tuple[str, ...]]] = {
    "trip": (True, ()),
    "restore": (True, ()),
    "derate": (True, ("pmax",)),
    "line_trip": (True, ()),
    "line_restore": (True, ()),
    "load_step": (True, ("mw",)),
    "engine_outage": (False, ("duration",)),
    "scada_freeze": (False, ("duration",)),
}

_TIME_RE = re.compile(r"^(?P<num>\d+(?:\.\d*)?)(?P<unit>s|m|min|h)?$")


class EventError(ValueError):
    """Malformed event."""


@dataclass(slots=True, order=True)
class Event:
    """A scheduled change of the simulated system."""

    t_s: float
    action: str = field(compare=False)
    target: str = field(default="", compare=False)
    params: dict[str, float] = field(default_factory=dict, compare=False)


def parse_time(text: str) -> float:
    """Seconds from ``600``, ``600s``, ``10m``, ``10min``, ``1h``, ``mm:ss``."""
    text = text.strip()
    if ":" in text:
        parts = text.split(":")
        if len(parts) > 3 or not all(p.isdigit() for p in parts):
            raise EventError(f"bad time {text!r}")
        total = 0.0
        for p in parts:
            total = 60.0 * total + float(p)
        return total
    m = _TIME_RE.match(text)
    if m is None:
        raise EventError(f"bad time {text!r}")
    unit = m.group("unit") or "s"
    scale = {"s": 1.0, "m": 60.0, "min": 60.0, "h": 3600.0}[unit]
    return float(m.group("num")) * scale


def _make(t: float, action: str, target: str, params: dict[str, Any]) -> Event:
    if action not in ACTIONS:
        raise EventError(f"unknown action {action!r} (one of {', '.join(ACTIONS)})")
    needs_target, required = ACTIONS[action]
    if needs_target and not target:
        raise EventError(f"{action}: needs a target")
    if not needs_target and target:
        raise EventError(f"{action}: takes no target")
    missing = [k for k in required if k not in params]
    if missing:
        raise EventError(f"{action}: missing {missing}")
    try:
        values = {k: float(v) for k, v in params.items()}
    except (TypeError, ValueError) as exc:
        raise EventError(f"{action}: non-numeric parameter ({exc})") from exc
    if t < 0.0:
        raise EventError(f"{action}: negative time")
    return Event(t_s=t, action=action, target=target, params=values)


def parse_event(item: str | dict[str, Any]) -> Event:
    """One event from its DSL string or its ``dict`` form."""
    if isinstance(item, dict):
        rest = dict(item)
        try:
            t = float(rest.pop("t"))
            action = str(rest.pop("action"))
        except KeyError as exc:
            raise EventError(f"event {item!r}: missing {exc}") from exc
        target = str(rest.pop("target", ""))
        return _make(t, action, target, rest)
    tokens = str(item).split()
    if len(tokens) < 2:
        raise EventError(f"event {item!r}: expected '<time> <action> ...'")
    t = parse_time(tokens[0])
    action = tokens[1]
    target = ""
    params: dict[str, Any] = {}
    for tok in tokens[2:]:
        if "=" in tok:
            key, _, val = tok.partition("=")
            params[key] = val
        elif not target:
            target = tok
        else:
            raise EventError(f"event {item!r}: unexpected {tok!r}")
    return _make(t, action, target, params)


def parse_events(items: list[Any]) -> list[Event]:
    """All events, sorted by time (stable for equal times)."""
    return sorted((parse_event(i) for i in items), key=lambda e: e.t_s)
