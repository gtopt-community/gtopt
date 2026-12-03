# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The fixed O&M formula of the docs vs ``evaluate.fixed_om``.

``docs/methods/private-investor-evaluation.md`` §1.2 ("Fixed O&M in the
LP") states the yearly fixed O&M line

    F = 0                          fom_in_case = true
    F = f ΔP  (battery f_E ΔE + f_P ΔP)   "auto" and the case sets f
    F = φ I                        otherwise

with the case fields and the default φ listed in the text.  These tests
read the field list and φ from the doc and evaluate that formula
independently against the implementation, so text and code cannot drift
apart again.
"""

from __future__ import annotations

import re
from pathlib import Path
from typing import Any

import pytest

from gtopt_private_eval.case_data import ProjectData, battery_power_elem
from gtopt_private_eval.defaults import DEFAULTS
from gtopt_private_eval.evaluate import CASE_FOM_FIELDS, fixed_om
from gtopt_private_eval.markets import EvalContext
from gtopt_private_eval.params import Params, deep_merge

_DOC = (
    Path(__file__).resolve().parents[3]
    / "docs"
    / "methods"
    / "private-investor-evaluation.md"
)


def _fom_paragraph() -> str:
    text = _DOC.read_text(encoding="utf-8")
    start = text.index("**Fixed O&M in the LP.**")
    end = text.index("### 1.3", start)
    return re.sub(r"\s+", " ", text[start:end])


def _doc_fields() -> list[str]:
    para = _fom_paragraph()
    m = re.search(r"the first of the case fields (.*?) present on the element", para)
    assert m, "§1.2 no longer lists the case fixed O&M fields"
    return re.findall(r"`([a-z_]+)`", m.group(1))


def _doc_pct() -> float:
    m = re.search(r"`fom_pct_capex` \(([\d.]+) % by default", _fom_paragraph())
    assert m, "§1.2 no longer states the default fom_pct_capex"
    return float(m.group(1)) / 100.0


def _documented(
    mode: Any,
    proj: ProjectData,
    capex: float,
    pct: float,
    fields: list[str],
) -> float:
    """§1.2 formula, written from the doc (not from the code)."""

    def f(elem: dict[str, Any]) -> float | None:
        for name in fields:
            if name in elem:
                return float(elem[name])
        return None

    if mode is True:
        return 0.0
    f_e, f_p = f(proj.elem), f(proj.power_elem)
    if mode == "auto" and (f_e is not None or f_p is not None):
        if proj.kind == "Battery":
            return (f_e or 0.0) * proj.new_mwh + (f_p or 0.0) * proj.new_mw
        return (f_e or 0.0) * proj.new_mw
    return pct * capex


def _ctx(proj: ProjectData, **finance: Any) -> EvalContext:
    params = Params(deep_merge(DEFAULTS, {"finance": finance}))
    ctx = EvalContext(sysd=None, params=params)  # type: ignore[arg-type]
    ctx.tech[proj.name] = "no_such_tech"  # finance default φ
    return ctx


def test_doc_lists_the_code_fields_and_default() -> None:
    assert _doc_fields() == list(CASE_FOM_FIELDS)
    assert _doc_pct() == pytest.approx(DEFAULTS["finance"]["fom_pct_capex"])
    para = _fom_paragraph()
    for key in ("fom_in_case", "case_fom_fields", "power_fixed_om_cost"):
        assert key in para
    assert '"fom_in_case": "auto"' in Path(__file__).resolve().parents[1].joinpath(
        "defaults.py"
    ).read_text(encoding="utf-8")


_GEN_ELEMS = [{}, {"fixed_om_cost": 12_000.0}, {"annual_fom": 7_500.0}]
_BAT_CASES = [
    ({}, {}),
    ({"fixed_om_cost": 900.0}, {}),
    ({}, {"fixed_om_cost": 11_000.0}),
    ({"fom_cost": 900.0}, {"annual_fixed_om": 11_000.0}),
]


@pytest.mark.parametrize("mode", ["auto", True, False])
@pytest.mark.parametrize("elem", _GEN_ELEMS)
def test_generator_matches_doc(mode: Any, elem: dict[str, Any]) -> None:
    proj = ProjectData(
        kind="Generator",
        name="g",
        uid=1,
        bus=1,
        new_mw=50.0,
        installed_mw=50.0,
        elem=dict(elem),
    )
    capex = 40e6
    ctx = _ctx(proj, fom_in_case=mode)
    want = _documented(mode, proj, capex, _doc_pct(), _doc_fields())
    assert fixed_om(ctx, proj, capex) == pytest.approx(want)


@pytest.mark.parametrize("mode", ["auto", True, False])
@pytest.mark.parametrize(("elem", "power"), _BAT_CASES)
def test_battery_matches_doc(
    mode: Any, elem: dict[str, Any], power: dict[str, Any]
) -> None:
    proj = ProjectData(
        kind="Battery",
        name="b",
        uid=1,
        bus=1,
        new_mw=20.0,
        installed_mw=20.0,
        new_mwh=80.0,
        elem=dict(elem),
        power_elem=dict(power),
    )
    capex = 30e6
    ctx = _ctx(proj, fom_in_case=mode)
    want = _documented(mode, proj, capex, _doc_pct(), _doc_fields())
    assert fixed_om(ctx, proj, capex) == pytest.approx(want)


def test_project_pct_override_matches_doc() -> None:
    """φ is looked up project → technology → finance."""
    proj = ProjectData(
        kind="Generator", name="g", uid=1, bus=1, new_mw=10.0, installed_mw=10.0
    )
    params = Params(deep_merge(DEFAULTS, {"projects": {"g": {"fom_pct_capex": 0.035}}}))
    ctx = EvalContext(sysd=None, params=params)  # type: ignore[arg-type]
    ctx.tech["g"] = "no_such_tech"
    assert fixed_om(ctx, proj, 1e6) == pytest.approx(0.035 * 1e6)


def test_battery_power_fixed_om_cost_reaches_the_converter() -> None:
    """``power_fixed_om_cost`` is the f_P of the doc (gtopt forwards it)."""
    bat = {"name": "b", "power_fixed_om_cost": 11_000.0, "wacc": 0.09}
    power = battery_power_elem(bat, {})
    assert power["fixed_om_cost"] == 11_000.0
    assert power["wacc"] == 0.09
    # the converter's own value wins
    power = battery_power_elem(bat, {"fixed_om_cost": 5_000.0})
    assert power["fixed_om_cost"] == 5_000.0
    assert "fixed_om_cost" not in battery_power_elem({"name": "b"}, {})
