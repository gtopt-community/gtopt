# -*- coding: utf-8 -*-

"""End-to-end: irrigation deliveries as a hard, unpriced requirement.

``plp_min_irrigation`` with lakes near their minimum and a third of the inflow,
from the start of each season.  The delivery is ``min(right, available
water)`` without a price, so every case must solve.
"""

from __future__ import annotations

import re
from pathlib import Path

import pandas as pd
import pytest

from plp2gtopt.tests.test_irrigation_e2e import (  # pylint: disable=unused-import
    _TOL,
    _gtopt_fixture,  # noqa: F401
    _Results,
    _solve,
)
from plp2gtopt.tests.test_irrigation_e2e import _convert as _convert_patched

pytestmark = pytest.mark.integration

#: initial volume in PLP units (1e9 m3): full case -> near the minimum
_LOW = {
    "ELTORO": ("3.0000000", "0.0200000"),
    "LMAULE": ("0.4000000", "0.1300000"),  # extraordinary reserve: 129
    "CIPRESES": ("0.1000000", "0.0000000"),
    "PEHUENCHE": ("0.2000000", "0.0500000"),
    "COLBUN": ("1.0000000", "0.3900000"),
}

#: CEN seepage of both lakes; without it the tables, and with them the hard
#: form, are not written.
_SEEPAGE = """\
# Archivo de Filtraciones de Embalses (plpfilemb.dat)
# Numero Embalses con filtraciones
2
# Nombre de embalse
'CIPRESES'
# Filtraciones medias
14.20
# Numero de Tramos
4
#Tramo    Vol[10e6 m3]  Pendiente    Constante
     1     0.0          0.000000      0.00000000
     2     4.716        1.337199     -6.30623048
     3     13.0         0.037851     10.58481
     4     98.0         0.074571      6.98653
# Nombre de la Central aguas abajo
'ARMERILLO'
# Nombre de embalse
'ELTORO'
# Filtraciones medias
30.80
# Numero de Tramos
3
#Tramo    Vol[10e6 m3]  Pendiente    Constante
     1     0.0          0.058532      0.0000000
     2     280.0        0.005520     14.843218
     3     2700.0       0.007149     10.444110
# Nombre de la Central aguas abajo
'RIEGZACO'
"""


def _dry(first: int):
    """Patch the PLP files; ``first`` = hydro month of the first stage."""

    def patch(src: Path) -> None:
        path = src / "plpcnfce.dat"
        text = path.read_text("latin-1")
        for name, (full, low) in _LOW.items():
            head, tail = text.split(f"'{name}'", 1)
            assert full in tail
            text = head + f"'{name}'" + tail.replace(full, low, 1)
        path.write_text(text, "latin-1")

        (src / "plpfilemb.dat").write_text(_SEEPAGE, "latin-1")

        path = src / "plpaflce.dat"
        flow = re.compile(r"^(\s+\d{3}\s+\d{3})\s+([\d.]+)\s+([\d.]+)\s*$")
        lines = []
        for line in path.read_text("latin-1").splitlines():
            if m := flow.match(line):
                low = [float(m[i]) / 3.0 for i in (2, 3)]
                line = f"{m[1]} {low[0]:8.2f} {low[1]:8.2f}"
            lines.append(line)
        # The basin of the Laja needs one inflow: a tributary at RIEGZACO.
        start = next(i for i, v in enumerate(lines) if v.startswith("'ELTORO'"))
        end = next(i for i, v in enumerate(lines) if v.startswith("'LMAULE'"))
        tributary = ["'RIEGZACO'", *lines[start + 1 : end]]
        count = next(i for i, v in enumerate(lines) if not v.startswith("#"))
        lines[count] = lines[count].replace("6", "7", 1)
        lines[start:start] = tributary
        path.write_text("\n".join(lines) + "\n", "latin-1")

        path = src / "plplajam.dat"
        text = path.read_text("latin-1")
        assert "'ABANICO'" in text
        path.write_text(text.replace("'ABANICO'", "'RIEGZACO'"), "latin-1")

        path = src / "plpeta.dat"
        stage = re.compile(r"^(\s+)(\d{3})(\s+)(\d{3})(\s+)(\d{3})(\s+F.*)$")
        lines = []
        for line in path.read_text("latin-1").splitlines():
            if m := stage.match(line):
                year, month = divmod(int(m[6]) + first - 2, 12)
                line = f"{m[1]}{year + 1:03d}{m[3]}{month + 1:03d}{m[5]}{m[6]}{m[7]}"
            lines.append(line)
        path.write_text("\n".join(lines) + "\n", "latin-1")

    return patch


