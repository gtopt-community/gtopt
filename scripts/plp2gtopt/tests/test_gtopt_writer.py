"""Tests for gtopt_writer.py module."""

import json
from pathlib import Path
from unittest.mock import MagicMock, patch

import numpy as np
import pytest

from plp2gtopt.central_parser import CentralParser
from plp2gtopt.gtopt_writer import GTOptWriter, default_cascade_options
from plp2gtopt.tests._falla_case import falla_case_parser
from plp2gtopt.idsim_parser import IdSimParser
from plp2gtopt.plp_parser import PLPParser
from plp2gtopt.simulation_writer import SimulationWriter

_CASES_DIR = Path(__file__).parent.parent.parent / "cases"
_PLPMin1Bus = _CASES_DIR / "plp_min_1bus"
_PLPMinBess = _CASES_DIR / "plp_min_bess"


def _make_opts(tmp_path: Path, case_name: str = "test") -> dict:
    out_dir = tmp_path / case_name
    out_dir.mkdir(parents=True, exist_ok=True)
    return {
        "output_dir": out_dir,
        "output_file": out_dir / f"{case_name}.json",
        "hydrologies": "1",
        "discount_rate": 0.0,
        "last_stage": -1,
        "compression": "snappy",
    }


class TestGTOptWriterWithRealParser:
    """Integration-style tests using the real PLPParser + GTOptWriter pipeline."""

    def test_to_json_structure(self, tmp_path):
        """GTOptWriter.to_json() produces the three top-level keys."""

        parser = PLPParser({"input_dir": _PLPMin1Bus})
        parser.parse_all()
        writer = GTOptWriter(parser)
        result = writer.to_json(_make_opts(tmp_path))
        assert set(result.keys()) >= {"options", "system", "simulation"}

    def test_to_json_simulation_has_required_arrays(self, tmp_path):
        """simulation block must contain stage_array, block_array, phase_array, scene_array."""

        parser = PLPParser({"input_dir": _PLPMin1Bus})
        parser.parse_all()
        writer = GTOptWriter(parser)
        result = writer.to_json(_make_opts(tmp_path))
        sim = result["simulation"]
        assert "stage_array" in sim
        assert "block_array" in sim
        assert len(sim["stage_array"]) > 0
        assert len(sim["block_array"]) > 0
        # phase_array: one phase per stage (sddp default)
        assert "phase_array" in sim
        assert len(sim["phase_array"]) == len(sim["stage_array"])
        for i, phase in enumerate(sim["phase_array"]):
            assert phase["first_stage"] == i
            assert phase["count_stage"] == 1
        # scene_array: one scene per scenario (sddp default)
        assert "scene_array" in sim
        assert len(sim["scene_array"]) == len(sim["scenario_array"])

    def test_to_json_simulation_monolithic_single_phase_scene(self, tmp_path):
        """Monolithic solver: single phase covering all stages, single scene with all scenarios."""

        parser = PLPParser({"input_dir": _PLPMin1Bus})
        parser.parse_all()
        writer = GTOptWriter(parser)
        opts = _make_opts(tmp_path)
        opts["hydrologies"] = "1"
        opts["method"] = "mono"
        result = writer.to_json(opts)
        sim = result["simulation"]

        num_stages = len(sim["stage_array"])
        assert num_stages > 0

        # Monolithic: exactly one phase spanning all stages
        assert len(sim["phase_array"]) == 1
        assert sim["phase_array"][0]["first_stage"] == 0
        assert sim["phase_array"][0]["count_stage"] == num_stages

        # Monolithic: exactly one scene containing all scenarios
        assert len(sim["scene_array"]) == 1
        assert sim["scene_array"][0]["first_scenario"] == 0
        assert sim["scene_array"][0]["count_scenario"] == 1

    def test_to_json_system_has_generators(self, tmp_path):
        """system block must contain a non-empty generator_array."""

        parser = PLPParser({"input_dir": _PLPMin1Bus})
        parser.parse_all()
        writer = GTOptWriter(parser)
        result = writer.to_json(_make_opts(tmp_path))
        assert "generator_array" in result["system"]
        assert len(result["system"]["generator_array"]) > 0

    def test_to_json_sddp_system_has_future_cost_array(self, tmp_path):
        """End-to-end: an SDDP planning's system carries the FutureCost
        element that activates the C++ α-output, and it survives the full
        to_json assembly (non-empty array, never pruned)."""

        parser = PLPParser({"input_dir": _PLPMin1Bus})
        parser.parse_all()
        writer = GTOptWriter(parser)
        opts = _make_opts(tmp_path)
        opts["method"] = "sddp"
        result = writer.to_json(opts)
        assert result["options"]["method"] == "sddp"
        assert result["system"]["future_cost_array"] == [
            {"uid": 1, "name": "fcf"},
        ]

    def test_to_json_monolithic_system_has_no_future_cost_array(self, tmp_path):
        """End-to-end: a monolithic planning's system must NOT carry a
        FutureCost element (SDDP-specific α-output)."""

        parser = PLPParser({"input_dir": _PLPMin1Bus})
        parser.parse_all()
        writer = GTOptWriter(parser)
        opts = _make_opts(tmp_path)
        opts["method"] = "mono"
        result = writer.to_json(opts)
        assert result["options"]["method"] == "monolithic"
        assert "future_cost_array" not in result["system"]

    def test_write_sddp_future_cost_array_survives_serialization(self, tmp_path):
        """The FutureCost element survives strip_internal_keys / sanitize_inf
        and lands in the written JSON file as the bare {uid, name} element."""

        parser = PLPParser({"input_dir": _PLPMin1Bus})
        parser.parse_all()
        writer = GTOptWriter(parser)
        opts = _make_opts(tmp_path)
        opts["method"] = "sddp"
        writer.write(opts)
        with open(opts["output_file"], encoding="utf-8") as f:
            written = json.load(f)
        assert written["system"]["future_cost_array"] == [
            {"uid": 1, "name": "fcf"},
        ]

    def test_write_creates_valid_json_file(self, tmp_path):
        """write() creates a JSON file that can be re-parsed."""

        parser = PLPParser({"input_dir": _PLPMin1Bus})
        parser.parse_all()
        writer = GTOptWriter(parser)
        opts = _make_opts(tmp_path)
        writer.write(opts)
        out_file = Path(opts["output_file"])
        assert out_file.exists()
        data = json.loads(out_file.read_text(encoding="utf-8"))
        assert isinstance(data, dict)

    def test_to_json_options_block(self, tmp_path):
        """options block includes expected keys including sddp_options."""

        parser = PLPParser({"input_dir": _PLPMin1Bus})
        parser.parse_all()
        writer = GTOptWriter(parser)
        result = writer.to_json(_make_opts(tmp_path))
        opts = result["options"]
        assert "input_directory" in opts
        assert "output_directory" in opts
        assert "demand_fail_cost" in opts.get("model_options", {})
        # Default method is sddp (top-level field)
        assert opts["method"] == "sddp"

    def test_to_json_options_monolithic_solver(self, tmp_path):
        """options block contains method=monolithic when requested."""

        parser = PLPParser({"input_dir": _PLPMin1Bus})
        parser.parse_all()
        writer = GTOptWriter(parser)
        opts = _make_opts(tmp_path)
        opts["method"] = "mono"
        result = writer.to_json(opts)
        assert result["options"]["method"] == "monolithic"

    def test_output_directory_colocated_json_is_results(self, tmp_path):
        """JSON inside the data dir (output_file.parent == output_dir) keeps
        the bare ``results`` (resolves case-local against the JSON location)."""

        parser = PLPParser({"input_dir": _PLPMin1Bus})
        parser.parse_all()
        writer = GTOptWriter(parser)
        # _make_opts places output_file inside output_dir -> input_directory ".".
        result = writer.to_json(_make_opts(tmp_path))
        opts = result["options"]
        assert opts["input_directory"] == "."
        assert opts["output_directory"] == "results"

    def test_output_directory_nests_under_input_dir_when_json_elsewhere(self, tmp_path):
        """When the JSON lives outside the data dir, ``output_directory`` is
        nested under the data dir so results land beside their inputs rather
        than in a shared ``./results`` clobbered by sibling cases."""

        parser = PLPParser({"input_dir": _PLPMin1Bus})
        parser.parse_all()
        writer = GTOptWriter(parser)
        data_dir = tmp_path / "case_data"
        data_dir.mkdir(parents=True, exist_ok=True)
        opts = _make_opts(tmp_path)
        # JSON sits in tmp_path, data lives in tmp_path/case_data -> mismatch.
        opts["output_dir"] = data_dir
        opts["output_file"] = tmp_path / "case_data.json"
        result = writer.to_json(opts)
        out = result["options"]
        assert out["input_directory"] == str(data_dir)
        # output_directory parallels input_directory: <data_dir>/results.
        assert out["output_directory"] == f"{data_dir}/results"


