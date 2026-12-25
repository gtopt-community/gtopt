"""Tests for the PLP boundary-cuts (planos) parser and writer."""

import csv
import inspect
from pathlib import Path

import pytest

from plp2gtopt.planos_parser import (
    PLANOS_GRAD_SCALE,
    PlanosParser,
    find_planos_files,
)
from plp2gtopt.planos_writer import write_boundary_cuts_csv


# ---------------------------------------------------------------------------
# Fixtures
# ---------------------------------------------------------------------------


@pytest.fixture()
def planos_files(tmp_path: Path):
    """Create minimal plpplaem1.dat and plpplaem2.dat files."""
    plaem1 = tmp_path / "plpplaem1.dat"
    plaem2 = tmp_path / "plpplaem2.dat"

    # plpplaem1.dat — 2 reservoirs
    plaem1.write_text(
        "2\n"  # number of reservoirs
        "1 'Rapel'\n"
        "2 'Colbun'\n"
    )

    # plpplaem2.dat — 3 cuts, boundary stage = 5.
    # Fields: IPDNumIte  IEtapa  ISimul  LDPhiPrv  GradX(1)  GradX(2)
    # LDPhiPrv values are POSITIVE (real PLP output), matching
    # `plp-espercnd.f:54` (`LDPhiPrv = PromedioZ` — averaged LP obj
    # across apertures, always positive for cost-minimization SDDP).
    plaem2.write_text(
        "5\n"  # boundary stage
        "1  5  1  1000.5  0.25  0.75\n"
        "1  5  2  2000.3  0.50  0.60\n"
        "2  5  1  1500.0  0.35  0.80\n"
        # This cut is for stage 3 (not boundary stage 5) — should be skipped
        "2  3  1  9999.0  0.99  0.99\n"
    )

    return plaem1, plaem2


# ---------------------------------------------------------------------------
# Parser tests
# ---------------------------------------------------------------------------


class TestPlanosParser:
    """Tests for PlanosParser."""

    def test_parse_reservoir_names(self, planos_files):
        plaem1, plaem2 = planos_files
        parser = PlanosParser(plaem1, plaem2)
        parser.parse()

        assert parser.reservoir_names == ["Rapel", "Colbun"]

    def test_parse_boundary_stage(self, planos_files):
        plaem1, plaem2 = planos_files
        parser = PlanosParser(plaem1, plaem2)
        parser.parse()

        assert parser.boundary_stage == 5

    def test_parse_cuts_count(self, planos_files):
        plaem1, plaem2 = planos_files
        parser = PlanosParser(plaem1, plaem2)
        parser.parse()

        # 3 cuts for stage 5, 1 cut for stage 3 (skipped)
        assert len(parser.cuts) == 3

    def test_parse_cut_fields(self, planos_files):
        plaem1, plaem2 = planos_files
        parser = PlanosParser(plaem1, plaem2)
        parser.parse()

        cut = parser.cuts[0]
        assert cut["name"] == "bc_1_1"
        assert cut["iteration"] == 1
        assert cut["scene"] == 1  # PLP ISimul=1 → scene UID=1
        assert cut["rhs"] == pytest.approx(1000.5)
        assert cut["coefficients"]["Rapel"] == pytest.approx(0.25)
        assert cut["coefficients"]["Colbun"] == pytest.approx(0.75)

    def test_parse_second_cut(self, planos_files):
        plaem1, plaem2 = planos_files
        parser = PlanosParser(plaem1, plaem2)
        parser.parse()

        cut = parser.cuts[1]
        assert cut["name"] == "bc_1_2"
        assert cut["iteration"] == 1
        assert cut["scene"] == 2  # PLP ISimul=2 → scene UID=2
        assert cut["rhs"] == pytest.approx(2000.3)

    def test_parse_iteration_preserved(self, planos_files):
        """The iteration (IPDNumIte) field should be preserved per cut."""
        plaem1, plaem2 = planos_files
        parser = PlanosParser(plaem1, plaem2)
        parser.parse()

        # Cut 0 and 1 are from iteration 1, cut 2 from iteration 2
        assert parser.cuts[0]["iteration"] == 1
        assert parser.cuts[1]["iteration"] == 1
        assert parser.cuts[2]["iteration"] == 2

    def test_stage_filter(self, planos_files):
        """Cuts not matching the boundary stage should be excluded."""
        plaem1, plaem2 = planos_files
        parser = PlanosParser(plaem1, plaem2)
        parser.parse()

        # Only cuts for stage 5 are kept
        for cut in parser.cuts:
            assert "_3_" not in cut["name"]  # stage-3 cut not present

    def test_empty_files(self, tmp_path):
        """Empty files should produce no cuts without raising errors."""
        p1 = tmp_path / "plaem1.dat"
        p2 = tmp_path / "plaem2.dat"
        p1.write_text("")
        p2.write_text("")

        parser = PlanosParser(p1, p2)
        parser.parse()

        assert not parser.reservoir_names
        assert not parser.cuts

    def test_zero_coefficient_excluded(self, tmp_path):
        """Zero coefficients should not appear in the coefficients dict."""
        p1 = tmp_path / "plaem1.dat"
        p2 = tmp_path / "plaem2.dat"
        p1.write_text("2\n1 'R1'\n2 'R2'\n")
        p2.write_text("1\n1  1  1  -100.0  0.5  0.0\n")

        parser = PlanosParser(p1, p2)
        parser.parse()

        assert len(parser.cuts) == 1
        assert "R1" in parser.cuts[0]["coefficients"]
        assert "R2" not in parser.cuts[0]["coefficients"]


