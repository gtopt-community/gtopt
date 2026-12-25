# -*- coding: utf-8 -*-

"""plp2gtopt wiring of ``--irrigation-model`` / ``--irrigation-option``.

Covers the CLI flags, the ``[plp2gtopt]`` config keys, the
``--legacy-profile cen`` mapping to the PLP model, and the injection of
the model and of the spill references into the agreement configs.
"""

from __future__ import annotations

import importlib
import sys
from pathlib import Path
from typing import Any, Dict

import pytest

from gtopt_expand.irrigation_model import maule_zone_thresholds, resolve
from plp2gtopt._parsers import PLP_LEGACY_PROFILES, _conf_irrigation_options
from plp2gtopt._writer_hydro import HydroMixin
from plp2gtopt.main import build_options, make_parser

main_mod = importlib.import_module("plp2gtopt.main")

_MIN = Path(__file__).resolve().parents[2] / "cases" / "plp_min_1bus"


def _opts(argv: list[str], monkeypatch: pytest.MonkeyPatch) -> dict[str, Any]:
    monkeypatch.setattr(sys, "argv", ["plp2gtopt", *argv])
    return build_options(make_parser().parse_args(argv))


class TestCli:
    def test_default_leaves_model_unset(self, monkeypatch):
        opts = _opts([str(_MIN)], monkeypatch)
        assert opts["irrigation_model"] is None
        assert opts["irrigation_options"] == {}

    @pytest.mark.parametrize("model", ["agreement", "plp", "legacy"])
    def test_model_flag(self, model, monkeypatch):
        opts = _opts([str(_MIN), "--irrigation-model", model], monkeypatch)
        assert opts["irrigation_model"] == model

    def test_options_repeatable_last_wins(self, monkeypatch):
        opts = _opts(
            [
                str(_MIN),
                "--irrigation-option",
                "anchor_spill=generation_spill",
                "--irrigation-option",
                "invernada_rule=plp_flags",
                "--irrigation-option",
                "anchor_spill=generation",
            ],
            monkeypatch,
        )
        assert opts["irrigation_options"] == {
            "anchor_spill": "generation",
            "invernada_rule": "plp_flags",
        }

    @pytest.mark.parametrize("bad", ["anchor_spill", "nope=1", "anchor_spill=x"])
    def test_bad_option_is_a_usage_error(self, bad):
        with pytest.raises(SystemExit):
            make_parser().parse_args([str(_MIN), "--irrigation-option", bad])

    def test_bad_model_is_a_usage_error(self):
        with pytest.raises(SystemExit):
            make_parser().parse_args([str(_MIN), "--irrigation-model", "x"])


class TestConfig:
    def test_conf_options_parsed(self):
        assert _conf_irrigation_options(
            {"irrigation_options": "anchor_spill=generation_spill, maule_savings=none"}
        ) == [("anchor_spill", "generation_spill"), ("maule_savings", "none")]
        assert _conf_irrigation_options({}) is None

    def test_conf_defaults_reach_the_parser(self, monkeypatch):
        monkeypatch.setattr(
            main_mod,
            "_conf_defaults",
            lambda: {
                "irrigation_model": "plp",
                "irrigation_options": "invernada_rule=always",
            },
        )
        opts = _opts([str(_MIN)], monkeypatch)
        assert opts["irrigation_model"] == "plp"
        assert opts["irrigation_options"] == {"invernada_rule": "always"}


class TestLegacyProfile:
    def test_cen_toggle_present(self):
        toggles = {t.dest: t for t in PLP_LEGACY_PROFILES["cen"]}
        assert toggles["irrigation_model"].value == "plp"
        assert "--irrigation-model" in toggles["irrigation_model"].flags

    def test_cen_selects_plp(self, monkeypatch):
        opts = _opts([str(_MIN), "--legacy-profile", "cen"], monkeypatch)
        assert opts["irrigation_model"] == "plp"
        assert "irrigation_model=plp" in opts["legacy_toggles"]

    def test_explicit_model_wins_over_profile(self, monkeypatch):
        opts = _opts(
            [str(_MIN), "--legacy-profile", "cen", "--irrigation-model", "agreement"],
            monkeypatch,
        )
        assert opts["irrigation_model"] == "agreement"
        assert "irrigation_model=plp" not in opts["legacy_toggles"]

    def test_docstring_table_lists_the_toggle(self):
        doc = main_mod._apply_plp_legacy_bundle.__doc__ or ""
        assert "irrigation_model" in doc


