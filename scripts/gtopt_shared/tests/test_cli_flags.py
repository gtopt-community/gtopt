# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for :mod:`gtopt_shared.cli_flags`.

The shared helpers exist to keep the eight canonical gtopt
converter flags in sync across ``plp2gtopt``, ``plexos2gtopt``,
``sddp2gtopt`` and ``pp2gtopt``.  Each helper is exercised here in
isolation against a throw-away ``argparse.ArgumentParser`` so a
single registrar change is caught even when no consumer test
covers the path yet.
"""

from __future__ import annotations

import argparse
import re
from pathlib import Path

import pytest

from gtopt_shared.cli_flags import (
    APERTURE_CHUNK_MODE_CHOICES,
    LINE_LOSSES_MODE_CHOICES,
    add_aperture_chunk_mode_argument,
    add_aperture_chunk_size_argument,
    add_common_arguments,
    add_demand_fail_cost_argument,
    add_emissions_arguments,
    add_lift_line_caps_argument,
    add_line_losses_mode_argument,
    add_loss_thermal_cost_argument,
    add_scale_objective_argument,
    add_scale_theta_argument,
    add_use_kirchhoff_argument,
    add_use_single_bus_argument,
)


def _parser() -> argparse.ArgumentParser:
    """Return a fresh parser; tests must not share state."""
    return argparse.ArgumentParser()


# ---------------------------------------------------------------------------
# add_emissions_arguments — Phase-1 helper kept from feat/pmin-fcost
# ---------------------------------------------------------------------------


def _parser_with_emissions() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser()
    add_emissions_arguments(parser)
    return parser


def test_ghg_weights_flag() -> None:
    """GWP-100 by default, the unit-weight mass sum on request."""
    assert _parser_with_emissions().parse_args([]).ghg_weights == "gwp100"
    args = _parser_with_emissions().parse_args(["--ghg-weights", "unit"])
    assert args.ghg_weights == "unit"
    with pytest.raises(SystemExit):
        _parser_with_emissions().parse_args(["--ghg-weights", "gwp20"])


def test_emissions_defaults_off() -> None:
    args = _parser_with_emissions().parse_args([])
    assert args.emissions is False
    assert args.emissions_file is None
    assert args.emissions_report is None


def test_emissions_master_switch_on() -> None:
    args = _parser_with_emissions().parse_args(["--emissions"])
    assert args.emissions is True


def test_emissions_custom_file_and_report(tmp_path: Path) -> None:
    custom = tmp_path / "custom.json"
    report = tmp_path / "report.json"
    args = _parser_with_emissions().parse_args(
        [
            "--emissions",
            "--emissions-file",
            str(custom),
            "--emissions-report",
            str(report),
        ]
    )
    assert args.emissions_file == custom
    assert args.emissions_report == report


def test_emissions_default_override_via_defaults_dict() -> None:
    parser = argparse.ArgumentParser()
    add_emissions_arguments(parser, defaults={"emissions": True})
    args = parser.parse_args([])
    assert args.emissions is True


# ---------------------------------------------------------------------------
# scale_objective
# ---------------------------------------------------------------------------


def test_scale_objective_default_value() -> None:
    parser = _parser()
    add_scale_objective_argument(parser)
    args = parser.parse_args([])
    assert args.scale_objective == 1000.0


def test_scale_objective_default_override() -> None:
    parser = _parser()
    add_scale_objective_argument(parser, default=1.0)
    args = parser.parse_args([])
    assert args.scale_objective == 1.0


def test_scale_objective_explicit_value() -> None:
    parser = _parser()
    add_scale_objective_argument(parser, default=1.0)
    args = parser.parse_args(["--scale-objective", "2500.5"])
    assert args.scale_objective == 2500.5


# ---------------------------------------------------------------------------
# scale_theta — positive and finite, like the other shared scales (#1214)
# ---------------------------------------------------------------------------


def test_scale_theta_default_unset() -> None:
    parser = _parser()
    add_scale_theta_argument(parser)
    assert parser.parse_args([]).scale_theta is None


def test_scale_theta_explicit_value() -> None:
    parser = _parser()
    add_scale_theta_argument(parser)
    assert parser.parse_args(["--scale-theta", "1000"]).scale_theta == 1000.0


@pytest.mark.parametrize("bad", ["0", "-1", "nan", "inf", "-inf", "x"])
def test_scale_theta_rejects_non_positive_or_non_finite(bad: str) -> None:
    parser = _parser()
    add_scale_theta_argument(parser)
    with pytest.raises(SystemExit):
        parser.parse_args(["--scale-theta", bad])


# ---------------------------------------------------------------------------
# demand_fail_cost
# ---------------------------------------------------------------------------


def test_demand_fail_cost_default_value() -> None:
    parser = _parser()
    add_demand_fail_cost_argument(parser)
    args = parser.parse_args([])
    assert args.demand_fail_cost == 1000.0


def test_demand_fail_cost_default_none() -> None:
    """``default=None`` signals auto-derive."""
    parser = _parser()
    add_demand_fail_cost_argument(parser, default=None)
    args = parser.parse_args([])
    assert args.demand_fail_cost is None


def test_demand_fail_cost_explicit() -> None:
    parser = _parser()
    add_demand_fail_cost_argument(parser, default=None)
    args = parser.parse_args(["--demand-fail-cost", "500"])
    assert args.demand_fail_cost == 500.0


def test_demand_fail_cost_custom_help() -> None:
    parser = _parser()
    add_demand_fail_cost_argument(parser, default=None, help_text="custom help string")
    fmt = parser.format_help()
    assert "custom help string" in fmt


# ---------------------------------------------------------------------------
# use_kirchhoff
# ---------------------------------------------------------------------------


def test_use_kirchhoff_default_true() -> None:
    parser = _parser()
    add_use_kirchhoff_argument(parser)
    args = parser.parse_args([])
    assert args.use_kirchhoff is True


def test_use_kirchhoff_negation() -> None:
    parser = _parser()
    add_use_kirchhoff_argument(parser)
    args = parser.parse_args(["--no-use-kirchhoff"])
    assert args.use_kirchhoff is False


def test_use_kirchhoff_short_flag() -> None:
    parser = _parser()
    add_use_kirchhoff_argument(parser)
    args = parser.parse_args(["-k"])
    assert args.use_kirchhoff is True


# ---------------------------------------------------------------------------
# use_single_bus
# ---------------------------------------------------------------------------


def test_use_single_bus_boolean_optional_default() -> None:
    """plp2gtopt dialect: tri-state default=None."""
    parser = _parser()
    add_use_single_bus_argument(parser, dialect="boolean_optional")
    args = parser.parse_args([])
    assert args.use_single_bus is None


def test_use_single_bus_boolean_optional_on() -> None:
    parser = _parser()
    add_use_single_bus_argument(parser, dialect="boolean_optional")
    args = parser.parse_args(["-b"])
    assert args.use_single_bus is True


def test_use_single_bus_boolean_optional_off() -> None:
    parser = _parser()
    add_use_single_bus_argument(parser, dialect="boolean_optional")
    args = parser.parse_args(["--no-use-single-bus"])
    assert args.use_single_bus is False


def test_use_single_bus_store_true_default() -> None:
    """plexos2gtopt dialect: default=False, no short flag."""
    parser = _parser()
    add_use_single_bus_argument(parser, dialect="store_true")
    args = parser.parse_args([])
    assert args.use_single_bus is False


def test_use_single_bus_store_true_set() -> None:
    parser = _parser()
    add_use_single_bus_argument(parser, dialect="store_true")
    args = parser.parse_args(["--use-single-bus"])
    assert args.use_single_bus is True


def test_use_single_bus_unknown_dialect_raises() -> None:
    parser = _parser()
    with pytest.raises(ValueError, match="unknown dialect"):
        add_use_single_bus_argument(parser, dialect="bogus")


# ---------------------------------------------------------------------------
# line_losses_mode
# ---------------------------------------------------------------------------


def test_line_losses_mode_default_none() -> None:
    parser = _parser()
    add_line_losses_mode_argument(parser)
    args = parser.parse_args([])
    assert args.line_losses_mode is None


def test_line_losses_mode_default_override() -> None:
    parser = _parser()
    add_line_losses_mode_argument(parser, default="adaptive")
    args = parser.parse_args([])
    assert args.line_losses_mode == "adaptive"


def test_line_losses_mode_help_shows_actual_default() -> None:
    """Help names the converter default when set, gtopt's when unset."""
    parser = _parser()
    add_line_losses_mode_argument(parser, default="tangent_signed_flow")
    text = " ".join(parser.format_help().split())
    assert "(default: tangent_signed_flow)" in text
    assert "gtopt picks 'adaptive')" not in text

    parser = _parser()
    add_line_losses_mode_argument(parser)
    text = " ".join(parser.format_help().split())
    assert "(default: not set — gtopt picks 'adaptive')" in text


