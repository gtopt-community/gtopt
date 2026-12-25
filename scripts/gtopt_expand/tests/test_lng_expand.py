# -*- coding: utf-8 -*-

"""Tests for the LNG terminal expansion (lng.json → gtopt entities)."""

import json

import pytest

from gtopt_expand.cli import main as cli_main
from gtopt_expand.lng_expand import (
    _build_delivery_schedule,
    _compute_heat_rate,
    expand_lng,
    expand_lng_from_file,
    expand_terminal,
    linked_generator_gcost,
)


# ---------------------------------------------------------------------------
# Minimal fixtures
# ---------------------------------------------------------------------------
def _minimal_terminal():
    return {
        "number": 1,
        "name": "GNL_Quintero",
        "vmax": 150000.0,
        "vini": 80000.0,
        "cgnl": 5.0,
        "cver": 100.0,
        "creg": 2.5,
        "calm": 0.01,
        "gnlren": 0.90,
        "generators": [
            {"name": "NEHUENCO_1", "efficiency": 0.40},
        ],
        "deliveries": [
            {"stage": 1, "volume": 50000},
            {"stage": 3, "volume": 50000},
        ],
    }


def _minimal_config():
    return {"terminals": [_minimal_terminal()]}


# ---------------------------------------------------------------------------
# Heat rate computation
# ---------------------------------------------------------------------------
class TestHeatRate:
    def test_basic(self):
        # heat_rate = 1 / (0.90 × 0.40 × 3.6) = 1 / 1.296 ≈ 0.7716
        hr = _compute_heat_rate(0.90, 0.40)
        assert hr == pytest.approx(1.0 / (0.90 * 0.40 * 3.6))

    def test_zero_efficiency_raises(self):
        with pytest.raises(ValueError, match="must be > 0"):
            _compute_heat_rate(0.90, 0.0)

    def test_negative_gnlren_raises(self):
        with pytest.raises(ValueError, match="must be > 0"):
            _compute_heat_rate(-0.5, 0.40)


# ---------------------------------------------------------------------------
# Delivery schedule builder
# ---------------------------------------------------------------------------
class TestDeliverySchedule:
    def test_sparse_to_dense(self):
        deliveries = [
            {"stage": 1, "volume": 50000},
            {"stage": 3, "volume": 30000},
        ]
        result = _build_delivery_schedule(deliveries, num_stages=4)
        assert result == [50000.0, 0.0, 30000.0, 0.0]

    def test_out_of_range_ignored(self):
        deliveries = [
            {"stage": 0, "volume": 10000},
            {"stage": 5, "volume": 20000},
        ]
        result = _build_delivery_schedule(deliveries, num_stages=3)
        assert result == [0.0, 0.0, 0.0]

    def test_empty(self):
        result = _build_delivery_schedule([], num_stages=2)
        assert result == [0.0, 0.0]


