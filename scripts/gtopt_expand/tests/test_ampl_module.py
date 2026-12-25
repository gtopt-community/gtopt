# -*- coding: utf-8 -*-

"""PAMPL ``module`` lines of the rendered agreement files.

Under ``irrigation_sign_form = balance_cost`` the Laja / Maule ``.pampl``
files declare their module first (``module conv_laja;`` /
``module conv_maule;``), so run-time options are named
``ampl.<module>.<param>``.  ``legacy`` output stays byte-identical (no
module line).  The rendered text passes ``gtopt_check_pampl`` with no
critical finding.
"""

from __future__ import annotations

from pathlib import Path
from typing import Any

import pytest

from gtopt_check_pampl._checks import Severity, run_all_checks
from gtopt_expand.laja_agreement import LajaAgreement
from gtopt_expand.maule_agreement import MauleAgreement
from gtopt_expand.tests.test_irrigation_model import _LajaStages, _laja_cfg
from gtopt_expand.tests.test_maule_plp_fidelity import _cfg as _maule_cfg
from gtopt_expand.tests.test_maule_plp_fidelity import _stages


def _render(kind: str, tmp_path: Path, **overrides: Any) -> str:
    agreement: Any
    if kind == "laja":
        agreement = LajaAgreement(_laja_cfg(**overrides), stage_parser=_LajaStages())
    else:
        if kind == "machicura":
            overrides["machicura_model"] = "embalse"
        agreement = MauleAgreement(
            _maule_cfg(**overrides), stage_parser=_stages([10, 11])
        )
    name = agreement.generate_pampl(tmp_path)
    return (tmp_path / name).read_text(encoding="utf-8")


def _statements(text: str) -> list[str]:
    return [
        line.strip()
        for line in text.splitlines()
        if line.strip() and not line.strip().startswith("#")
    ]


_MODULES = {"laja": "conv_laja", "maule": "conv_maule", "machicura": "conv_maule"}


@pytest.mark.parametrize("kind", sorted(_MODULES))
def test_balance_cost_declares_the_module_first(kind: str, tmp_path: Path) -> None:
    text = _render(kind, tmp_path, irrigation_sign_form="balance_cost")
    statements = _statements(text)
    assert statements[0] == f"module {_MODULES[kind]};"
    assert sum(s.startswith("module ") for s in statements) == 1
    critical = [
        f.message for f in run_all_checks(text) if f.severity == Severity.CRITICAL
    ]
    assert not critical


@pytest.mark.parametrize("kind", sorted(_MODULES))
def test_legacy_has_no_module_line(kind: str, tmp_path: Path) -> None:
    legacy = _render(kind, tmp_path / "a", irrigation_sign_form="legacy")
    default = _render(kind, tmp_path / "b")
    assert legacy == default
    assert not any(s.startswith("module ") for s in _statements(legacy))


@pytest.mark.parametrize("kind", sorted(_MODULES))
def test_module_line_is_the_only_difference_in_the_header(
    kind: str, tmp_path: Path
) -> None:
    """The block adds the module and its comment, and moves nothing else."""
    text = _render(kind, tmp_path, irrigation_sign_form="balance_cost")
    head, _, _ = text.partition(f"module {_MODULES[kind]};")
    assert "constraint " not in head
    assert "\nparam " not in head