class TestPlanosParserCSVFormat:
    """Tests for PlanosParser with CSV-format plpplem1.dat."""

    def test_csv_reservoir_names(self, tmp_path):
        """CSV-format plpplem1.dat should be parsed correctly."""
        p1 = tmp_path / "plpplem1.dat"
        p2 = tmp_path / "plpplem2.dat"

        # CSV format with extra columns (Tipo, Barra, N/A, VolMin, VolMax, ...)
        p1.write_text(
            "1,LMAULE                  ,A,  0,  0,      0.00,1424293.60\n"
            "2,COLBUN                  ,A,  0,  0,      0.00, 518000.00\n"
        )
        p2.write_text("5\n1  5  1  -1000.0  0.25  0.75\n")

        parser = PlanosParser(p1, p2)
        parser.parse()

        assert parser.reservoir_names == ["LMAULE", "COLBUN"]
        assert len(parser.cuts) == 1

    def test_csv_format_with_trailing_spaces(self, tmp_path):
        """CSV names with trailing spaces should be stripped."""
        p1 = tmp_path / "plpplem1.dat"
        p2 = tmp_path / "plpplem2.dat"

        p1.write_text(
            "1, Rapel   , A, 0, 0, 0.0, 100.0\n2, 'Colbun' , A, 0, 0, 0.0, 200.0\n"
        )
        p2.write_text("3\n1  3  1  -500.0  0.10  0.20\n")

        parser = PlanosParser(p1, p2)
        parser.parse()

        assert parser.reservoir_names == ["Rapel", "Colbun"]


class TestPlanosParserHeaderlessCuts:
    """plpplem2.dat as PLP writes it: a comment header, then cut rows only."""

    def test_first_cut_row_is_not_consumed_as_header(self, tmp_path):
        p1 = tmp_path / "plpplem1.dat"
        p2 = tmp_path / "plpplem2.dat"
        p1.write_text(
            "1,LMAULE                  ,A,  0,  0,      0.00,1424293.60\n"
            "2,COLBUN                  ,A,  0,  0,      0.00, 518000.00\n"
        )
        p2.write_text(
            "#IPDNumIte, IEtapa, ISimul, LDPhiPrv, Emb  1, Emb  2\n"
            "1,1,1,1.37E+09,-9.78E+01,-5.16E+02\n"
            "1,1,2,1.33E+09,-9.78E+01,-2.89E+02\n"
            "2,1,1,1.30E+09,-9.70E+01,-2.80E+02\n"
        )

        parser = PlanosParser(p1, p2)
        parser.parse()

        assert parser.boundary_stage == 1
        assert len(parser.all_cuts) == 3
        assert len(parser.cuts) == 3
        assert parser.cuts[0]["rhs"] == pytest.approx(1.37e9)


