"""Maintenance and outage derating of PSR SDDP plants (never both rates).

SDDP User Manual §5.1.3 k–l / §5.3 (hydro) and §7.1.1 d–e (thermal): in a
year the ``pm*`` maintenance schedule covers (with ``USA CRON.
MANTENIMIENTO = 1``) the capacity is ``Pot × schedule × (1 − ICP)``; a
period the schedule does not cover (blank, or a year without data) uses
``Pot × (1 − IH)`` — operators export a rolling 12-month / 52-week
window, so the blanks around it are "not known", not "no maintenance".
ICP (thermal ``Teif``) and IH are never applied together, and a year
without schedule data never borrows an earlier year's schedule.

Fixture stages: March and April 2030 (monthly, 2 blocks).
"""

from __future__ import annotations

import shutil
from pathlib import Path

import pytest

from sddp2gtopt.sddp_case import _availability, load_sddp_block_case
from sddp2gtopt.sddp_dat_parsers import (
    MonthlyFile,
    MonthlyTable,
    parse_sddp_control,
)

CASE = Path(__file__).parent / "data" / "sddp_block_case"
ZERO_RATES = "      0.      0."


def _copy(tmp_path: Path) -> Path:
    dst = tmp_path / "case"
    shutil.copytree(CASE, dst)
    return dst


def _set_rates(path: Path, code: int, icp: float, ih: float) -> None:
    """Set the ICP/IH (thermal Teif/Ih) pair of one fixed-width record.

    The rates are the last ``0. 0.`` pair of a fixture record (thermal:
    followed by CVaria).
    """
    lines = path.read_text(encoding="latin-1").splitlines()
    for i, ln in enumerate(lines):
        if ln.lstrip().startswith(str(code)):
            assert ZERO_RATES in ln
            head, _, tail = ln.rpartition(ZERO_RATES)  # the last pair
            lines[i] = f"{head}{icp:8.2f}{ih:8.2f}{tail}"
    path.write_text("\n".join(lines) + "\n", encoding="latin-1")


def _schedule(
    path: Path, code: int, name: str, rows: dict[int, list[float | None]]
) -> None:
    """``pm*`` maintenance file: absolute available MW per month."""
    hdr = "A~NO" + "".join(f" {str(p).rjust(7, '.')}" for p in range(1, 13))
    out = [
        "Tipo Info. :    2  (1=Reduc;2=Absoluto)",
        "Unidades   :    3  (1=No.Unid;2=%;3=MW)",
        f"**** Planta: {code:4d} {name}",
        hdr,
    ]
    for year, vals in rows.items():
        out.append(
            f"{year}" + "".join(f"{v:8.1f}" if v is not None else " " * 8 for v in vals)
        )
    path.write_text("\n".join(out) + "\n", encoding="latin-1")


def _cron(case: Path, flag: int) -> None:
    path = case / "sddp.dat"
    path.write_text(
        path.read_text(encoding="latin-1")
        + f"USA CRON. MANTENIMIENTO      {flag}  0=USA IP;  1=USA CRONOG;\n",
        encoding="latin-1",
    )


def _month(vals: dict[int, float]) -> list[float | None]:
    return [vals.get(m) for m in range(1, 13)]


def _thermals(case: Path) -> dict[int, list[list[float]]]:
    return {t.code: t.pmax for t in load_sddp_block_case(case).thermals}


def _hydros(case: Path) -> dict[int, list[list[float]]]:
    return {h.code: h.pmax for h in load_sddp_block_case(case).hydros}


def test_scheduled_period_icp_only_blank_period_ih_only(tmp_path: Path) -> None:
    case = _copy(tmp_path)
    _set_rates(case / "ctermitt.dat", 9001, 10.0, 20.0)
    # March 60 MW available, April blank (outside the schedule window).
    _schedule(case / "pmtrmett.dat", 9001, "TERMO_A", {2030: _month({3: 60.0})})
    th = _thermals(case)
    assert th[9001][0] == pytest.approx([60.0 * 0.9] * 2)  # 54 MW, not 43.2
    assert th[9001][1] == pytest.approx([100.0 * 0.8] * 2)  # blank → IH


def test_no_schedule_uses_ih_only(tmp_path: Path) -> None:
    case = _copy(tmp_path)
    _set_rates(case / "ctermitt.dat", 9001, 10.0, 20.0)
    th = _thermals(case)
    assert th[9001] == [pytest.approx([80.0] * 2)] * 2  # 100 × (1 − 0.20)