# ---------------------------------------------------------------------------
# Single terminal expansion
# ---------------------------------------------------------------------------
class TestExpandTerminal:
    def test_basic_fields(self):
        t = _minimal_terminal()
        result = expand_terminal(t, uid=42, num_stages=4)

        assert result["uid"] == 42
        assert result["name"] == "GNL_Quintero"
        assert result["emax"] == 150000.0
        assert result["eini"] == 80000.0
        assert result["use_state_variable"] is True

    def test_no_venting_by_default(self):
        # LNG is never vented: no outlet (surplus_mode unset = hard), no
        # flare, no gas node.
        result = expand_terminal(_minimal_terminal(), uid=1, num_stages=4)
        assert "surplus_mode" not in result
        assert "flare_cost" not in result
        assert "flare_capacity" not in result
        assert "gas_node" not in result

    def test_allow_venting_keeps_plp_cver(self):
        # PLP parity: CVer [$/m³ LNG] (genpdgnl.f:133) becomes the gas-side
        # flare at a terminal-local gas node, per km³ of gas (÷ 0.6), with
        # PLP's uncapped vent as one tank volume per hour.
        result = expand_terminal(
            _minimal_terminal(), uid=1, num_stages=4, allow_venting=True
        )
        assert result["surplus_mode"] == "flare"
        assert result["gas_node"] == "GNL_Quintero_gas"
        assert result["flare_cost"] == pytest.approx(100.0 / 0.6)
        assert result["flare_capacity"] == pytest.approx(0.6 * 150000.0)

    def test_allow_venting_adds_local_gas_node(self):
        frag = expand_lng(_minimal_config(), num_stages=4, allow_venting=True)
        assert frag["gas_node_array"] == [{"uid": 1, "name": "GNL_Quintero_gas"}]
        assert frag["lng_terminal_array"][0]["gas_node"] == "GNL_Quintero_gas"

    def test_no_gas_node_without_venting(self):
        frag = expand_lng(_minimal_config(), num_stages=4)
        assert "gas_node_array" not in frag

    def test_ecost_per_day_to_per_block(self):
        # PLP CAlm is $/m³/day on the end-of-stage volume (genpdgnl.f:132,
        # 339: CAlm/24 × stage hours).  gtopt charges ecost on every
        # block's end volume with no time factor, so ecost_b must be
        # CAlm × duration_b / 24: a 168 h single-block week costs
        # 0.24 $/m³/day × 7 days = 1.68 $/m³ (was 0.24 raw).
        t = _minimal_terminal()
        t["calm"] = 0.24
        result = expand_terminal(
            t,
            uid=1,
            num_stages=2,
            stage_block_durations=[[168.0], [6.0, 18.0]],
        )
        assert result["ecost"] == [
            [pytest.approx(1.68)],
            [pytest.approx(0.06), pytest.approx(0.18)],
        ]

    def test_ecost_single_block_matches_plp_stage_term(self):
        # One block per stage: Σ_b ecost_b·V_b == CAlm/24·edur·V_final.
        t = _minimal_terminal()
        calm, hours = 0.01, 720.0
        t["calm"] = calm
        result = expand_terminal(
            t, uid=1, num_stages=1, stage_block_durations=[[hours]]
        )
        assert result["ecost"][0][0] == pytest.approx(calm / 24.0 * hours)

    def test_ecost_without_durations_dropped(self, caplog):
        t = _minimal_terminal()
        with caplog.at_level("WARNING"):
            result = expand_terminal(t, uid=1, num_stages=4)
        assert "ecost" not in result
        assert "holding cost dropped" in caplog.text

    def test_zero_ecost_omitted(self):
        t = _minimal_terminal()
        t["calm"] = 0.0
        result = expand_terminal(t, uid=1, num_stages=4)
        assert "ecost" not in result

    def test_generators_heat_rate(self):
        t = _minimal_terminal()
        result = expand_terminal(t, uid=1, num_stages=4)

        gens = result["generators"]
        assert len(gens) == 1
        assert gens[0]["generator"] == "NEHUENCO_1"
        expected_hr = 1.0 / (0.90 * 0.40 * 3.6)
        assert gens[0]["heat_rate"] == pytest.approx(expected_hr)

    def test_mean_production_factor_from_plp(self):
        # MWh per m³ = GnlRen × Efficiency × 3.6 (genpdgnl.f:36), averaged
        # over the linked generators: (0.9·0.4 + 0.9·0.5)·3.6 / 2 = 1.458.
        t = _minimal_terminal()
        t["generators"].append({"name": "NEHUENCO_2", "efficiency": 0.50})
        result = expand_terminal(t, uid=1, num_stages=4)
        assert result["mean_production_factor"] == pytest.approx(1.458)
        # consistent with the per-generator heat rates
        hr0 = result["generators"][0]["heat_rate"]
        assert 1.0 / hr0 == pytest.approx(0.9 * 0.4 * 3.6)

    def test_mean_production_factor_out_of_range_warns(self, caplog):
        # Volumes in a unit ~1000× too small (e.g. m³ of regasified gas)
        # give ~0.001 MWh per unit: outside the [0.1, 100] carrier range.
        t = _minimal_terminal()
        t["gnlren"] = 0.001
        with caplog.at_level("WARNING"):
            result = expand_terminal(t, uid=1, num_stages=4)
        assert result["mean_production_factor"] == pytest.approx(0.00144)
        assert "outside" in caplog.text

    def test_delivery_schedule(self):
        t = _minimal_terminal()
        result = expand_terminal(t, uid=1, num_stages=4)

        assert result["delivery"] == [50000.0, 0.0, 50000.0, 0.0]

    def test_no_deliveries(self):
        t = _minimal_terminal()
        t["deliveries"] = []
        result = expand_terminal(t, uid=1, num_stages=4)
        assert "delivery" not in result

    def test_no_generators(self):
        t = _minimal_terminal()
        t["generators"] = []
        result = expand_terminal(t, uid=1, num_stages=4)
        assert "generators" not in result
        assert "mean_production_factor" not in result