class TestZoneThresholdOptions:
    """``maule_zone_thresholds`` and the per-threshold overrides."""

    @pytest.mark.parametrize("mode", ["plp", "design1947", "curve2025"])
    def test_mode_flag(self, mode, monkeypatch):
        opts = _opts(
            [str(_MIN), "--irrigation-option", f"maule_zone_thresholds={mode}"],
            monkeypatch,
        )
        assert opts["irrigation_options"] == {"maule_zone_thresholds": mode}

    def test_numeric_overrides(self, monkeypatch):
        opts = _opts(
            [
                str(_MIN),
                "--irrigation-option",
                "maule_upper_min_hm3=670",
                "--irrigation-option",
                "maule_extraordinary_hm3=170.5",
            ],
            monkeypatch,
        )
        assert opts["irrigation_options"] == {
            "maule_upper_min_hm3": "670",
            "maule_extraordinary_hm3": "170.5",
        }

    @pytest.mark.parametrize(
        "bad",
        [
            "maule_zone_thresholds=agreement",
            "maule_upper_min_hm3=high",
            "maule_ordinary_hm3=-5",
        ],
    )
    def test_bad_values_are_usage_errors(self, bad):
        with pytest.raises(SystemExit):
            make_parser().parse_args([str(_MIN), "--irrigation-option", bad])

    def test_config_keys(self, monkeypatch):
        monkeypatch.setattr(
            main_mod,
            "_conf_defaults",
            lambda: {
                "irrigation_options": (
                    "maule_zone_thresholds=curve2025, maule_extraordinary_hm3=170"
                ),
            },
        )
        opts = _opts([str(_MIN)], monkeypatch)
        assert opts["irrigation_options"] == {
            "maule_zone_thresholds": "curve2025",
            "maule_extraordinary_hm3": "170",
        }

    def test_cen_profile_resolves_to_plp_thresholds(self, monkeypatch):
        opts = _opts([str(_MIN), "--legacy-profile", "cen"], monkeypatch)
        resolved = resolve({"irrigation_model": opts["irrigation_model"]})
        assert resolved["maule_zone_thresholds"] == "plp"
        zones = maule_zone_thresholds(resolved, 170.0, 460.0)
        assert zones.upper_min == 630.0

    def test_cen_profile_with_threshold_override(self, monkeypatch):
        opts = _opts(
            [
                str(_MIN),
                "--legacy-profile",
                "cen",
                "--irrigation-option",
                "maule_zone_thresholds=curve2025",
            ],
            monkeypatch,
        )
        resolved = resolve(
            {
                "irrigation_model": opts["irrigation_model"],
                "irrigation_options": opts["irrigation_options"],
            }
        )
        assert resolved["anchor_spill"] == "generation_spill"
        assert maule_zone_thresholds(resolved, 170.0, 460.0).upper_min == 670.0


class _Writer(HydroMixin):
    def __init__(self, system: Dict[str, Any], options: Dict[str, Any]):
        self.planning = {"system": system, "simulation": {}}
        self._water_rights_options = options


class TestWriterInjection:
    def test_model_and_options_stamped(self):
        w = _Writer(
            {},
            {
                "irrigation_model": "plp",
                "irrigation_options": {"maule_savings": "model"},
            },
        )
        cfg: Dict[str, Any] = {"irrigation_options": {"anchor_spill": "generation"}}
        w._inject_irrigation_model(cfg)
        assert cfg["irrigation_model"] == "plp"
        assert cfg["irrigation_options"] == {
            "anchor_spill": "generation",
            "maule_savings": "model",
        }

    def test_unset_keeps_canonical_config(self):
        w = _Writer({}, {"irrigation_model": None, "irrigation_options": {}})
        cfg: Dict[str, Any] = {"irrigation_model": "plp"}
        w._inject_irrigation_model(cfg)
        assert cfg == {"irrigation_model": "plp"}

    def test_spill_refs(self):
        w = _Writer(
            {
                "waterway_array": [
                    {"name": "LMAULE_gen_1_2"},
                    {"name": "LMAULE_ver_1_3"},
                    {"name": "CIPRESES_ver"},
                ]
            },
            {},
        )
        assert w._spill_flow_ref("LMAULE") == "waterway('LMAULE_ver_1_3').flow"
        assert w._spill_flow_ref("cipreses") == "waterway('CIPRESES_ver').flow"
        assert w._spill_flow_ref("COLBUN") is None
        cfg: Dict[str, Any] = {}
        w._inject_spill_refs(cfg, {"a": "LMAULE", "b": "COLBUN"})
        assert cfg == {"a": "waterway('LMAULE_ver_1_3').flow"}


class TestSignForm:
    """--irrigation-sign-form and the method that picks its default."""

    def test_cli_flag(self, monkeypatch):
        assert _opts([str(_MIN)], monkeypatch)["irrigation_sign_form"] is None
        for form in ("balance_cost", "legacy"):
            opts = _opts([str(_MIN), "--irrigation-sign-form", form], monkeypatch)
            assert opts["irrigation_sign_form"] == form

    def test_method_and_form_stamped(self):
        w = _Writer({}, {"method": "cascade", "irrigation_sign_form": None})
        cfg: Dict[str, Any] = {}
        w._inject_irrigation_model(cfg)
        assert cfg == {"method": "cascade"}
        w = _Writer({}, {"method": "cascade", "irrigation_sign_form": "legacy"})
        cfg = {}
        w._inject_irrigation_model(cfg)
        assert cfg == {"method": "cascade", "irrigation_sign_form": "legacy"}

    @pytest.mark.parametrize("where", ["options", "planning"])
    def test_hydro_use_value_forbidden(self, where):
        options: Dict[str, Any] = {"method": "cascade"}
        w = _Writer({}, options)
        if where == "options":
            options["model_options"] = {"hydro_use_value": 20.0}
        else:
            w.planning["options"] = {"model_options": {"hydro_use_value": 20.0}}
        with pytest.raises(ValueError, match="hydro_use_value"):
            w._inject_irrigation_model({})

    def test_hydro_use_value_allowed_under_legacy(self):
        w = _Writer(
            {},
            {
                "method": "cascade",
                "irrigation_sign_form": "legacy",
                "model_options": {"hydro_use_value": 20.0},
            },
        )
        cfg: Dict[str, Any] = {}
        w._inject_irrigation_model(cfg)
        assert cfg["irrigation_sign_form"] == "legacy"
