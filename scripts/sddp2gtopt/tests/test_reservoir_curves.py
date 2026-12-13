"""PSR reservoir curves of SDDP block studies: vesp, vale and the CAR.

* ``vesp`` (volumen de espera, flood-control ceiling): a hard per-stage
  ``emax = min(VMax, vmxo, vesp)`` (SDDP User Manual §5.7: the reservoir is
  physically smaller; the penalty is ignored).
* ``vale`` (volumen de alerta): a second soft floor above the minimum
  operative volume, automatic penalty 1.1 × the most expensive thermal ×
  the accumulated production factor [MWh/hm³] (§5.6); redundant where it
  is not above the operating minimum.
* CAR (``cari*.dat``, ``AVRS`` != 0): a soft stage floor on the system's
  stored energy (Methodology §4.11, eq. 4.18), automatic penalty 1.1 × the
  most expensive thermal [$/MWh].
"""

from __future__ import annotations

import logging
import shutil
from pathlib import Path

import pytest

from sddp2gtopt.sddp_case import (
    HM3_PER_M3S_H,
    _max_thermal_cost,
    load_sddp_block_case,
)
from sddp2gtopt.sddp_case_writer import build_sddp_planning
from sddp2gtopt.sddp_dat_parsers import parse_monthly_file, parse_sddp_control
from sddp2gtopt.tests.test_sddp_legacy_study import _weekly_case

CASE = Path(__file__).parent / "data" / "sddp_block_case"

# Fixture: reservoir 9101 Embalse (VMin 10, VMax 110, FPMed 1.0) turbines
# into 9102 Pasada (FPMed 0.8): accumulated 1.8 MW/(m3/s) = 500 MWh/hm3.
RHO = 1.8 / HM3_PER_M3S_H


def _copy(tmp_path: Path) -> Path:
    dst = tmp_path / "case"
    shutil.copytree(CASE, dst)
    return dst


def _table(
    label: str,
    code: int,
    name: str,
    penal: str,
    rows: dict[int, list[float | None]],
    periods: int = 12,
) -> str:
    """A PSR ``A~NO`` × period schedule table (8-character fields)."""
    hdr = "A~NO" + "".join(f" {str(p).rjust(7, '.')}" for p in range(1, periods + 1))
    out = [f"**** {label}: {code:4d} {name:<12} Penal: {penal:>12}", hdr]
    for year, vals in rows.items():
        out.append(
            f"{year}" + "".join(f"{v:8.2f}" if v is not None else " " * 8 for v in vals)
        )
    return "\n".join(out) + "\n"


def _write(case: Path, fname: str, *tables: str) -> None:
    (case / fname).write_text("".join(tables), encoding="latin-1")


def _avrs(case: Path, value: int = 1) -> None:
    path = case / "sddp.dat"
    path.write_text(
        path.read_text(encoding="latin-1") + f"AVRS {value}\n", encoding="latin-1"
    )


def _ucs(planning: dict, prefix: str) -> list[dict]:
    return [
        uc
        for uc in planning["system"].get("user_constraint_array", [])
        if uc["name"].startswith(prefix)
    ]


def _hydro(case, name: str):  # type: ignore[no-untyped-def]
    return next(h for h in case.hydros if h.name == name)


# ───────────────────────────── vesp (ceiling) ───────────────────────────────


def test_monthly_vesp_is_a_hard_ceiling(tmp_path: Path) -> None:
    case_dir = _copy(tmp_path)
    vals: list[float | None] = [None] * 12
    vals[2], vals[3] = 80.0, 95.0  # March, April
    _write(
        case_dir, "vespmett.dat", _table("Planta", 9101, "Embalse", "-1", {2030: vals})
    )
    case = load_sddp_block_case(case_dir)
    assert _hydro(case, "Embalse").emax == [80.0, 95.0]
    assert any(
        "flood-control ceiling (vesp" in n and "Embalse" in n for n in case.skipped
    )
    planning, sink = build_sddp_planning(case, name="tiny", method="sddp")
    res = planning["system"]["reservoir_array"][0]
    assert res["capacity"] == 110.0  # the physical VMax is unchanged
    emax = sink.rows[("Reservoir", "emax")]
    assert sorted(set(emax["value"])) == [80.0, 95.0]


def test_vesp_not_above_vmin_is_ignored(tmp_path: Path) -> None:
    case_dir = _copy(tmp_path)
    _write(
        case_dir,
        "vespmett.dat",
        _table("Planta", 9101, "Embalse", "-1", {2030: [5.0] * 12}),
    )
    case = load_sddp_block_case(case_dir)
    assert _hydro(case, "Embalse").emax == [110.0, 110.0]


def test_vesp_takes_the_min_with_vmxo(tmp_path: Path) -> None:
    case_dir = _copy(tmp_path)
    _write(
        case_dir,
        "vmxomett.dat",
        _table("Planta", 9101, "Embalse", "-1", {2030: [90.0] * 12}),
    )
    vals: list[float | None] = [100.0] * 12
    vals[3] = 70.0
    _write(
        case_dir, "vespmett.dat", _table("Planta", 9101, "Embalse", "-1", {2030: vals})
    )
    case = load_sddp_block_case(case_dir)
    assert _hydro(case, "Embalse").emax == [90.0, 70.0]


