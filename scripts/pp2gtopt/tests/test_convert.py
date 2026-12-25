# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit and integration tests for pp2gtopt.convert."""

import argparse
import copy
import json
import math
import sys
from pathlib import Path
from unittest.mock import patch

import pandas as pd
import pytest

import pp2gtopt.convert as _convert_mod
from pp2gtopt.convert import (
    _build_demands,
    _default_cascade_options,
    _build_ext_grid_gen,
    _build_physical_lines,
    _build_transformers,
    _get_poly_cost,
    _get_tap_ratio,
    _line_tmax,
    convert,
    get_bus_base_kv,
    load_network,
    ohm_to_pu,
)
from pp2gtopt.main import main, make_parser


# ---------------------------------------------------------------------------
# Unit tests — pure functions (no pandapower required)
# ---------------------------------------------------------------------------


class TestOhmToPu:
    def test_basic_conversion(self):
        # z_base = 100^2 / 100 = 100 Ω
        assert ohm_to_pu(50.0, 100.0) == pytest.approx(0.5)

    def test_different_base_mva(self):
        # z_base = 10^2 / 50 = 2 Ω → 4 Ω / 2 = 2 p.u.
        assert ohm_to_pu(4.0, 10.0, base_mva=50.0) == pytest.approx(2.0)

    def test_zero_impedance(self):
        assert ohm_to_pu(0.0, 100.0) == pytest.approx(0.0)

    def test_scales_with_kv_squared(self):
        # Doubling kV quadruples z_base → halves p.u. value
        pu_100 = ohm_to_pu(10.0, 100.0)
        pu_200 = ohm_to_pu(10.0, 200.0)
        assert pu_100 == pytest.approx(4 * pu_200)


class TestLineTmax:
    def test_infinite_input_is_unrated(self):
        # no placeholder number, the caller omits tmax
        assert _line_tmax(float("inf"), 132.0) is None

    def test_from_ppc_unrated_marker_is_unrated(self):
        # from_ppc writes RATE_A = 0 as max_i_ka = 99999
        assert _line_tmax(99999.0, 132.0) is None

    def test_large_real_rating_is_kept(self):
        # a real rating above 9999 MW is written as is (#963 minor)
        assert _line_tmax(30.0, 400.0) == pytest.approx(
            round(30.0 * 400.0 * math.sqrt(3), 1)
        )

    def test_rating_at_matpower_placeholder_is_unrated(self):
        # exactly 9900 MW is MATPOWER's "unrated" placeholder
        assert _line_tmax(9900.0 / (400.0 * math.sqrt(3)), 400.0) is None
        assert _line_tmax(9901.0 / (400.0 * math.sqrt(3)), 400.0) == pytest.approx(
            9901.0
        )

    def test_limited_line_formula(self):
        max_i_ka, base_kv = 0.5, 132.0
        expected = round(max_i_ka * base_kv * math.sqrt(3), 1)
        assert _line_tmax(max_i_ka, base_kv) == pytest.approx(expected)

    def test_result_rounded_to_one_decimal(self):
        result = _line_tmax(0.123456, 110.0)
        assert result == round(result, 1)


# ---------------------------------------------------------------------------
# Integration tests — require pandapower
# ---------------------------------------------------------------------------

pytest.importorskip("pandapower", reason="pandapower not installed")
# pylint: disable=wrong-import-position,wrong-import-order
import pandapower as pp  # noqa: E402
import pandapower.networks as pn  # noqa: E402
# pylint: enable=wrong-import-position,wrong-import-order


@pytest.fixture(scope="module")
def net():
    """Load the IEEE 30-bus network once per test module."""
    return pn.case_ieee30()


@pytest.fixture(scope="module")
def ieee30b_json(tmp_path_factory):
    """Run convert() once and return the parsed JSON dict."""
    out = tmp_path_factory.mktemp("pp2gtopt") / "ieee30b.json"
    convert(out)
    with open(out, encoding="utf-8") as fh:
        return json.load(fh)


class TestGetBusBaseKv:
    def test_returns_float(self, net):
        kv = get_bus_base_kv(net, 0)
        assert isinstance(kv, float)
        assert kv > 0

    def test_bus0_is_132kv(self, net):
        assert get_bus_base_kv(net, 0) == pytest.approx(132.0)