class TestGTOptWriterProcessMethods:
    """Unit tests for individual process_* methods."""

    def test_process_options_default_discount(self):
        """process_options sets annual_discount_rate=0 on simulation."""
        writer = GTOptWriter(falla_case_parser())
        writer.process_options({"output_dir": "out"})
        assert writer.planning["simulation"]["annual_discount_rate"] == 0.0

    def test_process_options_default_method(self):
        """process_options defaults to method='sddp' at top level."""
        writer = GTOptWriter(falla_case_parser())
        writer.process_options({"output_dir": "out"})
        assert writer.planning["options"]["method"] == "sddp"

    def test_process_options_keeps_line_losses_pwl(self):
        """model_options.line_losses_pwl rides the writer's allowlist."""
        writer = GTOptWriter(falla_case_parser())
        writer.process_options(
            {
                "output_dir": "out",
                "model_options": {
                    "line_losses_mode": "tangent_signed_flow",
                    "line_losses_pwl": "centered",
                },
            }
        )
        model = writer.planning["options"]["model_options"]
        assert model["line_losses_pwl"] == "centered"
        writer2 = GTOptWriter(falla_case_parser())
        writer2.process_options({"output_dir": "out"})
        assert "line_losses_pwl" not in writer2.planning["options"]["model_options"]

    def test_process_options_monolithic_method(self):
        """process_options normalizes 'mono' to 'monolithic' in JSON output."""
        writer = GTOptWriter(falla_case_parser())
        writer.process_options({"output_dir": "out", "method": "mono"})
        assert writer.planning["options"]["method"] == "monolithic"

    def test_process_options_leaves_aperture_order_to_gtopt(self):
        """gtopt ranks Phase.apertures itself (aperture_order = auto, every case).

        plp2gtopt keeps writing its wettest-first lists but never the
        ``sddp_options.aperture_order`` key, so its output still loads in
        gtopt 1.4.0 (which rejects unknown sddp_options keys).
        """
        for method in ("sddp", "cascade"):
            writer = GTOptWriter(falla_case_parser())
            writer.process_options({"output_dir": "out", "method": method})
            sddp = writer.planning["options"].get("sddp_options", {})
            assert "aperture_order" not in sddp

    def test_cascade_algorithm_switch_user_value_wins(self):
        """A user algorithm_switch_iteration applies cascade-wide, no per-level."""
        writer = GTOptWriter(MagicMock())
        cascade = writer._build_default_cascade_options(  # pylint: disable=protected-access
            {}, {"max_iterations": 4, "algorithm_switch_iteration": 0}
        )
        assert cascade["sddp_options"]["algorithm_switch_iteration"] == 0
        for lvl in cascade["level_array"]:
            assert "algorithm_switch_iteration" not in lvl["sddp_options"]
            assert "algorithm_after_switch" not in lvl["sddp_options"]

    def test_process_options_cascade_method(self):
        """process_options emits cascade_options with 5-level default config."""
        writer = GTOptWriter(falla_case_parser())
        writer.process_options({"output_dir": "out", "method": "cascade"})
        opts = writer.planning["options"]
        assert opts["method"] == "cascade"
        assert "cascade_options" in opts
        cascade = opts["cascade_options"]
        assert "level_array" in cascade
        levels = cascade["level_array"]
        assert len(levels) == 5
        # 2026-06-02 (final): cascade FLAT 1 % ladder.
        # ``stationary_tol`` = [1 %, 1 %, 1 %, 1 %] on L0..L3;
        # ``stationary_window`` = 2 on every level;
        # No gap ceiling on any level: the UB-LB gap is not a stop
        # criterion in gtopt (``stationary_gap_ceiling`` removed).
        # Rationale: the realised Δgap on production full-CEN PLP runs plateaus once
        # cuts saturate, and heterogeneous-aperture transitions
        # re-tighten the bound regardless of the within-level exit
        # criterion — so any sub-1 % per-iter floor only burned
        # iters on noise.  Flat 1 % across every level exits at the
        # same noise regime as the terminal L3 stationarity bar.
        expected_stationary_tol = [0.01, 0.01, 0.01, 0.01, 0.01]
        for lvl, expected_tol in zip(levels, expected_stationary_tol):
            so = lvl["sddp_options"]
            assert "stationary_gap_ceiling" not in so
            assert so["stationary_window"] == 2
            assert so["stationary_tol"] == expected_tol
        # Mixed LP algorithm schedule: barrier for 2 iterations on every
        # level (the warm-up level used 10 until 2026-12-18), then dual
        # simplex.
        switches = [lvl["sddp_options"]["algorithm_switch_iteration"] for lvl in levels]
        assert switches == [2, 2, 2, 2, 2]
        for lvl in levels:
            assert lvl["sddp_options"]["algorithm_after_switch"] == "dual"
        # Level 0: warmup (single-bus, 1 head aperture → THE wettest hydrology).
        assert levels[0]["name"] == "warmup"
        assert levels[0]["model_options"]["use_single_bus"] is True
        assert levels[0]["sddp_options"]["num_apertures"] == 1
        assert levels[0]["sddp_options"]["aperture_selection_mode"] == "head"
        assert levels[0]["sddp_options"]["stationary_tol"] == 0.01  # 1 %
        # Level 1: uninodal (single-bus, 5 strata apertures).
        assert levels[1]["name"] == "uninodal"
        assert levels[1]["model_options"]["use_single_bus"] is True
        assert levels[1]["sddp_options"]["num_apertures"] == 5
        assert levels[1]["sddp_options"]["aperture_selection_mode"] == "strata"
        assert levels[1]["sddp_options"]["stationary_tol"] == 0.01  # 1 %
        # Level 2: transport (9 strata apertures, no kirchhoff, no losses).
        assert levels[2]["name"] == "transport"
        assert levels[2]["model_options"]["use_single_bus"] is False
        assert levels[2]["model_options"]["use_kirchhoff"] is False
        assert levels[2]["model_options"]["use_line_losses"] is False
        assert levels[2]["model_options"]["line_losses_override"] is True
        assert levels[2]["sddp_options"]["num_apertures"] == 9
        assert levels[2]["sddp_options"]["aperture_selection_mode"] == "strata"
        assert levels[2]["sddp_options"]["stationary_tol"] == 0.01  # 1 %
        # Every level now inherits the base warm + per_scene fast-path — no
        # per-level aperture_solve_mode / aperture_chunk_* override (the
        # former reduced_cost/-1 splits on the big levels were dropped so all
        # levels run the same warm + parallel-aperture config).
        for _lv in range(5):
            assert "aperture_solve_mode" not in levels[_lv]["sddp_options"]
            assert "aperture_chunk_size" not in levels[_lv]["sddp_options"]
            assert "aperture_chunk_mode" not in levels[_lv]["sddp_options"]
        # Level 3: full network WITHOUT line losses — Kirchhoff on,
        # losses off, full per-phase aperture list (every scenario).
        # ``num_apertures`` and ``aperture_selection_mode`` must be
        # ABSENT so the C++ side iterates the full ``Phase.apertures``
        # list (vs hardcoding a fixed count that only matches one
        # production case).
        assert levels[3]["name"] == "full_network_lossless"
        assert levels[3]["model_options"]["use_single_bus"] is False
        assert levels[3]["model_options"]["use_kirchhoff"] is True
        assert levels[3]["model_options"]["use_line_losses"] is False
        assert levels[3]["model_options"]["line_losses_override"] is True
        assert "num_apertures" not in levels[3]["sddp_options"]
        assert "aperture_selection_mode" not in levels[3]["sddp_options"]
        assert levels[3]["sddp_options"]["stationary_tol"] == 0.01  # 1 %
        # Level 4: full network WITH line losses (internal #1125): same
        # full aperture list, losses re-enabled.
        assert levels[4]["name"] == "full_network"
        assert "num_apertures" not in levels[4]["sddp_options"]
        assert "aperture_selection_mode" not in levels[4]["sddp_options"]
        assert levels[4]["sddp_options"]["stationary_tol"] == 0.01  # 1 %
        assert levels[4]["model_options"]["use_line_losses"] is True
        assert levels[4]["model_options"]["line_losses_override"] is False
        # Every level states ``lossless`` (levels inherit model_options
        # cumulatively): the relaxations are lossless, the final level not.
        assert [lvl["model_options"]["lossless"] for lvl in levels] == [
            True,
            True,
            True,
            True,
            False,
        ]

    def test_process_options_iterative_fast_path_emitted(self):
        """sddp + cascade emit the iterative fast-path onto top-level options.

        These top-level model_options / sddp_options become the cascade base
        (m_base_opts_) inherited by every level, so emitting them here is what
        makes the warm/dual/reduction config actually reach the solved LP.
        """
        for method in ("sddp", "cascade"):
            writer = GTOptWriter(falla_case_parser())
            writer.process_options({"output_dir": "out", "method": method})
            opts = writer.planning["options"]
            assert opts["model_options"]["lp_reduction"] is True, method
            so = opts["sddp_options"]
            assert so["aperture_solve_mode"] == "warm", method
            assert so["aperture_chunk_mode"] == "per_scene", method
            assert "aperture_chunk_size" not in so, method
            # no per-pass algorithm is emitted.
            assert "forward_solver_options" not in so, method
            assert "backward_solver_options" not in so, method
        # cascade base options carry lp_reduction for every level to inherit.
        assert opts["cascade_options"]["model_options"]["lp_reduction"] is True

    def test_process_options_monolithic_skips_iterative_fast_path(self):
        """Monolithic must NOT get the iterative knobs (barrier prm wins there)."""
        writer = GTOptWriter(falla_case_parser())
        writer.process_options({"output_dir": "out", "method": "monolithic"})
        opts = writer.planning["options"]
        assert "lp_reduction" not in opts["model_options"]
        assert "aperture_solve_mode" not in opts["sddp_options"]
        assert "forward_solver_options" not in opts["sddp_options"]

    def test_process_options_sddp_emits_future_cost_array(self):
        """SDDP / cascade emit the minimal FutureCost element that activates
        the C++ α-output (FutureCostLP::add_to_output self-finds the
        cost-to-go from the SDDP cut registries)."""
        for method in ("sddp", "cascade", "cascade-reduced"):
            writer = GTOptWriter(falla_case_parser())
            writer.process_options({"output_dir": "out", "method": method})
            fca = writer.planning["system"].get("future_cost_array")
            assert fca == [{"uid": 1, "name": "fcf"}], method
            # Only the bare {uid, name} — the self-finding α-output needs
            # nothing else; the cuts_file / scale_alpha / mean_shift /
            # sharing / mode / valuation fields stay omitted.
            assert set(fca[0].keys()) == {"uid", "name"}, method

    def test_process_options_monolithic_skips_future_cost_array(self):
        """Monolithic must NOT emit a FutureCost element — the SDDP α-output
        is SDDP-specific; monolithic α is handled separately on the C++ side."""
        writer = GTOptWriter(falla_case_parser())
        writer.process_options({"output_dir": "out", "method": "monolithic"})
        assert "future_cost_array" not in writer.planning["system"]

    def test_process_options_iterative_fast_path_overridable(self):
        """Source-conf model_options / sddp_options override the fast-path."""
        writer = GTOptWriter(falla_case_parser())
        writer.process_options(
            {
                "output_dir": "out",
                "method": "sddp",
                "model_options": {"lp_reduction": False},
                "sddp_options": {
                    "aperture_solve_mode": "cold",
                    "aperture_chunk_size": 8,
                },
            }
        )
        opts = writer.planning["options"]
        assert opts["model_options"]["lp_reduction"] is False
        assert opts["sddp_options"]["aperture_solve_mode"] == "cold"
        assert opts["sddp_options"]["aperture_chunk_size"] == 8

    def test_process_options_cascade_iteration_split(self):
        """Level budgets: L0 = 2·PDMaxIte, L1 = L2 = L3 = PDMaxIte.

        L0 (warmup) gets 2× PDMaxIte because its 1-aperture iter is
        the cheapest in the cascade and the bootstrap policy seeds
        every later level — extra headroom there pays off downstream.
        L1/L2/L3 each get the full PDMaxIte; earlier the deeper levels
        were capped at PDMaxIte/2 but the asymmetric caps made the
        transport / full_network exits opaque ("why did transport stop
        at iter 6?").  Uniform PDMaxIte caps let each level either
        stationary-converge or hit its own explicit budget — no magic
        ratios.
        """
        writer = GTOptWriter(falla_case_parser())
        writer.process_options(
            {
                "output_dir": "out",
                "method": "cascade",
                "max_iterations": 120,
            }
        )
        levels = writer.planning["options"]["cascade_options"]["level_array"]
        assert levels[0]["sddp_options"]["max_iterations"] == 240  # 2·PDMaxIte
        assert levels[1]["sddp_options"]["max_iterations"] == 120  # PDMaxIte
        assert levels[2]["sddp_options"]["max_iterations"] == 120  # PDMaxIte
        assert levels[3]["sddp_options"]["max_iterations"] == 120  # PDMaxIte

    def test_process_options_cascade_global_budget_is_sum_of_levels(self):
        """Cascade-level max_iterations = sum of per-level budgets, not total_iter.

        Regression: previously the cascade-global budget equalled total_iter,
        so level 0 (which gets the largest budget) alone exhausted it and
        the rest never ran.  The global budget must be >= the sum of
        per-level budgets for all levels to execute.
        """
        writer = GTOptWriter(falla_case_parser())
        writer.process_options(
            {
                "output_dir": "out",
                "method": "cascade",
                "max_iterations": 120,
            }
        )
        cascade = writer.planning["options"]["cascade_options"]
        levels = cascade["level_array"]
        per_level_sum = sum(level["sddp_options"]["max_iterations"] for level in levels)
        assert cascade["sddp_options"]["max_iterations"] == per_level_sum
        # 240 (warmup, 2·PDMaxIte) + 120 × 4 (uninodal, transport,
        # full_network_lossless, full_network — internal #1125).
        assert cascade["sddp_options"]["max_iterations"] == 720

    def test_process_options_cascade_small_budget_still_runs_all_levels(self):
        """With max_iterations=5 the cascade still allots ≥1 iter per level.

        Regression: previously with PDMaxIte=5 from plpmat.dat, level 0
        consumed all 5 iters and the rest never ran.  The cascade global
        budget must now leave room for all five levels.  Each level's
        per-level budget floors at 1.
        """
        writer = GTOptWriter(falla_case_parser())
        writer.process_options(
            {
                "output_dir": "out",
                "method": "cascade",
                "max_iterations": 5,
            }
        )
        cascade = writer.planning["options"]["cascade_options"]
        levels = cascade["level_array"]
        assert levels[0]["sddp_options"]["max_iterations"] == 10  # 2·PDMaxIte
        assert levels[1]["sddp_options"]["max_iterations"] == 5  # PDMaxIte
        assert levels[2]["sddp_options"]["max_iterations"] == 5  # PDMaxIte
        assert levels[3]["sddp_options"]["max_iterations"] == 5  # PDMaxIte
        assert levels[4]["sddp_options"]["max_iterations"] == 5  # PDMaxIte
        # 10 + 5 × 4.
        assert cascade["sddp_options"]["max_iterations"] == 30

    def test_process_options_cascade_inherits_all_cuts(self):
        """Each cascade transition inherits ALL cuts from previous levels.

        ``inherit_optimality_cuts = -1`` keeps the cut store forever
        across the cascade: L1 sees L0's cuts, L2 sees L0+L1, L3 sees
        L0+L1+L2.  Preserves the tightest available value-function
        envelope at every level (at the cost of a larger master LP at
        the tail).
        """
        writer = GTOptWriter(falla_case_parser())
        writer.process_options({"output_dir": "out", "method": "cascade"})
        levels = writer.planning["options"]["cascade_options"]["level_array"]
        # L0 (warmup) has no transition: it's the first level.
        assert "transition" not in levels[0]
        # L1/L2/L3 each have transition.inherit_optimality_cuts == -1.
        for lvl in levels[1:]:
            assert lvl["transition"]["inherit_optimality_cuts"] == -1

    def test_process_options_cascade_stationary_tol_default(self):
        """plp2gtopt defaults cascade.sddp_options.stationary_tol to 0.01.

        The C++ default is 0.005 (0.5%) which is too tight relative to
        the cuts' approximation floor on PLP-derived runs — the gap
        plateau on production-scale cases sits well above 0.5 %, so the
        level would never trip the stationary early-exit gate at the
        default.  1 % is a more useful default for these cases.
        """
        writer = GTOptWriter(falla_case_parser())
        writer.process_options({"output_dir": "out", "method": "cascade"})
        cascade = writer.planning["options"]["cascade_options"]
        assert cascade["sddp_options"]["stationary_tol"] == 0.01

    def test_process_options_cascade_no_cascade_for_sddp(self):
        """cascade_options is NOT emitted for plain sddp."""
        writer = GTOptWriter(falla_case_parser())
        writer.process_options({"output_dir": "out", "method": "sddp"})
        assert "cascade_options" not in writer.planning["options"]

    def test_process_options_no_num_apertures_in_sddp(self):
        """num_apertures is never emitted in sddp_options (C++ has no such field)."""
        writer = GTOptWriter(falla_case_parser())
        writer.process_options({"output_dir": "out", "num_apertures": "5"})
        sddp = writer.planning["options"]["sddp_options"]
        assert "num_apertures" not in sddp

    def test_process_options_no_num_apertures_all(self):
        """num_apertures is absent for 'all'/-1 and default cases."""
        writer = GTOptWriter(falla_case_parser())
        writer.process_options({"output_dir": "out", "num_apertures": "all"})
        sddp = writer.planning["options"]["sddp_options"]
        assert "num_apertures" not in sddp

        writer2 = GTOptWriter(falla_case_parser())
        writer2.process_options({"output_dir": "out"})
        sddp2 = writer2.planning["options"]["sddp_options"]
        assert "num_apertures" not in sddp2

    @staticmethod
    def _make_plpmat_parser(max_iterations=0, pd_error=0.0, default_cuts=0):
        """Build a mock parser with a plpmat_parser in parsed_data."""
        from types import SimpleNamespace

        return falla_case_parser(
            plpmat_parser=SimpleNamespace(
                max_iterations=max_iterations,
                pd_error=pd_error,
                default_cuts=default_cuts,
            )
        )

    def test_process_options_max_iterations_from_plpmat(self):
        """max_iterations defaults to PDMaxIte from plpmat.dat when > 1."""
        mock_parser = self._make_plpmat_parser(max_iterations=150)
        writer = GTOptWriter(mock_parser)
        writer.process_options({"output_dir": "out"})
        sddp = writer.planning["options"]["sddp_options"]
        assert sddp["max_iterations"] == 150

    def test_process_options_max_iterations_plpmat_one_ignored(self):
        """PDMaxIte=1 means monolithic in PLP, should not set max_iterations."""
        mock_parser = self._make_plpmat_parser(max_iterations=1)
        writer = GTOptWriter(mock_parser)
        writer.process_options({"output_dir": "out"})
        sddp = writer.planning["options"]["sddp_options"]
        assert "max_iterations" not in sddp

    def test_process_options_max_iterations_explicit_overrides_plpmat(self):
        """Explicit max_iterations overrides plpmat.dat value."""
        mock_parser = self._make_plpmat_parser(max_iterations=150)
        writer = GTOptWriter(mock_parser)
        writer.process_options({"output_dir": "out", "max_iterations": 300})
        sddp = writer.planning["options"]["sddp_options"]
        assert sddp["max_iterations"] == 300

    def test_process_options_max_iterations_no_plpmat(self):
        """Without plpmat.dat, max_iterations is absent when not specified."""
        writer = GTOptWriter(falla_case_parser())
        writer.process_options({"output_dir": "out"})
        sddp = writer.planning["options"]["sddp_options"]
        assert "max_iterations" not in sddp

    def test_process_options_convergence_tol_from_plpmat(self):
        """convergence_tol takes the raw PDError value from plpmat.dat."""
        mock_parser = self._make_plpmat_parser(pd_error=0.001)
        writer = GTOptWriter(mock_parser)
        writer.process_options({"output_dir": "out"})
        sddp = writer.planning["options"]["sddp_options"]
        assert sddp["convergence_tol"] == pytest.approx(0.001)

    def test_process_options_convergence_tol_no_unit_conversion(self):
        """PDError=1.0 is emitted verbatim (no implicit percentage→fraction)."""
        mock_parser = self._make_plpmat_parser(pd_error=1.0)
        writer = GTOptWriter(mock_parser)
        writer.process_options({"output_dir": "out"})
        sddp = writer.planning["options"]["sddp_options"]
        assert sddp["convergence_tol"] == pytest.approx(1.0)

    def test_process_options_convergence_tol_default(self):
        """convergence_tol defaults to 0.01 when plpmat has no PDError."""
        mock_parser = self._make_plpmat_parser(pd_error=0.0)
        writer = GTOptWriter(mock_parser)
        writer.process_options({"output_dir": "out"})
        sddp = writer.planning["options"]["sddp_options"]
        assert sddp["convergence_tol"] == pytest.approx(0.01)

    def test_process_options_convergence_tol_no_plpmat(self):
        """convergence_tol defaults to 0.01 when no plpmat.dat is present."""
        writer = GTOptWriter(falla_case_parser())
        writer.process_options({"output_dir": "out"})
        sddp = writer.planning["options"]["sddp_options"]
        assert sddp["convergence_tol"] == pytest.approx(0.01)

    def test_process_options_convergence_tol_explicit_overrides(self):
        """Explicit convergence_tol overrides plpmat.dat value."""
        mock_parser = self._make_plpmat_parser(pd_error=0.001)
        writer = GTOptWriter(mock_parser)
        writer.process_options({"output_dir": "out", "convergence_tol": 0.05})
        sddp = writer.planning["options"]["sddp_options"]
        assert sddp["convergence_tol"] == pytest.approx(0.05)

    def test_process_options_secondary_convergence_keys_omitted_by_default(self):
        """The secondary convergence knobs are *not* emitted when no
        explicit value is supplied — gtopt now ships coherent defaults
        (1 % gap target, 0.5 % stationary tol, 5 % gap ceiling, CI test
        disabled, 3-iter bootstrap), so plp2gtopt suppresses the
        redundant emit and lets a future gtopt default change propagate
        without re-running the converter.  Only ``convergence_tol``
        survives — it is PLP-derived (plpmat.dat::PDError)."""
        mock_parser = self._make_plpmat_parser(pd_error=0.001)
        writer = GTOptWriter(mock_parser)
        writer.process_options({"output_dir": "out"})
        sddp = writer.planning["options"]["sddp_options"]
        # convergence_tol stays — comes from plpmat.dat PDError.
        assert sddp["convergence_tol"] == pytest.approx(0.001)
        # All four secondary knobs absent unless user opts in.
        for key in (
            "stationary_tol",
            "stationary_window",
            "convergence_confidence",
            "min_iterations",
        ):
            assert key not in sddp, (
                f"secondary convergence key '{key}' should be omitted by "
                f"default but was emitted as {sddp[key]!r}"
            )

    def test_process_options_min_iterations_explicit_overrides(self):
        """Explicit min_iterations is forwarded into the JSON."""
        writer = GTOptWriter(falla_case_parser())
        writer.process_options({"output_dir": "out", "min_iterations": 10})
        sddp = writer.planning["options"]["sddp_options"]
        assert sddp["min_iterations"] == 10

    def test_process_options_convergence_confidence_explicit_overrides(self):
        """Explicit convergence_confidence is forwarded into the JSON."""
        writer = GTOptWriter(falla_case_parser())
        writer.process_options({"output_dir": "out", "convergence_confidence": 0.95})
        sddp = writer.planning["options"]["sddp_options"]
        assert sddp["convergence_confidence"] == pytest.approx(0.95)

    def test_process_options_stationary_tol_explicit_overrides(self):
        """Explicit stationary_tol is forwarded into the JSON."""
        writer = GTOptWriter(falla_case_parser())
        writer.process_options({"output_dir": "out", "stationary_tol": 0.005})
        sddp = writer.planning["options"]["sddp_options"]
        assert sddp["stationary_tol"] == pytest.approx(0.005)

    @staticmethod
    def _voll(centrals, costs=None, stages=(1, 2, 3), **model):
        """``demand_fail_cost`` written for *centrals* (+ plpcosce *costs*)."""
        central_parser = MagicMock()
        central_parser.centrals = centrals
        cost_parser = MagicMock()
        cost_parser.get_cost_by_name.side_effect = (costs or {}).get
        stage_parser = MagicMock()
        stage_parser.items = [{"number": st} for st in stages]
        parser = MagicMock()
        parser.parsed_data = {
            "central_parser": central_parser,
            "cost_parser": cost_parser,
            "stage_parser": stage_parser,
        }
        writer = GTOptWriter(parser)
        writer.process_options({"output_dir": "out", "model_options": model})
        return writer.planning["options"]["model_options"]["demand_fail_cost"]

    def test_demand_fail_cost_uniform_falla(self):
        """Uniform falla (plp_23y / pet27: 850 on every bus) → that value."""
        centrals = [
            {"type": "falla", "bus": b, "name": f"F{b}", "gcost": 850.0}
            for b in (1, 2, 3)
        ]
        assert self._voll(centrals) == pytest.approx(850.0)

    def test_demand_fail_cost_cheapest_escalon_and_bus(self):
        """Escalones / buses differ (plp_2y: 492.4..742.1) → the minimum."""
        centrals = [
            {"type": "falla", "bus": 1, "name": "F1_1", "gcost": 742.1},
            {"type": "falla", "bus": 1, "name": "F1_2", "gcost": 492.4},
            {"type": "falla", "bus": 2, "name": "F2_1", "gcost": 600.0},
            {"type": "termica", "bus": 2, "name": "T", "gcost": 10.0},
            {"type": "falla", "bus": 0, "name": "F0", "gcost": 1.0},
        ]
        assert self._voll(centrals) == pytest.approx(492.4)

    def test_demand_fail_cost_stage_schedule_minimum(self):
        """A plpcosce schedule below the base cost sets the floor."""
        centrals = [{"type": "falla", "bus": 1, "name": "F1", "gcost": 800.0}]
        costs = {"F1": {"stage": np.array([2]), "cost": np.array([450.0])}}
        assert self._voll(centrals, costs) == pytest.approx(450.0)
        # A schedule on a stage outside the case does not count.
        costs = {"F1": {"stage": np.array([9]), "cost": np.array([450.0])}}
        assert self._voll(centrals, costs) == pytest.approx(800.0)

    def test_demand_fail_cost_explicit_wins(self):
        """An explicit --demand-fail-cost overrides the falla floor."""
        centrals = [{"type": "falla", "bus": 1, "name": "F1", "gcost": 800.0}]
        assert self._voll(centrals, demand_fail_cost=750.0) == pytest.approx(750.0)

    def test_demand_fail_cost_no_falla_is_an_error(self):
        """No FALLA central → no VOLL: fail unless one is given."""
        thermal = [{"type": "termica", "bus": 1, "name": "T", "gcost": 10.0}]
        with pytest.raises(ValueError, match="no FALLA central"):
            self._voll(thermal)
        with pytest.raises(ValueError, match="no FALLA central"):
            GTOptWriter(MagicMock()).process_options({"output_dir": "out"})
        assert self._voll(thermal, demand_fail_cost=1200.0) == pytest.approx(1200.0)

    def test_demand_fail_cost_non_positive_falla_is_an_error(self):
        """A zero-cost falla would make curtailment free: refused."""
        centrals = [{"type": "falla", "bus": 1, "name": "F1", "gcost": 0.0}]
        with pytest.raises(ValueError, match="must be positive"):
            self._voll(centrals)

    def test_process_options_with_discount(self):
        """process_options passes discount_rate to simulation."""
        writer = GTOptWriter(falla_case_parser())
        writer.process_options({"output_dir": "out", "discount_rate": 0.08})
        assert writer.planning["simulation"]["annual_discount_rate"] == pytest.approx(
            0.08
        )

    def test_process_options_strict_storage_emin_default_true(self):
        """plp2gtopt emits ``strict_storage_emin = True``.
        PLP's vmin (plpcnfce, overwritten per stage by plpmanem) is a hard
        bound of the stage-end volume ``vf<u>`` in every stage
        (genpdcot.f:146).  The lax mode dropped it in every stage but the
        last, so plp2gtopt now writes the strict mode: emin bounds sini,
        every block and the stage end.
        """
        writer = GTOptWriter(falla_case_parser())
        writer.process_options({"output_dir": "out"})
        assert (
            writer.planning["options"]["model_options"]["strict_storage_emin"] is True
        )

    def test_process_options_strict_storage_emin_explicit_override(self):
        """The lax mode stays reachable through model_options."""
        writer = GTOptWriter(falla_case_parser())
        writer.process_options(
            {
                "output_dir": "out",
                "model_options": {"strict_storage_emin": False},
            }
        )
        assert (
            writer.planning["options"]["model_options"]["strict_storage_emin"] is False
        )

    # ---- SDDP (default) scenario/scene tests --------------------------------

    @staticmethod
    def _make_scenario_mock(num_hydrologies=10):
        """Create a mock parser with enough hydrologies for scenario tests."""
        mock = MagicMock()
        aflce = MagicMock()
        aflce.items = [{"num_hydrologies": num_hydrologies}]
        mock.parsed_data = {"idsim_parser": None, "aflce_parser": aflce}
        return mock

    def test_process_scenarios_single_hydrology(self):
        """Single hydrology → probability_factor = 1.0, uid = Fortran index."""
        writer = GTOptWriter(self._make_scenario_mock())
        writer.process_scenarios({"hydrologies": "2", "probability_factors": None})
        scenarios = writer.planning["simulation"]["scenario_array"]
        assert len(scenarios) == 1
        assert scenarios[0]["probability_factor"] == pytest.approx(1.0)
        assert scenarios[0]["hydrology"] == 1
        # UID = Fortran 1-based hydrology index (PLP convention)
        assert scenarios[0]["uid"] == 2

        scenes = writer.planning["simulation"]["scene_array"]
        assert len(scenes) == 1
        assert scenes[0]["uid"] == 1
        assert scenes[0]["first_scenario"] == 0
        assert scenes[0]["count_scenario"] == 1

    def test_process_scenarios_two_hydrologies_equal(self):
        """Two hydrologies with no explicit weights → 0.5 each, unique UIDs, 2 scenes."""
        writer = GTOptWriter(self._make_scenario_mock())
        writer.process_scenarios({"hydrologies": "1,3", "probability_factors": None})
        scenarios = writer.planning["simulation"]["scenario_array"]
        assert len(scenarios) == 2
        for s in scenarios:
            assert s["probability_factor"] == pytest.approx(0.5)
        # UIDs = Fortran hydrology indices
        assert scenarios[0]["uid"] == 1
        assert scenarios[1]["uid"] == 3

        scenes = writer.planning["simulation"]["scene_array"]
        assert len(scenes) == 2
        assert scenes[0]["first_scenario"] == 0
        assert scenes[1]["first_scenario"] == 1
        assert scenes[0]["count_scenario"] == 1
        assert scenes[1]["count_scenario"] == 1

    def test_process_scenarios_explicit_weights(self):
        """Explicit probability_factors are parsed as floats, 3 unique UIDs, 3 scenes."""
        writer = GTOptWriter(self._make_scenario_mock())
        writer.process_scenarios(
            {"hydrologies": "1,2,3", "probability_factors": "0.2,0.5,0.3"}
        )
        scenarios = writer.planning["simulation"]["scenario_array"]
        assert len(scenarios) == 3
        assert scenarios[0]["probability_factor"] == pytest.approx(0.2)
        assert scenarios[2]["probability_factor"] == pytest.approx(0.3)
        # Each scenario has a distinct UID
        uids = [s["uid"] for s in scenarios]
        assert len(uids) == len(set(uids)), "scenario UIDs must be unique"
        assert uids == sorted(uids), "scenario UIDs must be sorted"

        scenes = writer.planning["simulation"]["scene_array"]
        assert len(scenes) == 3
        for i, scene in enumerate(scenes):
            assert scene["first_scenario"] == i
            assert scene["count_scenario"] == 1

    # ---- Monolithic scenario/scene tests ------------------------------------

    def test_process_scenarios_monolithic_two_hydrologies(self):
        """Monolithic solver: 2 scenarios → 1 scene containing both."""
        writer = GTOptWriter(self._make_scenario_mock())
        writer.process_scenarios({"hydrologies": "1,2", "method": "monolithic"})
        scenarios = writer.planning["simulation"]["scenario_array"]
        assert len(scenarios) == 2
        assert scenarios[0]["probability_factor"] == pytest.approx(0.5)
        assert scenarios[1]["probability_factor"] == pytest.approx(0.5)

        scenes = writer.planning["simulation"]["scene_array"]
        assert len(scenes) == 1
        assert scenes[0]["uid"] == 1
        assert scenes[0]["first_scenario"] == 0
        assert scenes[0]["count_scenario"] == 2

    def test_process_scenarios_mono_alias(self):
        """'mono' is accepted as an alias for 'monolithic'."""
        writer = GTOptWriter(self._make_scenario_mock())
        writer.process_scenarios({"hydrologies": "1,2,3", "method": "mono"})
        scenes = writer.planning["simulation"]["scene_array"]
        assert len(scenes) == 1
        assert scenes[0]["count_scenario"] == 3

    def test_process_scenarios_invalid_index_zero(self):
        """Index 0 is not a valid 1-based hydrology index."""
        writer = GTOptWriter(self._make_scenario_mock(num_hydrologies=10))
        with pytest.raises(ValueError, match="Invalid hydrology indices"):
            writer.process_scenarios({"hydrologies": "0", "probability_factors": None})

    def test_process_scenarios_invalid_index_out_of_range(self):
        """Index beyond available hydrologies raises ValueError."""
        writer = GTOptWriter(self._make_scenario_mock(num_hydrologies=10))
        with pytest.raises(ValueError, match="Invalid hydrology indices"):
            writer.process_scenarios({"hydrologies": "50", "probability_factors": None})

    @staticmethod
    def _make_idsim_scenario_mock(tmp_path, num_hydrologies=55):
        """Mock parser with a rotating plpidsim.dat (sims start at 51-53)."""
        idsim_path = tmp_path / "plpidsim.dat"
        idsim_path.write_text(
            "# Archivo de caudales por etapa\n"
            "# Numero de simulaciones y etapas con caudales\n"
            "      3       4\n"
            "# Mes   Etapa  SimulInd(1,...,NSimul)\n"
            "   003   001   51   52   53\n"
            "   004   002   51   52   53\n"
            "   005   003   52   53   54\n"
            "   006   004   53   54   55\n"
        )
        idsim = IdSimParser(idsim_path)
        idsim.parse()
        mock = MagicMock()
        aflce = MagicMock()
        aflce.items = [{"num_hydrologies": num_hydrologies}]
        mock.parsed_data = {"idsim_parser": idsim, "aflce_parser": aflce}
        return mock

    def test_process_scenarios_hydrology_outside_simulated_set(self, tmp_path):
        """Any plpaflce.dat column is selectable, not only simulated starts.

        Hydrology 2 is not the stage-1 column of any simulation; it follows
        the simulated set's per-stage rotation (+0, +0, +1, +2).
        """
        writer = GTOptWriter(self._make_idsim_scenario_mock(tmp_path))
        options = {"hydrologies": "2,52", "probability_factors": None}
        writer.process_scenarios(options)
        scenarios = writer.planning["simulation"]["scenario_array"]
        assert [s["uid"] for s in scenarios] == [2, 52]
        assert [s["hydrology"] for s in scenarios] == [1, 51]
        maps = options["_hydrology_stage_maps"]
        # 0-based aflce columns per PLP stage
        assert maps[2] == {1: 1, 2: 1, 3: 2, 4: 3}
        # Simulated hydrology keeps its own plpidsim row
        assert maps[52] == {1: 51, 2: 51, 3: 52, 4: 53}

    def test_process_scenarios_hydrology_rotation_wraps(self, tmp_path):
        """Rotation past the last column wraps to the first (PLP 68 -> 1)."""
        writer = GTOptWriter(
            self._make_idsim_scenario_mock(tmp_path, num_hydrologies=55)
        )
        options = {"hydrologies": "54", "probability_factors": None}
        writer.process_scenarios(options)
        assert options["_hydrology_stage_maps"][54] == {1: 53, 2: 53, 3: 54, 4: 0}

    def test_process_scenarios_hydrology_beyond_inflow_columns(self, tmp_path):
        """Indices past the plpaflce.dat column count are still rejected."""
        writer = GTOptWriter(
            self._make_idsim_scenario_mock(tmp_path, num_hydrologies=55)
        )
        with pytest.raises(ValueError, match="Invalid hydrology indices: \\[56\\]"):
            writer.process_scenarios({"hydrologies": "56", "probability_factors": None})

    def test_process_buses_empty(self):
        """process_buses handles missing bus_parser gracefully."""
        mock_parser = MagicMock()
        mock_parser.parsed_data = {"bus_parser": []}
        writer = GTOptWriter(mock_parser)
        writer.process_buses()  # should not raise
        assert "bus_array" not in writer.planning["system"]

    def test_process_buses_takes_kv_from_incident_lines(self):
        """``OGP1220`` / ``Ancoa500auxS`` get the plpcnfli ``Tension``."""
        buses = MagicMock()
        buses.get_all.return_value = [
            {"number": 1, "name": "OGP1220", "voltage": 1220.0},
            {"number": 2, "name": "Ancoa500auxS", "voltage": 1.0},
            {"number": 3, "name": "Domeyko220", "voltage": 220.0},
        ]
        buses.items = buses.get_all.return_value
        lines = MagicMock()
        lines.get_all.return_value = [
            {"bus_a": 1, "bus_b": 3, "voltage": 220.0},
            {"bus_a": 2, "bus_b": 3, "voltage": 500.0},
        ]
        mock_parser = MagicMock()
        mock_parser.parsed_data = {"bus_parser": buses, "line_parser": lines}
        writer = GTOptWriter(mock_parser)
        writer.process_buses()
        kv = [b["voltage"] for b in writer.planning["system"]["bus_array"]]
        assert kv == [220.0, 500.0, 220.0]

    def test_process_demands_empty(self):
        """process_demands handles missing demand_parser gracefully."""
        mock_parser = MagicMock()
        mock_parser.parsed_data = {}
        writer = GTOptWriter(mock_parser)
        writer.process_demands({})  # should not raise

    def test_process_junctions_empty(self):
        """process_junctions is a no-op when JunctionWriter returns []."""
        mock_parser = MagicMock()
        mock_parser.parsed_data = {}
        writer = GTOptWriter(mock_parser)
        with patch("plp2gtopt._writer_hydro.JunctionWriter") as mock_jw:
            mock_jw.return_value.to_json_array.return_value = []
            writer.process_junctions({})  # should not raise

    def test_process_battery_no_storage(self):
        """process_battery is a no-op when no battery data present."""
        mock_central = MagicMock(spec=CentralParser)
        mock_central.centrals = []  # no batteries

        mock_parser = MagicMock()
        mock_parser.parsed_data = {
            "battery_parser": None,
            "central_parser": mock_central,
        }
        writer = GTOptWriter(mock_parser)
        writer.process_battery({})  # should not raise, and not add any arrays
        assert "battery_array" not in writer.planning["system"]