def test_soft_emin_is_capped_at_the_vesp_ceiling(tmp_path: Path) -> None:
    # vminme asks 30 hm3; a 25 hm3 flood ceiling makes the reservoir
    # physically smaller: the soft floor cannot sit above it.
    case_dir = _copy(tmp_path)
    _write(
        case_dir,
        "vespmett.dat",
        _table("Planta", 9101, "Embalse", "-1", {2030: [25.0] * 12}),
    )
    case = load_sddp_block_case(case_dir)
    planning, _ = build_sddp_planning(case, name="tiny", method="sddp")
    res = planning["system"]["reservoir_array"][0]
    assert res["emax"] == 25.0 and res["soft_emin"] == 25.0


def test_weekly_vesp_uses_the_weekly_file(tmp_path: Path) -> None:
    case_dir = _weekly_case(tmp_path)  # weeks 51/2030 .. 2/2031
    w2030: list[float | None] = [100.0] * 52
    w2030[50], w2030[51] = 70.0, 60.0
    w2031: list[float | None] = [None] * 52
    w2031[0] = 50.0  # week 2 blank: falls back to 2030 week 2 (100)
    _write(
        case_dir,
        "vespsett.dat",
        _table("Planta", 9101, "Embalse", "-1", {2030: w2030, 2031: w2031}, 52),
    )
    # A monthly-named file is not read in a weekly study.
    _write(
        case_dir,
        "vespmett.dat",
        _table("Planta", 9101, "Embalse", "-1", {2030: [1.0] * 12}),
    )
    case = load_sddp_block_case(case_dir, inflow_mode="psr")
    assert _hydro(case, "Embalse").emax == [70.0, 60.0, 50.0, 100.0]


# ───────────────────────────── vale (alert) ─────────────────────────────────