class TestPlanosParserAllCuts:
    """Tests for PlanosParser.all_cuts (all stages, not just boundary)."""

    def test_all_cuts_includes_non_boundary(self, planos_files):
        """all_cuts should include cuts from ALL stages."""
        plaem1, plaem2 = planos_files
        parser = PlanosParser(plaem1, plaem2)
        parser.parse()

        # 3 boundary (stage 5) + 1 non-boundary (stage 3) = 4 total
        assert len(parser.all_cuts) == 4
        assert len(parser.cuts) == 3

    def test_all_cuts_have_stage_field(self, planos_files):
        """Each cut in all_cuts should have a 'stage' field."""
        plaem1, plaem2 = planos_files
        parser = PlanosParser(plaem1, plaem2)
        parser.parse()

        for cut in parser.all_cuts:
            assert "stage" in cut

    def test_non_boundary_cut_stage(self, planos_files):
        """The non-boundary cut should have stage=3."""
        plaem1, plaem2 = planos_files
        parser = PlanosParser(plaem1, plaem2)
        parser.parse()

        non_boundary = [c for c in parser.all_cuts if c["stage"] != 5]
        assert len(non_boundary) == 1
        assert non_boundary[0]["stage"] == 3
        assert non_boundary[0]["coefficients"]["Rapel"] == pytest.approx(0.99)


class TestFindPlanosFiles:
    """Tests for find_planos_files() auto-discovery."""

    def test_plpplaem_naming(self, tmp_path):
        """Original naming (plpplaem*) should be found."""
        (tmp_path / "plpplaem1.dat").write_text("1\n1 R1\n")
        (tmp_path / "plpplaem2.dat").write_text("1\n1 1 1 -100.0 0.5\n")

        result = find_planos_files(tmp_path)
        assert result is not None
        assert result[0].name == "plpplaem1.dat"
        assert result[1].name == "plpplaem2.dat"

    def test_plpplem_naming(self, tmp_path):
        """Abbreviated naming (plpplem*) should be found."""
        (tmp_path / "plpplem1.dat").write_text("1\n1 R1\n")
        (tmp_path / "plpplem2.dat").write_text("1\n1 1 1 -100.0 0.5\n")

        result = find_planos_files(tmp_path)
        assert result is not None
        assert result[0].name == "plpplem1.dat"
        assert result[1].name == "plpplem2.dat"

    def test_plpplaem_preferred_over_plpplem(self, tmp_path):
        """If both naming conventions exist, plpplaem* is preferred."""
        (tmp_path / "plpplaem1.dat").write_text("1\n1 R1\n")
        (tmp_path / "plpplaem2.dat").write_text("1\n")
        (tmp_path / "plpplem1.dat").write_text("1\n1 R1\n")
        (tmp_path / "plpplem2.dat").write_text("1\n")

        result = find_planos_files(tmp_path)
        assert result is not None
        assert result[0].name == "plpplaem1.dat"

    def test_missing_files(self, tmp_path):
        """Should return None when no planos files exist."""
        result = find_planos_files(tmp_path)
        assert result is None

    def test_partial_files(self, tmp_path):
        """One file of the pair is an error, not "no cuts" (#883)."""
        (tmp_path / "plpplem1.dat").write_text("1\n1 R1\n")
        # plpplem2.dat is missing
        with pytest.raises(FileNotFoundError, match=r"plpplem1\.dat has no companion"):
            find_planos_files(tmp_path)

    def test_partial_files_second_only(self, tmp_path):
        (tmp_path / "plpplaem2.dat").write_text("1\n")
        with pytest.raises(FileNotFoundError, match=r"plpplaem1\.dat"):
            find_planos_files(tmp_path)


# ---------------------------------------------------------------------------
# Writer tests
# ---------------------------------------------------------------------------