class TestSimulationWriter:
    """Unit tests for the standalone SimulationWriter."""

    _CASES_DIR = Path(__file__).parent.parent.parent / "cases"

    def test_build_returns_required_keys(self, tmp_path):
        parser = PLPParser({"input_dir": self._CASES_DIR / "plp_min_1bus"})
        parser.parse_all()
        opts = {"output_dir": tmp_path, "hydrologies": "1", "method": "sddp"}
        sim = SimulationWriter(parser.parsed_data, opts).build()
        for key in (
            "block_array",
            "stage_array",
            "phase_array",
            "scenario_array",
            "scene_array",
        ):
            assert key in sim

    def test_sddp_one_phase_per_stage(self, tmp_path):
        parser = PLPParser({"input_dir": self._CASES_DIR / "plp_min_1bus"})
        parser.parse_all()
        opts = {"output_dir": tmp_path, "hydrologies": "1", "method": "sddp"}
        sim = SimulationWriter(parser.parsed_data, opts).build()
        assert len(sim["phase_array"]) == len(sim["stage_array"])

    def test_monolithic_one_phase(self, tmp_path):
        parser = PLPParser({"input_dir": self._CASES_DIR / "plp_min_1bus"})
        parser.parse_all()
        opts = {
            "output_dir": tmp_path,
            "hydrologies": "1",
            "method": "monolithic",
        }
        sim = SimulationWriter(parser.parsed_data, opts).build()
        assert len(sim["phase_array"]) == 1
        assert sim["phase_array"][0]["count_stage"] == len(sim["stage_array"])

    def test_stages_phase_spec(self, tmp_path):
        parser = PLPParser({"input_dir": self._CASES_DIR / "plp_min_1bus"})
        parser.parse_all()
        # plp_min_1bus has 1 stage
        opts = {"output_dir": tmp_path, "hydrologies": "1", "stages_phase": "1"}
        sim = SimulationWriter(parser.parsed_data, opts).build()
        assert len(sim["phase_array"]) == 1
        assert sim["phase_array"][0]["first_stage"] == 0


