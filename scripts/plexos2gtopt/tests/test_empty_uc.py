# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""User constraints with no element terms are not written.

gtopt rejects constant-only constraints (``0 <= 0``: "constraint has no
element terms"), so the converter drops them, warns per row and reports a
row that is infeasible as a constant as an error.
"""

from __future__ import annotations

import dataclasses
import json
import logging
from pathlib import Path
from typing import Any

import pytest

from plexos2gtopt import plexos2gtopt as p2g
from plexos2gtopt._empty_uc import (
    empty_cause,
    constant_feasible,
    constant_operands,
    constant_value,
    drop_empty_user_constraints,
)
from plexos2gtopt.entities import UserConstraintSpec, UserConstraintStats
from plexos2gtopt.main import make_parser
from plexos2gtopt.plexos2gtopt import convert_plexos_bundle

_BUNDLE = Path(__file__).resolve().parent / "fixtures" / "native_reserve"

_TERM = 'generator("G1").generation'


# --------------------------------------------------------------------------
# constant detection
# --------------------------------------------------------------------------


@pytest.mark.parametrize(
    ("text", "value"),
    [
        ("0", 0.0),
        (" -2.5 ", -2.5),
        ("1000/24", 1000.0 / 24.0),
        ("-(3 * 2) + 1", -5.0),
        ("+4", 4.0),
        ("1e3", 1000.0),
    ],
)
def test_constant_value_numeric(text: str, value: float) -> None:
    assert constant_value(text) == pytest.approx(value)


@pytest.mark.parametrize(
    "text",
    [_TERM, "penalty_x", "2 ** 3", "1/0", "", "1e400 * 10", "'a'", "True"],
)
def test_constant_value_rejects_non_constants(text: str) -> None:
    assert constant_value(text) is None


def test_constant_operands() -> None:
    assert constant_operands("0 <= 0") == ([0.0, 0.0], ["<="])
    assert constant_operands("1 <= 2 <= 3") == ([1.0, 2.0, 3.0], ["<=", "<="])
    assert constant_operands("0 == 0") == ([0.0, 0.0], ["=="])
    assert constant_operands(f"{_TERM} <= 5") is None
    assert constant_operands(f"0 <= {_TERM} <= 5") is None
    assert constant_operands("0") is None  # no relation at all


@pytest.mark.parametrize(
    ("values", "ops", "profile", "ok"),
    [
        ([0.0, 0.0], ["<="], (), True),
        ([0.0, 0.0], [">="], (), True),
        ([0.0, 0.0], ["="], (), True),
        ([0.0, 5.0], [">="], (), False),
        ([0.0, -1.0], ["<="], (), False),
        ([0.0, 1e-12], ["="], (), True),  # within tolerance
        ([0.0, 0.0], ["<="], (1.0, 2.0), True),
        ([0.0, 0.0], ["<="], (1.0, -2.0), False),  # one block infeasible
        ([0.0, 3.0, 2.0], ["<=", "<="], (), False),
    ],
)
def test_constant_feasible(
    values: list[float], ops: list[str], profile: tuple[float, ...], ok: bool
) -> None:
    assert constant_feasible(values, ops, profile) is ok


# --------------------------------------------------------------------------
# drop_empty_user_constraints
# --------------------------------------------------------------------------


def _specs() -> list[UserConstraintSpec]:
    return [
        UserConstraintSpec(name="REAL", expression=f"{_TERM} <= 5"),
        UserConstraintSpec(name="STUB", expression="0 <= 0", active=False),
        UserConstraintSpec(name="Gas_MaxOpDay0_X", expression="0 <= 0"),
        UserConstraintSpec(name="BAD", expression="0 >= 5"),
        UserConstraintSpec(
            name="BAD_PROFILE", expression="0 <= 0", rhs_profile=(1.0, -3.0)
        ),
        UserConstraintSpec(name="BAD_INACTIVE", expression="0 >= 5", active=False),
    ]


def test_empty_lhs_dropped_and_logged(caplog: pytest.LogCaptureFixture) -> None:
    with caplog.at_level(logging.WARNING, logger="plexos2gtopt._empty_uc"):
        kept, dropped = drop_empty_user_constraints(_specs())
    assert [uc.name for uc in kept] == ["REAL"]
    by_name = {d.name: d for d in dropped}
    assert set(by_name) == {
        "STUB",
        "Gas_MaxOpDay0_X",
        "BAD",
        "BAD_PROFILE",
        "BAD_INACTIVE",
    }
    assert "inactive" in by_name["STUB"].reason
    assert "no element terms" in by_name["Gas_MaxOpDay0_X"].reason
    assert not by_name["STUB"].infeasible
    assert not by_name["Gas_MaxOpDay0_X"].infeasible
    # one warning per feasible dropped row, naming it
    warned = [r.getMessage() for r in caplog.records if r.levelno == logging.WARNING]
    assert any("STUB" in m for m in warned)
    assert any("Gas_MaxOpDay0_X" in m for m in warned)
    assert any("dropped 5 user constraint(s)" in m for m in warned)


def test_constant_infeasible_reported_not_silent(
    caplog: pytest.LogCaptureFixture,
) -> None:
    with caplog.at_level(logging.WARNING, logger="plexos2gtopt._empty_uc"):
        _kept, dropped = drop_empty_user_constraints(_specs())
    infeasible = {d.name for d in dropped if d.infeasible}
    assert infeasible == {"BAD", "BAD_PROFILE", "BAD_INACTIVE"}
    errors = [r.getMessage() for r in caplog.records if r.levelno == logging.ERROR]
    assert len(errors) == 3
    assert any("BAD " in m and "INFEASIBLE as written" in m for m in errors)
    assert any("per-block RHS" in m for m in errors)
    assert any("was inactive" in m for m in errors)
    # the limits are not flipped: the dropped record keeps the expression
    assert {d.expression for d in dropped if d.name == "BAD"} == {"0 >= 5"}


def test_nothing_to_drop_is_silent(caplog: pytest.LogCaptureFixture) -> None:
    specs = [UserConstraintSpec(name="REAL", expression=f"{_TERM} <= 5")]
    with caplog.at_level(logging.WARNING, logger="plexos2gtopt._empty_uc"):
        kept, dropped = drop_empty_user_constraints(specs)
    assert kept == tuple(specs)
    assert not dropped
    assert not caplog.records


# --------------------------------------------------------------------------
# pipeline helpers + CLI flag
# --------------------------------------------------------------------------


@dataclasses.dataclass(frozen=True)
class _FakeCase:
    user_constraints: tuple[UserConstraintSpec, ...]
    uc_stats: UserConstraintStats | None = None


def test_drop_helpers_on_case() -> None:
    case: Any = _FakeCase(user_constraints=tuple(_specs()))
    same, none = p2g._drop_empty_ucs(case, enabled=False)
    assert same is case and not none
    kept, drops = p2g._drop_empty_ucs(case, enabled=True)
    assert [uc.name for uc in kept.user_constraints] == ["REAL"]
    assert len(drops) == 5
    clean: Any = _FakeCase(user_constraints=kept.user_constraints)
    assert p2g._drop_empty_ucs(clean, enabled=True) == (clean, [])
    assert p2g._with_empty_uc_count(case, 0) is case
    counted = p2g._with_empty_uc_count(case, 5)
    assert counted.uc_stats.empty_uc_dropped == 5
    recount = p2g._with_empty_uc_count(
        _FakeCase((), UserConstraintStats(raw_plexos_constraints=9)), 2
    )
    assert recount.uc_stats.raw_plexos_constraints == 9
    assert recount.uc_stats.empty_uc_dropped == 2


def test_cli_flag_default_on() -> None:
    parser = make_parser()
    assert parser.parse_args(["-i", "x"]).plexos_drop_empty_uc is True
    args = parser.parse_args(["-i", "x", "--no-plexos-drop-empty-uc"])
    assert args.plexos_drop_empty_uc is False


# --------------------------------------------------------------------------
# end to end: a real conversion with injected constant stubs
# --------------------------------------------------------------------------


def _convert_with_stubs(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, **opts: Any
) -> tuple[dict[str, Any], Path, Path]:
    real_extract = p2g.extract_case

    def _extract(*args: Any, **kwargs: Any) -> Any:
        case = real_extract(*args, **kwargs)
        stubs = (
            UserConstraintSpec(name="STUB_NOLIMIT", expression="0 <= 0", active=False),
            UserConstraintSpec(name="Gas_MaxOpDay0_Empty", expression="0 <= 0"),
            UserConstraintSpec(name="INFEASIBLE_CONST", expression="0 >= 5"),
        )
        return dataclasses.replace(
            case, user_constraints=(*case.user_constraints, *stubs)
        )

    monkeypatch.setattr(p2g, "extract_case", _extract)
    out_dir = tmp_path / "out"
    out_file = out_dir / "native_reserve.json"
    options: dict[str, Any] = {
        "input_bundle": _BUNDLE,
        "output_dir": out_dir,
        "output_file": out_file,
        "horizon_mode": "hourly",
        "horizon_days": 1,
        "lp_relax": True,
        "run_check": False,
    }
    options.update(opts)
    convert_plexos_bundle(options)
    return json.loads(out_file.read_text()), out_dir, out_file


def _emitted_text(planning: dict[str, Any], out_dir: Path) -> str:
    inline = json.dumps(planning["system"].get("user_constraint_array", []))
    pampl = "\n".join(p.read_text() for p in sorted(out_dir.glob("uc_*.pampl")))
    return inline + "\n" + pampl


def test_e2e_constant_stubs_not_written(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
    caplog: pytest.LogCaptureFixture,
) -> None:
    with caplog.at_level(logging.WARNING):
        planning, out_dir, out_file = _convert_with_stubs(tmp_path, monkeypatch)
    text = _emitted_text(planning, out_dir)
    for name in ("STUB_NOLIMIT", "Gas_MaxOpDay0_Empty", "INFEASIBLE_CONST"):
        assert name not in text
    # no constant-only row of any origin reaches gtopt
    for uc in planning["system"].get("user_constraint_array", []):
        assert constant_operands(uc["expression"]) is None, uc["name"]
    prov = json.loads(out_file.with_suffix(".provenance.json").read_text())
    dropped = {d["name"]: d for d in prov["dropped_empty_user_constraints"]}
    assert {"STUB_NOLIMIT", "Gas_MaxOpDay0_Empty", "INFEASIBLE_CONST"} <= set(dropped)
    assert dropped["INFEASIBLE_CONST"]["infeasible"] is True
    assert dropped["STUB_NOLIMIT"]["infeasible"] is False
    errors = [r.getMessage() for r in caplog.records if r.levelno == logging.ERROR]
    assert any("INFEASIBLE_CONST" in m for m in errors)


def test_e2e_option_off_keeps_old_emission(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    planning, out_dir, out_file = _convert_with_stubs(
        tmp_path, monkeypatch, plexos_drop_empty_uc=False
    )
    text = _emitted_text(planning, out_dir)
    assert "STUB_NOLIMIT" in text
    assert "Gas_MaxOpDay0_Empty" in text
    prov = json.loads(out_file.with_suffix(".provenance.json").read_text())
    assert prov["dropped_empty_user_constraints"] == []


@pytest.mark.parametrize(
    ("description", "active", "cause"),
    [
        (
            "pure-line-flow constraint with RHS=1e+05 ≥ 10000 sentinel",
            False,
            "no-limit sentinel",
        ),
        (
            "x — active=False (excluded from PLEXOS ST schedule / contingency row)",
            False,
            "ST schedule",
        ),
        (
            "x — 2 subsumed by gtopt's element model (offline gens)",
            None,
            "every member filtered out",
        ),
        (
            "x subsumed by gtopt's element model — excluded from PLEXOS ST schedule",
            False,
            "ST schedule (inactive scenario / date window); every member",
        ),
        ("", False, "inactive stub with no element terms"),
        ("", None, "every LHS term was filtered out"),
    ],
)
def test_empty_cause_names_the_real_reason(
    description: str, active: bool | None, cause: str, caplog: pytest.LogCaptureFixture
) -> None:
    uc = UserConstraintSpec(
        name="SD_x", expression="0 <= 0", active=active, description=description
    )
    assert cause in empty_cause(uc)
    with caplog.at_level(logging.WARNING):
        _kept, dropped = drop_empty_user_constraints([uc])
    assert cause in dropped[0].reason
    assert cause in caplog.text
