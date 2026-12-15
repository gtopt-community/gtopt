# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The active-power loss model gtopt builds for one line, in Python.

Used by the leaf elimination (``_leaf_elimination``) to tell lossless
branches from lossy ones and, under ``leaf_loss_policy =
booked_expected``, to evaluate the loss gtopt would book on a branch at
a given flow.  Mirrors ``source/line_losses.cpp``:

* mode resolution (``resolve_mode`` / ``line_own_mode``): an explicit
  ``use_line_losses = false`` wins at its scope; a per-line
  ``line_losses_mode`` beats the global one unless
  ``model_options.line_losses_override``; ``adaptive`` / ``dynamic``
  resolve to ``piecewise`` on a line without expansion;
* ``make_config``: ``loss_segments <= 0`` → no losses; a PWL mode with
  no resistance or one segment falls back to ``linear`` (``lossfactor``,
  else ``R·fmax/V²``) or ``none``;
* the PWL value: K equal-width secant chords of ``R·f²/V²`` over
  ``[0, fmax]`` (layouts ``uniform`` and its alias ``equal_error``); the
  LP fills the convex segments in order, so the loss at flow ``f`` is
  the secant interpolation of the parabola at the breakpoints
  ``k·fmax/K``.

The loss is booked at the receiving bus (``loss_allocation_mode =
receiver``, the default of every mode mirrored here) and the line's flow
is the sending-end flow, so a branch feeding a withdrawing leaf carries
``f`` with ``f - loss(f)`` = the withdrawal (:meth:`LossModel.sending_flow`).

Anything else (``tangent_signed_flow``, a ``sender`` / ``split``
``loss_allocation_mode``, the ``tangent`` / ``midpoint``
layouts, a decoupled ``loss_envelope``, an unrated line, per-unit
impedances) is reported as unsupported, never approximated.

Compiled defaults (``share/gtopt/gtopt-defaults.conf``):
``use-line-losses = true``, ``line-losses-mode = adaptive``,
``loss-segments = 4``.
"""

from __future__ import annotations

import math
from dataclasses import dataclass
from typing import Any

#: ``share/gtopt/gtopt-defaults.conf`` values the C++ falls back to.
DEFAULT_USE_LINE_LOSSES = True
DEFAULT_LINE_LOSSES_MODE = "adaptive"
DEFAULT_LOSS_SEGMENTS = 4

_PWL_MODES = frozenset({"piecewise", "bidirectional", "piecewise_direct"})
_SECANT_LAYOUTS = frozenset({"uniform", "equal_error"})


@dataclass(frozen=True, slots=True)
class LossModel:
    """Resolved loss model of one line.

    ``kind`` is ``none``, ``linear`` (``lossfactor·|f|``) or ``pwl``
    (``segments`` secant chords of ``r_over_v2·f²`` on ``[0, fmax]``).
    """

    kind: str
    r_over_v2: float = 0.0
    fmax: float = 0.0
    segments: int = 0
    lossfactor: float = 0.0

    def loss(self, flow: float) -> float:
        """Loss [MW] the LP books at active flow @p flow [MW]."""
        f = abs(flow)
        if self.kind == "linear":
            return self.lossfactor * f
        if self.kind != "pwl":
            return 0.0
        width = self.fmax / self.segments
        total = 0.0
        for k in range(1, self.segments + 1):
            filled = min(max(f - (k - 1) * width, 0.0), width)
            if filled <= 0.0:
                break
            total += self.r_over_v2 * width * (2 * k - 1) * filled
        return total

    def sending_flow(self, delivered: float) -> float:
        """Sending-end flow [MW] that delivers @p delivered >= 0 MW.

        gtopt books a line's loss at the receiving bus (``receiver``
        allocation) and its flow column is the SENDING-end flow ``f``, so
        the receiving end gets ``f - loss(f)``.  Solves ``f - loss(f) =
        delivered`` exactly on the piecewise-linear loss curve.
        """
        d = max(float(delivered), 0.0)
        if self.kind == "linear":
            if self.lossfactor >= 1.0:
                raise ValueError(f"lossfactor {self.lossfactor} >= 1")
            return d / (1.0 - self.lossfactor)
        if self.kind != "pwl":
            return d
        width = self.fmax / self.segments
        loss_start = 0.0  # loss at the segment start (k - 1)·width
        for k in range(1, self.segments + 1):
            start = (k - 1) * width
            slope = self.r_over_v2 * width * (2 * k - 1)
            if slope >= 1.0:
                raise ValueError(f"loss slope {slope} >= 1 in segment {k}")
            f = (d + loss_start - slope * start) / (1.0 - slope)
            if f <= start + width:
                return f
            loss_start += slope * width
        return d + loss_start  # past the envelope the loss stays flat

    def flow_to_leaf(self, withdrawal: float) -> float:
        """Branch flow towards a leaf whose net withdrawal is @p withdrawal.

        A withdrawing leaf (``withdrawal >= 0``) is the receiving end: the
        junction sends ``sending_flow(withdrawal)``.  An injecting leaf is
        the sending end: its injection is the flow, ``withdrawal`` itself.
        """
        if withdrawal >= 0.0:
            return self.sending_flow(withdrawal)
        return float(withdrawal)

    def branch_loss(self, withdrawal: float) -> float:
        """Loss [MW] the LP books on the branch of a leaf with net
        withdrawal @p withdrawal [MW] (see :meth:`flow_to_leaf`)."""
        return self.loss(self.flow_to_leaf(withdrawal))

    def as_dict(self) -> dict[str, Any]:
        """JSON-ready description (mapping file)."""
        return {
            "kind": self.kind,
            "r_over_v2": self.r_over_v2,
            "fmax": self.fmax,
            "segments": self.segments,
            "lossfactor": self.lossfactor,
        }

    @classmethod
    def from_dict(cls, data: dict[str, Any]) -> LossModel:
        """Inverse of :meth:`as_dict`."""
        return cls(
            kind=str(data["kind"]),
            r_over_v2=float(data["r_over_v2"]),
            fmax=float(data["fmax"]),
            segments=int(data["segments"]),
            lossfactor=float(data["lossfactor"]),
        )


class UnsupportedLossModel(ValueError):
    """The line's loss model has no Python mirror here (see module doc)."""