class TestLoadVariableScalesFile:
    """Tests for GTOptWriter._load_variable_scales_file."""

    def test_valid_file(self, tmp_path):
        f = tmp_path / "scales.json"
        data = [
            {"class_name": "Reservoir", "variable": "energy", "uid": 1, "scale": 0.01}
        ]
        f.write_text(json.dumps(data))
        result = GTOptWriter._load_variable_scales_file(f)
        assert len(result) == 1
        assert result[0]["scale"] == 0.01

    def test_empty_array(self, tmp_path):
        f = tmp_path / "scales.json"
        f.write_text("[]")
        result = GTOptWriter._load_variable_scales_file(f)
        assert not result

    def test_not_an_array(self, tmp_path):
        f = tmp_path / "scales.json"
        f.write_text('{"key": "value"}')
        result = GTOptWriter._load_variable_scales_file(f)
        assert not result

    def test_invalid_entry_skipped(self, tmp_path):
        f = tmp_path / "scales.json"
        data = [
            {"class_name": "Reservoir", "variable": "energy", "uid": 1, "scale": 0.01},
            {"bad": "entry"},
            "not a dict",
        ]
        f.write_text(json.dumps(data))
        result = GTOptWriter._load_variable_scales_file(f)
        assert len(result) == 1

    def test_missing_file(self, tmp_path):
        result = GTOptWriter._load_variable_scales_file(tmp_path / "missing.json")
        assert not result

    def test_corrupt_json(self, tmp_path):
        f = tmp_path / "scales.json"
        f.write_text("{ not json")
        result = GTOptWriter._load_variable_scales_file(f)
        assert not result


