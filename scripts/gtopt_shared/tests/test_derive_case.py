# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for gtopt_shared.derive_case (add one unit to a base case)."""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

import pandas as pd
import pytest

from gtopt_shared.derive_case import (
    SPEC_FILE,
    DeriveCaseError,
    UnitSpec,
    add_unit,
    derive_case,
    next_uid,
    pick_donor,
    read_candidates_csv,
    read_spec,
    resolve_bus,
    spec_from_dict,
)


def _planning() -> dict[str, Any]:
    return {
        "options": {"input_directory": "."},
        "simulation": {
            "block_array": [{"uid": i + 1, "duration": 1.0} for i in range(4)],
            "stage_array": [
                {"uid": 1, "first_block": 0, "count_block": 2},
                {"uid": 2, "first_block": 2, "count_block": 2},
            ],
            "scenario_array": [{"uid": 1}, {"uid": 2}],
        },
        "system": {
            "name": "tiny",
            "bus_array": [{"uid": 1, "name": "B1"}, {"uid": 7, "name": "North"}],
            "generator_array": [
                {"uid": 3, "name": "pv_n", "bus": 7, "capacity": 20.0,
                 "pmax": [[0.0, 10.0], [5.0, 20.0]], "type": "solar"},
                {"uid": 4, "name": "pv_big", "bus": 1, "capacity": 100.0,
                 "pmax": "pmax", "type": "solar"},
                {"uid": 5, "name": "nocap", "bus": 1, "pmax": [[0.0, 4.0], [2.0, 8.0]],
                 "type": "wind"},
                {"uid": 6, "name": "nopmax", "bus": 1, "type": "gas"},
            ],
            "battery_array": [{"uid": 40, "name": "bat0", "bus": 1}],
        },
    }  # fmt: skip


@pytest.fixture
def base(tmp_path: Path) -> Path:
    d = tmp_path / "base"
    (d / "Generator").mkdir(parents=True)
    pd.DataFrame(
        {
            "scenario": [1, 1, 1, 1, 2, 2, 2, 2],
            "block": [1, 2, 3, 4, 1, 2, 3, 4],
            "uid": [4] * 8,
            "value": [0.0, 50.0, 30.0, 100.0, 0.0, 70.0, 10.0, 80.0],
        }
    ).to_csv(d / "Generator" / "pmax.csv", index=False)
    p = _planning()
    p["options"]["input_format"] = "csv"
    (d / "case.json").write_text(json.dumps(p), encoding="utf-8")
    return d / "case.json"


def test_resolve_bus_and_next_uid() -> None:
    p = _planning()
    assert resolve_bus(p, 7) == (7, "North")
    assert resolve_bus(p, "north") == (7, "North")
    assert resolve_bus(p, "1") == (1, "B1")
    with pytest.raises(DeriveCaseError):
        resolve_bus(p, "nowhere")
    assert next_uid(p) == 41
    assert next_uid({"system": {"name": "x", "bus_array": ["junk"]}}) == 1


def test_validate_errors() -> None:
    bad = [
        UnitSpec(kind="nuclear", bus=1, capacity=10),
        UnitSpec(kind="solar", bus=1, capacity=0),
        UnitSpec(kind="bess", bus=1, capacity=10),
        UnitSpec(kind="bess", bus=1, capacity=10, energy=40, efficiency=1.5),
        UnitSpec(kind="solar", bus=1, capacity=10, cf=2.0),
    ]
    for spec in bad:
        with pytest.raises(DeriveCaseError):
            spec.validate()
    assert UnitSpec(kind="solar", bus="A b", capacity=2.5).default_name() == (
        "NEW_SOLAR_A_b_2p5MW"
    )


def test_pick_donor() -> None:
    p = _planning()
    assert pick_donor(p, "solar", 7, None)["name"] == "pv_n"
    assert pick_donor(p, "solar", 99, None)["name"] == "pv_big"
    assert pick_donor(p, "solar", 7, "pv_big")["uid"] == 4
    assert pick_donor(p, "solar", 7, 3)["name"] == "pv_n"
    assert pick_donor(p, "wind", 1, None)["name"] == "nocap"
    assert pick_donor(p, "thermal", 1, None) is None
    with pytest.raises(DeriveCaseError):
        pick_donor(p, "solar", 7, "ghost")


