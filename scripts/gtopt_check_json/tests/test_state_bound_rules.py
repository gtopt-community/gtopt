# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for the ``state_bound_rules`` check (bound_rule under SDDP)."""

from typing import Any

import pytest

from gtopt_check_json._checks import _CHECK_REGISTRY, check_state_bound_rules
from gtopt_check_json._checks_common import Severity
from gtopt_check_json._config import CHECK_DEFAULTS


def _rule(reservoir: Any = "laja", **extra: Any) -> dict[str, Any]:
    rule: dict[str, Any] = {
        "reservoir": reservoir,
        "segments": [
            {"volume": 0, "slope": 0.0, "constant": 10},
            {"volume": 1370, "slope": 0.0, "constant": 50},
        ],
    }
    rule.update(extra)
    return rule


def _planning(method: str | None = "sddp", **sanity: Any) -> dict[str, Any]:
    opts: dict[str, Any] = {}
    if method is not None:
        opts["method"] = method
    if sanity:
        opts["sanity_options"] = sanity
    return {
        "options": opts,
        "system": {
            "flow_right_array": [
                {"uid": 1, "name": "laja_riego", "bound_rule": _rule()},
                {"uid": 2, "name": "laja_elec", "bound_rule": _rule(1)},
                {"uid": 3, "name": "by_month", "bound_rule": _rule(axis="stage_month")},
                {"uid": 4, "name": "empty_rule", "bound_rule": {"reservoir": "laja"}},
                {"uid": 5, "name": "off", "active": 0, "bound_rule": _rule()},
                {"uid": 6, "name": "no_rule"},
            ],
            "volume_right_array": [
                {"uid": 1, "name": "laja_vr", "bound_rule": _rule()},
            ],
        },
    }


@pytest.mark.parametrize("method", ["sddp", "cascade"])
def test_one_warning_under_decomposition(method: str) -> None:
    findings = check_state_bound_rules(_planning(method))
    assert len(findings) == 1
    f = findings[0]
    assert f.check_id == "state_bound_rules"
    assert f.severity is Severity.WARNING
    assert f"method = {method}: 3 bound_rule(s)" in f.message
    assert "FlowRight 'laja_riego' (reservoir 'laja')" in f.message
    assert "FlowRight 'laja_elec' (reservoir '1')" in f.message
    assert "VolumeRight 'laja_vr'" in f.message
    assert "LB > UB" in f.message
    for skipped in ("by_month", "empty_rule", "'off'", "no_rule"):
        assert skipped not in f.message
    assert "reservoir('R').eini" in f.action
    assert "state_bound_rule_check" in f.action


@pytest.mark.parametrize("method", [None, "monolithic"])
def test_monolithic_is_silent(method: str | None) -> None:
    assert not check_state_bound_rules(_planning(method))


def test_no_volume_rules_is_silent() -> None:
    planning = _planning()
    planning["system"]["flow_right_array"] = [
        {"uid": 3, "name": "by_month", "bound_rule": _rule(axis="stage_month")},
    ]
    planning["system"].pop("volume_right_array")
    assert not check_state_bound_rules(planning)


@pytest.mark.parametrize(
    "sanity", [{"state_bound_rule_check": False}, {"enable": False}]
)
def test_option_silences(sanity: dict[str, Any]) -> None:
    assert not check_state_bound_rules(_planning(**sanity))


def test_long_list_is_capped() -> None:
    planning = _planning()
    planning["system"]["flow_right_array"] = [
        {"uid": i, "name": f"fr{i}", "bound_rule": _rule()} for i in range(8)
    ]
    planning["system"].pop("volume_right_array")
    (finding,) = check_state_bound_rules(planning)
    assert "8 bound_rule(s)" in finding.message
    assert "fr4" in finding.message
    assert "fr5" not in finding.message
    assert "(+3 more)" in finding.message


def test_registered_and_enabled_by_default() -> None:
    assert "state_bound_rules" in {cid for cid, _fn, _ai in _CHECK_REGISTRY}
    assert CHECK_DEFAULTS["state_bound_rules"] == "true"