class TestKirchhoffMode:
    """Tests for --kirchhoff-mode CLI default and L3 full_network propagation.

    The ``--kirchhoff-mode`` flag was added to ``_parsers.py`` with a default
    of ``"cycle_basis"`` and forwarded by ``main.py`` into
    ``model_opts["kirchhoff_mode"]``, which is passed as
    ``opts["model_options"]["kirchhoff_mode"]`` to ``process_options``.
    Inside ``process_options``, the value is conditionally transferred to the
    ``model_opts`` local dict and then to the L3 ``full_network`` level's
    ``model_options`` block via the allow-list filter in
    ``_build_default_cascade_options``.
    """

    def test_default_kirchhoff_mode_emitted_top_level(self):
        """An explicit kirchhoff_mode lands in top-level model_options.

        (The plp2gtopt CLI default is now ``node_angle``; main.py always
        injects ``args.kirchhoff_mode``.  Here we pin ``cycle_basis`` to
        prove an arbitrary value propagates.)
        """
        writer = GTOptWriter(falla_case_parser())
        # Simulate what main.py does: always injects kirchhoff_mode from args.
        writer.process_options(
            {
                "output_dir": "out",
                "method": "sddp",
                "model_options": {"kirchhoff_mode": "cycle_basis"},
            }
        )
        model_opts = writer.planning["options"]["model_options"]
        assert model_opts["kirchhoff_mode"] == "cycle_basis"

    def test_override_kirchhoff_mode_emitted_top_level(self):
        """Explicit node_angle override lands in top-level model_options."""
        writer = GTOptWriter(falla_case_parser())
        writer.process_options(
            {
                "output_dir": "out",
                "method": "sddp",
                "model_options": {"kirchhoff_mode": "node_angle"},
            }
        )
        model_opts = writer.planning["options"]["model_options"]
        assert model_opts["kirchhoff_mode"] == "node_angle"

    def test_kirchhoff_mode_absent_when_not_passed(self):
        """kirchhoff_mode is absent from model_options when not supplied.

        The C++ gtopt runtime has its own default (cycle_basis); plp2gtopt
        must NOT emit an implicit value so that a future C++ default change
        propagates without re-running the converter.
        """
        writer = GTOptWriter(falla_case_parser())
        writer.process_options({"output_dir": "out", "method": "sddp"})
        model_opts = writer.planning["options"]["model_options"]
        assert "kirchhoff_mode" not in model_opts

    def test_l3_full_network_propagates_cycle_basis(self):
        """cascade L3 full_network model_options includes kirchhoff_mode=cycle_basis."""
        writer = GTOptWriter(falla_case_parser())
        writer.process_options(
            {
                "output_dir": "out",
                "method": "cascade",
                "model_options": {"kirchhoff_mode": "cycle_basis"},
            }
        )
        levels = writer.planning["options"]["cascade_options"]["level_array"]
        l3 = levels[3]
        assert l3["name"] == "full_network_lossless"
        assert l3["model_options"]["kirchhoff_mode"] == "cycle_basis"
        l4 = levels[4]
        assert l4["name"] == "full_network"
        assert l4["model_options"]["kirchhoff_mode"] == "cycle_basis"

    def test_l3_full_network_propagates_node_angle(self):
        """cascade L3 full_network model_options includes kirchhoff_mode=node_angle."""
        writer = GTOptWriter(falla_case_parser())
        writer.process_options(
            {
                "output_dir": "out",
                "method": "cascade",
                "model_options": {"kirchhoff_mode": "node_angle"},
            }
        )
        levels = writer.planning["options"]["cascade_options"]["level_array"]
        l3 = levels[3]
        assert l3["name"] == "full_network_lossless"
        assert l3["model_options"]["kirchhoff_mode"] == "node_angle"
        l4 = levels[4]
        assert l4["name"] == "full_network"
        assert l4["model_options"]["kirchhoff_mode"] == "node_angle"

    def test_l3_lossless_follows_kirchhoff_off(self):
        """With Kirchhoff off, L3 must not be tighter than L4 (#1107 class)."""
        cascade = default_cascade_options(
            {"use_kirchhoff": False, "kirchhoff_mode": "node_angle"},
            {"max_iterations": 10},
        )
        levels = cascade["level_array"]
        assert [lvl["name"] for lvl in levels][3:] == [
            "full_network_lossless",
            "full_network",
        ]
        l3_mo = levels[3]["model_options"]
        assert l3_mo["use_kirchhoff"] is False
        assert l3_mo["kirchhoff_mode"] == "node_angle"
        assert l3_mo["use_line_losses"] is False
        assert levels[4]["model_options"]["use_kirchhoff"] is False
        assert levels[4]["model_options"]["use_line_losses"] is True

    @pytest.mark.parametrize(
        "model_opts",
        [
            {},
            {"use_line_losses": False},
            {"line_losses_mode": "none"},
            {"line_losses_mode": "tangent_signed_flow"},
        ],
    )
    def test_every_level_states_lossless(self, model_opts):
        """``lossless`` explicit on every level; only the final one false.

        Cascade levels inherit ``model_options`` cumulatively, so a
        ``lossless = true`` left unstated on the final level would carry
        over from the relaxation levels.  A lossless case drops L3, so
        the level count differs.
        """
        levels = default_cascade_options(model_opts, {"max_iterations": 10})[
            "level_array"
        ]
        flags = [lvl["model_options"].get("lossless") for lvl in levels]
        assert flags == [True] * (len(levels) - 1) + [False]
        assert levels[-1]["name"] == "full_network"
        # the single-bus relaxations are lossless too
        assert levels[0]["model_options"] == {
            "use_single_bus": True,
            "lossless": True,
        }
        assert levels[1]["model_options"] == levels[0]["model_options"]

    def test_final_level_follows_a_lossless_case(self):
        """A case that asks for a lossless run keeps it on the final level."""
        levels = default_cascade_options({"lossless": True}, {"max_iterations": 10})[
            "level_array"
        ]
        assert all(lvl["model_options"]["lossless"] is True for lvl in levels)

    def test_l3_lossless_kirchhoff_on_by_default(self):
        """Without use_kirchhoff in the case, L3 and L4 state gtopt's default."""
        levels = default_cascade_options({}, {"max_iterations": 10})["level_array"]
        assert levels[3]["model_options"]["use_kirchhoff"] is True
        assert levels[4]["model_options"]["use_kirchhoff"] is True

    @pytest.mark.parametrize(
        "model_opts",
        [{"use_line_losses": False}, {"line_losses_mode": "none"}],
    )
    def test_lossless_case_drops_l3(self, model_opts):
        """A lossless case gets 4 levels: L3 would duplicate L4."""
        cascade = default_cascade_options(model_opts, {"max_iterations": 10})
        levels = cascade["level_array"]
        assert [lvl["name"] for lvl in levels] == [
            "warmup",
            "uninodal",
            "transport",
            "full_network",
        ]
        assert [lvl["uid"] for lvl in levels] == [1, 2, 3, 4]
        # Global budget: warmup 2x + 3 levels x total_iter.
        assert cascade["sddp_options"]["max_iterations"] == 50
        l4_mo = levels[3]["model_options"]
        assert l4_mo["use_kirchhoff"] is True
        assert l4_mo.get("use_line_losses") is not True

    def test_l0_l1_l2_do_not_inherit_kirchhoff_mode(self):
        """L0/L1/L2 model_options do NOT include kirchhoff_mode (single-bus levels).

        L0 (warmup) and L1 (uninodal) force use_single_bus=True and do not
        need kirchhoff_mode.  L2 (transport) explicitly sets use_kirchhoff=False
        so kirchhoff_mode is irrelevant.  Only L3 (full_network) should carry it.
        """
        writer = GTOptWriter(falla_case_parser())
        writer.process_options(
            {
                "output_dir": "out",
                "method": "cascade",
                "model_options": {"kirchhoff_mode": "cycle_basis"},
            }
        )
        levels = writer.planning["options"]["cascade_options"]["level_array"]
        for lvl in levels[:3]:  # L0, L1, L2
            assert "kirchhoff_mode" not in lvl.get("model_options", {}), (
                f"Level {lvl['name']} should not contain kirchhoff_mode"
            )


