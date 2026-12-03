# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Command line, offline from a pre-filled cache."""

from __future__ import annotations

import csv
import json
import runpy
from pathlib import Path

import pandas as pd
import pytest

from infotec2gtopt import cli
from infotec2gtopt.tests.synthetic import raw_fixture, write_cache, write_case


def test_parse_helpers() -> None:
    assert cli.parse_classes("345=1.02,0=1") == ((345.0, 1.02), (0.0, 1.0))
    assert not cli.parse_classes(None)
    assert cli.parse_blocks("1-3,7") == [1, 2, 3, 7]
    assert cli.parse_blocks("") is None


def test_fetch_build_oppoint_acflow(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    cache = tmp_path / "cache"
    write_cache(raw_fixture(), cache)
    common = ["--cache-dir", str(cache), "--offline", "--pause", "0"]
    assert cli.main(["fetch", *common, "--lists", "reactores,cer"]) == 0
    # a sheet missing from the cache is an error, never fatal
    assert cli.main(["-v", "fetch", *common, "--lists", "condensadores_series"]) == 0
    net = tmp_path / "net"
    assert (
        cli.main(
            ["build", *common, "-o", str(net), "--vlimits", "0.9,1.1",
             "--as-of", "2030-01-01", "--phase-shift", "vector-group"]
        )
        == 0
    )  # fmt: skip
    planning = json.loads((net / "network.json").read_text(encoding="utf-8"))
    assert planning["system"]["bus_array"][0]["vmin_pu"] == 0.9
    case = write_case(planning, tmp_path / "case")
    assert cli.main(["build", *common, "-o", str(net), "--match-case", str(case)]) == 0
    q = json.loads((net / "quality.json").read_text(encoding="utf-8"))
    assert q["name_matches"]["bus"] >= 9
    op = tmp_path / "op"
    assert (
        cli.main(
            ["oppoint", "--network", str(net), "--case", str(case), "--results",
             str(case.parent / "output"), "-o", str(op), "--start-date", "2020-01-01",
             "--load-pf-class", "0=0.97", "--vset-class", "0=1.01", "--blocks", "1-2",
             "--mapping", str(net / "mapping.csv")]
        )
        == 0
    )  # fmt: skip
    assert set(pd.read_parquet(op / "units.parquet").vset) == {1.01}
    pytest.importorskip("pandapower")
    assert cli.main(["acflow", "--network", str(net), "--oppoint", str(op)]) == 0
    out = json.loads(capsys.readouterr().out)
    assert out["blocks"] == 4 and out["converged"] == 4


def test_offline_miss_and_module_entry(tmp_path: Path) -> None:
    with pytest.raises(OSError, match="offline"):
        cli.main(
            ["fetch", "--cache-dir", str(tmp_path), "--offline", "--lists", "barras"]
        )
    with pytest.raises(SystemExit) as e:
        runpy.run_module("infotec2gtopt", run_name="__main__", alter_sys=True)
    assert e.value.code == 2  # argparse: subcommand required
    import infotec2gtopt  # noqa: PLC0415

    with pytest.raises(SystemExit):
        infotec2gtopt.main()


def test_online_client_uses_generic_user_agent(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    seen: list[tuple[str, str]] = []

    def fake(url: str, timeout: float = 120.0, user_agent: str = "") -> bytes:
        del timeout
        seen.append((url, user_agent))
        return b"[]"

    monkeypatch.setattr(cli, "urllib_get", fake)
    assert (
        cli.main(
            ["fetch", "--cache-dir", str(tmp_path), "--pause", "0", "--lists", "barras"]
        )
        == 0
    )
    assert seen[0][0].endswith("/barras/")
    assert seen[0][1] == cli.USER_AGENT and "@" not in cli.USER_AGENT


def test_build_and_oppoint_with_overrides(tmp_path: Path) -> None:
    cache = tmp_path / "cache"
    write_cache(raw_fixture(), cache)
    common = ["--cache-dir", str(cache), "--offline"]
    ov = tmp_path / "overrides.csv"
    ov.write_text(
        "# synthetic\n"
        "action,a,b,share,r_ohm,x_ohm,rate_mva,note\n"
        "merge,PLANTA 220,NORTE 220,,,,,\n"
        "map_bus,MyCentro66,CENTRO 66,1.0,,,,\n"
        "map_unit,MyPlanta,PLANTA U1,,,,,\n"
        "map_bus,Ghost,NO SUCH BUS,,,,,\n"
        "drop,NOWHERE,,,,,,\n",
        encoding="utf-8",
    )
    net = tmp_path / "net"
    assert (
        cli.main(
            ["build", *common, "-o", str(net), "--overrides", str(ov),
             "--island-min-score", "0.9", "--no-join-islands",
             "--no-level-transformers"]
        )
        == 0
    )  # fmt: skip
    q = json.loads((net / "quality.json").read_text(encoding="utf-8"))
    assert q["mapping_overrides"] == 2
    assert q["quality"]["events"]["override_merge"] == 1
    rows = list(csv.DictReader((net / "mapping.csv").open(encoding="utf-8")))
    planta = next(r for r in rows if r["name"] == "PLANTA 220")
    norte = next(r for r in rows if r["name"] == "NORTE 220")
    assert planta["uid"] == norte["uid"]  # merged: points at NORTE 220
    assert next(r for r in rows if r["name"] == "CENTRO 66")["match_name"] == (
        "MyCentro66"
    )
    assert (net / "islands_left.csv").exists() and (net / "island_joins.csv").exists()
    planning = json.loads((net / "network.json").read_text(encoding="utf-8"))
    case = write_case(planning, tmp_path / "case")
    op = tmp_path / "op"
    assert (
        cli.main(
            ["oppoint", "--network", str(net), "--case", str(case), "--results",
             str(case.parent / "output"), "-o", str(op), "--overrides", str(ov),
             "--fuzzy-min-score", "0.95"]
        )
        == 0
    )  # fmt: skip
    rep = json.loads((op / "oppoint_report.json").read_text(encoding="utf-8"))
    assert "NOWHERE" not in rep["unmatched_demand_buses"]  # dropped