def test_line_losses_mode_accepts_every_choice() -> None:
    """Every C++ enum value must round-trip through argparse."""
    for choice in LINE_LOSSES_MODE_CHOICES:
        parser = _parser()
        add_line_losses_mode_argument(parser)
        args = parser.parse_args(["--line-losses-mode", choice])
        assert args.line_losses_mode == choice


def test_line_losses_mode_rejects_unknown() -> None:
    parser = _parser()
    add_line_losses_mode_argument(parser)
    with pytest.raises(SystemExit) as excinfo:
        parser.parse_args(["--line-losses-mode", "not_a_mode"])
    assert excinfo.value.code == 2


def test_line_losses_mode_choices_match_cpp_enum() -> None:
    """Pin the canonical 8-mode list as published to the C++ enum."""
    assert LINE_LOSSES_MODE_CHOICES == (
        "none",
        "linear",
        "piecewise",
        "bidirectional",
        "adaptive",
        "dynamic",
        "piecewise_direct",
        "tangent_signed_flow",
    )


# ---------------------------------------------------------------------------
# loss_thermal_cost
# ---------------------------------------------------------------------------


def test_loss_thermal_cost_plp_default_none() -> None:
    parser = _parser()
    add_loss_thermal_cost_argument(parser, dialect="plp")
    args = parser.parse_args([])
    assert args.loss_thermal_cost is None