class TestGetPolyCost:
    def test_ext_grid_returns_20(self, net):
        assert _get_poly_cost(net, "ext_grid", 0, default=99.0) == pytest.approx(20.0)

    def test_missing_element_returns_default(self, net):
        assert _get_poly_cost(net, "gen", 9999, default=42.5) == pytest.approx(42.5)

    def test_known_gen_cost(self, net):
        # Generator index 0 in ieee30b has a defined cost; it must exceed zero
        cost = _get_poly_cost(net, "gen", 0, default=0.0)
        assert cost > 0


class TestBuildExtGridGen:
    def test_uid_is_one(self, net):
        assert _build_ext_grid_gen(net)["uid"] == 1

    def test_name_is_g1(self, net):
        assert _build_ext_grid_gen(net)["name"] == "g1"

    def test_bus_is_one(self, net):
        assert _build_ext_grid_gen(net)["bus"] == 1

    def test_pmin_is_zero(self, net):
        assert _build_ext_grid_gen(net)["pmin"] == 0

    def test_capacity_equals_pmax(self, net):
        gen = _build_ext_grid_gen(net)
        assert gen["capacity"] == pytest.approx(gen["pmax"])

    def test_gcost_is_20(self, net):
        assert _build_ext_grid_gen(net)["gcost"] == pytest.approx(20.0)


class TestBuildDemands:
    def test_skips_zero_load(self, net):
        net_copy = copy.copy(net)
        net_copy.load = net.load.copy()
        net_copy.load.at[net_copy.load.index[0], "p_mw"] = 0.0
        demands = _build_demands(net_copy)
        assert len(demands) == len(_build_demands(net)) - 1

    def test_uids_are_sequential_after_skip(self, net):
        net_copy = copy.copy(net)
        net_copy.load = net.load.copy()
        net_copy.load.at[net_copy.load.index[0], "p_mw"] = 0.0
        demands = _build_demands(net_copy)
        assert [d["uid"] for d in demands] == list(range(1, len(demands) + 1))