# ``TestBuildStageToPhaseMap`` retired in 2026-05 along with
# ``GTOptWriter._build_stage_to_phase_map`` (was only used to wire
# hot-start cuts into CSV, a path now retired in favour of Parquet).


class TestProcessVariableScales:
    """Tests for GTOptWriter.process_variable_scales."""

    def test_reservoir_auto_scale(self, tmp_path):
        """auto_reservoir_energy_scale adds reservoir energy+flow scale entries."""
        parser = PLPParser({"input_dir": _PLPMin1Bus})
        parser.parse_all()
        writer = GTOptWriter(parser)
        opts = _make_opts(tmp_path)
        writer.to_json(opts)

        # Inject a reservoir to test scaling
        writer.planning["system"]["reservoir_array"] = [{"uid": 1, "name": "rsv1"}]
        writer.planning["options"] = {}

        # Mock central_parser with energy_scale
        cp = MagicMock()
        cp.centrals = [{"name": "rsv1", "type": "embalse", "energy_scale": 0.001}]
        writer.parser.parsed_data["central_parser"] = cp

        writer.process_variable_scales({**opts, "auto_reservoir_energy_scale": True})
        scales = writer.planning["options"].get("variable_scales", [])
        rsv_scales = [s for s in scales if s["class_name"] == "Reservoir"]
        assert len(rsv_scales) == 2  # energy + flow
        assert rsv_scales[0]["variable"] == "energy"
        assert rsv_scales[1]["variable"] == "flow"

    def test_battery_auto_scale(self, tmp_path):
        """auto_battery_energy_scale adds battery scale entries."""
        parser = PLPParser({"input_dir": _PLPMin1Bus})
        parser.parse_all()
        writer = GTOptWriter(parser)
        opts = _make_opts(tmp_path)
        writer.to_json(opts)

        writer.planning["system"]["battery_array"] = [{"uid": 1, "name": "bat1"}]
        writer.planning["options"] = {}

        writer.process_variable_scales({**opts, "auto_battery_energy_scale": True})
        scales = writer.planning["options"].get("variable_scales", [])
        bat_scales = [s for s in scales if s["class_name"] == "Battery"]
        assert len(bat_scales) == 2
        bat_energy = [s for s in bat_scales if s["variable"] == "energy"]
        bat_flow = [s for s in bat_scales if s["variable"] == "flow"]
        assert len(bat_energy) == 1
        assert bat_energy[0]["scale"] == 0.01
        assert len(bat_flow) == 1
        assert bat_flow[0]["scale"] == 0.01

    def test_file_scales_merged(self, tmp_path):
        """File-based scales are loaded and merged."""
        parser = PLPParser({"input_dir": _PLPMin1Bus})
        parser.parse_all()
        writer = GTOptWriter(parser)
        opts = _make_opts(tmp_path)
        writer.to_json(opts)
        writer.planning["options"] = {}

        scales_file = tmp_path / "scales.json"
        scales_file.write_text(
            json.dumps(
                [
                    {
                        "class_name": "Generator",
                        "variable": "power",
                        "uid": 1,
                        "scale": 0.5,
                    }
                ]
            )
        )
        writer.process_variable_scales(
            {**opts, "variable_scales_file": str(scales_file)}
        )
        scales = writer.planning["options"].get("variable_scales", [])
        assert any(s["class_name"] == "Generator" for s in scales)

    def test_no_scales_when_disabled(self, tmp_path):
        """No variable_scales when nothing is enabled."""
        parser = PLPParser({"input_dir": _PLPMin1Bus})
        parser.parse_all()
        writer = GTOptWriter(parser)
        opts = _make_opts(tmp_path)
        writer.to_json(opts)
        writer.planning["options"] = {}

        writer.process_variable_scales(opts)
        assert "variable_scales" not in writer.planning.get("options", {})


# ---------------------------------------------------------------------------
# Falla → Demand fcost mapping
# ---------------------------------------------------------------------------


class TestFallaFcost:
    """Test falla central → demand fcost mapping."""

    def _make_writer_with_fallas(self, falla_centrals):
        """Create a GTOptWriter with mock central_parser containing fallas."""
        mock_parser = MagicMock(spec=PLPParser)
        mock_cp = MagicMock()
        mock_cp.centrals = falla_centrals
        mock_parser.parsed_data = {"central_parser": mock_cp}
        writer = GTOptWriter(mock_parser)
        return writer

    def test_falla_by_bus_basic(self):
        """Single falla per bus returns the falla central."""
        writer = self._make_writer_with_fallas(
            [
                {"name": "FALLA_001", "type": "falla", "bus": 1, "gcost": 406.0},
                {"name": "FALLA_002", "type": "falla", "bus": 2, "gcost": 500.0},
            ]
        )
        result = writer._falla_by_bus()
        assert result[1]["gcost"] == 406.0
        assert result[2]["gcost"] == 500.0

    def test_falla_by_bus_min_on_same_bus(self):
        """Multiple fallas on same bus: smallest gcost wins."""
        writer = self._make_writer_with_fallas(
            [
                {"name": "FALLA_001_A", "type": "falla", "bus": 1, "gcost": 500.0},
                {"name": "FALLA_001_B", "type": "falla", "bus": 1, "gcost": 300.0},
                {"name": "FALLA_001_C", "type": "falla", "bus": 1, "gcost": 800.0},
            ]
        )
        result = writer._falla_by_bus()
        assert result[1]["gcost"] == 300.0
        assert result[1]["name"] == "FALLA_001_B"

    def test_falla_by_bus_skips_bus_zero(self):
        """Falla centrals with bus <= 0 are ignored."""
        writer = self._make_writer_with_fallas(
            [
                {"name": "FALLA_NOBUS", "type": "falla", "bus": 0, "gcost": 100.0},
                {"name": "FALLA_NEG", "type": "falla", "bus": -1, "gcost": 100.0},
                {"name": "FALLA_OK", "type": "falla", "bus": 3, "gcost": 200.0},
            ]
        )
        result = writer._falla_by_bus()
        assert 3 in result
        assert 0 not in result

    def test_falla_by_bus_skips_non_falla(self):
        """Non-falla centrals are ignored."""
        writer = self._make_writer_with_fallas(
            [
                {"name": "GEN1", "type": "termica", "bus": 1, "gcost": 50.0},
                {"name": "FALLA_001", "type": "falla", "bus": 1, "gcost": 406.0},
            ]
        )
        result = writer._falla_by_bus()
        assert result[1]["gcost"] == 406.0

    def test_falla_by_bus_empty_when_no_centrals(self):
        """No central_parser → empty mapping."""
        mock_parser = MagicMock(spec=PLPParser)
        mock_parser.parsed_data = {}
        writer = GTOptWriter(mock_parser)
        assert not writer._falla_by_bus()

    def test_process_demands_uniform_falla_is_the_global(self, tmp_path):
        """One falla cost → demand_fail_cost carries it, no per-demand fcost."""
        parser = PLPParser({"input_dir": _PLPMin1Bus})
        parser.parse_all()
        writer = GTOptWriter(parser)
        writer.to_json(_make_opts(tmp_path))

        fallas = [
            c
            for c in parser.parsed_data["central_parser"].centrals
            if c.get("type") == "falla"
        ]
        assert len({c["gcost"] for c in fallas}) == 1
        model = writer.planning["options"]["model_options"]
        assert model["demand_fail_cost"] == pytest.approx(fallas[0]["gcost"])
        demand_array = writer.planning["system"]["demand_array"]
        assert demand_array
        assert all("fcost" not in d for d in demand_array)


