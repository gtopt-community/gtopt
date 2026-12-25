# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Report the line-loss model PLEXOS declares next to the one gtopt gets.

PLEXOS keeps its loss settings as attributes of the ``Transmission``
object (``Losses Enabled``, ``Loss Method``, ``Max Loss Tranches``,
``Loss Tolerance``, ``Max Loss Iterations``, ...).  The converter did not
read them, so a conversion summary could not say whether the PLEXOS run
priced losses with a piecewise-linear relaxation (endogenous losses,
which can absorb surplus energy as non-physical losses at zero or
negative prices) or with a single-pass GPF (losses from a first pass,
fixed in the second: no non-physical losses, but prices measured without
the marginal loss factor).

:func:`plexos_loss_model` decodes them and :func:`log_loss_model` logs
one line per conversion that names both models, so the modeller sees
when ``--line-losses-mode`` departs from what PLEXOS solved.  The record
is also written to the provenance sidecar (``plexos_loss_model``).  The
emitted LP is never changed here.
"""

from __future__ import annotations

import logging
from collections.abc import Mapping
from dataclasses import asdict, dataclass
from typing import Any

logger = logging.getLogger(__name__)

#: PLEXOS ``Transmission.Loss Method`` enumeration (the attribute's
#: ``input_mask`` in the XML schema).  2 is not defined by PLEXOS.
LOSS_METHODS: dict[int, str] = {
    0: "Auto",
    1: "Piecewise Linear",
    3: "Conic",
    4: "Successive MLF",
    5: "Single-pass GPF",
}

#: PLEXOS defaults of the attributes when a bundle does not set them
#: (``t_attribute.default_value`` of the schema).
_DEFAULTS: dict[str, float] = {
    "Losses Enabled": 0.0,
    "Loss Method": 0.0,
    "Max Loss Tranches": 100.0,
    "Loss Tolerance": 1e-5,
    "Max Loss Iterations": 50.0,
    "Max Embedded Loss Iterations": 2.0,
    "Loss Voltage Threshold": 0.0,
    "Detect Non-physical Losses": 0.0,
}

#: How each PLEXOS method relates to the gtopt line-loss modes.
_FAMILY: dict[str, str] = {
    "Auto": "pwl",
    "Piecewise Linear": "pwl",
    "Conic": "conic",
    "Successive MLF": "fixed",
    "Single-pass GPF": "fixed",
}

#: gtopt ``line_losses_mode`` values with endogenous PWL loss columns.
_PWL_MODES = frozenset({"piecewise", "piecewise_direct", "bidirectional", "adaptive"})


@dataclass(frozen=True)
class PlexosLossModel:
    """The loss settings of the PLEXOS ``Transmission`` object."""

    losses_enabled: bool
    method: str
    method_code: int
    method_explicit: bool
    max_loss_tranches: int
    loss_tolerance: float
    max_loss_iterations: int
    max_embedded_loss_iterations: int
    loss_voltage_threshold: float
    detect_non_physical_losses: bool

    @property
    def family(self) -> str:
        """``pwl`` / ``fixed`` / ``conic`` / ``none``."""
        if not self.losses_enabled:
            return "none"
        return _FAMILY.get(self.method, "unknown")


def plexos_loss_model(attrs: Mapping[str, float]) -> PlexosLossModel | None:
    """Decode the ``Transmission`` attributes; ``None`` when the bundle has
    no ``Transmission`` object (no attribute at all)."""
    if not attrs:
        return None

    def _get(name: str) -> float:
        return float(attrs.get(name, _DEFAULTS[name]))

    code = int(_get("Loss Method"))
    return PlexosLossModel(
        losses_enabled=_get("Losses Enabled") != 0.0,
        method=LOSS_METHODS.get(code, f"unknown ({code})"),
        method_code=code,
        method_explicit="Loss Method" in attrs,
        max_loss_tranches=int(_get("Max Loss Tranches")),
        loss_tolerance=_get("Loss Tolerance"),
        max_loss_iterations=int(_get("Max Loss Iterations")),
        max_embedded_loss_iterations=int(_get("Max Embedded Loss Iterations")),
        loss_voltage_threshold=_get("Loss Voltage Threshold"),
        detect_non_physical_losses=_get("Detect Non-physical Losses") != 0.0,
    )


def _gtopt_family(mode: str | None) -> str:
    """``none`` / ``pwl`` / ``other`` (unset = converter default
    ``tangent_signed_flow``, an outer approximation)."""
    if mode == "none":
        return "none"
    if mode in _PWL_MODES:
        return "pwl"
    return "other"


def compare_note(model: PlexosLossModel, gtopt_mode: str | None) -> tuple[str, bool]:
    """``(note, mismatch)``: how the gtopt loss mode relates to PLEXOS'."""
    g = _gtopt_family(gtopt_mode)
    p = model.family
    if p == "none":
        if g == "none":
            return "both lossless", False
        return "PLEXOS solves WITHOUT losses; gtopt models them", True
    if g == "none":
        return "PLEXOS models losses; gtopt is lossless", True
    if p == "pwl" and g == "pwl":
        return (
            "both use endogenous piecewise-linear losses (a relaxation: "
            "losses can absorb surplus at zero / negative prices)",
            False,
        )
    if p == "pwl":
        return (
            "PLEXOS uses endogenous piecewise-linear losses (can create "
            "non-physical losses at zero / negative prices); gtopt's mode "
            "cannot, so prices at surplus hours will differ",
            True,
        )
    if p == "fixed" and g == "pwl":
        return (
            "PLEXOS fixes losses from a first pass (no non-physical losses; "
            "its published prices carry the marginal loss factor ex post); "
            "gtopt's piecewise losses are endogenous and can absorb surplus",
            True,
        )
    if p == "fixed":
        return (
            "PLEXOS fixes losses from a first pass (published prices carry "
            "the marginal loss factor ex post); gtopt prices endogenous, "
            "physical-only losses",
            True,
        )
    return f"PLEXOS loss family '{p}' has no gtopt counterpart", True