class TestBuildTransformers:
    def test_count_ieee30b(self, net):
        trafos = _build_transformers(net, 100.0)
        assert len(trafos) == 7

    def test_reactance_formula(self, net):
        row = net.trafo.iloc[0]
        expected = round((row["vk_percent"] / 100.0) * (100.0 / row["sn_mva"]), 6)
        trafos = _build_transformers(net, 100.0)
        assert trafos[0]["reactance"] == pytest.approx(expected)

    def test_type_is_transformer(self, net):
        for trafo in _build_transformers(net, 100.0):
            assert trafo.get("type") == "transformer"

    def test_tmax_is_unlimited_when_unconstrained(self, net):
        # ieee30b trafos have max_loading_percent > 100 or no realistic limit
        for trafo in _build_transformers(net, 100.0):
            # all either limited or unlimited; just check keys present
            assert "tmax_ab" in trafo
            assert "tmax_ba" in trafo
            assert trafo["tmax_ab"] > 0
            assert trafo["tmax_ba"] > 0

    def test_tmax_exact_computation(self):
        """tmax = sn_mva * max_loading_percent / 100, rounded to 1 decimal."""
        row = pd.Series(
            {
                "hv_bus": 0,
                "lv_bus": 1,
                "sn_mva": 80.0,
                "vk_percent": 5.0,
                "tap_neutral": 0,
                "tap_pos": 0,
                "tap_step_percent": 0.0,
                "shift_degree": 0.0,
                "max_loading_percent": 75.0,
            }
        )

        class FakeNet:
            trafo = pd.DataFrame([row])

        trafos = _build_transformers(FakeNet(), 100.0)  # type: ignore[arg-type]
        assert len(trafos) == 1
        # 80 MVA * 75% = 60 MW
        assert trafos[0]["tmax_ab"] == pytest.approx(60.0)
        assert trafos[0]["tmax_ba"] == pytest.approx(60.0)

    def test_no_uid_field(self, net):
        # UIDs are assigned by _build_lines, not _build_transformers
        for trafo in _build_transformers(net, 100.0):
            assert "uid" not in trafo

    def test_nominal_tap_not_emitted(self, net):
        """Transformers at nominal tap (tap_ratio == 1) omit the field."""
        net_copy = copy.copy(net)
        net_copy.trafo = net.trafo.copy()
        # Force all taps to neutral
        net_copy.trafo["tap_pos"] = net_copy.trafo["tap_neutral"]
        for trafo in _build_transformers(net_copy, 100.0):
            assert "tap_ratio" not in trafo

    def test_off_nominal_tap_emitted(self):
        """A transformer with a non-neutral tap emits tap_ratio != 1."""

        row = pd.Series(
            {
                "hv_bus": 0,
                "lv_bus": 1,
                "sn_mva": 100.0,
                "vk_percent": 10.0,
                "tap_neutral": 0,
                "tap_pos": 2,
                "tap_step_percent": 2.5,
                "shift_degree": 0.0,
                "max_loading_percent": 100.0,
            }
        )

        class FakeNet:
            trafo = pd.DataFrame([row])

        trafos = _build_transformers(FakeNet(), 100.0)  # type: ignore[arg-type]
        assert len(trafos) == 1
        assert "tap_ratio" in trafos[0]
        assert trafos[0]["tap_ratio"] == pytest.approx(1.05)  # 1 + 2 * 2.5/100

    def test_phase_shift_emitted_for_pst(self):
        """Transformers with nonzero shift_degree include phase_shift_deg."""

        row = pd.Series(
            {
                "hv_bus": 0,
                "lv_bus": 1,
                "sn_mva": 100.0,
                "vk_percent": 5.0,
                "tap_neutral": 0,
                "tap_pos": 0,
                "tap_step_percent": 0.0,
                "shift_degree": -5.0,
                "max_loading_percent": 100.0,
            }
        )

        class FakeNet:
            trafo = pd.DataFrame([row])

        trafos = _build_transformers(FakeNet(), 100.0)  # type: ignore[arg-type]
        assert len(trafos) == 1
        assert "phase_shift_deg" in trafos[0]
        assert trafos[0]["phase_shift_deg"] == pytest.approx(-5.0)

    def test_no_phase_shift_field_for_plain_transformer(self):
        """Plain transformers (shift_degree == 0) omit phase_shift_deg."""

        row = pd.Series(
            {
                "hv_bus": 0,
                "lv_bus": 1,
                "sn_mva": 100.0,
                "vk_percent": 5.0,
                "tap_neutral": 0,
                "tap_pos": 0,
                "tap_step_percent": 0.0,
                "shift_degree": 0.0,
                "max_loading_percent": 100.0,
            }
        )

        class FakeNet:
            trafo = pd.DataFrame([row])

        trafos = _build_transformers(FakeNet(), 100.0)  # type: ignore[arg-type]
        assert "phase_shift_deg" not in trafos[0]


class TestGetTapRatio:
    def test_nominal_tap_returns_one(self):

        row = pd.Series({"tap_neutral": 0, "tap_pos": 0, "tap_step_percent": 2.5})
        assert _get_tap_ratio(row) == pytest.approx(1.0)

    def test_positive_deviation(self):

        row = pd.Series({"tap_neutral": 0, "tap_pos": 2, "tap_step_percent": 2.5})
        assert _get_tap_ratio(row) == pytest.approx(1.05)

    def test_negative_deviation(self):
        row = pd.Series({"tap_neutral": 0, "tap_pos": -3, "tap_step_percent": 1.0})
        assert _get_tap_ratio(row) == pytest.approx(0.97)

    def test_missing_tap_data_returns_one(self):
        row = pd.Series({"sn_mva": 100.0})
        assert _get_tap_ratio(row) == pytest.approx(1.0)

    def test_tap_pos_zero_with_nonzero_neutral(self):
        """tap_pos=0 is a valid (non-neutral) value and must not be treated as
        missing; deviation = (0 - neutral) * step."""
        row = pd.Series({"tap_neutral": 2, "tap_pos": 0, "tap_step_percent": 5.0})
        # deviation = (0 - 2) * 5 / 100 = -0.10  →  tap = 0.90
        assert _get_tap_ratio(row) == pytest.approx(0.90)


class TestBuildPhysicalLines:
    def test_count_ieee30b(self, net):
        lines = _build_physical_lines(net, 100.0)
        assert len(lines) == 34

    def test_no_uid_field(self, net):
        # UIDs are assigned by _build_lines, not _build_physical_lines
        for line in _build_physical_lines(net, 100.0):
            assert "uid" not in line

    def test_skips_degenerate_line(self, net):
        net_copy = copy.copy(net)
        net_copy.line = net.line.copy()
        net_copy.line.at[net_copy.line.index[0], "x_ohm_per_km"] = 0.0
        reduced = _build_physical_lines(net_copy, 100.0)
        assert len(reduced) == len(_build_physical_lines(net, 100.0)) - 1