class TestWriteFcostParquet:
    """Test Demand/fcost generation from falla cost schedules."""

    def _make_mocks(self, fallas, cost_entries, stages):
        """Build mock parsers for falla+cost+stage data."""
        mock_cp = MagicMock()
        mock_cp.centrals = fallas

        mock_cost = MagicMock()
        mock_cost.get_cost_by_name = lambda name: next(
            (
                {
                    "cost": np.array(e["cost"], dtype=np.float64),
                    "stage": np.array(e["stage"], dtype=np.int32),
                }
                for e in cost_entries
                if e["name"] == name
            ),
            None,
        )

        mock_stage = MagicMock()
        mock_stage.items = [{"number": s} for s in stages]

        return mock_cost, mock_stage, mock_cp

    @staticmethod
    def _falla_by_bus(fallas):
        """Replicate GTOptWriter._falla_by_bus logic for test falla lists."""
        result = {}
        for c in fallas:
            if c.get("type") != "falla":
                continue
            bus = c.get("bus", 0)
            if bus <= 0:
                continue
            prev = result.get(bus)
            if prev is None or c.get("gcost", 0.0) < prev.get("gcost", 0.0):
                result[bus] = c
        return result

    def test_writes_parquet_with_schedule(self, tmp_path):
        """Falla with cost schedule produces Demand/fcost.parquet."""
        import pandas as pd
        from plp2gtopt.demand_writer import DemandWriter

        fallas = [
            {"name": "FALLA_1", "type": "falla", "bus": 1, "gcost": 400.0},
        ]
        costs = [
            {"name": "FALLA_1", "stage": [1, 2, 3], "cost": [400.0, 450.0, 500.0]},
        ]
        cost_p, stage_p, central_p = self._make_mocks(fallas, costs, stages=[1, 2, 3])
        demand_array = [{"uid": 1, "name": "d1", "bus": 1}]
        falla_by_bus = self._falla_by_bus(fallas)
        opts = {"output_dir": tmp_path, "compression": "snappy"}
        dw = DemandWriter(options=opts)

        filed = dw.write_fcost(demand_array, falla_by_bus, cost_p, stage_p, central_p)

        assert 1 in filed
        parquet_path = tmp_path / "Demand" / "fcost.parquet"
        assert parquet_path.exists()
        df = pd.read_parquet(parquet_path)
        # Long layout: [stage, uid, value].
        assert "stage" in df.columns
        assert "uid" in df.columns and "value" in df.columns
        assert 1 in set(df["uid"])
        u1 = df[df["uid"] == 1].reset_index(drop=True)
        assert list(u1["value"]) == [400.0, 450.0, 500.0]

    def test_constant_schedule_stays_scalar(self, tmp_path):
        """Falla whose schedule equals base gcost → no file, stays scalar."""
        from plp2gtopt.demand_writer import DemandWriter

        fallas = [
            {"name": "FALLA_1", "type": "falla", "bus": 1, "gcost": 400.0},
        ]
        costs = [
            {"name": "FALLA_1", "stage": [1, 2, 3], "cost": [400.0, 400.0, 400.0]},
        ]
        cost_p, stage_p, central_p = self._make_mocks(fallas, costs, stages=[1, 2, 3])
        demand_array = [{"uid": 1, "name": "d1", "bus": 1}]
        falla_by_bus = self._falla_by_bus(fallas)
        opts = {"output_dir": tmp_path, "compression": "snappy"}
        dw = DemandWriter(options=opts)

        filed = dw.write_fcost(demand_array, falla_by_bus, cost_p, stage_p, central_p)

        assert not filed  # No file written

    def test_multiple_fallas_min_per_stage(self, tmp_path):
        """Multiple fallas on same bus → element-wise min cost per stage."""
        import pandas as pd
        from plp2gtopt.demand_writer import DemandWriter

        fallas = [
            {"name": "FALLA_A", "type": "falla", "bus": 1, "gcost": 500.0},
            {"name": "FALLA_B", "type": "falla", "bus": 1, "gcost": 400.0},
        ]
        costs = [
            {"name": "FALLA_A", "stage": [1, 2, 3], "cost": [300.0, 600.0, 500.0]},
            {"name": "FALLA_B", "stage": [1, 2, 3], "cost": [500.0, 400.0, 450.0]},
        ]
        cost_p, stage_p, central_p = self._make_mocks(fallas, costs, stages=[1, 2, 3])
        demand_array = [{"uid": 1, "name": "d1", "bus": 1}]
        falla_by_bus = self._falla_by_bus(fallas)
        opts = {"output_dir": tmp_path, "compression": "snappy"}
        dw = DemandWriter(options=opts)

        filed = dw.write_fcost(demand_array, falla_by_bus, cost_p, stage_p, central_p)

        assert 1 in filed
        df = pd.read_parquet(tmp_path / "Demand" / "fcost.parquet")
        # Long layout: filter to uid==1, read value column.
        assert 1 in set(df["uid"])
        u1 = df[df["uid"] == 1].reset_index(drop=True)
        # min(300,500)=300, min(600,400)=400, min(500,450)=450
        assert list(u1["value"]) == [300.0, 400.0, 450.0]

    def test_falla_without_schedule_uses_constant(self, tmp_path):
        """Falla with no cost schedule contributes its constant gcost."""
        import pandas as pd
        from plp2gtopt.demand_writer import DemandWriter

        fallas = [
            {"name": "FALLA_A", "type": "falla", "bus": 1, "gcost": 300.0},
            {"name": "FALLA_B", "type": "falla", "bus": 1, "gcost": 500.0},
        ]
        # Only FALLA_B has a schedule; FALLA_A uses constant 300.0
        costs = [
            {"name": "FALLA_B", "stage": [1, 2, 3], "cost": [200.0, 600.0, 500.0]},
        ]
        cost_p, stage_p, central_p = self._make_mocks(fallas, costs, stages=[1, 2, 3])
        demand_array = [{"uid": 1, "name": "d1", "bus": 1}]
        falla_by_bus = self._falla_by_bus(fallas)
        opts = {"output_dir": tmp_path, "compression": "snappy"}
        dw = DemandWriter(options=opts)

        filed = dw.write_fcost(demand_array, falla_by_bus, cost_p, stage_p, central_p)

        assert 1 in filed
        df = pd.read_parquet(tmp_path / "Demand" / "fcost.parquet")
        # Long layout: filter to uid==1, read value column.
        assert 1 in set(df["uid"])
        u1 = df[df["uid"] == 1].reset_index(drop=True)
        # min(300,200)=200, min(300,600)=300, min(300,500)=300
        assert list(u1["value"]) == [200.0, 300.0, 300.0]

    def test_no_cost_parser_returns_empty(self, tmp_path):
        """No cost_parser → no file written."""
        from plp2gtopt.demand_writer import DemandWriter

        fallas = [
            {"name": "FALLA_1", "type": "falla", "bus": 1, "gcost": 400.0},
        ]
        demand_array = [{"uid": 1, "name": "d1", "bus": 1}]
        falla_by_bus = self._falla_by_bus(fallas)
        opts = {"output_dir": tmp_path, "compression": "snappy"}
        dw = DemandWriter(options=opts)

        filed = dw.write_fcost(demand_array, falla_by_bus, None, None, None)

        assert not filed

    def test_parquet_has_stage_index_only(self, tmp_path):
        """Parquet file has 'stage' column but no 'block' column (T-indexed)."""
        import pandas as pd
        from plp2gtopt.demand_writer import DemandWriter

        fallas = [
            {"name": "FALLA_1", "type": "falla", "bus": 1, "gcost": 400.0},
        ]
        costs = [
            {"name": "FALLA_1", "stage": [1, 2], "cost": [400.0, 500.0]},
        ]
        cost_p, stage_p, central_p = self._make_mocks(fallas, costs, stages=[1, 2])
        demand_array = [{"uid": 1, "name": "d1", "bus": 1}]
        falla_by_bus = self._falla_by_bus(fallas)
        opts = {"output_dir": tmp_path, "compression": "snappy"}
        dw = DemandWriter(options=opts)

        dw.write_fcost(demand_array, falla_by_bus, cost_p, stage_p, central_p)

        df = pd.read_parquet(tmp_path / "Demand" / "fcost.parquet")
        assert "stage" in df.columns
        assert "block" not in df.columns
        assert df["stage"].dtype == "int32"


# ── Per-segment seepage / discharge_limit feasibility validation ──────────