def test_loss_thermal_cost_plp_explicit() -> None:
    parser = _parser()
    add_loss_thermal_cost_argument(parser, dialect="plp")
    args = parser.parse_args(["--loss-thermal-cost", "1e-6"])
    assert args.loss_thermal_cost == 1e-6


def test_loss_thermal_cost_plexos_default_none() -> None:
    # The default lives in gtopt (0.1 $/MWh): unset flag -> None.
    parser = _parser()
    add_loss_thermal_cost_argument(parser, dialect="plexos")
    args = parser.parse_args([])
    assert args.loss_thermal_cost is None


def test_loss_thermal_cost_explicit_zero_kept() -> None:
    # An explicit 0 is the only way to disable eps -> must survive.
    for dialect in ("plp", "plexos"):
        parser = _parser()
        add_loss_thermal_cost_argument(parser, dialect=dialect)
        args = parser.parse_args(["--loss-thermal-cost", "0"])
        assert args.loss_thermal_cost == 0.0


def test_loss_thermal_cost_plexos_default_override() -> None:
    parser = _parser()
    add_loss_thermal_cost_argument(parser, dialect="plexos", default=1e-6)
    args = parser.parse_args([])
    assert args.loss_thermal_cost == 1e-6


def test_loss_thermal_cost_unknown_dialect_raises() -> None:
    parser = _parser()
    with pytest.raises(ValueError, match="unknown dialect"):
        add_loss_thermal_cost_argument(parser, dialect="bogus")


# ---------------------------------------------------------------------------
# lift_line_caps
# ---------------------------------------------------------------------------


def test_lift_line_caps_plp_default_none() -> None:
    parser = _parser()
    add_lift_line_caps_argument(parser, dialect="plp")
    args = parser.parse_args([])
    assert args.lift_line_caps is None


def test_lift_line_caps_plp_explicit() -> None:
    parser = _parser()
    add_lift_line_caps_argument(parser, dialect="plp")
    args = parser.parse_args(["--lift-line-caps", "L1:3.0,L2"])
    assert args.lift_line_caps == {"L1": 3.0, "L2": 2.0}
    args = parser.parse_args(["--lift-line-caps", "L1=3", "--lift-line-caps", "L3"])
    assert args.lift_line_caps == {"L1": 3.0, "L3": 2.0}


def test_lift_line_caps_plexos_default_is_plexos_lifted_set() -> None:
    from gtopt_shared.cli_flags import DEFAULT_LIFT_LINE_CAPS_PLEXOS

    parser = _parser()
    add_lift_line_caps_argument(parser, dialect="plexos")
    args = parser.parse_args([])
    # Default ships the data-derived PLEXOS-lifted set (34 EL=0 lines that the
    # solution runs above rating + the EL=1 Capricornio corridor).
    assert args.lift_line_caps == DEFAULT_LIFT_LINE_CAPS_PLEXOS
    names = args.lift_line_caps.split(",")
    assert "Capricornio110->LaNegra110" in names
    assert "S-Km6100->Salar110" in names  # a known-lifted EL=0 line
    assert "PMontt220->Chiloe110" not in names  # the cable is NEVER lifted
    assert len(names) == 35


def test_lift_line_caps_plexos_empty_opt_in_soft_mode() -> None:
    """Empty string activates the experimental SOFT-EL=1 mode."""
    parser = _parser()
    add_lift_line_caps_argument(parser, dialect="plexos")
    args = parser.parse_args(["--lift-line-caps", ""])
    assert args.lift_line_caps == ""


def test_lift_line_caps_unknown_dialect_raises() -> None:
    parser = _parser()
    with pytest.raises(ValueError, match="unknown dialect"):
        add_lift_line_caps_argument(parser, dialect="bogus")


# ---------------------------------------------------------------------------
# aperture_chunk_size
# ---------------------------------------------------------------------------