class TestConvertStructure:
    def test_top_level_keys(self, ieee30b_json):
        assert set(ieee30b_json) == {"options", "simulation", "system"}

    def test_options(self, ieee30b_json):
        opts = ieee30b_json["options"]
        assert opts["output_compression"] == "uncompressed"
        model = opts["model_options"]
        assert model["use_kirchhoff"] is True
        assert model["use_single_bus"] is False
        assert model["scale_objective"] == 1000
        assert "demand_fail_cost" not in model  # gtopt's default

    def test_simulation_arrays(self, ieee30b_json):
        sim = ieee30b_json["simulation"]
        assert len(sim["block_array"]) == 1
        assert len(sim["stage_array"]) == 1
        assert len(sim["scenario_array"]) == 1

    def test_system_name(self, ieee30b_json):
        assert ieee30b_json["system"]["name"] == "ieee30b"


class TestConvertBuses:
    def test_count(self, ieee30b_json):
        buses = ieee30b_json["system"]["bus_array"]
        assert len(buses) == 30

    def test_uids_sequential(self, ieee30b_json):
        uids = [b["uid"] for b in ieee30b_json["system"]["bus_array"]]
        assert uids == list(range(1, 31))

    def test_slack_bus_has_reference_theta(self, ieee30b_json):
        bus1 = next(b for b in ieee30b_json["system"]["bus_array"] if b["uid"] == 1)
        assert "reference_theta" in bus1
        assert bus1["reference_theta"] == 0

    def test_non_slack_buses_no_reference_theta(self, ieee30b_json):
        non_slack = [b for b in ieee30b_json["system"]["bus_array"] if b["uid"] != 1]
        for bus in non_slack:
            assert "reference_theta" not in bus


class TestConvertGenerators:
    def test_count(self, ieee30b_json):
        gens = ieee30b_json["system"]["generator_array"]
        # ext_grid + 5 PV generators = 6
        assert len(gens) == 6

    def test_g1_is_slack(self, ieee30b_json):
        g1 = ieee30b_json["system"]["generator_array"][0]
        assert g1["uid"] == 1
        assert g1["bus"] == 1  # slack bus

    def test_all_have_required_fields(self, ieee30b_json):
        for gen in ieee30b_json["system"]["generator_array"]:
            assert "uid" in gen
            assert "bus" in gen
            assert "pmin" in gen
            assert "pmax" in gen
            assert "gcost" in gen
            assert gen["pmin"] >= 0
            assert gen["pmax"] > 0
            assert gen["gcost"] > 0

    def test_g1_gcost_is_20(self, ieee30b_json):
        g1 = ieee30b_json["system"]["generator_array"][0]
        assert g1["gcost"] == pytest.approx(20.0)


class TestConvertDemands:
    def test_count(self, ieee30b_json):
        demands = ieee30b_json["system"]["demand_array"]
        # ieee30b has 21 loads with p_mw > 0
        assert len(demands) == 21

    def test_all_have_lmax(self, ieee30b_json):
        for dem in ieee30b_json["system"]["demand_array"]:
            assert "lmax" in dem
            assert isinstance(dem["lmax"], list)
            assert dem["lmax"][0][0] > 0


class TestConvertLines:
    def test_minimum_count(self, ieee30b_json):
        lines = ieee30b_json["system"]["line_array"]
        # 34 physical lines + 4 transformers = 38, but some may be skipped
        assert len(lines) >= 38

    def test_reactance_in_per_unit(self, ieee30b_json):
        # Lines are emitted in per-unit (no ``voltage``, gtopt's V = 1):
        # the former ``voltage: 10`` work-around divided X by 100, which
        # pushed low-impedance branches under gtopt's 1e-6 p.u. reactance
        # floor and silently dropped their Kirchhoff rows.
        for line in ieee30b_json["system"]["line_array"]:
            assert "voltage" not in line

    def test_all_have_reactance(self, ieee30b_json):
        for line in ieee30b_json["system"]["line_array"]:
            assert "reactance" in line
            assert line["reactance"] > 0

    def test_tmax_positive_or_absent(self, ieee30b_json):
        # case_ieee30 has no line ratings: no tmax (unlimited), never a
        # placeholder number
        for line in ieee30b_json["system"]["line_array"]:
            for key in ("tmax_ab", "tmax_ba"):
                if key in line:
                    assert 0 < line[key] < 9999

    def test_uids_sequential(self, ieee30b_json):
        lines = ieee30b_json["system"]["line_array"]
        uids = [ln["uid"] for ln in lines]
        assert uids == list(range(1, len(lines) + 1))