class TestPlanosWriter:
    """Tests for write_boundary_cuts_csv."""

    def test_write_csv(self, planos_files, tmp_path):
        plaem1, plaem2 = planos_files
        parser = PlanosParser(plaem1, plaem2)
        parser.parse()

        csv_path = write_boundary_cuts_csv(
            parser.cuts, parser.reservoir_names, tmp_path / "boundary_cuts.csv"
        )
        assert csv_path.exists()

        with open(csv_path, newline="", encoding="utf-8") as f:
            reader = csv.reader(f)
            header = next(reader)
            rows = list(reader)

        # No leading ``name`` column — retired in 2026-05 (PLP never
        # emitted one).
        assert header == [
            "iteration",
            "scene",
            "rhs",
            "Rapel",
            "Colbun",
        ]
        assert len(rows) == 3

    def test_csv_values(self, planos_files, tmp_path):
        plaem1, plaem2 = planos_files
        parser = PlanosParser(plaem1, plaem2)
        parser.parse()

        csv_path = write_boundary_cuts_csv(
            parser.cuts, parser.reservoir_names, tmp_path / "bc.csv"
        )

        with open(csv_path, newline="", encoding="utf-8") as f:
            reader = csv.DictReader(f)
            row = next(reader)

        # No ``name`` column — retired in 2026-05.
        assert "name" not in row
        assert row["iteration"] == "1"
        assert row["scene"] == "1"  # PLP ISimul=1 → scene UID=1
        assert float(row["rhs"]) == pytest.approx(1000.5)
        assert float(row["Rapel"]) == pytest.approx(0.25)
        assert float(row["Colbun"]) == pytest.approx(0.75)

    def test_empty_cuts(self, tmp_path):
        """Writing zero cuts should produce a header-only CSV."""
        csv_path = write_boundary_cuts_csv([], ["R1", "R2"], tmp_path / "empty.csv")
        assert csv_path.exists()

        with open(csv_path, newline="", encoding="utf-8") as f:
            reader = csv.reader(f)
            header = next(reader)
            rows = list(reader)

        assert header == ["iteration", "scene", "rhs", "R1", "R2"]
        assert not rows


# ``TestHotStartCutsWriter`` was retired in 2026-05 along with
# ``write_hot_start_cuts_csv`` (hot-start cuts now travel via the
# typed Parquet path on the gtopt side).