def test_aperture_chunk_size_default_none() -> None:
    parser = _parser()
    add_aperture_chunk_size_argument(parser)
    args = parser.parse_args([])
    assert args.aperture_chunk_size is None


def test_aperture_chunk_size_explicit() -> None:
    parser = _parser()
    add_aperture_chunk_size_argument(parser)
    args = parser.parse_args(["--aperture-chunk-size", "4"])
    assert args.aperture_chunk_size == 4


def test_aperture_chunk_size_serial_negative() -> None:
    """-1 = legacy per_scene selector (still accepted, gtopt warns)."""
    parser = _parser()
    add_aperture_chunk_size_argument(parser)
    args = parser.parse_args(["--aperture-chunk-size", "-1"])
    assert args.aperture_chunk_size == -1


def test_aperture_chunk_size_rejects_non_int() -> None:
    parser = _parser()
    add_aperture_chunk_size_argument(parser)
    with pytest.raises(SystemExit):
        parser.parse_args(["--aperture-chunk-size", "auto"])


# ---------------------------------------------------------------------------
# aperture_chunk_mode
# ---------------------------------------------------------------------------


def test_aperture_chunk_mode_choices_mirror_cpp_enum() -> None:
    """Choices must match ``aperture_chunk_mode_entries`` in sddp_enums.hpp."""
    header = (
        Path(__file__).resolve().parents[3] / "include" / "gtopt" / "sddp_enums.hpp"
    )
    text = header.read_text(encoding="utf-8")
    block = text.split("aperture_chunk_mode_entries =", 1)[1].split("});", 1)[0]
    names = tuple(re.findall(r'\.name = "(\w+)"', block))
    assert names == APERTURE_CHUNK_MODE_CHOICES


def test_aperture_chunk_mode_default_none() -> None:
    parser = _parser()
    add_aperture_chunk_mode_argument(parser)
    assert parser.parse_args([]).aperture_chunk_mode is None


@pytest.mark.parametrize("mode", APERTURE_CHUNK_MODE_CHOICES)
def test_aperture_chunk_mode_accepts_names(mode: str) -> None:
    parser = _parser()
    add_aperture_chunk_mode_argument(parser)
    args = parser.parse_args(["--aperture-chunk-mode", mode])
    assert args.aperture_chunk_mode == mode


def test_aperture_chunk_mode_rejects_unknown() -> None:
    parser = _parser()
    add_aperture_chunk_mode_argument(parser)
    with pytest.raises(SystemExit):
        parser.parse_args(["--aperture-chunk-mode", "serial"])


# ---------------------------------------------------------------------------
# Grouped registrar
# ---------------------------------------------------------------------------


def test_add_common_arguments_registers_all_flags() -> None:
    """Every flag must be present after a default-args call."""
    parser = _parser()
    add_common_arguments(parser)
    args = parser.parse_args([])
    for field in (
        "scale_objective",
        "demand_fail_cost",
        "use_kirchhoff",
        "use_single_bus",
        "line_losses_mode",
        "loss_thermal_cost",
        "lift_line_caps",
        "aperture_chunk_mode",
        "aperture_chunk_size",
    ):
        assert hasattr(args, field), f"missing {field}"


def test_add_common_arguments_default_overrides() -> None:
    parser = _parser()
    add_common_arguments(
        parser,
        defaults={
            "scale_objective": 1.0,
            "demand_fail_cost": 250.0,
            "use_kirchhoff": False,
            "line_losses_mode": "adaptive",
            "aperture_chunk_size": 2,
        },
    )
    args = parser.parse_args([])
    assert args.scale_objective == 1.0
    assert args.demand_fail_cost == 250.0
    assert args.use_kirchhoff is False
    assert args.line_losses_mode == "adaptive"
    assert args.aperture_chunk_size == 2


def test_add_common_arguments_plexos_dialects() -> None:
    parser = _parser()
    add_common_arguments(
        parser,
        dialects={
            "use_single_bus": "store_true",
            "loss_thermal_cost": "plexos",
            "lift_line_caps": "plexos",
        },
    )
    args = parser.parse_args([])
    assert args.use_single_bus is False  # store_true default
    assert args.loss_thermal_cost is None
    from gtopt_shared.cli_flags import DEFAULT_LIFT_LINE_CAPS_PLEXOS

    assert args.lift_line_caps == DEFAULT_LIFT_LINE_CAPS_PLEXOS


def test_add_common_arguments_skip() -> None:
    """``skip=`` omits the named flags."""
    parser = _parser()
    add_common_arguments(parser, skip={"aperture_chunk_size", "lift_line_caps"})
    args = parser.parse_args([])
    assert hasattr(args, "scale_objective")
    assert not hasattr(args, "aperture_chunk_size")
    assert not hasattr(args, "lift_line_caps")