# ---------------------------------------------------------------------------
# Linked generator cost (PLP CReg / Rendim)
# ---------------------------------------------------------------------------
class TestLinkedGeneratorGcost:
    def test_creg_over_efficiency(self):
        # genpdgnl.f:363  CenCVar = CReg / Rendim  → 2.5 / 0.40 = 6.25 $/MWh
        assert linked_generator_gcost(_minimal_config()) == {
            "NEHUENCO_1": pytest.approx(6.25)
        }

    def test_zero_creg_gives_zero_cost(self):
        cfg = _minimal_config()
        cfg["terminals"][0]["creg"] = 0.0
        assert linked_generator_gcost(cfg) == {"NEHUENCO_1": 0.0}

    def test_zero_efficiency_raises(self):
        cfg = _minimal_config()
        cfg["terminals"][0]["generators"][0]["efficiency"] = 0.0
        with pytest.raises(ValueError, match="must be > 0"):
            linked_generator_gcost(cfg)

    def test_no_terminals(self):
        assert not linked_generator_gcost({"terminals": []})


# ---------------------------------------------------------------------------
# Full expand
# ---------------------------------------------------------------------------
class TestExpandLng:
    def test_single_terminal(self):
        result = expand_lng(_minimal_config(), num_stages=4)
        assert "lng_terminal_array" in result
        assert len(result["lng_terminal_array"]) == 1
        assert result["lng_terminal_array"][0]["uid"] == 1

    def test_uid_start(self):
        result = expand_lng(_minimal_config(), num_stages=4, uid_start=100)
        assert result["lng_terminal_array"][0]["uid"] == 100

    def test_empty_terminals(self):
        result = expand_lng({"terminals": []}, num_stages=4)
        assert not result["lng_terminal_array"]


# ---------------------------------------------------------------------------
# File I/O round-trip
# ---------------------------------------------------------------------------
class TestExpandFromFile:
    def test_round_trip(self, tmp_path):
        lng_path = tmp_path / "lng.json"
        lng_path.write_text(json.dumps(_minimal_config()), encoding="utf-8")

        result = expand_lng_from_file(lng_path, num_stages=4)
        assert len(result["lng_terminal_array"]) == 1
        assert result["lng_terminal_array"][0]["name"] == "GNL_Quintero"


# ---------------------------------------------------------------------------
# CLI round-trip
# ---------------------------------------------------------------------------
class TestLngCli:
    def test_cli_lng(self, tmp_path):
        lng_path = tmp_path / "lng.json"
        lng_path.write_text(json.dumps(_minimal_config()), encoding="utf-8")
        out_dir = tmp_path / "output"

        rc = cli_main(
            [
                "lng",
                "--input",
                str(lng_path),
                "--output",
                str(out_dir),
                "--num-stages",
                "4",
            ]
        )
        assert rc == 0

        entities_path = out_dir / "lng_entities.json"
        assert entities_path.exists()

        with open(entities_path, encoding="utf-8") as fh:
            entities = json.load(fh)
        assert "lng_terminal_array" in entities
        assert len(entities["lng_terminal_array"]) == 1
        assert entities["lng_terminal_array"][0]["name"] == "GNL_Quintero"

    def test_cli_lng_uid_start(self, tmp_path):
        lng_path = tmp_path / "lng.json"
        lng_path.write_text(json.dumps(_minimal_config()), encoding="utf-8")
        out_dir = tmp_path / "output2"

        rc = cli_main(
            [
                "lng",
                "--input",
                str(lng_path),
                "--output",
                str(out_dir),
                "--num-stages",
                "4",
                "--uid-start",
                "50",
            ]
        )
        assert rc == 0

        with open(out_dir / "lng_entities.json", encoding="utf-8") as fh:
            entities = json.load(fh)
        assert entities["lng_terminal_array"][0]["uid"] == 50

    def test_cli_lng_allow_venting(self, tmp_path):
        lng_path = tmp_path / "lng.json"
        lng_path.write_text(json.dumps(_minimal_config()), encoding="utf-8")
        out_dir = tmp_path / "output3"
        rc = cli_main(
            [
                "lng",
                "--input",
                str(lng_path),
                "--output",
                str(out_dir),
                "--num-stages",
                "4",
                "--allow-venting",
            ]
        )
        assert rc == 0
        with open(out_dir / "lng_entities.json", encoding="utf-8") as fh:
            entities = json.load(fh)
        assert entities["lng_terminal_array"][0]["flare_cost"] == pytest.approx(
            100.0 / 0.6
        )
        assert entities["gas_node_array"][0]["name"] == "GNL_Quintero_gas"

    def test_cli_lng_missing_input(self, tmp_path):
        rc = cli_main(
            [
                "lng",
                "--input",
                str(tmp_path / "missing.json"),
                "--output",
                str(tmp_path / "out"),
                "--num-stages",
                "4",
            ]
        )
        assert rc == 2