def test_add_solar_inline_donor(tmp_path: Path) -> None:
    p = _planning()
    out, info = add_unit(p, tmp_path, UnitSpec(kind="solar", bus="North", capacity=40))
    gen = out["system"]["generator_array"][-1]
    assert info.uid == 41 and info.bus_uid == 7 and info.element == "generator_array"
    assert "pv_n" in info.profile_source
    # pv_n profile / 20 MW, scaled to 40 MW
    assert gen["pmax"] == [[0.0, 20.0], [10.0, 40.0]]
    assert gen["name"] == "NEW_SOLAR_North_40MW"
    # the input planning is not modified
    assert len(p["system"]["generator_array"]) == 4


def test_add_solar_file_donor_scenario_mean(base: Path) -> None:
    p = json.loads(base.read_text(encoding="utf-8"))
    out, info = add_unit(
        p, base.parent, UnitSpec(kind="solar", bus=1, capacity=10, name="pv_new")
    )
    gen = out["system"]["generator_array"][-1]
    assert "pv_big" in info.profile_source
    # mean of scenarios / 100 MW * 10 MW
    assert gen["pmax"] == [[0.0, 6.0], [2.0, 9.0]]


def test_add_wind_without_capacity_and_placeholder(tmp_path: Path) -> None:
    p = _planning()
    out, _ = add_unit(p, tmp_path, UnitSpec(kind="wind", bus=1, capacity=8))
    # donor "nocap": normalised by its largest pmax (8)
    assert out["system"]["generator_array"][-1]["pmax"] == [[0.0, 4.0], [2.0, 8.0]]
    out, info = add_unit(
        p, tmp_path, UnitSpec(kind="solar", bus=1, capacity=10, cf=0.5)
    )
    assert out["system"]["generator_array"][-1]["pmax"] == [[5.0, 5.0], [5.0, 5.0]]
    assert "placeholder" in info.profile_source
    p["system"]["generator_array"] = []
    out, info = add_unit(p, tmp_path, UnitSpec(kind="solar", bus=1, capacity=10))
    assert out["system"]["generator_array"][-1]["pmax"][0] == [2.5, 2.5]
    assert "0.25" in info.profile_source


def test_donor_without_pmax(tmp_path: Path) -> None:
    p = _planning()
    with pytest.raises(DeriveCaseError):
        add_unit(p, tmp_path, UnitSpec(kind="solar", bus=1, capacity=8, profile_from=6))


def test_add_thermal_and_bess(tmp_path: Path) -> None:
    p = _planning()
    out, info = add_unit(
        p, tmp_path, UnitSpec(kind="thermal", bus=1, capacity=50, gcost=80, uid=900)
    )
    gen = out["system"]["generator_array"][-1]
    assert gen["pmax"] == 50 and gen["gcost"] == 80 and info.uid == 900
    out, info = add_unit(
        p,
        tmp_path,
        UnitSpec(kind="bess", bus=7, capacity=25, energy=100, efficiency=0.9,
                 extra={"emin": 5.0}),
    )  # fmt: skip
    bat = out["system"]["battery_array"][-1]
    assert info.element == "battery_array"
    assert bat["pmax_charge"] == 25 and bat["emax"] == 100 and bat["emin"] == 5.0
    assert bat["input_efficiency"] == 0.9


def test_add_unit_duplicates(tmp_path: Path) -> None:
    p = _planning()
    with pytest.raises(DeriveCaseError):
        add_unit(p, tmp_path, UnitSpec(kind="thermal", bus=1, capacity=5, name="pv_n"))
    with pytest.raises(DeriveCaseError):
        add_unit(p, tmp_path, UnitSpec(kind="thermal", bus=1, capacity=5, uid=3))


