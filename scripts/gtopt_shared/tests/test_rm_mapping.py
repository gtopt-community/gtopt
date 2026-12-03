# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of gtopt_shared.rm_mapping (plaintext reserve-market mapping)."""

from __future__ import annotations

import copy
import json
from pathlib import Path

import pytest

from gtopt_shared import rm_mapping as rm

SYSTEM = {
    "generator_array": [{"uid": 1, "name": "g1"}, {"uid": 2, "name": "g2"}],
    "reserve_provision_array": [
        {"uid": 1, "name": "rp1", "generator": "g1"},
        {"uid": 2, "name": "rp2", "generator": "g2"},
        {"uid": 3, "name": "rp3", "generator": "bess_gen"},
    ],
}
MARKET = {
    "name": "mk",
    "block_array": [
        {"name": "night", "start_hour": 0, "end_hour": 8},
        {"name": "day", "start_hour": 8, "end_hour": 24},
    ],
    "service_array": [{"name": "R+", "market_id": "UP"}, {"name": "R-"}],
    "participant_array": [{"name": "p1", "group": "G1"}],
    "configuration_array": [
        {
            "name": "c1",
            "market_id": "CFG-1",
            "participant": "p1",
            "generator": "g1",
            "reserve_provision": "rp1",
            "technology": "coal",
        },
        {
            "name": "c3",
            "participant": "p1",
            "generator": "bess_gen",
            "technology": "coal",
        },
    ],
    "theta_array": [
        {"technology": "coal", "service": "R+", "theta": 4.0},
        {"technology": "coal", "service": "R-", "theta": 4.0},
    ],
    "capacity_array": [{"configuration": "c1", "service": "R+", "max_mw": 20}],
    "raw_offer_table": "mk_raw",
}


def _case(tmp: Path, market: dict, **opts) -> Path:
    planning = {"options": opts, "system": {**SYSTEM, "reserve_market_array": [market]}}
    p = tmp / "case.json"
    p.write_text(json.dumps(planning))
    return p


def test_clean_mapping_passes_with_coverage_note(tmp_path: Path) -> None:
    rep = rm.check_case(_case(tmp_path, MARKET))
    assert rep.ok(), rep.errors
    assert any("rp2" in n for n in rep.notes)  # g2 offered by nobody


def test_every_problem_is_reported(tmp_path: Path) -> None:
    m = copy.deepcopy(MARKET)
    m["configuration_array"].append(
        {
            "name": "c9",
            "market_id": "CFG-1",  # duplicate market id
            "participant": "nobody",
            "generator": "g9",
            "reserve_provision": "rp9",
            "technology": "",
            "status": "weird",
        }
    )
    m["participant_array"].append({"name": "p2"})
    m["block_array"][1]["end_hour"] = 20
    m["capacity_array"] = [
        {"configuration": "cX", "service": "R+", "max_mw": 0},
        {"configuration": "c1", "service": "R+", "max_mw": 5},
    ]
    m["theta_array"].pop()
    m["offer_table"] = "offers"
    rep = rm.check_case(_case(tmp_path, m))
    text = "\n".join(rep.errors)
    for needle in (
        "market_id 'CFG-1' is used twice",
        "unknown participant 'nobody'",
        "unknown generator 'g9'",
        "unknown reserve_provision 'rp9'",
        "status 'weird'",
        "no technology",
        "participant 'p2' has no group",
        "do not reach 24 h",
        "capacity row cX/R+",
        "no theta for technology 'coal', service 'R-'",
        "exclusive",
    ):
        assert needle in text, needle
    assert any("max_mw" in n for n in rep.notes)
    assert not rep.ok()


def test_block_gaps_and_cen_and_no_services(tmp_path: Path) -> None:
    m = copy.deepcopy(MARKET)
    m["block_array"][1]["start_hour"] = 9
    assert any("tile" in e for e in rm.check_market(m, SYSTEM).errors)
    m = copy.deepcopy(MARKET)
    m.pop("block_array")
    m["rules"] = "cen"
    assert rm.check_market(m, SYSTEM).ok()
    m["service_array"] = []
    assert any("no service_array" in e for e in rm.check_market(m, SYSTEM).errors)
    rep = rm.check_case(_empty_case(tmp_path))
    assert rep.ok() and rep.notes


def _empty_case(tmp: Path) -> Path:
    p = tmp / "empty.json"
    p.write_text(json.dumps({"system": {}}))
    return p


def test_mapping_tables_are_read_offers_never(tmp_path: Path) -> None:
    import pyarrow as pa
    import pyarrow.parquet as pq

    d = tmp_path / "input" / "ReserveMarket"
    d.mkdir(parents=True)
    m = copy.deepcopy(MARKET)
    parts = m.pop("participant_array")
    pq.write_table(pa.Table.from_pylist(parts), d / "parts.parquet")
    m["participant_table"] = "parts"
    (d / "theta.csv").write_text(
        "technology,service,theta\ncoal,R+,4\ncoal,R-,4\n", encoding="utf-8"
    )
    m.pop("theta_array")
    m["theta_table"] = "theta"
    # the raw offers may be sealed: never opened
    (d / "mk_raw.parquet.gtseal").write_bytes(b"GTSEAL\x00\x01junk")
    case = _case(tmp_path, m, input_directory="input")
    rep = rm.check_case(case)
    assert rep.ok(), rep.errors
    assert rm.main(["check", str(case)]) == 0
    assert rm.main(["check", str(case), "--json"]) == 0


def test_sealed_mapping_tables_are_refused(tmp_path: Path, capsys) -> None:
    d = tmp_path / "input" / "ReserveMarket"
    d.mkdir(parents=True)
    (d / "parts.parquet.gtseal").write_bytes(b"x")
    m = copy.deepcopy(MARKET)
    m["participant_table"] = "parts"
    case = _case(tmp_path, m, input_directory="input")
    with pytest.raises(rm.MappingError, match="sealed"):
        rm.check_case(case)
    assert rm.main(["check", str(case)]) == 2
    assert "sealed" in capsys.readouterr().err
    with pytest.raises(rm.MappingError):
        rm.check_case(tmp_path / "case.json.gtseal")
    m["participant_table"] = "missing"
    with pytest.raises(rm.MappingError, match="not found"):
        rm.check_case(_case(tmp_path, m, input_directory="input"))


def test_cli_failures_and_template(tmp_path: Path, capsys) -> None:
    m = copy.deepcopy(MARKET)
    m["configuration_array"][0]["generator"] = "nope"
    case = _case(tmp_path, m)
    assert rm.main(["check", str(case)]) == 1
    out = capsys.readouterr().out
    assert "ERROR:" in out and "note:" in out
    assert rm.main(["template", str(case), "--market", "sscc"]) == 0
    skel = json.loads(capsys.readouterr().out)["configuration_array"]
    assert [r["market_id"] for r in skel] == ["g1", "g2", "bess_gen"]
    assert skel[0]["name"] == "sscc_g1"
