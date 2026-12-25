# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--reserve-pricing``: availability (clean default) vs the CEN formulation.

A tiny synthetic planning dict (3 hourly blocks) carries a coal unit
(CV = 8 + 0.4 · 125 = 58 USD/MWh), a run-of-river hydro, a BESS, the
Table 3 / Table 2 hydro plants and an off-line CTF provision; every
expected cost is hand-computed from the minute's equations (8) and (9).
"""

from __future__ import annotations

import copy
import json
from pathlib import Path
from typing import Any

import pytest

from plexos2gtopt._reserve_pricing import (
    CPF_DEFAULT_GAMMA,
    RESERVE_PRICING_MODES,
    CenPricingInputs,
    apply_reserve_pricing,
    block_layout,
    co_reservoir,
    hourly_mean,
    read_activation_factors,
    read_bess_activation,
    read_production_factors,
    reservoir_co,
)
from plexos2gtopt.main import PLEXOS_LEGACY_PROFILES, main, make_parser
from plexos2gtopt.tests import horizon_fixture as fx
from gtopt_shared.cli_flags import apply_legacy_profile

#: Hourly γ (hours 1..3 used by the 3-block case).
GAMMA = {
    "CPF_RS": [0.5, 0.6, 0.4] + [0.5] * 21,
    "CPF_LW": [0.3, 0.4, 0.2] + [0.3] * 21,
    "CTF_RS": [0.02] * 24,
    "CTF_LW": [0.05] * 24,
    "CTF_OFF": [1.0] * 24,
}
#: BESS γ [p.u.] (the CSV is in %).
BESS_GAMMA = {"CPF_RS_BESS": [0.6] * 24, "CPF_LW_BESS": [0.7] * 24}
#: Water values [USD/CMD]; CO = wv / (24 · pf).
WATER = {"ELTORO": 24.0 * 4.0 * 50.0, "CIPRESES": 24.0 * 2.0 * 30.0}
PFS = {"EL_TORO_U1": 4.0, "CIPRESES_U1": 2.0}


def _prov(name: str, gen: str, zones: list[str], **extra: Any) -> dict[str, Any]:
    return {
        "name": name,
        "generator": gen,
        "reserve_zones": zones,
        "urmax": 30.0,
        "drmax": 30.0,
        "urcost": 10.0,
        "drcost": 10.0,
        **extra,
    }


def _planning() -> dict[str, Any]:
    return {
        "simulation": {
            "block_array": [{"uid": b, "duration": 1} for b in (1, 2, 3)],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 3}],
        },
        "system": {
            "generator_array": [
                {
                    "uid": 1,
                    "name": "COAL",
                    "gcost": 8.0,
                    "heat_rate": 0.4,
                    "fuel": "coal",
                    "pmax": 150.0,
                },
                {"uid": 2, "name": "ROR", "gcost": 0.0, "pmax": 50.0},
                {"uid": 3, "name": "RUCUE", "gcost": 0.0, "pmax": 170.0},
                {"uid": 4, "name": "ISLA", "gcost": 0.0, "pmax": 35.0},
                {"uid": 5, "name": "ANTUCO_U1", "gcost": 0.0, "pmax": 160.0},
                {"uid": 6, "name": "DIESEL", "gcost": 200.0, "pmax": 20.0},
                {"uid": 7, "name": "NOCAP", "gcost": 70.0, "pmax": 40.0},
                {"uid": 8, "name": "DEAD", "gcost": 70.0, "pmax": 0.0},
            ],
            "fuel_array": [{"uid": 1, "name": "coal", "price": 125.0}],
            "battery_array": [{"uid": 1, "name": "BAT"}],
            "commitment_array": [
                {"generator": "DIESEL", "startup_cost": 300.0},
            ],
            "turbine_array": [],
            "reserve_provision_array": [
                _prov("coal_cpf", "COAL", ["CPF_LW", "CPF_RS", "CPF5mDown"]),
                _prov("ror_cpf", "ROR", ["CPF_LW", "CPF_RS"]),
                _prov("rucue_ctf", "RUCUE", ["CTF_DownMinProvision"]),
                _prov("isla_ctf", "ISLA", ["CTF_LW", "CTF_RS"]),
                _prov("antuco_ctf", "ANTUCO_U1", ["CTF_LW", "CTF_RS"]),
                _prov(
                    "diesel__CTFOFF",
                    "DIESEL",
                    ["CTF_UpMinProvision"],
                    offline=True,
                ),
                _prov(
                    "diesel_ctf_on",
                    "DIESEL",
                    ["CTF_DownMinProvision", "CTF_UpMinProvision"],
                    ur_zone_factors=[0.0, 1.0],
                    dr_zone_factors=[1.0, 0.0],
                ),
                _prov("bat_cpf_lw", "BAT_gen", ["CPF_LW_BESS", "CPF5mDown"]),
                {
                    "name": "nocap_cpf",
                    "generator": "NOCAP",
                    "reserve_zones": ["CPF_LW", "CPF_RS"],
                    "urcost": 1.0,
                    "drcost": 1.0,
                },
                {
                    "name": "dead_cpf",
                    "generator": "DEAD",
                    "reserve_zones": ["CPF_LW"],
                    "drcost": 1.0,
                },
                {
                    "name": "up_only",
                    "generator": "COAL",
                    "reserve_zones": ["CTF_UpMinProvision"],
                    "urmax": 5.0,
                    "ur_zone_factors": [1.0],
                    "dr_zone_factors": [0.0],
                    "urcost": 4.0,
                    "drcost": 4.0,
                },
                {"name": "zoneless", "generator": "ROR", "reserve_zones": []},
            ],
        },
    }


def _inputs(**extra: Any) -> CenPricingInputs:
    return CenPricingInputs(
        gamma=GAMMA,
        bess_gamma=BESS_GAMMA,
        water_values=WATER,
        production_factors=PFS,
        **extra,
    )


def _provs(planning: dict[str, Any]) -> dict[str, dict[str, Any]]:
    return {p["name"]: p for p in planning["system"]["reserve_provision_array"]}


def _blocks(val: Any) -> list[float]:
    if isinstance(val, (int, float)):
        return [float(val)] * 3
    return [float(v) for v in val[0]]


# ── availability (clean default) ────────────────────────────────────────
def test_availability_is_default_and_leaves_costs(
    caplog: pytest.LogCaptureFixture,
) -> None:
    assert RESERVE_PRICING_MODES[0] == "availability"
    planning = _planning()
    before = copy.deepcopy(planning)
    report = apply_reserve_pricing(planning)
    assert "NEGATIVE" not in caplog.text
    assert planning == before
    assert report.mode == "availability"
    assert report.as_dict()["negative_cost_provisions"] == 0
    provs = _provs(planning)
    # Symmetric availability cost, up and down, non-negative.
    for p in provs.values():
        for key in ("urcost", "drcost"):
            assert p.get(key, 0.0) >= 0.0
    assert provs["coal_cpf"]["urcost"] == provs["coal_cpf"]["drcost"]
    assert not any("allow_negative_cost" in p for p in provs.values())


def test_unknown_mode_is_rejected() -> None:
    with pytest.raises(ValueError, match="--reserve-pricing"):
        apply_reserve_pricing(_planning(), mode="pjm")


# ── cen terms ───────────────────────────────────────────────────────────
def test_cen_thermal_up_and_negative_down_per_hour(
    caplog: pytest.LogCaptureFixture,
) -> None:
    planning = _planning()
    with caplog.at_level("WARNING"):
        report = apply_reserve_pricing(planning, mode="cen", inputs=_inputs())
    coal = _provs(planning)["coal_cpf"]
    cv = 8.0 + 0.4 * 125.0
    up = [10.0 + cv * g for g in (0.5, 0.6, 0.4)]
    dn = [(0.0 - cv + 0.0 + 10.0) * g for g in (0.3, 0.4, 0.2)]
    assert _blocks(coal["urcost"]) == pytest.approx(up)
    assert _blocks(coal["drcost"]) == pytest.approx(dn)
    assert all(v < 0.0 for v in dn)
    assert coal["allow_negative_cost"] is True
    assert coal["drmax"] == 30.0
    assert report.negative >= 1
    # Converter warning: count and most negative value.
    assert report.min_cost <= min(dn) < 0.0
    assert report.negative_blocks >= 3
    assert "NEGATIVE reserve costs on" in caplog.text
    assert f"{report.negative} provision(s)" in caplog.text
    assert f"min {report.min_cost:.4g} USD/MW-h" in caplog.text


def test_cen_zero_cv_unit_keeps_positive_down_cost() -> None:
    planning = _planning()
    apply_reserve_pricing(planning, mode="cen", inputs=_inputs())
    ror = _provs(planning)["ror_cpf"]
    assert _blocks(ror["drcost"]) == pytest.approx([10 * g for g in (0.3, 0.4, 0.2)])
    assert _blocks(ror["urcost"]) == pytest.approx([10.0] * 3)
    assert "allow_negative_cost" not in ror


def test_cen_pco_plants_and_table3_co() -> None:
    planning = _planning()
    report = apply_reserve_pricing(planning, mode="cen", inputs=_inputs())
    provs = _provs(planning)
    co_toro, co_cip = 50.0, 30.0
    assert report.co == pytest.approx({"CIPRESES": co_cip, "ELTORO": co_toro})
    assert report.pco["RUCUE"] == pytest.approx(1.289 * co_toro)
    assert report.pco["ISLA"] == pytest.approx(1.365 * co_cip)
    # Rucue: CV 0, PCO 1.289·CO_ElToro; CTF− γ 0.05.
    assert _blocks(provs["rucue_ctf"]["drcost"]) == pytest.approx(
        [(1.289 * co_toro + 10.0) * 0.05] * 3
    )
    # Antuco (Table 3, El Toro): CV = CO_ElToro, no PCO.
    assert _blocks(provs["antuco_ctf"]["urcost"]) == pytest.approx(
        [10.0 + co_toro * 0.02] * 3
    )
    assert _blocks(provs["antuco_ctf"]["drcost"]) == pytest.approx(
        [(-co_toro + 10.0) * 0.05] * 3
    )


def test_cen_cpu_only_on_offline_ctf_up() -> None:
    planning = _planning()
    report = apply_reserve_pricing(planning, mode="cen", inputs=_inputs())
    provs = _provs(planning)
    off = provs["diesel__CTFOFF"]
    # γ = 1, CPU = 300 / 30 MW.
    assert off["urcost"] == pytest.approx(10.0 + (300.0 / 30.0 + 200.0) * 1.0)
    assert "drcost" not in off  # an off-line provision has no down side
    on = provs["diesel_ctf_on"]
    assert on["urcost"] == pytest.approx(10.0 + 200.0 * 0.02)  # no CPU
    assert report.cpu == 1


def test_cen_bess_percent_scaling_and_charge_cost() -> None:
    planning = _planning()
    apply_reserve_pricing(planning, mode="cen", inputs=_inputs(charge_cost=5.0))
    bat = _provs(planning)["bat_cpf_lw"]
    assert bat["drcost"] == pytest.approx((0.0 - 0.0 + 5.0 + 10.0) * 0.7)
    assert bat["urcost"] == pytest.approx(10.0 + 5.0 * 0.6)


def test_cen_caps_clamps_and_inactive_sides() -> None:
    planning = _planning()
    report = apply_reserve_pricing(planning, mode="cen", inputs=_inputs())
    provs = _provs(planning)
    nocap = provs["nocap_cpf"]
    assert nocap["allow_negative_cost"] is True
    assert nocap["drmax"] == 40.0 and nocap["urmax"] == 40.0
    dead = provs["dead_cpf"]  # no cap and pmax 0: negative cost dropped
    assert "drcost" not in dead or min(_blocks(dead["drcost"])) >= 0.0
    assert "allow_negative_cost" not in dead
    assert report.clamped >= 1 and report.caps_added >= 2
    # A side with every zone factor 0 carries no cost.
    assert "drcost" not in provs["up_only"]
    assert "urcost" not in provs["zoneless"]


def test_cen_missing_gamma_falls_back(caplog: pytest.LogCaptureFixture) -> None:
    planning = _planning()
    report = apply_reserve_pricing(
        planning, mode="cen", inputs=CenPricingInputs(gamma={"CTF_RS": [0.0] * 24})
    )
    coal = _provs(planning)["coal_cpf"]
    assert coal["urcost"] == pytest.approx(10.0 + 58.0 * CPF_DEFAULT_GAMMA)
    assert "CPF_LW" in report.missing_gamma
    assert "no activation factor" in caplog.text
    # No water values: CO / PCO are 0.
    assert not report.co
    assert json.dumps(report.as_dict())


def test_cen_multi_stage_schedules_and_sched_shapes() -> None:
    planning = _planning()
    planning["simulation"]["stage_array"] = [
        {"uid": 1, "first_block": 0, "count_block": 2},
        {"uid": 2, "first_block": 2, "count_block": 1},
    ]
    coal = planning["system"]["generator_array"][0]
    coal["gcost"] = [[8.0, 8.0], [18.0]]
    planning["system"]["fuel_array"][0]["price"] = [125.0, 125.0]
    planning["system"]["reserve_provision_array"][0]["drcost"] = "file.parquet"
    apply_reserve_pricing(planning, mode="cen", inputs=_inputs())
    dn = _provs(planning)["coal_cpf"]["drcost"]
    assert len(dn) == 2 and len(dn[0]) == 2 and len(dn[1]) == 1
    assert dn[1][0] == pytest.approx(-(18.0 + 50.0) * 0.2)


# ── helpers ─────────────────────────────────────────────────────────────
def test_hourly_mean_and_layout() -> None:
    prof = [float(h) for h in range(24)]
    assert hourly_mean(prof, 0.0, 2.0) == pytest.approx(0.5)
    assert hourly_mean(prof, 23.0, 2.0) == pytest.approx((23.0 + 0.0) / 2)
    assert hourly_mean(prof, 0.5, 1.0) == pytest.approx(0.5)
    assert hourly_mean([], 0.0, 1.0) == 0.0
    assert hourly_mean(prof, 0.0, 0.0) == 0.0
    layout = block_layout({"simulation": {"block_array": [{"duration": 2}] * 2}})
    assert layout == [[(0.0, 2.0), (2.0, 2.0)]]


def test_co_lookup_and_turbine_pf() -> None:
    assert co_reservoir("PANGUE_U1") == "RALCO"
    assert co_reservoir("ANDINA") is None
    system = {
        "turbine_array": [
            {"generator": "RALCO_U1", "production_factor": 2.0},
            {"generator": "X", "production_factor": "file"},
        ]
    }
    co = reservoir_co(system, {"RALCO": 480.0, "RAPEL": 1.0})
    assert co == pytest.approx({"RALCO": 10.0})


def test_readers(tmp_path: Path) -> None:
    act = tmp_path / "Activation_Factors.csv"
    hours = ",".join(str(h) for h in range(1, 25))
    act.write_text(
        f"Service,{hours}\nCPF_RS,{','.join(['0.5'] * 24)}\n,\n", encoding="utf-8"
    )
    assert read_activation_factors(act) == {"CPF_RS": [0.5] * 24}
    bess = tmp_path / "SSCC_Activation_BESS.csv"
    bess.write_text(
        "Year,Pattern,CPF_LW_BESS\n"
        + "\n".join(f"2026,H{h}-{h + 1},66.9" for h in range(1, 24, 2))
        + "\n",
        encoding="utf-8",
    )
    assert read_bess_activation(bess)["CPF_LW_BESS"] == pytest.approx([0.669] * 24)
    pf = tmp_path / "Hydro_EfficiencyIncr.csv"
    pf.write_text(
        "NAME,YEAR,MONTH,DAY,PERIOD,VALUE\nA,2026,1,1,1,0\nA,2026,1,1,2,4.7\n"
        "A,2026,1,1,3,5\nB,2026,1,1,1,x\n",
        encoding="utf-8",
    )
    assert read_production_factors(pf) == {"A": 4.7}


# ── CLI: profile / flag precedence ──────────────────────────────────────
def _resolve(argv: list[str]):
    args = make_parser().parse_args(["bundle", *argv])
    apply_legacy_profile(
        args,
        PLEXOS_LEGACY_PROFILES,
        alias_dest="plexos_legacy",
        alias_flag="--plexos-legacy",
        argv=argv,
    )
    return args


@pytest.mark.parametrize(
    ("argv", "expected"),
    [
        ([], "availability"),
        (["--legacy-profile", "cen"], "cen"),
        (["--reserve-pricing", "cen"], "cen"),
        (
            ["--legacy-profile", "cen", "--reserve-pricing", "availability"],
            "availability",
        ),
    ],
)
def test_profile_flag_precedence(argv: list[str], expected: str) -> None:
    assert _resolve(argv).reserve_pricing == expected


@pytest.mark.parametrize("mode", ["availability", "cen"])
def test_main_records_the_pricing(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, mode: str
) -> None:
    monkeypatch.setenv("GTOPT_EL0_LINES", "")
    monkeypatch.delenv("GTOPT_EL0_LINES")
    bundle = fx.write_bundle(tmp_path / "bundle")
    hours = ",".join(str(h) for h in range(1, 25))
    (bundle / "Activation_Factors.csv").write_text(
        f"Service,{hours}\nCPF_RS,{','.join(['0.5'] * 24)}\n", encoding="utf-8"
    )
    (bundle / "Hydro_EfficiencyIncr.csv").write_text(
        "NAME,YEAR,MONTH,DAY,PERIOD,VALUE\nHYD,2026,11,7,1,2\n", encoding="utf-8"
    )
    out = tmp_path / "out"
    argv = [
        str(bundle),
        "-o",
        str(out),
        "--no-check",
        "--horizon-mode",
        "hourly",
        "--horizon-days",
        "1",
        "--lp-relax",
        "--reserve-pricing",
        mode,
    ]
    try:
        main(argv)
    except SystemExit as exc:
        assert not exc.code
    (prov_path,) = out.glob("*.provenance.json")
    prov = json.loads(prov_path.read_text())
    assert prov["reserve_pricing"]["mode"] == mode