#: The converter's per-line loss mode when none is given.
_DEFAULT_GTOPT_MODE = "tangent_signed_flow"


def effective_line_losses_pwl(gtopt_mode: str | None, pwl: str | None) -> str | None:
    """``model_options.line_losses_pwl`` the case gets, or ``None``.

    gtopt reads ``line_losses_pwl`` only under ``tangent_signed_flow``
    (the converter's per-line default when ``gtopt_mode`` is ``None``),
    so the key is written only there; any other mode drops it.
    """
    if not pwl or (gtopt_mode or _DEFAULT_GTOPT_MODE) != _DEFAULT_GTOPT_MODE:
        return None
    return pwl


def effective_secant_nodes(
    gtopt_mode: str | None, pwl: str | None, nodes: str | None = None
) -> str | None:
    """``model_options.line_losses_secant_nodes`` the case gets, or ``None``.

    ``mean_value`` pairs with ``quadratic`` nodes (the P2L layout) unless
    ``nodes`` says otherwise; ``tangent`` and the other modes read no nodes.
    """
    shape = effective_line_losses_pwl(gtopt_mode, pwl)
    if shape is None or shape == "tangent":
        return None
    return nodes or ("quadratic" if shape == "mean_value" else None)


def _mode_text(gtopt_mode: str | None, pwl: str | None) -> str:
    mode = gtopt_mode or _DEFAULT_GTOPT_MODE
    shape = effective_line_losses_pwl(gtopt_mode, pwl)
    if mode != _DEFAULT_GTOPT_MODE:
        return mode
    return f"{mode} (line_losses_pwl {shape or 'unset: gtopt default tangent'})"


def loss_model_record(
    model: PlexosLossModel | None,
    gtopt_mode: str | None,
    gtopt_pwl: str | None = None,
) -> dict[str, Any]:
    """Provenance record (``plexos_loss_model``).

    ``gtopt_line_losses_pwl`` is the ``line_losses_pwl`` written to the
    case (``None``: not written, gtopt's default ``tangent`` applies, or
    the mode does not read it).
    """
    pwl = effective_line_losses_pwl(gtopt_mode, gtopt_pwl)
    if model is None:
        return {
            "plexos": None,
            "gtopt_line_losses_mode": gtopt_mode,
            "gtopt_line_losses_pwl": pwl,
        }
    note, mismatch = compare_note(model, gtopt_mode)
    return {
        "plexos": {**asdict(model), "family": model.family},
        "gtopt_line_losses_mode": gtopt_mode or _DEFAULT_GTOPT_MODE,
        "gtopt_line_losses_pwl": pwl,
        "mismatch": mismatch,
        "note": note,
    }


def log_loss_model(
    model: PlexosLossModel | None,
    gtopt_mode: str | None,
    gtopt_pwl: str | None = None,
) -> None:
    """One line naming the PLEXOS and the gtopt loss model."""
    if model is None:
        logger.info(
            "PLEXOS loss model: no Transmission object in the bundle; "
            "gtopt line_losses_mode %s",
            _mode_text(gtopt_mode, gtopt_pwl),
        )
        return
    note, mismatch = compare_note(model, gtopt_mode)
    detail = (
        f"Loss Method {model.method}"
        f"{'' if model.method_explicit else ' (unset: PLEXOS default)'}, "
        f"Losses Enabled {'Yes' if model.losses_enabled else 'No'}, "
        f"Max Loss Tranches {model.max_loss_tranches}"
    )
    if model.family == "fixed":
        detail += (
            f", Loss Tolerance {model.loss_tolerance:g}, "
            f"Max Loss Iterations {model.max_loss_iterations}"
        )
    (logger.warning if mismatch else logger.info)(
        "PLEXOS loss model: %s; gtopt line_losses_mode %s: %s",
        detail,
        _mode_text(gtopt_mode, gtopt_pwl),
        note,
    )


__all__ = [
    "LOSS_METHODS",
    "PlexosLossModel",
    "compare_note",
    "effective_line_losses_pwl",
    "effective_secant_nodes",
    "log_loss_model",
    "loss_model_record",
    "plexos_loss_model",
]
