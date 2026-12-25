# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""A tiny synthetic AMEBA package (2 years x 2 months x 24 h, 3 busbars).

It exercises every element class the converter maps: existing and
candidate branches, thermal / PV / wind / CSP / ESS / hydro units, a dam
with overflow and filtration, irrigation, a seawater pumped-storage
unit, reserves and penetration caps.  The names carry a U+FFFD, as the
real tables do.
"""

from __future__ import annotations

import csv
import io
import zipfile
from collections.abc import Iterable, Sequence
from pathlib import Path

import pytest

PREFIX = "Tiny case"
YEARS = (2020, 2025)
OPEN = ("1970-01-01-00:00", "3000-01-01-00:00")


def _csv_text(header: Sequence[str], rows: Iterable[Sequence[object]]) -> str:
    buf = io.StringIO()
    writer = csv.writer(buf, lineterminator="\n")
    writer.writerow(header)
    writer.writerows(rows)
    return buf.getvalue()


def _zip_bytes(members: dict[str, bytes]) -> bytes:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w") as zf:
        for name, data in members.items():
            zf.writestr(name, data)
    return buf.getvalue()


def _write(
    root: Path, stem: str, header: Sequence[str], rows: Iterable[Sequence[object]]
) -> None:
    (root / f"{PREFIX}_{stem}.csv").write_text(
        _csv_text(header, rows), encoding="utf-8"
    )


def _write_zip(
    root: Path, stem: str, header: Sequence[str], rows: Iterable[Sequence[object]]
) -> None:
    data = _csv_text(header, rows).encode()
    (root / f"{PREFIX}_{stem}.zip").write_bytes(_zip_bytes({f"{stem}.csv": data}))


def _time(year: int, month: int = 1, hour: int = 0) -> str:
    return f"{year:04d}-{month:02d}-01-{hour:02d}:00"


GEN_COLS = [
    "name",
    "start_time",
    "end_time",
    "connected",
    "busbar",
    "pmax",
    "rpmax_up",
    "rpmax_down",
    "rsmax_up",
    "rsmax_down",
    "vomc_avg",
    "unavailability",
    "forced_outage_rate",
    "candidate",
    "dimensioned",
    "gen_inv_cost",
    "fom_cost",
    "lifetime",
    "is_ncre",
]


def _gen(
    name: str,
    bus: str,
    pmax: float,
    *,
    cand: bool = False,
    start: str = OPEN[0],
    connected: bool = True,
    cost: float = 1000.0,
    ncre: bool = False,
) -> list[object]:
    return [
        name,
        start,
        OPEN[1],
        connected,
        bus,
        pmax,
        10,
        10,
        5,
        5,
        1.5,
        0.1,
        0.0,
        cand,
        cand,
        cost,
        20,
        25,
        ncre,
    ]


def build_package(root: Path) -> Path:  # pylint: disable=too-many-statements
    """Write the synthetic package into *root*; returns *root*."""
    root.mkdir(parents=True, exist_ok=True)
    _write(
        root,
        "System",
        [
            "name",
            "sbase",
            "busbar_ref",
            "interest_rate",
            "co2_emission_tax",
            "minihydro_power_limit",
            "minihydro_date_limit",
        ],
        [["GENERAL", 100, "North", 0.06, 5, 20, "2007-01-01-00:00"]],
    )
    _write(
        root,
        "Busbar",
        ["name", "start_time", "end_time"],
        [[b, *OPEN] for b in ("North", "South", "Sea")],
    )
    _write(
        root,
        "Branch",
        [
            "name",
            "start_time",
            "end_time",
            "connected",
            "busbari",
            "busbarf",
            "max_flow",
            "max_flow_reverse",
            "r",
            "x",
            "dc",
            "losses",
            "candidate",
            "dimensioned",
            "branch_inv_cost",
            "lifetime",
        ],
        [
            [
                "L_NS",
                *OPEN,
                True,
                "North",
                "South",
                500,
                400,
                0.001,
                0.01,
                True,
                True,
                False,
                False,
                0,
                30,
            ],
            [
                "L_NS_late",
                "2025-06-01-00:00",
                OPEN[1],
                True,
                "North",
                "South",
                100,
                100,
                0,
                0.2,
                True,
                False,
                False,
                False,
                0,
                30,
            ],
            [
                "L_NSea",
                *OPEN,
                True,
                "North",
                "Sea",
                300,
                300,
                0,
                0.01,
                True,
                False,
                False,
                False,
                0,
                30,
            ],
            [
                "L_NS_new",
                "2022-01-01-00:00",
                OPEN[1],
                True,
                "North",
                "South",
                1000,
                1000,
                0,
                0.02,
                True,
                True,
                True,
                True,
                200,
                40,
            ],
            [
                "L_old_cand",
                "2010-01-01-00:00",
                "2015-01-01-00:00",
                True,
                "North",
                "South",
                10,
                10,
                0,
                0.02,
                True,
                False,
                True,
                True,
                200,
                40,
            ],
            [
                "L_bad",
                *OPEN,
                True,
                "North",
                "Nowhere",
                10,
                10,
                0,
                0.02,
                True,
                False,
                False,
                False,
                0,
                30,
            ],
            [
                "L_off",
                *OPEN,
                False,
                "North",
                "South",
                10,
                10,
                0,
                0.02,
                True,
                False,
                False,
                False,
                0,
                30,
            ],
            [
                "L_gone",
                "2010-01-01-00:00",
                "2015-01-01-00:00",
                True,
                "North",
                "South",
                10,
                10,
                0,
                0.02,
                True,
                False,
                False,
                False,
                0,
                30,
            ],
        ],
    )
    _write(
        root,
        "Load",
        [
            "name",
            "start_time",
            "end_time",
            "busbar",
            "connected",
            "demand",
            "projection_type",
            "voll",
        ],
        [
            ["L_North", *OPEN, "North", True, 0, "Proj_N", 650],
            ["L_South", *OPEN, "South", True, 80, "Proj_Missing", 0],
            ["L_off", *OPEN, "South", False, 10, "", 0],
            ["L_bad", *OPEN, "Nowhere", True, 10, "", 0],
            [
                "L_zero",
                "2010-01-01-00:00",
                "2011-01-01-00:00",
                "South",
                True,
                10,
                "",
                0,
            ],
        ],
    )
    _write(
        root,
        "Fuel",
        ["name", "fuel_type", "fuel_price"],
        [["Comb_Coal", "coal", 50], ["Comb_Gas", "gnl", 8], ["Comb_X", "mystery", 1]],
    )
    _write(
        root,
        "ThermalGenerator",
        [*GEN_COLS, "fuel_name", "heatrate_avg", "co2_emission"],
        [
            _gen("Coal�1", "North", 300) + ["Comb_Coal", 0.4, 0.9],
            _gen("Gas_new", "South", 200, cand=True, start="2021-01-01-00:00")
            + ["Comb_Gas", 7.0, 0.4],
            _gen("Odd", "South", 50) + ["Comb_X", 1.0, 0.0],
            _gen("Retired", "North", 50) + ["Comb_Coal", 0.5, 0.0],
            _gen("Tiny", "North", 0.5) + ["Comb_Coal", 0.5, 0.0],
            _gen("NoBus", "Nowhere", 50) + ["Comb_Coal", 0.5, 0.0],
            _gen("Offline", "North", 50, connected=False) + ["Comb_Coal", 0.5, 0.0],
            _gen("TooLate", "North", 50, cand=True, start="2030-01-01-00:00")
            + ["Comb_Gas", 7.0, 0.4],
        ],
    )
    _write(
        root,
        "PvGenerator",
        [*GEN_COLS, "zone"],
        [
            _gen("PV_old", "North", 100) + ["Profile_Sun"],
            _gen("PV_new", "North", 500, cand=True) + ["Profile_Sun"],
            _gen("PV_static", "North", 10) + ["Profile_Static"],
            _gen("PV_none", "North", 10) + ["Profile_None"],
            _gen("PV_off", "North", 10, connected=False) + ["Profile_Sun"],
        ],
    )
    _write(
        root,
        "WindGenerator",
        [*GEN_COLS, "zone"],
        [
            _gen("Wind_new", "South", 300, cand=True, start="2021-01-01-00:00")
            + ["Profile_Wind"]
        ],
    )
    _write(
        root,
        "Profile",
        ["name", "start_time", "end_time", "power"],
        [["Profile_Static", *OPEN, 0.25]],
    )
    _write(
        root,
        "CSPGenerator",
        [
            *GEN_COLS,
            "zone",
            "hrs_storage",
            "solar_multiple",
            "eff_c",
            "eff_d",
            "eff_se",
            "eff_fe",
        ],
        [
            _gen(
                "CSP_new", "North", 100, cand=True, start="2021-01-01-00:00", cost=3000
            )
            + ["Profile_CSP", 6, 2.5, 1, 1, 1, 1],
            _gen("CSP_old", "North", 100) + ["Profile_CSP", 6, 2.5, 1, 1, 1, 1],
            _gen("CSP_nosto", "North", 100, cand=True)
            + ["Profile_CSP", 0, 2.5, 1, 1, 1, 1],
            _gen("CSP_noprof", "South", 100, cand=True)
            + ["Profile_Nope", 6, 2.0, 1, 1, 1, 1],
            _gen("CSP_off", "South", 100, cand=True, connected=False)
            + ["Profile_CSP", 6, 2.0, 1, 1, 1, 1],
            _gen("CSP_nobus", "Nowhere", 100, cand=True)
            + ["Profile_CSP", 6, 2.0, 1, 1, 1, 1],
        ],
    )
    _write(
        root,
        "ESS",
        [
            "name",
            "start_time",
            "end_time",
            "busbar",
            "connected",
            "pmax",
            "ess_pmaxc",
            "ess_emax",
            "ess_emin",
            "ess_eini",
            "ess_effc",
            "ess_effd",
            "ess_intrastage_balance",
            "candidate",
            "dimensioned",
            "gen_inv_cost",
            "fom_cost",
            "lifetime",
            "unavailability",
        ],
        [
            [
                "ESS_4h",
                "2022-07-01-00:00",
                OPEN[1],
                "South",
                True,
                100,
                100,
                400,
                0,
                200,
                0.9,
                0.9,
                True,
                True,
                True,
                1400,
                8,
                25,
                0,
            ],
            [
                "Bomb_33h",
                "2021-01-01-00:00",
                OPEN[1],
                "South",
                True,
                50,
                50,
                1650,
                0,
                0,
                0.8,
                0.9,
                False,
                True,
                True,
                2000,
                10,
                40,
                0,
            ],
            [
                "ESS_old",
                "2021-01-01-00:00",
                OPEN[1],
                "North",
                True,
                20,
                20,
                40,
                0,
                50,
                0.9,
                0.9,
                False,
                False,
                False,
                0,
                0,
                25,
                0,
            ],
            [
                "ESS_gone",
                "2010-01-01-00:00",
                "2011-01-01-00:00",
                "North",
                True,
                20,
                20,
                40,
                0,
                0,
                0.9,
                0.9,
                True,
                False,
                False,
                0,
                0,
                25,
                0,
            ],
            [
                "ESS_late",
                "2030-01-01-00:00",
                OPEN[1],
                "North",
                True,
                20,
                20,
                40,
                0,
                0,
                0.9,
                0.9,
                True,
                True,
                True,
                1000,
                0,
                25,
                0,
            ],
            [
                "ESS_empty",
                *OPEN,
                "North",
                True,
                0,
                0,
                0,
                0,
                0,
                0.9,
                0.9,
                True,
                False,
                False,
                0,
                0,
                25,
                0,
            ],
            [
                "ESS_off",
                *OPEN,
                "North",
                False,
                20,
                20,
                40,
                0,
                0,
                0.9,
                0.9,
                True,
                False,
                False,
                0,
                0,
                25,
                0,
            ],
            [
                "ESS_nobus",
                *OPEN,
                "Nowhere",
                True,
                20,
                20,
                40,
                0,
                0,
                0.9,
                0.9,
                True,
                False,
                False,
                0,
                0,
                25,
                0,
            ],
        ],
    )
    _write(
        root,
        "HydroGenerator",
        [
            *GEN_COLS,
            "hydro_group_name",
            "eff",
            "use_pump_mode",
            "pmax_pump",
            "eff_pump",
        ],
        [
            _gen("Hydro_Dam", "South", 200) + ["HG_Dam", 1.5, False, 0, 1],
            _gen("Hydro_RoR", "South", 15, start="2010-01-01-00:00", ncre=True)
            + ["HG_RoR", 0.8, False, 0, 1],
            _gen("Hid_new", "South", 80, cand=True, start="2025-01-01-00:00")
            + ["HG_new", 80, False, 0, 1],
            _gen("BG_pump", "Sea", 100, cand=True, start="2021-01-01-00:00")
            + ["HG_BG", 1, True, 100, 1],
            _gen("Hydro_off", "South", 10, connected=False)
            + ["HG_RoR", 1, False, 0, 1],
        ],
    )
    _write(
        root, "HydroGroup", ["name"], [["HG_Dam"], ["HG_RoR"], ["HG_new"], ["HG_BG"]]
    )
    _write(
        root,
        "HydroNode",
        ["name", "formulate_bal"],
        [["Node_Down", True], ["MAR", False]],
    )
    _write(
        root,
        "Dam",
        [
            "name",
            "vmax",
            "vmin",
            "vini",
            "vend",
            "non_physical_inflow",
            "non_physical_inflow_penalty",
            "filt_avg",
            "vol_ovf",
        ],
        [
            ["Emb_Big", 1000, 100, 600, 500, True, 80000, 2.0, 900],
            ["Emb_Sea", 8.64, 0, 0, 0, False, 0, 0, 8.64],
            ["Emb_Leak", 50, 0, 40, 0, False, 0, 0.1, 50],
        ],
    )
    _write(
        root,
        "HydroConnection",
        ["name", "h_type", "ini", "end", "h_max_flow", "h_min_flow"],
        [
            ["in1", "inflow", "Afl_Big", "Emb_Big", 99999, 0],
            ["in2", "inflow", "Afl_RoR", "HG_RoR", 99999, 0],
            ["in3", "inflow", "Afl_Static", "Node_Down", 99999, 0],
            ["in_zero", "inflow", "Afl_Zero", "Node_Down", 99999, 0],
            ["in_bad", "inflow", "Afl_Big", "Nowhere", 99999, 0],
            ["rel", "released", "Emb_Big", "HG_Dam", 500, 1],
            ["tur", "turbinated", "HG_Dam", "Node_Down", 99999, 0],
            ["spl", "spilled", "HG_Dam", "Node_Down", 99999, 0],
            ["ww", "waterway", "Node_Down", "HG_new", 99999, 0],
            ["ww_bad", "waterway", "Node_Down", "Nowhere", 99999, 0],
            ["ovf", "overflow", "Emb_Big", "Node_Down", 99999, 0],
            ["flt", "filtrated", "Emb_Big", "Node_Down", 99999, 0],
            ["flt2", "filtrated", "Emb_Leak", "Node_Down", 99999, 0],
            ["irr", "irrigation", "Node_Down", "Irr_Canal", 99999, 0],
            ["irr0", "irrigation", "Node_Down", "Irr_None", 99999, 0],
            ["pump", "pumped", "HG_BG", "Emb_Sea", 99999, 0],
            ["rel_sea", "released", "Emb_Sea", "HG_BG", 99999, 0],
            ["odd", "teleport", "Node_Down", "MAR", 99999, 0],
        ],
    )
    _write(
        root,
        "Inflow",
        ["name", "inflows_qm3"],
        [["Afl_Big", 0], ["Afl_RoR", 0], ["Afl_Static", 3.0], ["Afl_Zero", 0]],
    )
    _write(
        root,
        "Irrigation",
        ["name", "irrigations_qm3", "voli"],
        [["Irr_Canal", 0, 100], ["Irr_None", 0, 0]],
    )
    _write(
        root,
        "ControlArea",
        ["name", "rpreq_up", "rpreq_down", "rsreq_up", "rsreq_down", "inertia_req"],
        [["SEN", 20, 10, 0, 0, 1000]],
    )

    # --- time series ---------------------------------------------------
    hours = [(y, m, h) for y in YEARS for m in range(1, 13) for h in range(24)]
    _write(
        root,
        "demand",
        ["time", "scenario", "L_North", "L_South"],
        [
            [_time(y, m, h), s, 100 + h + (10 if s == "high" else 0), 50]
            for s in ("base", "high")
            for (y, m, h) in hours
        ],
    )
    _write(root, "factor", ["time", "Proj_N"], [[_time(2019), 1.0], [_time(2025), 1.5]])
    _write_zip(
        root,
        "fuel_price",
        ["time", "scenario", "Comb_Coal", "Comb_Gas"],
        [[_time(2020), "ref", 60, 9], [_time(2025), "ref", 70, 10]],
    )
    _write_zip(
        root,
        "gen_inv_cost",
        ["time", "scenario", "Gas_new", "Wind_new"],
        [[_time(2020), "Medio", 900, 1500], [_time(2025), "Medio", 850, 1200]],
    )
    sun = [0.0] * 6 + [0.5] * 12 + [0.0] * 6
    _write_zip(
        root,
        "power",
        ["time", "scenario", "Profile_Sun", "Profile_Wind", "Profile_CSP"],
        [
            [_time(2019, m, h), "ph", sun[h], 0.4, sun[h] * 1.2]
            for m in range(1, 13)
            for h in range(24)
        ],
    )
    _write_zip(
        root,
        "co2_emission_tax",
        ["name", "time", "value"],
        [["SEN", _time(2020), 0], ["SEN", _time(2023), 5]],
    )
    _write_zip(root, "pmax", ["name", "time", "value"], [["Retired", _time(2025), 0]])
    _write_zip(
        root,
        "unavailability",
        ["name", "time", "value"],
        [["Hydro_Dam", _time(2017), 0.02]],
    )
    _write_zip(
        root,
        "inflows_qm3",
        ["time", "scenario", "Afl_Big", "Afl_RoR"],
        [[_time(2019, m), "H1", 20 + m, 5] for m in range(1, 13)],
    )
    _write_zip(
        root,
        "irrigations_qm3",
        ["name", "time", "scenario", "value"],
        [["Irr_Canal", _time(2019, m), "pre", 2.0] for m in range(1, 13)],
    )
    _write_zip(
        root,
        "max_pv_penetration",
        ["name", "time", "value"],
        [["SEN", _time(2020), 50], ["SEN", _time(2025), 50000]],
    )
    _write_zip(
        root,
        "max_wind_penetration",
        ["name", "time", "value"],
        [["OTHER", _time(2020), 5]],
    )
    _write_zip(
        root, "filt_poly", ["name", "avg", "a", "b"], [["Emb_Big", 0, 1.0, 0.002]]
    )

    # --- time config ---------------------------------------------------
    stages = [
        [i + 1, _time(y, m), _time(y + (m == 12), m % 12 + 1), 24]
        for i, (y, m) in enumerate((y, m) for y in YEARS for m in range(1, 13))
    ]
    blocks = [[s[0], h + 1, 31] for s in stages for h in range(24)]
    stages_zip = _zip_bytes(
        {
            "stages.csv": _csv_text(
                ["s_id", "start_time", "end_time", "num_blocks"], stages
            ).encode()
        }
    )
    members = {
        "cfg/stages.zip": stages_zip,
        f"cfg/{PREFIX}_blocksTable.csv": _csv_text(
            ["stage", "block", "duration [hrs]"], blocks
        ).encode(),
        f"cfg/{PREFIX}_scenario_tuples.csv": _csv_text(
            [
                "name",
                "iid",
                "demand",
                "fuel_price",
                "inflows_qm3",
                "irrigations_qm3",
                "power",
                "gen_inv_cost",
            ],
            [
                ["H1", "st1", "base", "ref", "H1", "pre", "ph", "Medio"],
                ["H2", "st2", "high", "ref", "H1", "pre", "ph", "Medio"],
            ],
        ).encode(),
    }
    (root / f"{PREFIX}_Time_config.zip").write_bytes(_zip_bytes(members))
    return root


@pytest.fixture(scope="session")
def package_dir(tmp_path_factory: pytest.TempPathFactory) -> Path:
    """The synthetic AMEBA input package."""
    return build_package(tmp_path_factory.mktemp("ameba") / "Input")
