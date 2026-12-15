# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of the class tables and the classifiers."""

from __future__ import annotations

import re

import pytest

from gtopt_lp_parity import COLUMN_CLASSES, GTOPT, PLP, ROW_CLASSES, ROW_RULES
from gtopt_lp_parity._classes import (
    class_def,
    classify_key,
    classify_signature,
    element_id,
    name_key,
)


@pytest.mark.parametrize(
    ("dialect", "name", "key", "ident"),
    [
        (PLP, "g1384_1", "gN_N", "1384"),
        (PLP, "l35fp2_1", "lNfpN_N", "35"),
        (PLP, "cen3i1_4", "cenNiN_N", "3"),
        (PLP, "qx1@2_5", "qxN@N_N", "1"),
        (PLP, "m_vmgorf", "m_vmgorf", "m_vmgorf"),
        (GTOPT, "generator_generation_12_51_26_136", "generator_generation", "12"),
        (GTOPT, "line_flowp_seg_35_51_26_136_2", "line_flowp_seg", "35"),
        (GTOPT, "bus_balance_1_51_26_136#0", "bus_balance", "1"),
        (GTOPT, "bat_x_2a_fv_constraint_4_51_26_136", "bat_x_2a_fv_constraint", "4"),
        (GTOPT, "plain", "plain", "plain"),
    ],
)
def test_name_key_and_element_id(dialect: str, name: str, key: str, ident: str) -> None:
    assert name_key(dialect, name) == key
    assert element_id(dialect, name) == ident


@pytest.mark.parametrize(
    ("kind", "dialect", "key", "expected"),
    [
        ("column", PLP, "gN_N", "generation"),
        ("column", PLP, "lNfnN_N", "line_flow_neg"),
        ("column", PLP, "veN", "reservoir_volume"),
        ("column", PLP, "l_qdr_N", "irrigation"),
        ("column", PLP, "m_vmgorf", "irrigation"),
        ("column", PLP, "varphiN", "future_cost"),
        ("column", PLP, "zzN", None),
        ("column", PLP, "generator_generation", None),
        ("column", GTOPT, "generator_generation", "generation"),
        ("column", GTOPT, "line_flowp", "line_flow_pos"),
        ("column", GTOPT, "line_flowp_seg", "line_flow_pos"),
        ("column", GTOPT, "reservoir_sini", "reservoir_volume"),
        ("column", GTOPT, "sddp_alpha", "future_cost"),
        ("column", GTOPT, "commitment_status", "commitment"),
        ("column", GTOPT, "simplecommitment_u", "commitment"),
        ("column", GTOPT, "simple_commitment_status", "commitment"),
        ("column", GTOPT, "commitment_startup", "commitment"),
        ("column", GTOPT, "commitment_shutdown", "commitment"),
        ("column", GTOPT, "linecommitment_status", "commitment"),
        ("column", GTOPT, "line_commitment_loss_gate_p", "commitment"),
        ("column", GTOPT, "reservoir_discharge_limit_x", "reservoir_discharge_limit_x"),
        ("column", GTOPT, "allowance_pool_bank", "allowance_pool_bank"),
        ("column", GTOPT, "allowancepool_bank", "allowancepool_bank"),
        # a known element class without a table entry is its own class
        ("column", GTOPT, "reserveprovision_up", "reserveprovision_up"),
        ("column", GTOPT, "martian_flux", None),
        ("column", GTOPT, "generator", None),
        ("column", GTOPT, "gN_N", None),
        ("row", GTOPT, "bus_balance", "bus_balance"),
        ("row", GTOPT, "line_theta", "kirchhoff"),
        ("row", GTOPT, "bat_x_charge_source_constraint", "battery_charge_link"),
        ("row", GTOPT, "some_rule_constraint", "user_constraint"),
        ("row", GTOPT, "sddp_scut", "optimality_cut"),
        ("row", GTOPT, "sddp_share_cut_m1", "optimality_cut"),
        ("row", GTOPT, "sddp_fcut", "feasibility_cut"),
        ("row", GTOPT, "sddp_afcut", "feasibility_cut"),
        ("row", GTOPT, "linecommitment_logic", "commitment"),
        ("row", GTOPT, "commitment_gen_upper", "commitment"),
        ("row", GTOPT, "commitment_min_up_time", "commitment"),
        # forbidden classes are tested before any other pattern
        ("row", GTOPT, "commitment_x_constraint", "commitment"),
        ("row", GTOPT, "simple_commitment_x_charge_source_constraint", "commitment"),
        ("row", GTOPT, "sddp_ecut", "optimality_cut"),
        ("row", GTOPT, "sddp_bcut", "optimality_cut"),
        ("row", GTOPT, "sddp_aperture_cut", "optimality_cut"),
        ("row", GTOPT, "loaded_cut", "optimality_cut"),
        ("row", GTOPT, "boundary_cut", "optimality_cut"),
        ("row", GTOPT, "reservoir_mcut", "optimality_cut"),
        ("row", GTOPT, "sddp_frcut", "feasibility_cut"),
        ("row", GTOPT, "reservoir_plpcut", "feasibility_cut"),
        ("row", GTOPT, "battery_plpcut", "feasibility_cut"),
        ("row", PLP, "cN", None),
    ],
)
def test_classify_key(kind: str, dialect: str, key: str, expected: str | None) -> None:
    assert classify_key(kind, dialect, key) == expected