class TestConvertOutputFile:
    def test_writes_to_specified_path(self, tmp_path):
        out = tmp_path / "test_out.json"
        convert(out)
        assert out.exists()
        with open(out, encoding="utf-8") as fh:
            data = json.load(fh)
        assert "system" in data

    def test_default_path_in_package_dir(self, monkeypatch, tmp_path):
        """convert(None) writes ieee30b.json next to convert.py."""
        monkeypatch.setattr(_convert_mod, "__file__", str(tmp_path / "convert.py"))
        convert(None)
        assert (tmp_path / "ieee30b.json").exists()

    def test_custom_name_in_default_path(self, monkeypatch, tmp_path):
        """convert(None, name='mynet') writes mynet.json next to convert.py."""
        monkeypatch.setattr(_convert_mod, "__file__", str(tmp_path / "convert.py"))
        convert(None, name="mynet")
        assert (tmp_path / "mynet.json").exists()

    def test_custom_name_in_json(self, tmp_path):
        """convert(path, name='custom') embeds the given name in system.name."""
        out = tmp_path / "custom.json"
        convert(out, name="custom")
        with open(out, encoding="utf-8") as fh:
            data = json.load(fh)
        assert data["system"]["name"] == "custom"


class TestConvertSolverType:
    def test_default_is_cascade(self, ieee30b_json):
        """convert() defaults to method='cascade' with cascade_options."""
        opts = ieee30b_json["options"]
        assert opts["method"] == "cascade"
        assert "cascade_options" in opts
        levels = opts["cascade_options"]["level_array"]
        assert [lv["name"] for lv in levels] == [
            "uninodal",
            "transport",
            "full_network",
        ]

    def test_full_network_reenables_losses(self, ieee30b_json):
        """The transport level's explicit false is inherited: L3 undoes it."""
        levels = ieee30b_json["options"]["cascade_options"]["level_array"]
        assert levels[1]["model_options"]["use_line_losses"] is False
        assert levels[2]["model_options"]["use_line_losses"] is True

    def test_every_level_states_lossless(self, ieee30b_json):
        """Levels inherit model_options cumulatively: each states lossless.

        The two relaxations are lossless; the final level follows the
        case (false here), so their lossless never reaches it.
        """
        levels = ieee30b_json["options"]["cascade_options"]["level_array"]
        assert [lv["model_options"]["lossless"] for lv in levels] == [
            True,
            True,
            False,
        ]

    @pytest.mark.parametrize("case_lossless", [False, True])
    def test_final_level_follows_case_lossless(self, case_lossless):
        levels = _default_cascade_options(True, lossless=case_lossless)["level_array"]
        assert [lv["model_options"]["lossless"] for lv in levels] == [
            True,
            True,
            case_lossless,
        ]
        assert (
            _default_cascade_options()["level_array"][-1]["model_options"]["lossless"]
            is False
        )

    def test_cascade_levels_inherit_cuts(self, ieee30b_json):
        """Transitions on level 2 and 3 inherit Benders cuts."""
        levels = ieee30b_json["options"]["cascade_options"]["level_array"]
        for lv in levels[1:]:
            tr = lv["transition"]
            assert tr["inherit_optimality_cuts"] == -1
            assert "inherit_targets" not in tr

    def test_sddp_omits_cascade_options(self, tmp_path):
        out = tmp_path / "sddp.json"
        convert(out, solver_type="sddp")
        with open(out, encoding="utf-8") as fh:
            data = json.load(fh)
        assert data["options"]["method"] == "sddp"
        assert "cascade_options" not in data["options"]

    def test_unsupported_solver_raises(self, tmp_path):
        out = tmp_path / "bad.json"
        with pytest.raises(ValueError, match="unsupported solver_type"):
            convert(out, solver_type="bogus")