class TestUnitProbabilityContract:
    """The CSV holds every PLP plane at UNIT probability (2026-12-19).

    A plane is written at full magnitude: ``rhs`` verbatim and every
    gradient times the uniform ``grad_scale`` unit conversion only.  No
    scenario weight (the former ``1/NVarPhi`` pre-division) is applied:
    gtopt weighs each cut at load by the probability its scene has in
    the run that reads the file.  See the ``planos_writer`` docstring.
    """

    def test_default_verbatim(self, tmp_path):
        """With the default ``grad_scale=1`` the writer is a pass-through."""
        cuts = [
            {
                "name": "bc_1_1",
                "iteration": 1,
                "scene": 1,
                "rhs": 1.0,
                "coefficients": {"R1": 0.5, "R2": 0.25},
            }
        ]
        csv_path = write_boundary_cuts_csv(cuts, ["R1", "R2"], tmp_path / "x.csv")
        with open(csv_path, newline="", encoding="utf-8") as f:
            row = next(csv.DictReader(f))
        assert float(row["rhs"]) == pytest.approx(1.0)
        assert float(row["R1"]) == pytest.approx(0.5)
        assert float(row["R2"]) == pytest.approx(0.25)

    def test_no_num_scenarios_parameter(self, tmp_path):
        """The NVarPhi divisor is gone from the writer's signature."""
        assert (
            "num_scenarios" not in inspect.signature(write_boundary_cuts_csv).parameters
        )
        cuts = [{"iteration": 1, "scene": 1, "rhs": 1.0, "coefficients": {}}]
        with pytest.raises(TypeError):
            write_boundary_cuts_csv(  # pylint: disable=unexpected-keyword-arg
                cuts,
                ["R1"],
                tmp_path / "bad.csv",
                num_scenarios=4,  # type: ignore[call-arg]
            )

    def test_grad_scale_uniform_dam3_to_hm3(self, tmp_path):
        """``grad_scale=1000`` scales every gradient (never the rhs).

        PLP plpplem2 gradients are ``$/dam³`` for EVERY reservoir — the
        plem1 FEscala column is an LP-numerics scale that cancels in
        PLP's own planos round trip (``plp-gdbdple.f`` ÷ScaleVol,
        ``defprbpd.f:775`` ×ScaleVol) — so the CSV conversion to
        gtopt's ``$/hm³`` is a UNIFORM ×1000, replacing the former
        per-reservoir ``10^(FEscala-6)`` mis-scaling (2026-07-12).
        """
        cuts = [
            {
                "iteration": 1,
                "scene": 1,
                "rhs": 2.0e9,
                "coefficients": {"R1": -97.8, "R2": -54.2},
            }
        ]
        csv_path = write_boundary_cuts_csv(
            cuts, ["R1", "R2"], tmp_path / "gs.csv", grad_scale=1000.0
        )
        with open(csv_path, newline="", encoding="utf-8") as f:
            row = next(csv.DictReader(f))
        assert float(row["rhs"]) == pytest.approx(2.0e9)  # rhs untouched
        assert float(row["R1"]) == pytest.approx(-97800.0)
        assert float(row["R2"]) == pytest.approx(-54200.0)

    def test_many_scenes_full_magnitude(self, tmp_path):
        """Planes of NVarPhi = 4 hydrologies keep their full magnitude."""
        cuts = [
            {
                "iteration": 1,
                "scene": scene,
                "rhs": 4.0 * scene,
                "coefficients": {"R1": -2.0 * scene},
            }
            for scene in range(1, 5)
        ]
        csv_path = write_boundary_cuts_csv(
            cuts, ["R1"], tmp_path / "gs2.csv", grad_scale=1000.0
        )
        with open(csv_path, newline="", encoding="utf-8") as f:
            rows = list(csv.DictReader(f))
        assert [int(r["scene"]) for r in rows] == [1, 2, 3, 4]
        assert [float(r["rhs"]) for r in rows] == pytest.approx([4.0, 8.0, 12.0, 16.0])
        assert [float(r["R1"]) for r in rows] == pytest.approx(
            [-2000.0, -4000.0, -6000.0, -8000.0]
        )

    def test_preserves_other_columns(self, tmp_path):
        """``iteration`` / ``scene`` pass through; no ``name`` column.

        The legacy leading ``name`` column was retired in 2026-05; the
        writer silently ignores any ``name`` key present on the input
        cut dicts (we leave it on the fixture below to also pin the
        backward-compatibility behaviour).
        """
        cuts = [
            {
                "name": "bc_2_3",  # ignored on output (no name column)
                "iteration": 2,
                "scene": 3,
                "rhs": 16.0,
                "coefficients": {"R1": 4.0},
            }
        ]
        csv_path = write_boundary_cuts_csv(cuts, ["R1"], tmp_path / "id.csv")
        with open(csv_path, newline="", encoding="utf-8") as f:
            row = next(csv.DictReader(f))
        assert "name" not in row
        assert row["iteration"] == "2"
        assert row["scene"] == "3"
        assert float(row["rhs"]) == pytest.approx(16.0)
        assert float(row["R1"]) == pytest.approx(4.0)


class TestNameAlias:
    """Tests for the ``name_alias`` header-rename option."""

    def test_boundary_cuts_alias_renames_header(self, planos_files, tmp_path):
        """Alias map renames columns; coefficient lookup uses original keys."""
        plaem1, plaem2 = planos_files
        parser = PlanosParser(plaem1, plaem2)
        parser.parse()

        csv_path = write_boundary_cuts_csv(
            parser.cuts,
            parser.reservoir_names,
            tmp_path / "bc_alias.csv",
            name_alias={"Rapel": "RAPEL_GT", "Unknown": "ignored"},
        )

        with open(csv_path, newline="", encoding="utf-8") as f:
            reader = csv.reader(f)
            header = next(reader)
            first = next(reader)

        assert header == [
            "iteration",
            "scene",
            "rhs",
            "RAPEL_GT",
            "Colbun",
        ]
        # Renamed column still carries the original Rapel coefficient.
        # Indices shifted by 1 after the legacy ``name`` column was
        # dropped in 2026-05.
        assert float(first[3]) == pytest.approx(0.25)
        assert float(first[4]) == pytest.approx(0.75)

    def test_boundary_cuts_alias_none_is_identity(self, tmp_path):
        """Passing ``name_alias=None`` leaves headers unchanged."""
        csv_path = write_boundary_cuts_csv(
            [], ["R1", "R2"], tmp_path / "nb.csv", name_alias=None
        )
        with open(csv_path, newline="", encoding="utf-8") as f:
            header = next(csv.reader(f))
        assert header[-2:] == ["R1", "R2"]


