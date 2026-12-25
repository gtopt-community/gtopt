# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--line-losses-pwl`` and the cen source profile's loss defaults.

Design choice: CEN PCP bundles convert with ``line_losses_mode =
tangent_signed_flow`` and ``line_losses_pwl = centered`` (secants lowered
by c*w^2/8).  Unit tier: argparse, profile resolution, the model_options
gate and the provenance / log record.
"""

from __future__ import annotations

import argparse
import logging
from pathlib import Path

import pytest

from gtopt_shared.cli_flags import (
    LINE_LOSSES_PWL_CHOICES,
    add_line_losses_pwl_argument,
    apply_legacy_profile,
)
from plexos2gtopt import _source_profile as sp
from plexos2gtopt._loss_method import (
    effective_line_losses_pwl,
    effective_secant_nodes,
    log_loss_model,
    loss_model_record,
    plexos_loss_model,
)
from plexos2gtopt.entities import BundleSpec
from plexos2gtopt.gtopt_writer import build_options
from plexos2gtopt.main import (
    PLEXOS_LEGACY_PROFILES,
    _note_unused_line_losses_pwl,
    make_parser,
)

_TSF = "tangent_signed_flow"


def _cen_dir(tmp_path: Path) -> Path:
    bundle = tmp_path / "bundle"
    bundle.mkdir()
    (bundle / "DBSEN_PRGDIARIO.xml").write_text("<x/>")
    return bundle


def _resolve(tmp_path: Path, extra: list[str]) -> argparse.Namespace:
    bundle = _cen_dir(tmp_path)
    argv = [str(bundle), *extra]
    args = make_parser().parse_args(argv)
    sp.resolve_source_profile(args, bundle, argv=argv)
    return args


# ---------------------------------------------------------------------------
# argparse
# ---------------------------------------------------------------------------


def test_choices_mirror_the_cpp_enum() -> None:
    assert LINE_LOSSES_PWL_CHOICES == ("tangent", "secant", "centered", "mean_value")


def test_plexos_default_is_p2l() -> None:
    args = make_parser().parse_args(["x"])
    assert args.line_losses_pwl == "mean_value"
    assert args.line_losses_secant_nodes is None  # follows the shape
    assert effective_secant_nodes(_TSF, args.line_losses_pwl) == "quadratic"


@pytest.mark.parametrize(
    ("mode", "pwl", "nodes", "want"),
    [
        (_TSF, "mean_value", None, "quadratic"),
        (None, "mean_value", None, "quadratic"),
        (_TSF, "mean_value", "uniform", "uniform"),
        (_TSF, "centered", None, None),
        (_TSF, "centered", "quadratic", "quadratic"),
        (_TSF, "tangent", "quadratic", None),
        (_TSF, None, "quadratic", None),
        ("piecewise", "mean_value", "quadratic", None),
    ],
)
def test_effective_secant_nodes(
    mode: str | None, pwl: str | None, nodes: str | None, want: str | None
) -> None:
    assert effective_secant_nodes(mode, pwl, nodes) == want


@pytest.mark.parametrize("value", LINE_LOSSES_PWL_CHOICES)
def test_plexos_accepts_each_choice(value: str) -> None:
    args = make_parser().parse_args(["x", "--line-losses-pwl", value])
    assert args.line_losses_pwl == value


def test_plexos_rejects_unknown_choice() -> None:
    with pytest.raises(SystemExit):
        make_parser().parse_args(["x", "--line-losses-pwl", "midpoint"])


def test_shared_helper_default_and_help() -> None:
    parser = argparse.ArgumentParser()
    add_line_losses_pwl_argument(parser, default="secant")
    assert parser.parse_args([]).line_losses_pwl == "secant"
    assert "(default: secant)" in parser.format_help()
    bare = argparse.ArgumentParser()
    add_line_losses_pwl_argument(bare)
    assert bare.parse_args([]).line_losses_pwl is None
    assert "gtopt picks 'tangent'" in " ".join(bare.format_help().split())


# ---------------------------------------------------------------------------
# source profile
# ---------------------------------------------------------------------------


def test_cen_profile_sets_tsf_and_p2l(tmp_path: Path) -> None:
    args = _resolve(tmp_path, [])
    assert args.line_losses_mode == _TSF
    assert args.line_losses_pwl == "mean_value"
    applied = args.source_profile_resolution.applied
    assert f"line_losses_mode={_TSF}" in applied
    assert "line_losses_pwl=mean_value" in applied


def test_profile_toggles_are_documented_in_help() -> None:
    text = " ".join(make_parser().format_help().split())
    assert "--line-losses-pwl mean_value" in text
    assert f"--line-losses-mode {_TSF}" in text


@pytest.mark.parametrize("value", ["tangent", "secant"])
def test_typed_pwl_wins(tmp_path: Path, value: str) -> None:
    args = _resolve(tmp_path, ["--line-losses-pwl", value])
    assert args.line_losses_pwl == value
    assert args.line_losses_mode == _TSF
    assert "line_losses_pwl" in args.source_profile_resolution.kept


def test_typed_pwl_equals_form_wins(tmp_path: Path) -> None:
    args = _resolve(tmp_path, ["--line-losses-pwl=secant"])
    assert args.line_losses_pwl == "secant"


def test_typed_piecewise_restores_the_old_mode(tmp_path: Path) -> None:
    args = _resolve(tmp_path, ["--line-losses-mode", "piecewise"])
    assert args.line_losses_mode == "piecewise"
    # the toggle still applies, but nothing reads it under piecewise
    assert args.line_losses_pwl == "mean_value"
    assert effective_line_losses_pwl(args.line_losses_mode, "mean_value") is None


def test_profile_none_keeps_p2l(tmp_path: Path) -> None:
    args = _resolve(tmp_path, ["--source-profile", "none"])
    assert args.line_losses_pwl == "mean_value"
    assert args.line_losses_mode == _TSF  # the generic converter default


def test_legacy_profile_restores_tangent(tmp_path: Path) -> None:
    bundle = _cen_dir(tmp_path)
    argv = [str(bundle), "--legacy-profile", "cen"]
    args = make_parser().parse_args(argv)
    apply_legacy_profile(
        args, PLEXOS_LEGACY_PROFILES, alias_dest=None, alias_flag=None, argv=argv
    )
    sp.resolve_source_profile(args, bundle, argv=argv)
    assert args.line_losses_pwl == "tangent"


# ---------------------------------------------------------------------------
# model_options gate
# ---------------------------------------------------------------------------


@pytest.mark.parametrize(
    ("mode", "pwl", "expected"),
    [
        (_TSF, "centered", "centered"),
        (None, "secant", "secant"),  # converter's per-line default is tsf
        (_TSF, None, None),
        ("piecewise", "centered", None),
        ("bidirectional", "tangent", None),
    ],
)
def test_effective_pwl(mode: str | None, pwl: str | None, expected: str | None) -> None:
    assert effective_line_losses_pwl(mode, pwl) == expected


def test_build_options_writes_pwl_only_under_tsf() -> None:
    bundle = BundleSpec()
    on = build_options(bundle, line_losses_mode=_TSF, line_losses_pwl="centered")
    assert on["model_options"]["line_losses_pwl"] == "centered"
    off = build_options(
        bundle, line_losses_mode="piecewise", line_losses_pwl="centered"
    )
    assert "line_losses_pwl" not in off["model_options"]
    unset = build_options(bundle, line_losses_mode=_TSF)
    assert "line_losses_pwl" not in unset["model_options"]


# ---------------------------------------------------------------------------
# provenance record and log line
# ---------------------------------------------------------------------------


def test_record_and_log_name_the_pwl(caplog: pytest.LogCaptureFixture) -> None:
    model = plexos_loss_model({"Losses Enabled": -1.0, "Loss Method": 5.0})
    rec = loss_model_record(model, _TSF, "centered")
    assert rec["gtopt_line_losses_pwl"] == "centered"
    assert loss_model_record(None, _TSF, "centered")["gtopt_line_losses_pwl"] == (
        "centered"
    )
    assert (
        loss_model_record(model, "piecewise", "centered")["gtopt_line_losses_pwl"]
        is None
    )
    with caplog.at_level(logging.INFO):
        log_loss_model(model, _TSF, "centered")
        log_loss_model(model, _TSF, None)
        log_loss_model(None, _TSF, "secant")
    text = caplog.text
    assert f"{_TSF} (line_losses_pwl centered)" in text
    assert "line_losses_pwl unset: gtopt default tangent" in text
    assert "no Transmission object in the bundle; gtopt line_losses_mode" in text
    assert "line_losses_pwl secant" in text


def test_unused_pwl_is_logged(caplog: pytest.LogCaptureFixture) -> None:
    args = argparse.Namespace(line_losses_pwl="centered", line_losses_mode="piecewise")
    with caplog.at_level(logging.INFO):
        _note_unused_line_losses_pwl(args)
    assert "line_losses_pwl centered not written" in caplog.text
    caplog.clear()
    with caplog.at_level(logging.INFO):
        _note_unused_line_losses_pwl(
            argparse.Namespace(line_losses_pwl="centered", line_losses_mode=_TSF)
        )
    assert "not written" not in caplog.text