def test_derive_case_writes_dir(base: Path, tmp_path: Path) -> None:
    out_dir = tmp_path / "derived"
    info = derive_case(base, UnitSpec(kind="thermal", bus=1, capacity=5), out_dir)
    assert info.json_path == out_dir / "case.json"
    assert (out_dir / "Generator").is_symlink()
    assert (out_dir / "Generator" / "pmax.csv").is_file()
    doc = json.loads(info.json_path.read_text(encoding="utf-8"))
    assert doc["system"]["name"] == "tiny+NEW_THERMAL_1_5MW"
    spec = read_spec(out_dir)
    assert spec["uid"] == 41 and spec["unit"]["kind"] == "thermal"
    assert (out_dir / SPEC_FILE).is_file()
    # idempotent re-derive into the same dir (symlinks already there)
    derive_case(base, UnitSpec(kind="thermal", bus=1, capacity=5), out_dir)
    # json_name override
    info = derive_case(
        base, UnitSpec(kind="thermal", bus=1, capacity=6), tmp_path / "d2",
        json_name="x.json",
    )  # fmt: skip
    assert info.json_path.name == "x.json"


def test_derive_case_refuses_inside_and_conflicts(base: Path, tmp_path: Path) -> None:
    spec = UnitSpec(kind="thermal", bus=1, capacity=5)
    with pytest.raises(DeriveCaseError):
        derive_case(base, spec, base.parent / "sub")
    with pytest.raises(DeriveCaseError):
        derive_case(base, spec, base.parent)
    out_dir = tmp_path / "clash"
    (out_dir / "Generator").mkdir(parents=True)
    with pytest.raises(DeriveCaseError):
        derive_case(base, spec, out_dir)
    bad = tmp_path / "bad.json"
    bad.write_text("[1, 2]")
    with pytest.raises(DeriveCaseError):
        derive_case(bad, spec, tmp_path / "o3")


def test_spec_from_dict() -> None:
    spec = spec_from_dict(
        {"kind": "bess", "bus": 3, "capacity": 5, "energy": 20, "emin": 1,
         "extra": {"soc": 2}}
    )  # fmt: skip
    assert spec.extra == {"emin": 1, "soc": 2}
    with pytest.raises(DeriveCaseError):
        spec_from_dict({"kind": "bess"})


def test_read_candidates_csv(tmp_path: Path) -> None:
    path = tmp_path / "cand.csv"
    path.write_text(
        "bus_uid,bus_name,power_mw,energy_mwh,type,name,capex_per_mw,wacc\n"
        "7,North,50,200,,bess_n,300000,0.08\n"
        ",B1,20,,bess,,,\n"
        "1,,30,,solar,pv_x,,\n",
        encoding="utf-8",
    )
    specs = read_candidates_csv(path, {"duration_h": 4, "fixed_om": 9.0})
    assert [s.bus for s in specs] == [7, "B1", 1]
    assert specs[0].energy == 200 and specs[0].capex == 300000 and specs[0].wacc == 0.08
    assert specs[1].energy == 80 and specs[1].kind == "bess"
    assert specs[2].kind == "solar" and specs[2].energy is None
    assert all(s.fixed_om == 9.0 for s in specs)


@pytest.mark.parametrize(
    "body",
    [
        "bus,power_mw\n",
        "bus,energy\n1,4\n",
        "bus,power_mw\n1,abc\n",
        "bus,power_mw\n1,inf\n",
        "bus,power_mw,type\n1,5,bess\n",
    ],
)
def test_read_candidates_csv_errors(tmp_path: Path, body: str) -> None:
    path = tmp_path / "c.csv"
    path.write_text(body, encoding="utf-8")
    with pytest.raises(DeriveCaseError):
        read_candidates_csv(path)


def test_derive_case_from_compressed_base(base: Path, tmp_path: Path) -> None:
    from gtopt_shared.committed_csv import zstd_compress  # noqa: PLC0415

    packed = base.with_name(base.name + ".zst")
    packed.write_bytes(zstd_compress(base.read_bytes()))
    base.unlink()
    out_dir = tmp_path / "from_zst"
    info = derive_case(packed, UnitSpec(kind="thermal", bus=1, capacity=5), out_dir)
    # The derived planning is written plain, named after the logical JSON.
    assert info.json_path == out_dir / "case.json"
    assert not (out_dir / "case.json.zst").exists()
    doc = json.loads(info.json_path.read_text(encoding="utf-8"))
    assert doc["system"]["name"] == "tiny+NEW_THERMAL_1_5MW"