def _solve_dry(gtopt, root: Path, first: int, *options: str) -> _Results:
    case = _convert_patched(
        root,
        "both",
        method="sddp",  # one phase per stage: the requirement follows the state
        patch=_dry(first),
        # a start in summer would owe a return of savings never made
        extra=(
            "--maule-savings-agreement",
            "off",
            "--irrigation-sign-form",
            "balance_cost",
            *options,
        ),
    )
    return _solve(gtopt, case)


@pytest.fixture(scope="module", name="dry", params=[1, 6, 9], ids=["apr", "sep", "dec"])
def _dry_fixture(gtopt, tmp_path_factory, request) -> _Results:
    root = tmp_path_factory.mktemp(f"irr_dry_{request.param}")
    return _solve_dry(gtopt, root, request.param)


def _rights(dry: _Results) -> dict[str, dict]:
    return {fr["name"]: fr for fr in dry.system["flow_right_array"]}


def test_low_lakes_are_feasible(dry):
    status = pd.read_csv(dry.root / "solution.csv")
    assert (status["status_name"] == "optimal").all(), status


def test_no_delivery_has_a_price(dry):
    """Only the two terms that order the Laja rights keep a cost, the
    Melado offtake, whose river this case does not have, and the 1 USD/hm3
    that breaks the ties of the Res. 105 delivery."""
    priced = {
        name: fr.get("uvalue", fr.get("fcost"))
        for name, fr in _rights(dry).items()
        if fr.get("uvalue") or fr.get("fcost")
    }
    priced.pop("deficit_Melado")
    assert priced.pop("maule_resolucion_105") == pytest.approx(0.0036)
    assert set(priced) <= {"laja_der_mixto", "laja_gasto_anticipado"}, priced


def test_delivery_is_never_below_the_requirement(dry):
    rights = _rights(dry)
    checked = {}
    for name in rights:
        # The 1947 curve is checked at Armerillo, not at an offtake.
        if not name.endswith("_exigible") or name == "maule_convenio_exigible":
            continue
        base = name.removesuffix("_exigible")
        delivered = "maule_resolucion_105" if base == "maule_res105" else base
        required = dry.flow_right(name)
        assert (dry.flow_right(delivered) >= required - _TOL).all(), name
        checked[base] = required.max()
    assert "maule_res105" in checked
    assert len(checked) > 3
    # dry, not empty: something is still required
    assert checked["maule_res105"] > 1.0


def test_the_shortage_is_physical(dry):
    """The requirement is below the right in some stage, never above it."""
    curve = _rights(dry)["maule_resolucion_105"]["fmax"]
    right = pd.Series([row[0] for row in curve], index=dry.stages)
    required = dry.flow_right("maule_res105_exigible").unstack("scenario")
    assert (required.le(right + _TOL, axis=0)).all().all()
    assert (required.lt(right - 1.0, axis=0)).any().any()


def test_price_of_the_undelivered_flow(gtopt, tmp_path):
    """maule_undelivered = data: a price on top of the hard delivery."""
    run = _solve_dry(
        gtopt, tmp_path, 9, "--irrigation-option", "maule_undelivered=data"
    )
    test_low_lakes_are_feasible(run)
    assert _rights(run)["maule_resolucion_105"]["fcost"] > 0.0
    delivered = run.flow_right("maule_resolucion_105")
    required = run.flow_right("maule_res105_exigible")
    assert (delivered >= required - _TOL).all()