def test_vale_below_the_operating_minimum_is_redundant(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    # vminme = 30 hm3: an alert of 20 hm3 never binds before it.
    case_dir = _copy(tmp_path)
    _write(
        case_dir,
        "VALEMETT.DAT",
        _table("Planta", 9101, "Embalse", "-1", {2030: [20.0] * 12}),
    )
    with caplog.at_level(logging.INFO, logger="sddp2gtopt.sddp_case"):
        case = load_sddp_block_case(case_dir)
    assert _hydro(case, "Embalse").alert_emin == []
    assert any("redundant, skipped" in r.getMessage() for r in caplog.records)
    assert any("alert volume (vale) of 1 plant(s) not above" in n for n in case.skipped)
    planning, _ = build_sddp_planning(case, name="tiny", method="sddp")
    assert not _ucs(planning, "vale_")


def test_vale_above_the_minimum_is_a_second_soft_floor(tmp_path: Path) -> None:
    case_dir = _copy(tmp_path)
    vals: list[float | None] = [None] * 12
    vals[2], vals[3] = 40.0, 25.0  # April: below vminme 30 -> no row
    _write(
        case_dir, "valemett.dat", _table("Planta", 9101, "Embalse", "-1", {2030: vals})
    )
    case = load_sddp_block_case(case_dir)
    h = _hydro(case, "Embalse")
    assert h.alert_emin == [40.0, 0.0]
    max_cost = _max_thermal_cost(case.thermals)
    assert max_cost > 0
    assert h.alert_cost == pytest.approx(1.1 * max_cost * RHO)
    # The minimum operative volume stays the reservoir's soft_emin.
    assert h.soft_emin == [30.0, 30.0] and h.soft_emin_cost == 50_000.0
    planning, _ = build_sddp_planning(case, name="tiny", method="sddp")
    (uc,) = _ucs(planning, "vale_")
    assert uc["name"] == "vale_Embalse_1"
    assert uc["expression"] == ("reservoir('r_Embalse').efin >= 40, for(stage in 1..1)")
    assert uc["scope"] == "stage"
    assert uc["penalty"] == pytest.approx(1.1 * max_cost * RHO)
    assert any("as a second soft floor" in n for n in case.skipped)


def test_vale_explicit_penalty_in_k_per_hm3(tmp_path: Path) -> None:
    case_dir = _copy(tmp_path)
    _write(
        case_dir,
        "valemett.dat",
        _table("Planta", 9101, "Embalse", "5.", {2030: [60.0] * 12}),
    )
    case = load_sddp_block_case(case_dir)
    h = _hydro(case, "Embalse")
    assert h.alert_emin == [60.0, 60.0]
    assert h.alert_cost == 5000.0  # k$/hm3 -> $/hm3
    planning, _ = build_sddp_planning(case, name="tiny", method="sddp")
    (uc,) = _ucs(planning, "vale_")
    assert uc["expression"].endswith(">= 60, for(stage in 1..2)")


def test_weekly_vale_file_name(tmp_path: Path) -> None:
    case_dir = _weekly_case(tmp_path)
    _write(
        case_dir,
        "VALESETT.DAT",
        _table(
            "Planta", 9101, "Embalse", "-1", {2030: [40.0] * 52, 2031: [45.0] * 52}, 52
        ),
    )
    case = load_sddp_block_case(case_dir, inflow_mode="psr")
    assert _hydro(case, "Embalse").alert_emin == [40.0, 40.0, 45.0, 45.0]


# ───────────────────────────── CAR ──────────────────────────────────────────


def _car(case_dir: Path, penal: str = "-1", name: str = "carimett.dat") -> None:
    vals: list[float | None] = [0.0] * 12
    vals[2], vals[3] = 40.0, 50.0
    _write(case_dir, name, _table("Sistem", 1, "TINY", penal, {2030: vals}))


def test_control_reads_avrs(tmp_path: Path) -> None:
    case_dir = _copy(tmp_path)
    assert parse_sddp_control(case_dir / "sddp.dat").risk_aversion == 0
    _avrs(case_dir, 1)
    assert parse_sddp_control(case_dir / "sddp.dat").risk_aversion == 1


def test_car_header_is_parsed(tmp_path: Path) -> None:
    case_dir = _copy(tmp_path)
    _car(case_dir)
    (table,) = parse_monthly_file(case_dir / "carimett.dat").tables
    assert (table.code, table.name, table.penalty) == (1, "TINY", -1.0)


def test_car_soft_energy_floor_per_stage(tmp_path: Path) -> None:
    case_dir = _copy(tmp_path)
    _car(case_dir)
    _avrs(case_dir)
    case = load_sddp_block_case(case_dir)
    curve = case.risk_curve
    assert curve is not None
    assert curve.car == [0.4, 0.5]
    max_cost = _max_thermal_cost(case.thermals)
    assert curve.penalty == pytest.approx(1.1 * max_cost)
    planning, _ = build_sddp_planning(case, name="tiny", method="sddp")
    ucs = _ucs(planning, "car_")
    assert [uc["name"] for uc in ucs] == ["car_TINY_1", "car_TINY_2"]
    # Σ ρ·efin >= Σ ρ·vmin + car · Σ ρ·(vmax - vmin) [MWh]:
    # 500 × 10 + 0.4 × 500 × 100 = 25000; 0.5 -> 30000.
    lhs = f"{RHO:.10g} * reservoir('r_Embalse').efin"
    assert ucs[0]["expression"] == f"{lhs} >= 25000, for(stage in 1..1)"
    assert ucs[1]["expression"] == f"{lhs} >= 30000, for(stage in 2..2)"
    for uc in ucs:
        assert uc["scope"] == "stage"
        assert uc["penalty"] == pytest.approx(1.1 * max_cost)


def test_car_storable_energy_follows_the_stage_ceiling(tmp_path: Path) -> None:
    case_dir = _copy(tmp_path)
    _car(case_dir)
    _avrs(case_dir)
    _write(
        case_dir,
        "vespmett.dat",
        _table("Planta", 9101, "Embalse", "-1", {2030: [60.0] * 12}),
    )
    case = load_sddp_block_case(case_dir)
    planning, _ = build_sddp_planning(case, name="tiny", method="sddp")
    ucs = _ucs(planning, "car_")
    # 500 × 10 + 0.4 × 500 × (60 - 10) = 15000.
    assert ucs[0]["expression"].endswith(">= 15000, for(stage in 1..1)")


def test_car_explicit_penalty_in_usd_per_mwh(tmp_path: Path) -> None:
    case_dir = _copy(tmp_path)
    _car(case_dir, penal="250.")
    _avrs(case_dir)
    case = load_sddp_block_case(case_dir)
    assert case.risk_curve is not None and case.risk_curve.penalty == 250.0


def test_car_needs_avrs(tmp_path: Path) -> None:
    case_dir = _copy(tmp_path)
    _car(case_dir)
    case = load_sddp_block_case(case_dir)
    assert case.risk_curve is None
    assert any("not represented (AVRS 0)" in n for n in case.skipped)
    planning, _ = build_sddp_planning(case, name="tiny", method="sddp")
    assert not _ucs(planning, "car_")


def test_car_follows_the_buffer_years(tmp_path: Path) -> None:
    case_dir = _copy(tmp_path)
    _car(case_dir)
    _avrs(case_dir)
    case = load_sddp_block_case(case_dir, additional_years=1)
    assert case.risk_curve is not None
    assert case.risk_curve.car == [0.4, 0.5, 0.4, 0.5]
    planning, _ = build_sddp_planning(case, name="tiny", method="sddp")
    assert len(_ucs(planning, "car_")) == 4


def test_weekly_car_file_name(tmp_path: Path) -> None:
    case_dir = _weekly_case(tmp_path)
    _avrs(case_dir)
    vals = [30.0 + w for w in range(52)]
    _write(
        case_dir,
        "cariSETT.dat",
        _table("Sistem", 1, "TINY", "-1", {2030: vals, 2031: vals}, 52),  # type: ignore[dict-item]
    )
    case = load_sddp_block_case(case_dir, inflow_mode="psr")
    assert case.risk_curve is not None
    assert case.risk_curve.car == pytest.approx([0.80, 0.81, 0.30, 0.31])
