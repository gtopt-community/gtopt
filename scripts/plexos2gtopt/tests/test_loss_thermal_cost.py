"""Unit tests for the ``--loss-thermal-cost`` CLI / writer plumbing.

Pins three invariants:
  1) DEFAULT (``loss_thermal_cost = None``): the field is NOT emitted in
     ``options.model_options`` — gtopt's built-in 0.1 $/MWh applies.
  2) EXPLICIT (any value, including ``0`` to disable): the field IS
     emitted in ``options.model_options`` with the requested value.
  3) Per-line ``Line.loss_thermal_cost`` is left to the C++ side — the
     writer emits the global default; per-line overrides are JSON-
     editable post hoc (matches the per-line ``loss_envelope`` /
     ``loss_pwl_layout`` plumbing convention).
"""

from __future__ import annotations

from plexos2gtopt.entities import BundleSpec
from plexos2gtopt.gtopt_writer import build_options


def test_loss_thermal_cost_default_omits_field() -> None:
    """Default ``loss_thermal_cost = None`` must NOT emit the field."""
    bundle = BundleSpec(bundle_date="2026-01-01")
    opts = build_options(bundle)
    mo = opts["model_options"]
    assert "loss_thermal_cost" not in mo, (
        "unset loss_thermal_cost must omit the field so gtopt's 0.1 default"
        f" applies; got mo={mo!r}"
    )


def test_loss_thermal_cost_zero_explicit_emits_field() -> None:
    """Explicit ``loss_thermal_cost = 0.0`` disables ε — must be emitted."""
    bundle = BundleSpec(bundle_date="2026-01-01")
    opts = build_options(bundle, loss_thermal_cost=0.0)
    mo = opts["model_options"]
    assert mo.get("loss_thermal_cost") == 0.0


def test_loss_thermal_cost_positive_emits_field() -> None:
    """Positive ``loss_thermal_cost`` lands in ``model_options.loss_thermal_cost``."""
    bundle = BundleSpec(bundle_date="2026-01-01")
    opts = build_options(bundle, loss_thermal_cost=1e-6)
    mo = opts["model_options"]
    assert mo.get("loss_thermal_cost") == 1e-6


def test_loss_thermal_cost_via_build_planning() -> None:
    """``build_planning`` plumbs ``loss_thermal_cost`` into model_options."""
    # Build a minimal PlexosCase via the existing fixture helpers
    # — we only need the options block, so a hollow bundle suffices.
    from plexos2gtopt.entities import PlexosCase

    bundle = BundleSpec(bundle_date="2026-01-01")
    case = PlexosCase(bundle=bundle)
    from plexos2gtopt.gtopt_writer import build_planning

    planning = build_planning(
        case,
        name="test_planning",
        loss_thermal_cost=2.5e-7,
    )
    assert planning["options"]["model_options"]["loss_thermal_cost"] == 2.5e-7

    # Default plumbing (``loss_thermal_cost=None``) must omit the field.
    planning_default = build_planning(case, name="test_planning")
    assert "loss_thermal_cost" not in planning_default["options"]["model_options"]
