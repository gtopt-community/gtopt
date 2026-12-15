# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Synthetic PLP and gtopt phase LPs (two buses, one line, one block)."""

from __future__ import annotations

from pathlib import Path

import pytest

PLP_LP = r"""\ENCODING=ISO-8859-1
\Problem name: LP_3_1

Minimize
 obj1: 10 g1_1 + 500 g2_1 + 0.001 l1fp1_1 + 0.001 l1fn1_1 + 2 qg1_1
       + 1000 varphi1 + 7 vmh1 + 3 qrb1
Subject To
 c1:  g1_1 + g3_1 - 1.01 l1fp1_1 + 0.99 l1fn1_1 + 0.5 qg1_1 = 0
 c2:  g2_1 + 0.99 l1fp1_1 - 1.01 l1fn1_1 = 40
 c3:  th1_1 - th2_1 - 0.05 l1fp1_1 + 0.05 l1fn1_1 = 0
 c4:  qg1_1 + qv1_1 + qe1_1 + qf1 + qx1@1_1 = 12
 c5:  ve1 + 3.6 qe1_1 = 100
 c6:  vf1 - ve1 + qrb1 = 0
 c7:  ve1 + vrbp1 - vrbn1 = 500
 c8:  qrb1 - vrbp1 <= 0
 c9:  qf1 - 0.01 vf1 = 0.2
 c10: vf1 + vmh1 >= 50
 c11: soc1_1 - 0.9 cen1i1_1 + den1_1 - ten1 = 0
 c12: den1_1 - g3_1 = 0
 c13: cen1i1_1 - g1_1 <= 0
 c14: ten1 - 0.9 cen1i1_1 = 0
 c15: varphi1 + 0.5 vf1 + 0.1 m_vmgorf >= 1200
 c16: m_qri1 - l_qdr_1 = 0
 c17: zz9 + g1_1 >= 1
Bounds
 0 <= g1_1 <= 100
 0 <= g2_1 <= 40
 g3_1 = 0
 0 <= l1fp1_1 <= 80
 0 <= l1fn1_1 <= 80
 th1_1 Free
 th2_1 = 0
 0 <= qg1_1 <= 30
 qe1_1 Free
 0 <= ve1 <= 900
 0 <= vf1 <= 900
 0 <= soc1_1 <= 50
 varphi1 Free
 -inf <= zz9 <= 4
End
"""

GTOPT_LP = r"""\Problem name: gtopt_1_3

Minimize
 obj1: 0.01 generator_generation_1_51_3_7 - 0.5 demand_load_2_51_3_7
       + 0.002 turbine_flow_1_51_3_7 + sddp_alpha_1_1_3
Subject To
 bus_balance_1_51_3_7: generator_generation_1_51_3_7
                       + generator_generation_4_51_3_7
                       - 1.01 line_flowp_seg_1_51_3_7_1
                       + 0.99 line_flown_seg_1_51_3_7_1 = 0
 bus_balance_2_51_3_7: - demand_load_2_51_3_7
                       + 0.99 line_flowp_seg_1_51_3_7_1
                       - 1.01 line_flown_seg_1_51_3_7_1 = 0
 line_theta_1_51_3_7: bus_theta_1_51_3_7 - bus_theta_2_51_3_7
                      - 0.05 line_flowp_seg_1_51_3_7_1
                      + 0.05 line_flown_seg_1_51_3_7_1 = 0
 turbine_conversion_1_51_3_7: generator_generation_4_51_3_7
                              - 0.5 turbine_flow_1_51_3_7 = 0
 junction_balance_1_51_3_7: flow_flow_1_51_3_7 + reservoir_extraction_1_51_3_7
                            - turbine_flow_1_51_3_7 - junction_drain_1_51_3_7
                            - waterway_flow_1_51_3_7 = 0
 reservoir_energy_balance_1_51_3_7: reservoir_energy_1_51_3_7
                                    - reservoir_sini_1_51_3
                                    + 3.6 reservoir_extraction_1_51_3_7
                                    + reservoir_drain_1_51_3_7 = 0
 reservoirseepage_seepage_1_51_3_7: waterway_flow_1_51_3_7
                                    - 0.01 reservoir_energy_1_51_3_7 = 0.2
 reservoir_semin_ge_1_51_3: reservoir_energy_1_51_3_7
                            + reservoir_soft_emin_1_51_3 >= 50
 battery_energy_balance_9_51_3_7: battery_energy_9_51_3_7
                                  - 0.9 battery_finp_9_51_3_7
                                  + battery_fout_9_51_3_7
                                  - battery_sini_9_51_3 = 0
 battery_storage_close_9_51_3: battery_energy_9_51_3_7 - battery_sini_9_51_3 = 0
 converter_generation_1_51_3_7: generator_generation_3_51_3_7
                                - battery_fout_9_51_3_7 = 0
 converter_demand_1_51_3_7: demand_load_7_51_3_7 - battery_finp_9_51_3_7 = 0
 bat_x_2a_charge_source_constraint_4_51_3_7: demand_load_7_51_3_7
                                - generator_generation_1_51_3_7 <= 0
 my_rule_constraint_5_51_3_7: generator_generation_1_51_3_7 <= 90
 sddp_scut_1_1_3_1_0: sddp_alpha_1_1_3 + 0.5 reservoir_energy_1_51_3_7 >= 1200
 sddp_fcut_1_1_3_1_1: reservoir_energy_1_51_3_7 >= 10
 reservezone_urequirement_1_51_3_7#17: generator_generation_1_51_3_7 >= 0
Bounds
 0 <= generator_generation_1_51_3_7 <= 100
 0 <= generator_generation_3_51_3_7 <= 20
 0 <= generator_generation_4_51_3_7 <= 15
 0 <= demand_load_2_51_3_7 <= 40
 0 <= demand_load_7_51_3_7 <= 20
 0 <= line_flowp_seg_1_51_3_7_1 <= 80
 0 <= line_flown_seg_1_51_3_7_1 <= 80
 bus_theta_1_51_3_7 = 0
 -6.28 <= bus_theta_2_51_3_7 <= 6.28
 flow_flow_1_51_3_7 = 12
 -30 <= reservoir_extraction_1_51_3_7 <= 30
 0 <= reservoir_energy_1_51_3_7 <= 900
 reservoir_sini_1_51_3 = 0
 0 <= battery_energy_9_51_3_7 <= 50
End
"""


@pytest.fixture(name="plp_lp")
def plp_lp_fixture(tmp_path: Path) -> Path:
    """A small PLP-dialect LP file."""
    path = tmp_path / "plp.lp"
    path.write_text(PLP_LP, encoding="utf-8")
    return path


@pytest.fixture(name="gtopt_lp")
def gtopt_lp_fixture(tmp_path: Path) -> Path:
    """A small gtopt-dialect LP file."""
    path = tmp_path / "gtopt.lp"
    path.write_text(GTOPT_LP, encoding="utf-8")
    return path
