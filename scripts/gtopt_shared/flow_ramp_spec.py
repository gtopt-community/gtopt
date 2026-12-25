# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Converter-side ``flow_ramp`` specs (``--flow-ramp NAME:key=value,...``).

Neither PLP nor the CEN PLEXOS bundles carry a per-hour hydro flow ramp
(the PCP ``RALCOramp_max_e*`` rows are daily ENERGY budgets, not ramps;
see ``docs/scripts/plexos2gtopt.md``), so a converter can only attach a
``FlowRamp`` from data the user supplies.  A spec names a Turbine (its
turbined flow) or, failing that, a Waterway, and sets the ``FlowRamp``
fields of ``include/gtopt/flow_ramp.hpp``::

    --flow-ramp "RALCO:ramp_up=40,ramp_down=25,daily_band=120"
    --flow-ramp "ww_bypass:ramp_down=10,soft=true"

The result is the element's ``flow_ramp`` JSON object; the solver applies
it on chronological stages only (``model_options.use_flow_ramp``).
"""

from __future__ import annotations

import logging
from typing import Any

_logger = logging.getLogger(__name__)

#: Numeric ``FlowRamp`` fields (``include/gtopt/flow_ramp.hpp``).
FLOW_RAMP_NUMERIC_KEYS: frozenset[str] = frozenset(
    {
        "ramp_up",
        "ramp_down",
        "daily_band",
        "initial_flow",
        "penalty",
        "energy_factor",
    }
)
#: Boolean ``FlowRamp`` fields.
FLOW_RAMP_BOOL_KEYS: frozenset[str] = frozenset({"soft"})

_TRUE = frozenset({"1", "true", "yes", "on"})
_FALSE = frozenset({"0", "false", "no", "off"})


def parse_flow_ramp_spec(spec: str) -> tuple[str, dict[str, Any]]:
    """Parse ``NAME:key=value[,key=value...]`` into ``(name, flow_ramp)``.

    Raises ``ValueError`` on a malformed spec, an unknown key, a
    non-numeric / negative value or a spec that sets no limit.
    """
    name, sep, body = spec.partition(":")
    name = name.strip()
    if not sep or not name or not body.strip():
        raise ValueError(
            f"--flow-ramp '{spec}': expected NAME:key=value[,key=value...]"
        )
    ramp: dict[str, Any] = {}
    for item in body.split(","):
        key, eq, raw = item.partition("=")
        key = key.strip()
        raw = raw.strip()
        if not eq or not raw:
            raise ValueError(f"--flow-ramp '{spec}': '{item}' is not key=value")
        if key in FLOW_RAMP_BOOL_KEYS:
            low = raw.lower()
            if low not in _TRUE | _FALSE:
                raise ValueError(f"--flow-ramp '{spec}': {key} must be true/false")
            ramp[key] = low in _TRUE
            continue
        if key not in FLOW_RAMP_NUMERIC_KEYS:
            known = sorted(FLOW_RAMP_NUMERIC_KEYS | FLOW_RAMP_BOOL_KEYS)
            raise ValueError(
                f"--flow-ramp '{spec}': unknown key '{key}' (known: {known})"
            )
        try:
            value = float(raw)
        except ValueError as exc:
            raise ValueError(f"--flow-ramp '{spec}': {key} is not a number") from exc
        if value < 0.0 or (key == "energy_factor" and value == 0.0):
            raise ValueError(f"--flow-ramp '{spec}': {key} must be positive")
        ramp[key] = value
    if not any(k in ramp for k in ("ramp_up", "ramp_down", "daily_band")):
        raise ValueError(
            f"--flow-ramp '{spec}': set at least one of ramp_up, ramp_down, daily_band"
        )
    return name, ramp


def apply_flow_ramps(system: dict[str, Any], specs: list[str] | None) -> list[str]:
    """Attach the ``flow_ramp`` of each spec to its Turbine / Waterway.

    A Turbine named ``NAME`` wins over a Waterway of the same name.
    Returns the names that matched no element (logged as warnings).
    """
    missing: list[str] = []
    for spec in specs or []:
        name, ramp = parse_flow_ramp_spec(spec)
        target = next(
            (t for t in system.get("turbine_array", []) if t.get("name") == name),
            None,
        )
        if target is None:
            target = next(
                (w for w in system.get("waterway_array", []) if w.get("name") == name),
                None,
            )
        if target is None:
            _logger.warning(
                "--flow-ramp: no turbine or waterway named '%s'; skipped", name
            )
            missing.append(name)
            continue
        target["flow_ramp"] = ramp
        _logger.info("--flow-ramp: %s.flow_ramp = %s", name, ramp)
    return missing
