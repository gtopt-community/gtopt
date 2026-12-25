# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Synthetic PB-CEP workbook (same xls2gms layout, invented numbers)."""

from __future__ import annotations

from pathlib import Path
from typing import Any

PERIODS = ["h01", "h02", "h03", "h04"]

GEN_HEADERS = [
    "Enable",
    "EnableInvest",
    "IniUnits",
    "MaxUnits",
    "InvestCost",
    "MaxProd",
    "MinProd",
    "SUcap",
    "SDcap",
    "RampUp",
    "RampDw",
    "CO2EmissFact",
    "FuelCost",
    "SlopeVarCost",
    "InterVarCost",
    "OMVarCost",
    "MinTU",
    "MinTD",
    "SDduration",
    "ShutdownCost",
    "SUduration1",
    "SUduration2",
    "SUduration3",
    "DownTtimeforSU1",
    "DownTtimeforSU2",
    "DownTtimeforSU3",
    "SUcost1",
    "SUcost2",
    "SUcost3",
]

STO_HEADERS = [
    "Enable",
    "MaxEner",
    "MinEner",
    "MaxProd",
    "Efficiency",
    "RampUp",
    "RampDw",
    "InvestCostPerMW",
    "InvestCostPerMWh",
    "OMVarCost",
    "EnergyToPowerRatio",
    "CapStepSize",
    "MaxInvest",
]

RES_HEADERS = [
    "Enable",
    "MaxProd",
    "UseProfile",
    "ConstCapFact",
    "EnableInvest",
    "InvestCost",
    "OMVarCost",
    "MaxInvest",
]


def _put(ws: Any, row: int, col: int, values: list[Any]) -> None:
    for k, value in enumerate(values):
        if value is not None:
            ws.cell(row=row, column=col + k, value=value)