class TestLowerBoundWaterValueByReservoir:
    """Tests for PlanosParser.lower_bound_water_value_by_reservoir.

    The lower bound is ``-max(signed coeff)`` positive-floored (see
    :func:`gtopt_shared.water_values.cut_lower_bound`), after the
    ``1/num_scenarios`` divisor and the uniform ``grad_scale`` unit
    conversion.  Most tests pass ``grad_scale=1.0`` to check the raw
    reduction arithmetic; the unit conversion has its own tests.
    """

    def test_basic_lower_bound_is_neg_max_signed(self, tmp_path):
        """GradX = [-100, -200, -300] → lower bound = -max = 100."""
        p1 = tmp_path / "plpplaem1.dat"
        p2 = tmp_path / "plpplaem2.dat"
        p1.write_text("1\n1 'LMAULE'\n")
        p2.write_text(
            "5\n"
            "1  5  1  1000.0  -100.0\n"
            "1  5  2  1000.0  -200.0\n"
            "1  5  3  1000.0  -300.0\n"
        )
        parser = PlanosParser(p1, p2)
        parser.parse()

        out = parser.lower_bound_water_value_by_reservoir(grad_scale=1.0)
        # -max([-100, -200, -300]) = -(-100) = 100.0
        assert out["LMAULE"] == pytest.approx(100.0)

    def test_num_scenarios_divides_before_reduction(self, tmp_path):
        """``num_scenarios=N`` divides each coeff by N before ``-max``."""
        p1 = tmp_path / "plpplaem1.dat"
        p2 = tmp_path / "plpplaem2.dat"
        p1.write_text("1\n1 'R1'\n")
        p2.write_text("5\n1  5  1  1000.0  -100.0\n1  5  2  1000.0  -200.0\n")
        parser = PlanosParser(p1, p2)
        parser.parse()

        # coeffs /4 = [-25, -50]; -max = 25.0
        out = parser.lower_bound_water_value_by_reservoir(
            num_scenarios=4, grad_scale=1.0
        )
        assert out["R1"] == pytest.approx(25.0)

    def test_default_grad_scale_is_dam3_to_hm3(self, tmp_path):
        """Default scaling is the uniform ``$/dam³ → $/hm³`` ×1000."""
        p1 = tmp_path / "plpplaem1.dat"
        p2 = tmp_path / "plpplaem2.dat"
        p1.write_text("1\n1 'R1'\n")
        p2.write_text("5\n1  5  1  1000.0  -100.0\n")
        parser = PlanosParser(p1, p2)
        parser.parse()

        assert PLANOS_GRAD_SCALE == pytest.approx(1000.0)
        out = parser.lower_bound_water_value_by_reservoir()
        assert out["R1"] == pytest.approx(100.0 * PLANOS_GRAD_SCALE)

    def test_fescala_does_not_scale_water_value(self, tmp_path):
        """FEscala is an LP-numerics scale, not a unit: it must NOT change
        the water value (regression for the retired ``10^(FEscala-6)``
        scaling that disagreed with the boundary_cuts.csv gradients)."""
        p1 = tmp_path / "plpplaem1.dat"
        p2 = tmp_path / "plpplaem2.dat"
        # CSV format so FEscala (field index 9) is parsed.
        p1.write_text(
            "#Numero,Nombre,Tipo,Barra,NA,VolMin,VolMax,VMinN,VMaxN,FEscala\n"
            "1,R8,A,0,0,0,0,0,0,8\n"
            "2,R10,A,0,0,0,0,0,0,10\n"
        )
        p2.write_text("5\n1  5  1  1000.0  -100.0  -100.0\n")
        parser = PlanosParser(p1, p2)
        parser.parse()
        assert parser.reservoir_fescala == {"R8": 8, "R10": 10}

        out = parser.lower_bound_water_value_by_reservoir()
        assert out["R8"] == pytest.approx(100.0 * PLANOS_GRAD_SCALE)
        assert out["R10"] == pytest.approx(100.0 * PLANOS_GRAD_SCALE)
        raw = parser.lower_bound_water_value_by_reservoir(grad_scale=1.0)
        assert raw == {"R8": pytest.approx(100.0), "R10": pytest.approx(100.0)}

    def test_positive_only_coeff_falls_back_to_cut_floor(self, tmp_path):
        """A cut pricing water as a liability (only positive coeff) → floor.

        ``cut_lower_bound`` computes ``-max([+50]) = -50 <= 0``; with no
        negative coefficient to fall back to, it returns the ``_CUT_FLOOR``
        sentinel (1.0) so the reservoir is never priced at zero.
        """
        p1 = tmp_path / "plpplaem1.dat"
        p2 = tmp_path / "plpplaem2.dat"
        p1.write_text("1\n1 'R1'\n")
        p2.write_text("5\n1  5  1  1000.0  50.0\n")
        parser = PlanosParser(p1, p2)
        parser.parse()

        out = parser.lower_bound_water_value_by_reservoir(grad_scale=1.0)
        assert out["R1"] == pytest.approx(1.0)

    def test_mixed_sign_floors_to_smallest_positive_water_value(self, tmp_path):
        """Mixed signs: ``-max`` non-positive ⇒ use ``-max_neg_coeff``.

        Coeffs ``[+30, -80]`` ⇒ ``-max = -30 <= 0`` ⇒ fall back to the
        smallest positive water value ``-max(neg) = -(-80) = 80``.
        """
        p1 = tmp_path / "plpplaem1.dat"
        p2 = tmp_path / "plpplaem2.dat"
        p1.write_text("1\n1 'R1'\n")
        p2.write_text("5\n1  5  1  1000.0  30.0\n1  5  2  1000.0  -80.0\n")
        parser = PlanosParser(p1, p2)
        parser.parse()

        out = parser.lower_bound_water_value_by_reservoir(grad_scale=1.0)
        assert out["R1"] == pytest.approx(80.0)

    def test_empty_cuts_empty_result(self, tmp_path):
        """No cuts ⇒ empty dict (None / empty handling)."""
        p1 = tmp_path / "plpplaem1.dat"
        p2 = tmp_path / "plpplaem2.dat"
        p1.write_text("")
        p2.write_text("")
        parser = PlanosParser(p1, p2)
        parser.parse()
        assert not parser.lower_bound_water_value_by_reservoir(grad_scale=1.0)

    def test_zero_coefficients_omitted(self, tmp_path):
        """All-zero cuts for a reservoir ⇒ no lower bound emitted."""
        p1 = tmp_path / "plpplaem1.dat"
        p2 = tmp_path / "plpplaem2.dat"
        p1.write_text("2\n1 'R1'\n2 'R2'\n")
        # R1 has a real gradient; R2 is always zero.
        p2.write_text("5\n1  5  1  1000.0  -100.0  0.0\n1  5  2  1000.0  -200.0  0.0\n")
        parser = PlanosParser(p1, p2)
        parser.parse()

        out = parser.lower_bound_water_value_by_reservoir(grad_scale=1.0)
        assert out == {"R1": pytest.approx(100.0)}