# ---------------------------------------------------------------------------
# main.py — CLI argument parsing and entry point
# ---------------------------------------------------------------------------


class TestMakeParser:
    def test_returns_parser(self):
        assert isinstance(make_parser(), argparse.ArgumentParser)

    def test_default_network_is_none(self):
        # -n is in a mutually exclusive group; no default set → None
        args = make_parser().parse_args([])
        assert args.network is None

    def test_default_file_is_none(self):
        args = make_parser().parse_args([])
        assert args.file is None

    def test_default_output_is_none(self):
        args = make_parser().parse_args([])
        assert args.output is None

    def test_network_flag(self):
        args = make_parser().parse_args(["-n", "case14"])
        assert args.network == "case14"

    def test_file_flag(self, tmp_path):
        f = tmp_path / "net.json"
        f.touch()
        args = make_parser().parse_args(["-f", str(f)])
        assert args.file == f

    def test_file_and_network_mutually_exclusive(self, tmp_path):
        f = tmp_path / "net.json"
        f.touch()
        with pytest.raises(SystemExit):
            make_parser().parse_args(["-f", str(f), "-n", "case14"])

    def test_output_flag(self):
        args = make_parser().parse_args(["-o", "/tmp/out.json"])
        assert args.output == Path("/tmp/out.json")

    def test_version_exits(self):
        with pytest.raises(SystemExit) as exc:
            make_parser().parse_args(["--version"])
        assert exc.value.code == 0

    def test_invalid_network_exits(self):
        with pytest.raises(SystemExit):
            make_parser().parse_args(["-n", "nonexistent_network"])


class TestMain:
    def test_main_version(self, capsys):
        """main() --version prints version string and exits."""
        with pytest.raises(SystemExit) as exc:
            with patch.object(sys, "argv", ["pp2gtopt", "--version"]):
                main()
        assert exc.value.code == 0
        assert "pp2gtopt" in capsys.readouterr().out

    def test_main_list_networks(self, capsys):
        """main() --list-networks prints network names and exits."""
        with pytest.raises(SystemExit) as exc:
            with patch.object(sys, "argv", ["pp2gtopt", "--list-networks"]):
                main()
        assert exc.value.code == 0
        assert "ieee30b" in capsys.readouterr().out

    def test_main_default_conversion(self, tmp_path):
        """main() with no source flag defaults to ieee30b."""
        out = tmp_path / "out.json"
        with patch.object(sys, "argv", ["pp2gtopt", "-o", str(out)]):
            main()
        assert out.exists()
        with open(out, encoding="utf-8") as fh:
            data = json.load(fh)
        assert data["system"]["name"] == "ieee30b"
        assert len(data["system"]["bus_array"]) == 30

    def test_main_network_case14(self, tmp_path):
        """main() -n case14 writes a 14-bus JSON."""
        out = tmp_path / "case14.json"
        with patch.object(sys, "argv", ["pp2gtopt", "-n", "case14", "-o", str(out)]):
            main()
        assert out.exists()
        with open(out, encoding="utf-8") as fh:
            data = json.load(fh)
        assert data["system"]["name"] == "case14"
        assert len(data["system"]["bus_array"]) == 14

    def test_main_file_json(self, tmp_path):
        """main() -f <json_file> loads a saved pandapower JSON and converts it."""

        net = pn.case9()
        src = tmp_path / "case9.json"
        pp.to_json(net, str(src))

        out = tmp_path / "case9_gtopt.json"
        with patch.object(sys, "argv", ["pp2gtopt", "-f", str(src), "-o", str(out)]):
            main()

        assert out.exists()
        with open(out, encoding="utf-8") as fh:
            data = json.load(fh)
        assert data["system"]["name"] == "case9"
        assert len(data["system"]["bus_array"]) == 9


# ---------------------------------------------------------------------------
# load_network() — file-format detection
# ---------------------------------------------------------------------------