def _global_mode(mo: dict[str, Any]) -> str:
    """``PlanningOptionsLP::line_losses_mode_of``."""
    if not bool(mo.get("use_line_losses", DEFAULT_USE_LINE_LOSSES)):
        return "none"
    mode = mo.get("line_losses_mode")
    if mode is not None:
        return str(mode)
    return DEFAULT_LINE_LOSSES_MODE


def resolve_mode(line: dict[str, Any], mo: dict[str, Any]) -> str:
    """Loss mode of @p line under model options @p mo (``resolve_mode``)."""
    global_mode = _global_mode(mo)
    explicit_global = "use_line_losses" in mo or "line_losses_mode" in mo
    if bool(mo.get("line_losses_override", False)) and explicit_global:
        mode = global_mode
    elif line.get("use_line_losses") is False:
        mode = "none"
    elif line.get("line_losses_mode") is not None:
        mode = str(line["line_losses_mode"])
    elif line.get("use_line_losses") is True:
        mode = global_mode if global_mode != "none" else DEFAULT_LINE_LOSSES_MODE
    else:
        mode = global_mode
    if mode in ("adaptive", "dynamic"):
        return "piecewise"  # no expansion on an eliminable branch
    return mode


def line_loss_model(line: dict[str, Any], mo: dict[str, Any], fmax: float) -> LossModel:
    """The :class:`LossModel` gtopt builds for @p line (``make_config``).

    @p fmax is the line's flow envelope [MW]: the larger direction of its
    ``tmax`` over the stage (``math.inf`` when unrated).  Raises
    :class:`UnsupportedLossModel` for a model without a Python mirror.
    """
    mode = resolve_mode(line, mo)
    if mode == "none":
        return LossModel(kind="none")
    if mode not in _PWL_MODES and mode != "linear":
        raise UnsupportedLossModel(f"line_losses_mode {mode!r}")
    layout = str(line.get("loss_pwl_layout", "uniform"))
    if layout not in _SECANT_LAYOUTS:
        raise UnsupportedLossModel(f"loss_pwl_layout {layout!r}")
    allocation = line.get("loss_allocation_mode", mo.get("loss_allocation_mode"))
    if allocation not in (None, "receiver"):
        raise UnsupportedLossModel(f"loss_allocation_mode {allocation!r}")
    if line.get("loss_envelope") is not None:
        raise UnsupportedLossModel("decoupled loss_envelope")
    voltage = line.get("voltage")
    if not isinstance(voltage, (int, float)) or voltage <= 0.0:
        raise UnsupportedLossModel("no line voltage")
    r = line.get("resistance", 0.0)
    if not isinstance(r, (int, float)):
        raise UnsupportedLossModel("resistance schedule")
    lossfactor = line.get("lossfactor", 0.0)
    if not isinstance(lossfactor, (int, float)):
        raise UnsupportedLossModel("lossfactor schedule")
    nseg = int(
        line.get("loss_segments", mo.get("loss_segments", DEFAULT_LOSS_SEGMENTS))
    )
    v2 = float(voltage) ** 2
    rated = math.isfinite(fmax) and fmax > 0.0
    kind = "pwl" if mode in _PWL_MODES else "linear"
    if kind == "pwl" and nseg <= 0:
        return LossModel(kind="none")
    if kind == "pwl" and (r <= 0.0 or nseg < 2):
        kind = "linear"
    if kind == "linear" and lossfactor > 0.0:
        return LossModel(kind="linear", lossfactor=float(lossfactor))
    if r <= 0.0:
        return LossModel(kind="none")
    if not rated:
        raise UnsupportedLossModel("unrated lossy line")
    if kind == "linear":
        return LossModel(kind="linear", lossfactor=float(r) * fmax / v2)
    return LossModel(kind="pwl", r_over_v2=float(r) / v2, fmax=fmax, segments=nseg)
