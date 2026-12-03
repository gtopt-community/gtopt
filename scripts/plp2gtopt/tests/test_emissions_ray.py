# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for plp2gtopt._emissions_ray — synthetic emissions ray
construction for the --only-emissions LP horizon (#520).
"""

from __future__ import annotations

import csv
import math
from pathlib import Path

import pytest

from plp2gtopt._emissions_ray import (
    HM3_IN_CUMEC_HOURS,
    build_emissions_ray,
    npv_factor,
    reference_volumes,
    stamp_boundary_cuts_file_ref,
    write_emissions_ray_csv,
)


# ---------------------------------------------------------------------------
# npv_factor
# ---------------------------------------------------------------------------


class TestNpvFactor:
    def test_perpetuity_at_5pct(self) -> None:
        assert npv_factor(0.05) == pytest.approx(1.0 / 0.05)
        assert npv_factor(0.05) == pytest.approx(20.0)

    def test_perpetuity_at_10pct(self) -> None:
        assert npv_factor(0.10) == pytest.approx(10.0)

    def test_finite_annuity_at_5pct_20yrs(self) -> None:
        """20-year annuity at 5 % ≈ 12.46 yr."""
        v = npv_factor(0.05, horizon_years=20)
        expected = (1 - math.pow(1.05, -20)) / 0.05
        assert v == pytest.approx(expected, rel=1e-6)
        assert v == pytest.approx(12.4622, rel=1e-3)

    def test_zero_discount_finite_horizon_returns_horizon(self) -> None:
        """Zero discount + finite horizon → undiscounted sum = N years."""
        assert npv_factor(0.0, horizon_years=10) == 10.0

    def test_zero_discount_perpetuity_caps_at_one(self) -> None:
        """Zero discount + infinite horizon → can't diverge; defaults
        to single-period (1.0) per the documented contract."""
        assert npv_factor(0.0) == 1.0


# ---------------------------------------------------------------------------
# build_emissions_ray — pure-function semantics
# ---------------------------------------------------------------------------


class TestBuildEmissionsRayLegacy:
    """``mode="legacy"``: the first perpetual-flow form, kept reachable."""

    def test_l_maule_slope_at_5pct_perpetuity(self) -> None:
        """L_Maule (EPF=9.34) at 5 % perpetuity:
        slope = 9.34 × 0.5 × 0.95 × 8760 × 20
              ≈ 776,635 tCO2eq per cumec"""
        rhs, slopes = build_emissions_ray({"L_Maule": 9.34}, mode="legacy")
        assert rhs == 0.0
        expected = 9.34 * 0.5 * 0.95 * 8760 * 20.0
        assert slopes["L_Maule"] == pytest.approx(expected, rel=1e-4)
        assert slopes["L_Maule"] == pytest.approx(777_259, rel=1e-3)

    def test_zero_epf_omitted_from_slopes(self) -> None:
        """Reservoirs with EPF=0 (terminal hydros) drop out."""
        _rhs, slopes = build_emissions_ray(
            {"L_Maule": 9.34, "TERMINAL_HYDRO": 0.0}, mode="legacy"
        )
        assert "L_Maule" in slopes
        assert "TERMINAL_HYDRO" not in slopes

    def test_custom_discount_changes_slopes(self) -> None:
        """Higher discount rate → smaller slope (less future value)."""
        _, low_r = build_emissions_ray({"X": 5.0}, mode="legacy", discount_rate=0.05)
        _, high_r = build_emissions_ray({"X": 5.0}, mode="legacy", discount_rate=0.10)
        assert high_r["X"] == pytest.approx(low_r["X"] / 2.0, rel=1e-4)

    def test_finite_horizon_smaller_than_perpetuity(self) -> None:
        """20-yr annuity < perpetuity at the same rate."""
        _, perp = build_emissions_ray({"X": 5.0}, mode="legacy")
        _, ann = build_emissions_ray({"X": 5.0}, mode="legacy", horizon_years=20)
        assert ann["X"] < perp["X"]


class TestBuildEmissionsRayVolume:
    """Default ``mode="volume"``: α ≥ Σ value_r (V_r − v_r)."""

    def test_l_maule_value_per_hm3(self) -> None:
        """L_Maule (EPF=9.34): value = 9.34 × 0.5 × 0.95 × 277.78
        ≈ 1232.4 tCO2eq per hm³ kept, the overlay's water_value."""
        rhs, coeffs = build_emissions_ray(
            {"L_Maule": 9.34}, reference_volume={"L_Maule": 1000.0}
        )
        value = 9.34 * 0.5 * 0.95 * HM3_IN_CUMEC_HOURS
        assert value == pytest.approx(1232.43, rel=1e-4)
        # Storing water LOWERS the future emissions: negative coefficient.
        assert coeffs["L_Maule"] == pytest.approx(-value)
        # The cut is the emissions of refilling to V_ref: α(V_ref) = 0.
        assert rhs == pytest.approx(value * 1000.0)
        assert rhs + coeffs["L_Maule"] * 1000.0 == pytest.approx(0.0, abs=1e-6)

    def test_scales_linearly_and_ignores_discounting(self) -> None:
        vref = {"X": 10.0}
        _, base = build_emissions_ray({"X": 5.0}, reference_volume=vref)
        _, high = build_emissions_ray({"X": 5.0}, reference_volume=vref, gas_em=1.0)
        _, disc = build_emissions_ray(
            {"X": 5.0}, reference_volume=vref, discount_rate=0.5, horizon_years=3
        )
        assert high["X"] == pytest.approx(2.0 * base["X"], rel=1e-9)
        assert disc == base

    def test_reservoir_without_reference_volume_left_out(
        self, caplog: pytest.LogCaptureFixture
    ) -> None:
        rhs, coeffs = build_emissions_ray(
            {"A": 1.0, "B": 2.0, "C": 0.0}, reference_volume={"A": 4.0}
        )
        assert set(coeffs) == {"A"}
        assert rhs == pytest.approx(-coeffs["A"] * 4.0)
        assert "B has no numeric emax/capacity" in caplog.text

    def test_empty_input_produces_empty_cut(self) -> None:
        rhs, coeffs = build_emissions_ray({})
        assert rhs == 0.0
        assert not coeffs

    def test_unknown_mode_rejected(self) -> None:
        with pytest.raises(ValueError, match="not one of"):
            build_emissions_ray({"X": 1.0}, mode="flow")


class TestReferenceVolumes:
    def test_emax_then_capacity_numeric_only(self) -> None:
        system = {
            "reservoir_array": [
                {"name": "a", "emax": 100.0, "capacity": 120.0},
                {"name": "b", "emax": "emax.parquet", "capacity": 50},
                {"name": "c", "emax": "emax.parquet"},
                {"name": "d", "emax": True},
                {"emax": 3.0},
            ]
        }
        assert reference_volumes(system) == {"a": 100.0, "b": 50.0}
        assert not reference_volumes({})


# ---------------------------------------------------------------------------
# write_emissions_ray_csv — I/O semantics
# ---------------------------------------------------------------------------


class TestWriteEmissionsRayCsv:
    def test_csv_format_matches_boundary_cuts_schema(self, tmp_path: Path) -> None:
        """One header row + one data row, schema
        ``iteration,scene,rhs,Reservoir1,...``."""
        p = tmp_path / "boundary_cuts.csv"
        write_emissions_ray_csv(
            p,
            {"L_Maule": 9.34, "COLBUN": 1.42},
            reference_volume={"L_Maule": 1.0, "COLBUN": 1.0},
            reservoir_order=["L_Maule", "COLBUN"],
        )
        with open(p, encoding="utf-8") as f:
            rows = list(csv.reader(f))
        assert len(rows) == 2
        assert rows[0] == ["iteration", "scene", "rhs", "L_Maule", "COLBUN"]
        # Arrow CSV writes shortest round-trip floats, so 0.0 -> "0".
        # Compare on numeric equivalence, not textual form.
        assert [float(x) for x in rows[1][:2]] == [1.0, 0.0]
        # rhs = the refill emissions; coefficients are negative values
        assert float(rows[1][2]) == pytest.approx(
            -(float(rows[1][3]) + float(rows[1][4])), rel=1e-9
        )
        assert float(rows[1][3]) < 0
        assert float(rows[1][4]) < 0
        # L_Maule has 6.6× the EPF of COLBUN → 6.6× the slope
        ratio = float(rows[1][3]) / float(rows[1][4])
        assert ratio == pytest.approx(9.34 / 1.42, rel=1e-5)

    def test_csv_zero_for_missing_reservoirs(self, tmp_path: Path) -> None:
        """Reservoirs in reservoir_order but not in EPF dict → slope = 0."""
        p = tmp_path / "boundary_cuts.csv"
        write_emissions_ray_csv(
            p,
            {"L_Maule": 9.34},  # only one EPF
            mode="legacy",
            reservoir_order=["L_Maule", "TERMINAL"],
        )
        with open(p, encoding="utf-8") as f:
            rows = list(csv.reader(f))
        assert float(rows[1][3]) > 0
        assert float(rows[1][4]) == 0.0

    def test_csv_sorted_default_order(self, tmp_path: Path) -> None:
        """No reservoir_order → sorted alphabetically."""
        p = tmp_path / "boundary_cuts.csv"
        write_emissions_ray_csv(p, {"Z": 1.0, "A": 2.0, "M": 1.5})
        with open(p, encoding="utf-8") as f:
            rows = list(csv.reader(f))
        assert rows[0][3:] == ["A", "M", "Z"]

    def test_csv_creates_parent_directory(self, tmp_path: Path) -> None:
        """Writing into a non-existent subdirectory creates it."""
        p = tmp_path / "deep" / "nested" / "boundary_cuts.csv"
        assert not p.parent.exists()
        write_emissions_ray_csv(p, {"X": 5.0})
        assert p.exists()


# ---------------------------------------------------------------------------
# stamp_boundary_cuts_file_ref
# ---------------------------------------------------------------------------


class TestStampBoundaryCutsFileRef:
    """The ray is wired through the FutureCost element, never options."""

    @staticmethod
    def _fcf(pl: dict) -> dict:
        return pl["system"]["future_cost_array"][0]

    def test_stamps_when_missing(self) -> None:
        pl: dict = {"options": {}}
        stamp_boundary_cuts_file_ref(pl)
        assert self._fcf(pl)["cuts_file"] == "boundary_cuts.csv"
        assert "boundary_cuts_file" not in pl["options"]

    def test_preserves_user_value(self) -> None:
        """User-set FutureCost cuts_file wins (idempotent)."""
        pl = {
            "system": {
                "future_cost_array": [
                    {"uid": 1, "name": "fcf", "cuts_file": "custom_cuts.csv"}
                ]
            }
        }
        stamp_boundary_cuts_file_ref(pl)
        assert self._fcf(pl)["cuts_file"] == "custom_cuts.csv"
        assert len(pl["system"]["future_cost_array"]) == 1

    def test_creates_element_if_missing(self) -> None:
        pl: dict = {}
        stamp_boundary_cuts_file_ref(pl)
        assert self._fcf(pl) == {
            "uid": 1,
            "name": "fcf",
            "cuts_file": "boundary_cuts.csv",
        }

    def test_reuses_existing_bare_element(self) -> None:
        pl: dict = {"system": {"future_cost_array": [{"uid": 1, "name": "fcf"}]}}
        stamp_boundary_cuts_file_ref(pl)
        assert len(pl["system"]["future_cost_array"]) == 1
        assert self._fcf(pl)["cuts_file"] == "boundary_cuts.csv"

    def test_custom_relative_path(self) -> None:
        pl: dict = {}
        stamp_boundary_cuts_file_ref(pl, "emissions/cuts.csv")
        assert self._fcf(pl)["cuts_file"] == "emissions/cuts.csv"