def test_year_without_schedule_does_not_borrow(tmp_path: Path) -> None:
    case = _copy(tmp_path)
    _set_rates(case / "ctermitt.dat", 9001, 10.0, 20.0)
    # Only 2029 is scheduled: 2030 falls back to IH, not to 2029's 30 MW.
    _schedule(
        case / "pmtrmett.dat",
        9001,
        "TERMO_A",
        {2029: _month(dict.fromkeys(range(1, 13), 30.0)), 2030: [None] * 12},
    )
    th = _thermals(case)
    assert th[9001] == [pytest.approx([80.0] * 2)] * 2


def test_flag_zero_ignores_schedule(tmp_path: Path) -> None:
    case = _copy(tmp_path)
    _set_rates(case / "ctermitt.dat", 9001, 10.0, 20.0)
    _schedule(case / "pmtrmett.dat", 9001, "TERMO_A", {2030: _month({3: 60.0})})
    _cron(case, 0)
    assert parse_sddp_control(case / "sddp.dat").use_maintenance_schedule is False
    assert _thermals(case)[9001] == [pytest.approx([80.0] * 2)] * 2


def test_flag_default_and_one(tmp_path: Path) -> None:
    assert parse_sddp_control(CASE / "sddp.dat").use_maintenance_schedule is True
    case = _copy(tmp_path)
    _cron(case, 1)
    assert parse_sddp_control(case / "sddp.dat").use_maintenance_schedule is True


def test_hydro_same_rule(tmp_path: Path) -> None:
    case = _copy(tmp_path)
    _set_rates(case / "chidrott.dat", 9101, 5.0, 20.0)  # Embalse, Pot 50 MW
    _set_rates(case / "chidrott.dat", 9102, 5.0, 20.0)  # Pasada, Pot 30 MW
    _schedule(case / "pmhimett.dat", 9101, "Embalse", {2030: _month({4: 25.0})})
    hy = _hydros(case)
    # Embalse: March blank → 50 × (1 − IH), April 25 × (1 − ICP).
    assert hy[9101][0] == pytest.approx([40.0] * 2)
    assert hy[9101][1] == pytest.approx([23.75] * 2)
    # Pasada: no schedule → 30 × (1 − IH) = 24 MW, ICP not applied.
    assert hy[9102] == [pytest.approx([24.0] * 2)] * 2


@pytest.mark.parametrize(
    ("year", "month", "expected"),
    [
        (2030, 3, 0.5 * 0.9),  # scheduled period × (1 − ICP)
        (2030, 4, 0.8),  # blank period of a scheduled year → (1 − IH)
        (2031, 3, 0.8),  # unscheduled year → (1 − IH)
    ],
)
def test_availability_rule(year: int, month: int, expected: float) -> None:
    t = MonthlyTable(code=1)
    t.values[(2030, 0)] = [None, None, 50.0] + [None] * 9
    mf = MonthlyFile(tables=[t], units=3, info_type=2)
    got = _availability(mf, 1, year, month, 100.0, 1, icp=10.0, ih=20.0)
    assert got == pytest.approx(expected)
    assert _availability(None, 1, 2030, 3, 100.0, 1, icp=10.0, ih=20.0) == (
        pytest.approx(0.8)
    )
    off = _availability(mf, 1, 2030, 3, 100.0, 1, icp=10.0, ih=20.0, use_schedule=False)
    assert off == pytest.approx(0.8)


def test_capacity_covers_germax_modification(tmp_path: Path) -> None:
    """``capacity`` = max over stages of (PotIns, GerMax) of the record."""
    case = _copy(tmp_path)
    mod = case / "mtermitt.dat"
    lines = mod.read_text(encoding="latin-1").splitlines()
    diesel = next(ln for ln in lines if ln.startswith("9003"))
    # Same field as the fixture's DIESEL_C GerMax modification (2030-04).
    lines.append(
        "9001 TERMO_A" + diesel[len("9003 DIESEL_C") :].replace(" 50.", "120.")
    )
    mod.write_text("\n".join(lines) + "\n", encoding="latin-1")
    th = {t.code: t for t in load_sddp_block_case(case).thermals}
    assert th[9001].pmax[1] == pytest.approx([120.0] * 2)
    assert th[9001].capacity == pytest.approx(120.0)  # was PotIns 100
    assert th[9003].capacity == pytest.approx(60.0)  # a lower GerMax: PotIns