class TestComplementCutStates:
    """balance_cost: cut columns of states written as r = A - g."""

    _CUTS = [
        {
            "iteration": 1,
            "scene": 1,
            "rhs": 1000.5,
            "coefficients": {"ELTORO": -0.1, "IVGAF": 0.3},
        },
    ]

    def test_flip_and_rhs(self):
        # pylint: disable-next=import-outside-toplevel
        from plp2gtopt.planos_writer import complement_cut_states

        out, rec = complement_cut_states(
            self._CUTS,
            ["ELTORO", "IVGAF"],
            {"laja_vol_gasto_anticipado": 5000.0},
            grad_scale=1000.0,
        )
        assert out[0]["coefficients"] == {"ELTORO": -0.1, "IVGAF": -0.3}
        assert out[0]["rhs"] == pytest.approx(1000.5 + 300.0 * 5000.0)
        assert rec == [
            {
                "state": "laja_vol_gasto_anticipado",
                "plp_column": "IVGAF",
                "rewrite": "complement r = A - g: coefficient -c, rhs += c*A",
                "A_hm3": 5000.0,
                "scale": 1000.0,
            }
        ]
        assert self._CUTS[0]["coefficients"]["IVGAF"] == 0.3  # input untouched

    @pytest.mark.parametrize("g0", [0.0, 1234.5, 5000.0])
    def test_same_alpha_at_a_state_point(self, g0):
        # pylint: disable-next=import-outside-toplevel
        from plp2gtopt.planos_writer import complement_cut_states

        scale, cap, v = 1000.0, 5000.0, 4321.0
        (new,), _ = complement_cut_states(
            self._CUTS,
            ["ELTORO", "IVGAF"],
            {"laja_vol_gasto_anticipado": cap},
            grad_scale=scale,
        )
        old = self._CUTS[0]

        def alpha(cut, x):  # alpha >= rhs + sum c_i x_i (CSV convention)
            return cut["rhs"] + sum(
                scale * c * x[k] for k, c in cut["coefficients"].items()
            )

        a_old = alpha(old, {"ELTORO": v, "IVGAF": g0})
        a_new = alpha(new, {"ELTORO": v, "IVGAF": cap - g0})
        assert a_new == pytest.approx(a_old)

    def test_alias_and_no_complement(self):
        # pylint: disable-next=import-outside-toplevel
        from plp2gtopt.planos_writer import complement_cut_states

        out, rec = complement_cut_states(self._CUTS, ["ELTORO", "IVGAF"], {})
        assert out is self._CUTS and not rec
        out, rec = complement_cut_states(
            [{**self._CUTS[0], "coefficients": {"X": 0.3}}],
            ["X"],
            {"laja_vol_gasto_anticipado": 10.0},
            name_alias={"X": "laja_vol_gasto_anticipado"},
        )
        assert out[0]["coefficients"]["X"] == -0.3
        assert out[0]["rhs"] == pytest.approx(1000.5 + 3.0)
        assert rec[0]["plp_column"] == "X"