@pytest.mark.parametrize(
    ("classes", "expected"),
    [
        (set(), "empty_row"),
        ({"future_cost", "reservoir_volume", "irrigation"}, "optimality_cut"),
        ({"bus_angle", "line_flow_pos", "line_flow_neg"}, "kirchhoff"),
        ({"bus_angle"}, "kirchhoff"),
        ({"generation"}, "bus_balance"),
        ({"generation", "turbine_flow", "line_flow_pos"}, "bus_balance"),
        ({"load", "line_flow_neg"}, "bus_balance"),
        ({"battery_discharge", "generation"}, "battery_discharge_link"),
        ({"battery_charge", "generation"}, "battery_charge_link"),
        ({"battery_energy", "battery_discharge"}, "battery_energy_balance"),
        ({"battery_energy", "battery_stage"}, "battery_energy_balance"),
        ({"battery_charge", "battery_stage"}, "battery_stage_close"),
        ({"turbine_flow", "hydro_spill"}, "hydro_balance"),
        ({"turbine_flow", "hydro_spill", "irrigation", "filtration"}, "hydro_balance"),
        ({"reservoir_volume", "reservoir_spill_volume"}, "reservoir_spill_volume"),
        ({"reservoir_volume", "reservoir_extraction"}, "reservoir_balance"),
        ({"reservoir_volume", "reservoir_spill"}, "reservoir_balance"),
        ({"filtration", "reservoir_volume"}, "filtration"),
        ({"reservoir_soft_min", "reservoir_volume"}, "reservoir_soft_min"),
        ({"irrigation", "turbine_flow"}, "irrigation"),
        ({"turbine_flow"}, None),
        ({"reservoir_volume"}, None),
        ({"generation", "?"}, None),
        ({"bus_angle", "generation"}, None),
    ],
)
def test_classify_signature(classes: set[str], expected: str | None) -> None:
    assert classify_signature(frozenset(classes)) == expected


def test_tables_are_consistent() -> None:
    column_names = [cls.name for cls in COLUMN_CLASSES]
    row_names = [cls.name for cls in ROW_CLASSES]
    assert len(set(column_names)) == len(column_names)
    assert len(set(row_names)) == len(row_names)
    for cls in (*COLUMN_CLASSES, *ROW_CLASSES):
        for pattern in (*cls.plp, *cls.gtopt):
            re.compile(pattern)
    for rule in ROW_RULES:
        # a rule yields a row class of the table and reads column classes
        assert rule.name in row_names
        used = rule.all_of | rule.any_of | (rule.only or frozenset())
        assert used <= set(column_names)
        if rule.only is not None:
            assert rule.all_of <= rule.only


def test_class_def() -> None:
    cls = class_def("column", "commitment")
    assert cls is not None and cls.forbidden
    assert not cls.keys(PLP)
    assert cls.keys(GTOPT)
    assert class_def("row", "bus_balance") is not None
    assert class_def("row", "generation") is None