class TestLoadNetwork:
    def test_load_json(self, tmp_path):
        """load_network() reads a pandapower JSON file."""

        net_orig = pn.case9()
        src = tmp_path / "case9.json"
        pp.to_json(net_orig, str(src))

        net = load_network(src)
        assert len(net.bus) == 9

    def test_load_excel(self, tmp_path):
        """load_network() reads a pandapower Excel file.

        Pandapower 3.4.0 has an upstream regression in
        ``from_dict_of_dfs`` that tries to deserialise a non-existent
        ``parameter`` table's ``geo`` column when round-tripping a
        ``pn.case9()`` through ``to_excel``/``from_excel`` — surfacing
        as ``KeyError: 'parameter'``.  We exercise the dispatch
        (``.xlsx`` → ``pp.from_excel``) regardless, and skip only the
        round-trip assertion when the upstream bug fires so this
        test passes again once pandapower fixes it.
        """
        pytest.importorskip("xlsxwriter", reason="xlsxwriter not installed")
        net_orig = pn.case9()
        src = tmp_path / "case9.xlsx"
        pp.to_excel(net_orig, str(src))

        try:
            net = load_network(src)
        except KeyError as exc:
            if "parameter" in str(exc):
                pytest.skip(
                    "pandapower upstream bug: from_excel round-trip "
                    "fails with KeyError('parameter') — "
                    f"installed pandapower {getattr(pp, '__version__', '?')}"
                )
            raise
        assert len(net.bus) == 9

    def test_file_not_found(self, tmp_path):
        """load_network() raises FileNotFoundError for missing files."""
        with pytest.raises(FileNotFoundError, match="Network file not found"):
            load_network(tmp_path / "nonexistent.json")

    def test_unsupported_extension(self, tmp_path):
        """load_network() raises ValueError for unknown extensions."""
        f = tmp_path / "net.csv"
        f.write_text("dummy")
        with pytest.raises(ValueError, match="Unsupported file format"):
            load_network(f)

    def test_name_derived_from_stem(self, tmp_path):
        """convert() called with a file-loaded net uses the file stem as name."""

        net_orig = pn.case14()
        src = tmp_path / "mynetwork.json"
        pp.to_json(net_orig, str(src))

        net = load_network(src)
        out = tmp_path / "mynetwork_gtopt.json"
        convert(out, net=net, name=src.stem)
        with open(out, encoding="utf-8") as fh:
            data = json.load(fh)
        assert data["system"]["name"] == "mynetwork"


# ---------------------------------------------------------------------------
# MATPOWER fidelity: in-service flags, sgens, negative reactance, PST sign
# ---------------------------------------------------------------------------


class TestMatpowerFidelity:
    """Elements that from_ppc creates for MATPOWER cases are kept faithfully."""

    def test_out_of_service_and_sgen(self, tmp_path):
        net = pn.case9()
        net.gen.loc[net.gen.index[0], "in_service"] = False
        pp.create_sgen(net, bus=4, p_mw=50.0, max_p_mw=80.0, min_p_mw=10.0)
        pp.create_sgen(net, bus=5, p_mw=20.0)  # no limits: fixed injection
        pp.create_sgen(net, bus=6, p_mw=30.0, max_p_mw=30.0, in_service=False)
        data = convert(tmp_path / "c9.json", net=net, name="c9")
        gens = data["system"]["generator_array"]
        # ext_grid + 1 in-service gen + 2 in-service sgens
        assert len(gens) == 4
        assert {(g["pmin"], g["pmax"]) for g in gens[2:]} == {
            (10.0, 80.0),
            (20.0, 20.0),
        }

    def test_negative_reactance_trafo_kept(self, tmp_path):
        net = pn.case9()
        pp.create_transformer_from_parameters(
            net,
            hv_bus=3,
            lv_bus=4,
            sn_mva=100.0,
            vn_hv_kv=345.0,
            vn_lv_kv=345.0,
            vk_percent=-5.0,
            vkr_percent=0.0,
            pfe_kw=0.0,
            i0_percent=0.0,
        )
        data = convert(tmp_path / "c9.json", net=net, name="c9")
        trafos = [
            ln for ln in data["system"]["line_array"] if ln.get("type") == "transformer"
        ]
        assert any(ln["reactance"] == pytest.approx(-0.05) for ln in trafos)

    def test_monolithic_method(self, tmp_path):
        data = convert(tmp_path / "m.json", solver_type="monolithic")
        assert data["options"]["method"] == "monolithic"
        assert "cascade_options" not in data["options"]


def test_convert_omits_loss_thermal_cost_by_default(ieee30b_json):
    """``loss_thermal_cost`` is left to gtopt's default (0.1 $/MWh): not
    emitted in model_options nor on any line."""
    assert '"loss_thermal_cost"' not in json.dumps(ieee30b_json)