@pytest.mark.parametrize("form", ["balance_cost", "legacy"])
def test_conversion_rewrites_ivgaf_cut(form, tmp_path):
    """A PLP FCF with an IVGAF column: flipped under balance_cost only."""
    # pylint: disable=import-outside-toplevel
    import json
    import shutil

    from plp2gtopt.main import main as plp2gtopt_main

    case = tmp_path / "case"
    shutil.copytree(
        Path(__file__).resolve().parents[2] / "cases" / "plp_min_irrigation", case
    )
    (case / "plpplem1.dat").write_text(
        "#Numero, Nombre, Tipo\n  1,ELTORO,E\n  2,IVGAF,E\n", encoding="ascii"
    )
    (case / "plpplem2.dat").write_text(
        "#IPDNumIte, IEtapa, ISimul, LDPhiPrv, GradX...\n"
        "  1, 12, 1, 1000.5, -0.10, 0.30\n",
        encoding="ascii",
    )
    alias = case / "alias.json"
    alias.write_text(
        json.dumps({"IVGAF": "laja_vol_gasto_anticipado"}), encoding="utf-8"
    )
    out = tmp_path / "out"
    args = ["-i", str(case), "-o", str(out), "--expand-water-rights"]
    args += ["-F", "csv", "-M", "cascade", "--irrigation-sign-form", form]
    args += ["--alias-file", str(alias)]
    try:
        plp2gtopt_main(args)
    except SystemExit:
        pass  # balance_cost: reset_debit_mode is not in the C++ contract yet
    with open(out / "boundary_cuts.csv", newline="", encoding="utf-8") as f:
        row = next(csv.DictReader(f))
    src = json.loads(
        (out / "boundary_cuts.csv.manifest.json").read_text(encoding="utf-8")
    )["source"]
    if form == "legacy":
        assert float(row["laja_vol_gasto_anticipado"]) == pytest.approx(300.0)
        assert float(row["rhs"]) == pytest.approx(1000.5)
        assert "state_rewrites" not in src
    else:
        assert float(row["laja_vol_gasto_anticipado"]) == pytest.approx(-300.0)
        assert float(row["rhs"]) == pytest.approx(1000.5 + 300.0 * 5000.0)
        (rec,) = src["state_rewrites"]
        assert rec["state"] == "laja_vol_gasto_anticipado"
        assert rec["A_hm3"] == pytest.approx(5000.0)
        assert rec["scale"] == pytest.approx(1000.0)
