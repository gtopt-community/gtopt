# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Loss model of every line, as the LP books it.

A booked loss is fictitious only when it is above what the loss model of
the line gives for its flow.  :class:`LineSpec` holds that reference:

* quadratic modes: ``coef * f^2`` with ``coef = R / V^2`` [1/MW], plus the
  largest amount :attr:`LineSpec.allowance` [MW] by which the pieces of
  the model lie above the curve (``c w^2 / 4`` for a chord of width ``w``,
  ``c w^2 / 8`` centered, ``c w^2 / 12`` mean value, 0 for tangents);
* linear mode: ``slope * |f|``, with ``slope`` the ``lossfactor`` of the
  line, or ``R * Fmax / V^2`` when it has none.
"""

from __future__ import annotations

import math
from collections.abc import Mapping
from dataclasses import dataclass
from typing import Any

import pandas as pd

from ._resolve import (
    NO_LOSS,
    CaseFields,
    line_loss_mode,
    model_options,
    number,
)

#: gtopt's built-in ``model_options.loss_thermal_cost`` [USD/MWh].
DEFAULT_LOSS_THERMAL_COST = 0.1
#: gtopt's built-in ``model_options.loss_segments``.
DEFAULT_LOSS_SEGMENTS = 4

#: Modes without a loss column: ``loss_thermal_cost`` cannot price them.
UNGUARDED_MODES = frozenset({"linear", "piecewise_direct"})
#: Modes made of ``K`` chords per direction.
CHORD_MODES = frozenset(
    {"piecewise", "bidirectional", "adaptive", "dynamic", "piecewise_direct"}
)
TANGENT_MODE = "tangent_signed_flow"
#: ``tangent_signed_flow`` with the exact SOS2 form (never exposed).
SOS2_LABEL = "tangent_signed_flow+sos2"
#: Largest height of the pieces over the curve, in ``c w^2``.
_PIECE_HEIGHT = {"secant": 1 / 4, "centered": 1 / 8, "mean_value": 1 / 12}


@dataclass(frozen=True)
class LineSpec:  # pylint: disable=too-many-instance-attributes
    """Resolved loss model of one line with losses."""

    uid: int
    name: str
    bus_a: int | None
    bus_b: int | None
    mode: str
    #: ``loss_thermal_cost`` that guards the line [USD/MWh] (0 = none).
    thermal_cost: float
    #: ``R / V^2`` [1/MW]; 0 for ``linear``, NaN when it is unknown.
    coef: float
    #: Loss above the curve the model itself may book [MW].
    allowance: float
    #: Loss per MW of flow (``linear`` mode only).
    slope: float = 0.0


def expected_loss(
    flow: pd.Series, uid: pd.Series, specs: Mapping[int, LineSpec]
) -> Any:
    """Physical loss [MW] of each row (NaN for a line without losses)."""
    coef = uid.map({u: s.coef for u, s in specs.items()})
    slope = uid.map({u: s.slope for u, s in specs.items()})
    return coef * flow**2 + slope * flow.abs()


def bus_uid_map(planning: Mapping[str, Any]) -> dict[str, int]:
    """Bus name and text uid -> bus uid."""
    out: dict[str, int] = {}
    for bus in planning.get("system", {}).get("bus_array", []) or []:
        uid = int(bus.get("uid", 0))
        out[str(uid)] = uid
        if bus.get("name") is not None:
            out[str(bus["name"])] = uid
    return out


def resolve_bus(ref: object, names: Mapping[str, int]) -> int | None:
    """Bus uid of a reference (uid or name)."""
    if isinstance(ref, bool) or ref is None:
        return None
    if isinstance(ref, int):
        return ref
    return names.get(str(ref))


def _allowance(
    line: Mapping[str, Any],
    mopts: Mapping[str, Any],
    mode: str,
    curve: tuple[float, float, int],
) -> float:
    """:attr:`LineSpec.allowance`; *curve* = (coef, envelope, segments)."""
    coef, envelope, nseg = curve

    def option(key: str, default: Any) -> Any:
        own = line.get(key)
        return mopts.get(key, default) if own is None else own

    if mode in CHORD_MODES:
        return coef * (envelope / nseg) ** 2 / 4.0
    if mode == SOS2_LABEL:
        pieces = int(number(option("loss_secant_segments", 1)) or 1)
        return coef * (envelope / pieces) ** 2 / 4.0
    height = _PIECE_HEIGHT.get(str(option("line_losses_pwl", "tangent")), 0.0)
    if height <= 0.0:
        return 0.0
    pieces = math.ceil(nseg / 2)
    widest = 1.0 / pieces
    if option("line_losses_secant_nodes", "uniform") == "quadratic":
        widest = (2 * pieces - 1) / pieces**2
    return coef * (envelope * widest) ** 2 * height


def _line_spec(
    line: Mapping[str, Any],
    mopts: Mapping[str, Any],
    names: Mapping[str, int],
    fields: CaseFields,
) -> LineSpec | None:
    uid = int(line.get("uid", 0))
    mode = line_loss_mode(line, mopts)
    if mode == NO_LOSS:
        return None

    def largest(key: str, default: float = 0.0) -> float:
        value = line.get(key)
        if value is None:
            return default
        found = fields.largest("Line", uid, value)
        return math.nan if found is None else found

    def option(key: str, default: float) -> float:
        own = line.get(key)
        value = mopts.get(key) if own is None else own
        num = number(value)
        return default if num is None else num

    voltage = largest("voltage") or 1.0
    resistance = largest("resistance")
    coef = 0.0 if resistance <= 0.0 else resistance / (voltage * voltage)
    slope = largest("lossfactor")
    nseg = int(option("loss_segments", DEFAULT_LOSS_SEGMENTS))
    if mode != "linear" and nseg <= 0:
        return None
    if mode != "linear" and (coef <= 0.0 or nseg < 2):
        mode = "linear"
    limits = [largest(key) for key in ("tmax_ab", "tmax_ba", "tmax")]
    rating = max(limits, key=lambda x: math.inf if math.isnan(x) else x)
    if mode == "linear":
        if slope <= 0.0:
            slope = coef * rating
        if slope <= 0.0:
            return None
        coef = 0.0
    else:
        slope = 0.0
    sos2 = line.get("loss_use_sos2")
    sos2 = bool(mopts.get("loss_use_sos2", False)) if sos2 is None else bool(sos2)
    if mode == TANGENT_MODE and sos2 and option("loss_secant_segments", 1.0) >= 2:
        mode = SOS2_LABEL
    allowance = 0.0
    if mode != "linear":
        envelope = largest("loss_envelope") or rating
        allowance = _allowance(line, mopts, mode, (coef, envelope, nseg))
    thermal_cost = option("loss_thermal_cost", DEFAULT_LOSS_THERMAL_COST)
    if mode in UNGUARDED_MODES:
        thermal_cost = 0.0
    return LineSpec(
        uid=uid,
        name=str(line.get("name", f"uid:{uid}")),
        bus_a=resolve_bus(line.get("bus_a"), names),
        bus_b=resolve_bus(line.get("bus_b"), names),
        mode=mode,
        thermal_cost=max(thermal_cost, 0.0),
        coef=coef,
        allowance=allowance,
        slope=slope,
    )


def resolve_line_specs(
    planning: Mapping[str, Any], fields: CaseFields | None = None
) -> dict[int, LineSpec]:
    """Loss model of every line with losses, with the fall-backs of
    ``line_losses::make_config`` (no segments -> no loss; no resistance or
    one segment -> linear).  A resistance schedule counts with its largest
    value; NaN (the line is not judged) when its table is not found."""
    fields = fields or CaseFields(planning)
    mopts = model_options(planning)
    names = bus_uid_map(planning)
    out: dict[int, LineSpec] = {}
    for line in planning.get("system", {}).get("line_array", []) or []:
        spec = _line_spec(line, mopts, names, fields)
        if spec is not None:
            out[spec.uid] = spec
    return out