def make_workbook(
    path: Path,
    *,
    buses_1_to_n: bool = False,
    two_scenarios: bool = True,
    numeric_string: bool = False,
) -> Path:
    """Write a synthetic 3-bus (+ border buses ``DE`` / ``BE``) PB-CEP workbook."""
    import openpyxl  # noqa: PLC0415

    wb = openpyxl.Workbook()
    ws = wb.active
    ws.title = "Indices&Param"
    _put(ws, 3, 2, ["* indices"])
    if buses_1_to_n:
        _put(ws, 11, 3, ["i", "bus", "/", 1, "*", 3, "/"])
    else:
        _put(ws, 11, 3, ["i", "bus", "/", "b1"])
        _put(ws, 12, 6, ["b2"])
        _put(ws, 13, 6, ["b3"])
        _put(ws, 14, 6, ["DE"])
        _put(ws, 15, 6, ["BE"])
        _put(ws, 16, 6, ["/"])
    r = 18
    _put(ws, r, 3, ["gi(g,i)", "generation to node", "/"])
    _put(ws, r + 1, 2, ["*", "thermal generation"])
    _put(ws, r + 2, 6, ["g_coal", ".", "b1" if not buses_1_to_n else 1])
    _put(ws, r + 3, 6, ["g_gas", ".", "b2" if not buses_1_to_n else 2])
    _put(ws, r + 4, 2, ["*", "storage units"])
    _put(ws, r + 5, 6, ["bat1", ".", "b2" if not buses_1_to_n else 2])
    _put(ws, r + 6, 2, ["*", "renewable units"])
    _put(ws, r + 7, 6, ["wind1", ".", "b3" if not buses_1_to_n else 3])
    _put(ws, r + 8, 6, ["bio1", ".", "b1" if not buses_1_to_n else 1])
    _put(ws, r + 9, 6, ["wind_mw", ".", "b3" if not buses_1_to_n else 3, "/"])
    _put(ws, r + 10, 3, ["gtech(g,tech)", "generation technology", "/"])
    _put(ws, r + 11, 6, ["g_coal", ".", "Coal"])
    _put(ws, r + 12, 6, ["g_gas", ".", "Gas"])
    _put(ws, r + 13, 6, ["/"])
    p = r + 15
    _put(ws, p, 2, ["* parameters"])
    _put(ws, p + 1, 3, ["pENSCost", "=", 8000, ";"])
    _put(ws, p + 2, 3, ["pRESCurtCost", "=", 5, ";"])
    _put(ws, p + 3, 3, ["pCO2Price", "=", 100, ";"])
    _put(ws, p + 4, 3, ["p2ndResUPPerc", "=", 0.05, ";"])
    _put(ws, p + 5, 3, ["p2ndResDWPerc", "=", 0.05, ";"])
    _put(ws, p + 6, 3, ["pNetworkConst", "=", 1, ";"])
    _put(ws, p + 7, 3, ["pFormulation", "=", 1, ";"])
    _put(ws, p + 8, 3, ["pIntInvest", "=", 1, ";"])
    _put(ws, p + 9, 3, ["pSBase", "=", 100, ";"])
    _put(ws, p + 10, 3, ["pSubPer", "=", 2, ";"])
    _put(
        ws, p + 11, 3, ["pScenProb", "('sc01')", "=", 0.75 if two_scenarios else 1, ";"]
    )
    if two_scenarios:
        _put(ws, p + 12, 3, ["pScenProb", "('sc02')", "=", 0.25, ";"])
    _put(ws, p + 13, 3, ["pScenProb", "('sc03')", "=", 0, ";"])

    ws = wb.create_sheet("Generation")
    _put(ws, 8, 4, GEN_HEADERS)
    _put(ws, 9, 4, ["[0,1]"] * len(GEN_HEADERS))
    _put(ws, 10, 2, ["*", "section banner"])
    coal = [
        1,
        1,
        0,
        3,
        40000,
        100,
        30,
        30,
        30,
        40,
        40,
        100,
        1,
        12,
        50,
        0,
        2,
        2,
        2,
        0,
        2,
        3,
        None,
        2,
        5,
        None,
        100,
        300,
        None,
    ]
    gas = [
        1,
        1,
        0,
        2,
        30000,
        60,
        15,
        15,
        15,
        50,
        50,
        57,
        8.0,
        10.0,
        5.0,
        numeric_string and "1.5" or 1.5,
        1,
        1,
        1,
        0,
        1,
        1,
        1,
        1,
        3,
        10,
        10,
        20,
        30,
    ]
    _put(ws, 11, 3, ["g_coal", *coal])
    _put(ws, 12, 3, ["g_gas", *gas])

    ws = wb.create_sheet("Storage")
    _put(ws, 5, 4, STO_HEADERS)
    _put(ws, 6, 4, ["[0,1]"] * len(STO_HEADERS))
    _put(
        ws,
        8,
        3,
        ["bat1", 1, 0, 0, 0, 0.9, 2, 2, 50000, 10000, 2, 4, 10, 40],
    )

    ws = wb.create_sheet("RES")
    _put(ws, 5, 4, RES_HEADERS)
    _put(ws, 6, 4, ["[0,1]"] * len(RES_HEADERS))
    _put(ws, 8, 3, ["wind1", 1, 1 if buses_1_to_n else 80, 1, 0, 1, 50000, 1, 100])
    _put(ws, 9, 3, ["bio1", 1, 50, 0, 0.6, 0, 60000, 0, 50])
    _put(ws, 10, 3, ["wind_mw", 1, 1, 1, 0, 0, 50000, 1, 100])

    ws = wb.create_sheet("Network")
    _put(ws, 4, 8, ["InService", "PrintPF", "R ", "X ", "Pmax"])
    _put(ws, 5, 3, ["From bus i", None, "To bus j", None, "Circuit ID"])
    b = (lambda x: x) if buses_1_to_n else (lambda x: f"b{x}")
    lines = [
        (b(1), b(2), "c1", 1, 1, 0.01, 0.1, 150),
        (b(2), b(3), "c1", 1, 1, 0.01, 0.1, 150),
        (b(1), b(3), "c1", 0, 0, 0.02, 0.2, 100),
        ("DE", b(1), "c1", 1, 1, 0.001, 0.1, 200),
        ("BE", b(2), "c1", 1, 1, 0.001, 0.1, 200),
    ]
    for k, (a, bb, c, ins, pp, r_, x, pmax) in enumerate(lines):
        _put(ws, 6 + k, 3, [a, ".", bb, ".", c, ins, pp, r_, x, pmax])

    ws = wb.create_sheet("DemandReserveIG")
    _put(ws, 3, 2, ["* demand [MW]", None, None, None, None, "* intermittent [MW]"])
    b1 = "1" if buses_1_to_n else "b1"
    b3 = "3" if buses_1_to_n else "b3"
    _put(
        ws,
        5,
        4,
        [
            f"Power.{b1}.sc00",
            f"Power.{b3}.sc00",
            "Power.DE.sc00",
            "Power.BE.sc00",
            "Pw.wind1.sc01",
            "Pw.wind1.sc02",
            "Pw.wind1.sc03",
            "Pw.wind_mw.sc01",
        ],
    )
    for k, per in enumerate(PERIODS):
        _put(
            ws,
            6 + k,
            3,
            [
                per,
                100 + 10 * k,
                50 + 5 * k,
                -40,
                60,
                0.3 + 0.05 * k,
                10 * k,
                0,
                70 + 5 * k,
            ],
        )

    ws = wb.create_sheet("DemIG_sp")
    _put(
        ws,
        3,
        2,
        [
            "* Demand per subperiod [MW]",
            None,
            None,
            None,
            None,
            None,
            "* Wind per subperiod [MW]",
        ],
    )
    _put(
        ws,
        4,
        4,
        [
            f"{b1}.sc00",
            f"{b3}.sc00",
            "DE.sc00",
            "BE.sc00",
            "wind1.sc01",
            "wind1.sc02",
            "wind_mw.sc01",
        ],
    )
    for h in range(4):
        for s in range(2):
            k = 2 * h + s
            _put(
                ws,
                5 + k,
                3,
                [
                    f"sp{k + 1:03d}",
                    100 + 10 * h + 2 * s,
                    50 + 5 * h + s,
                    -40,
                    60,
                    0.3 + 0.05 * h + 0.02 * s,
                    10 * h,
                    70 + 5 * h,
                ],
            )
    wb.save(path)
    return path