class TestValidatePiecewiseSegments:
    """Per-segment feasibility check on the synthesised planning dict.

    Mirrors the C++ side's `validate_planning.cpp::check_piecewise_feasibility`
    so PLP authors get the same actionable warning whether they're
    hand-writing JSON or generating it from PLP.  Warn-only — does not
    abort.  Schedule-form (vector / file) emin/emax/fmin/fmax are
    skipped (deferred to load-time).
    """

    @staticmethod
    def _planning_with(seepages=None, discharge_limits=None):
        return {
            "system": {
                "reservoir_array": [
                    {"uid": 1, "name": "r1", "emin": 100.0, "emax": 1000.0},
                ],
                "waterway_array": [
                    {"uid": 10, "name": "w1", "fmin": 0.0, "fmax": 100.0},
                ],
                "reservoir_seepage_array": seepages or [],
                "reservoir_discharge_limit_array": discharge_limits or [],
            },
        }

    def test_clean_seepage_emits_no_warning(self):
        from plp2gtopt.gtopt_writer import _validate_piecewise_segments

        # f(efin) over [100, 1000] = constant + slope·efin.
        # seg 0: f(100)=0, f(500)=4 ∈ [0, 100] ✓
        # seg 1: f(500)=4, f(1000)=29 ∈ [0, 100] ✓
        planning = self._planning_with(
            seepages=[
                {
                    "name": "seep1",
                    "reservoir": 1,
                    "waterway": 10,
                    "segments": [
                        {"volume": 100, "slope": 0.01, "constant": -1.0},
                        {"volume": 500, "slope": 0.05, "constant": -21.0},
                    ],
                },
            ],
        )
        assert not _validate_piecewise_segments(planning)

    def test_seepage_below_fmin_warns(self):
        from plp2gtopt.gtopt_writer import _validate_piecewise_segments

        # f(100) = -5 + 0.01·100 = -4 < fmin=0.  The same input also
        # fails the q(emin)=0 check (q(100) = -4 ≠ 0), so two warnings
        # fire; assert that the fmin one is among them.
        planning = self._planning_with(
            seepages=[
                {
                    "name": "seep1",
                    "reservoir": 1,
                    "waterway": 10,
                    "segments": [
                        {"volume": 100, "slope": 0.01, "constant": -5.0},
                    ],
                },
            ],
        )
        warns = _validate_piecewise_segments(planning)
        fmin_warns = [w for w in warns if "fmin" in w and "segment 0" in w]
        assert len(fmin_warns) == 1
        assert "seep1" in fmin_warns[0]

    def test_seepage_above_fmax_warns(self):
        from plp2gtopt.gtopt_writer import _validate_piecewise_segments

        # f(100) = 10 + 0.2·100 = 30 ∈ [0, 100] ✓ (lower bound ok)
        # f(1000) = 10 + 0.2·1000 = 210 > fmax=100 ✗
        # The same input also fails the q(emin)=0 check (q(100) = 30 ≠
        # 0), so two warnings fire; assert that the fmax one is among
        # them.
        planning = self._planning_with(
            seepages=[
                {
                    "name": "seep1",
                    "reservoir": 1,
                    "waterway": 10,
                    "segments": [
                        {"volume": 100, "slope": 0.20, "constant": 10.0},
                    ],
                },
            ],
        )
        warns = _validate_piecewise_segments(planning)
        fmax_warns = [w for w in warns if "fmax" in w]
        assert len(fmax_warns) == 1
        assert "seep1" in fmax_warns[0]

    def test_seepage_q_at_emin_nonzero_single_segment_warns_no_fix(self):
        from plp2gtopt.gtopt_writer import _validate_piecewise_segments

        # Single segment with q(efin=100) = -0.5 + 0.01·100 = 0.5 m³/s.
        # The validator can't auto-anchor (no second segment to preserve
        # continuity with), so it emits a "cannot auto-anchor (single
        # segment)" warning and leaves the data unchanged.
        planning = self._planning_with(
            seepages=[
                {
                    "name": "seep1",
                    "reservoir": 1,
                    "waterway": 10,
                    "segments": [
                        {"volume": 100, "slope": 0.01, "constant": -0.5},
                    ],
                },
            ],
        )
        warns = _validate_piecewise_segments(planning)
        anchor_warns = [w for w in warns if "qfilt(efin=emin" in w]
        assert len(anchor_warns) == 1
        assert "single segment" in anchor_warns[0]
        # Coefficients are NOT mutated when auto-anchor is impossible.
        seg = planning["system"]["reservoir_seepage_array"][0]["segments"][0]
        assert seg["slope"] == 0.01
        assert seg["constant"] == -0.5

    def test_seepage_anchor_floor_when_emin_not_strict(self):
        from plp2gtopt.gtopt_writer import _validate_piecewise_segments

        # strict_storage_emin = false: efin >= 0, so the anchor is 0.
        # q(0) = -0.5 ≠ 0; q(500) = 4.5 kept -> slope 0.009, constant 0.
        def planning(strict):
            out = self._planning_with(
                seepages=[
                    {
                        "name": "seep1",
                        "reservoir": 1,
                        "waterway": 10,
                        "segments": [
                            {"volume": 0, "slope": 0.01, "constant": -0.5},
                            {"volume": 500, "slope": 0.02, "constant": -5.5},
                        ],
                    },
                ],
            )
            out["options"] = {"model_options": {"strict_storage_emin": strict}}
            return out

        floor = planning(False)
        warns = _validate_piecewise_segments(floor)
        assert any("qfilt(efin=0, emin=100)" in w for w in warns)
        seg0 = floor["system"]["reservoir_seepage_array"][0]["segments"][0]
        assert seg0["slope"] == pytest.approx(0.009)
        assert seg0["constant"] == 0.0
        # Strict emin (or seepage_anchor = emin): anchored at emin = 100.
        for plan, mode in ((planning(True), "floor"), (planning(False), "emin")):
            warns = _validate_piecewise_segments(plan, mode)
            assert any("qfilt(efin=emin=100)" in w for w in warns)
            seg0 = plan["system"]["reservoir_seepage_array"][0]["segments"][0]
            assert seg0["slope"] == pytest.approx(4.5 / 400.0)
            assert seg0["constant"] == pytest.approx(-100 * 4.5 / 400.0)

    def test_seepage_q_at_emin_nonzero_two_segments_auto_anchored(self):
        from plp2gtopt.gtopt_writer import _validate_piecewise_segments

        # First segment: q(emin=100) = 2 + 0.05·100 = 7 m³/s ≠ 0.
        # Second segment starts at vol=500 → continuity anchor point.
        # Auto-anchor target:
        #   q_at_seg2 = 2 + 0.05·500 = 27
        #   new_slope = 27 / (500 - 100) = 0.0675
        #   new_constant = -0.0675 · 100 = -6.75
        planning = self._planning_with(
            seepages=[
                {
                    "name": "seep1",
                    "reservoir": 1,
                    "waterway": 10,
                    "segments": [
                        {"volume": 100, "slope": 0.05, "constant": 2.0},
                        {"volume": 500, "slope": 0.10, "constant": -20.0},
                    ],
                },
            ],
        )
        warns = _validate_piecewise_segments(planning)
        anchor_warns = [w for w in warns if "auto-anchored" in w]
        assert len(anchor_warns) == 1
        assert "seep1" in anchor_warns[0]
        # Segments mutated in place — verify the fixed coefficients.
        seg0 = planning["system"]["reservoir_seepage_array"][0]["segments"][0]
        assert seg0["slope"] == pytest.approx(0.0675)
        assert seg0["constant"] == pytest.approx(-6.75)
        # Sanity: the rebuilt curve now yields q(emin=100) ≈ 0
        assert seg0["constant"] + seg0["slope"] * 100 == pytest.approx(0.0, abs=1e-12)

    def test_seepage_q_at_emin_zero_emits_no_warning(self):
        from plp2gtopt.gtopt_writer import _validate_piecewise_segments

        # First segment perfectly anchored at q(emin=100) = 0:
        # constant + slope·100 = -1 + 0.01·100 = 0.0 ✓
        # No warnings should fire (this also exercises the path that
        # CIPRESES auto-rebuild produces).
        planning = self._planning_with(
            seepages=[
                {
                    "name": "seep1",
                    "reservoir": 1,
                    "waterway": 10,
                    "segments": [
                        {"volume": 100, "slope": 0.01, "constant": -1.0},
                    ],
                },
            ],
        )
        assert not _validate_piecewise_segments(planning)

    def test_clean_discharge_limit_emits_no_warning(self):
        from plp2gtopt.gtopt_writer import _validate_piecewise_segments

        # f(efin) over [100, 1000] = -100 + 1·efin → [0, 900] all ≥ 0 ✓
        planning = self._planning_with(
            discharge_limits=[
                {
                    "name": "ddl1",
                    "reservoir": 1,
                    "waterway": 10,
                    "segments": [
                        {"volume": 100, "slope": 1.0, "intercept": -100.0},
                    ],
                },
            ],
        )
        assert not _validate_piecewise_segments(planning)

    def test_discharge_limit_negative_warns(self):
        from plp2gtopt.gtopt_writer import _validate_piecewise_segments

        # f(100) = -3 + 0.02·100 = -1 < 0
        planning = self._planning_with(
            discharge_limits=[
                {
                    "name": "ddl1",
                    "reservoir": 1,
                    "waterway": 10,
                    "segments": [
                        {"volume": 100, "slope": 0.02, "intercept": -3.0},
                    ],
                },
            ],
        )
        warns = _validate_piecewise_segments(planning)
        assert len(warns) == 1
        assert "ddl1" in warns[0]
        assert "negative" in warns[0]

    def test_schedule_form_emin_defers(self):
        from plp2gtopt.gtopt_writer import _validate_piecewise_segments

        # Replace scalar emin with a vector schedule — validation
        # must skip segment feasibility (deferred to per-stage load).
        planning = self._planning_with(
            seepages=[
                {
                    "name": "seep1",
                    "reservoir": 1,
                    "waterway": 10,
                    "segments": [
                        # Obviously infeasible if emin were 0 — but
                        # vector emin defers, so no warning.
                        {"volume": 0, "slope": 0.01, "constant": -50.0},
                    ],
                },
            ],
        )
        planning["system"]["reservoir_array"][0]["emin"] = [100.0, 200.0]
        assert not _validate_piecewise_segments(planning)

    def test_missing_reservoir_skips(self):
        from plp2gtopt.gtopt_writer import _validate_piecewise_segments

        # Seepage references a non-existent reservoir uid → skip
        # (referential integrity is checked elsewhere).
        planning = self._planning_with(
            seepages=[
                {
                    "name": "seep1",
                    "reservoir": 999,
                    "waterway": 10,
                    "segments": [{"volume": 0, "slope": 0.0, "constant": -5.0}],
                },
            ],
        )
        assert not _validate_piecewise_segments(planning)

    def test_empty_segments_skips(self):
        from plp2gtopt.gtopt_writer import _validate_piecewise_segments

        planning = self._planning_with(
            seepages=[
                {
                    "name": "seep1",
                    "reservoir": 1,
                    "waterway": 10,
                    "segments": [],
                },
            ],
        )
        assert not _validate_piecewise_segments(planning)


def test_to_json_flow_ramp_option(tmp_path):
    """``--flow-ramp`` attaches a ``flow_ramp`` object to the named turbine
    in the written system; other turbines are untouched."""
    parser = PLPParser({"input_dir": _CASES_DIR / "plp_min_hydro"})
    parser.parse_all()
    base = GTOptWriter(parser).to_json(_make_opts(tmp_path, "base"))
    turbines = base["system"].get("turbine_array", [])
    assert turbines, "plp_min_hydro must carry a turbine"
    assert all("flow_ramp" not in t for t in turbines)
    name = turbines[0]["name"]

    parser = PLPParser({"input_dir": _CASES_DIR / "plp_min_hydro"})
    parser.parse_all()
    opts = _make_opts(tmp_path, "ramp")
    opts["flow_ramp"] = [f"{name}:ramp_up=40,daily_band=100"]
    result = GTOptWriter(parser).to_json(opts)
    by_name = {t["name"]: t for t in result["system"]["turbine_array"]}
    assert by_name[name]["flow_ramp"] == {"ramp_up": 40.0, "daily_band": 100.0}
    assert all("flow_ramp" not in t for n, t in by_name.items() if n != name)
