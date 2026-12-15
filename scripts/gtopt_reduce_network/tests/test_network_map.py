# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Verified full <-> reduced network map: a clean map on
the real reductions, one synthetic failing case per rule."""

from __future__ import annotations

import dataclasses
import json
import logging
from pathlib import Path

import pytest

from gtopt_reduce_network._busmap import AggregatorRow, BusmapRow, LinemapRow
from gtopt_reduce_network._io import Case, load_case
from gtopt_reduce_network._network_map import (
    MapIssue,
    errors,
    network_map_document,
    resolve_line,
    verify_network_map,
)
from gtopt_reduce_network._reduce import ReduceConfig, ReduceResult, reduce_case
from gtopt_reduce_network.main import main


def _verify(full: Case, res: ReduceResult) -> list[MapIssue]:
    return verify_network_map(full, res.case, res.busmap, res.linemap, res.aggregator)


def _rules(issues: list[MapIssue]) -> set[str]:
    return {i.rule for i in errors(issues)}


@pytest.mark.parametrize("k", [3, 7, 10])
def test_ieee14_map_is_valid(ieee14_path: Path, k: int) -> None:
    full = load_case(ieee14_path)
    res = reduce_case(full, ReduceConfig(target_buses=k))
    assert errors(_verify(full, res)) == []


def test_ieee57_map_is_valid(ieee57_path: Path) -> None:
    full = load_case(ieee57_path)
    res = reduce_case(full, ReduceConfig(target_buses=12))
    assert errors(_verify(full, res)) == []


def test_tiny_chain_with_local_merges(tiny_chain_case: Case) -> None:
    """Parallel + series merges, then aggregation: chains resolve."""
    res = reduce_case(tiny_chain_case, ReduceConfig(target_buses=2))
    assert errors(_verify(tiny_chain_case, res)) == []


@pytest.fixture
def reduced(two_clusters_case: Case) -> tuple[Case, ReduceResult]:
    cfg = ReduceConfig(
        target_buses=2, user_anchor_uids=(1, 6), skip_local_simplify=True
    )
    res = reduce_case(two_clusters_case, cfg)
    assert errors(_verify(two_clusters_case, res)) == []
    return two_clusters_case, res


def test_m1_bus_rows(reduced: tuple[Case, ReduceResult]) -> None:
    full, res = reduced
    # a missing row
    res.busmap = [r for r in res.busmap if r.original_bus_uid != 2]
    assert _rules(_verify(full, res)) >= {"M1"}
    # an ambiguous row
    full2, res2 = full, dataclasses.replace(res)
    res2.busmap = list(res.busmap) + [
        BusmapRow(original_bus_uid=1, cluster_bus_uid=6),
        BusmapRow(original_bus_uid=2, cluster_bus_uid=999),
    ]
    issues = _verify(full2, res2)
    msgs = [i.message for i in issues if i.rule == "M1"]
    assert any("several" in m for m in msgs)
    assert any("not in the reduced case" in m for m in msgs)


def test_m2_line_rows(reduced: tuple[Case, ReduceResult]) -> None:
    full, res = reduced
    some = res.linemap[0].original_line_uid
    res.linemap = [r for r in res.linemap if r.original_line_uid != some]
    assert "M2" in _rules(_verify(full, res))
    # a drop without a declared reason
    res.linemap.append(
        LinemapRow(original_line_uid=some, equivalent_line_uid=None, rule="gone")
    )
    issues = _verify(full, res)
    assert any("no declared drop reason" in i.message for i in issues)


def test_m2_resolve_chain_and_cycle() -> None:
    rows = {
        1: [LinemapRow(1, 50, "parallel-merge")],
        50: [LinemapRow(50, 900, "inter-cluster")],
        2: [LinemapRow(2, 3, "series-merge")],
        3: [LinemapRow(3, 2, "series-merge")],
        4: [LinemapRow(4, None, "intra-cluster")],
        5: [LinemapRow(5, 5, "parallel-merge")],
    }
    reduced = {900, 5, 7}
    assert resolve_line(1, rows, reduced) == {900}
    assert resolve_line(2, rows, reduced) == {"cycle"}
    assert resolve_line(4, rows, reduced) == {"dropped:intra-cluster"}
    assert resolve_line(5, rows, reduced) == {5}
    assert resolve_line(7, rows, reduced) == {7}  # kept intact
    assert resolve_line(8, rows, reduced) == set()


def test_m3_components(reduced: tuple[Case, ReduceResult]) -> None:
    full, res = reduced
    gens = res.case.array("generator_array")
    # moved to the wrong reduced bus
    other = {r.cluster_bus_uid for r in res.busmap} - {
        r.cluster_bus_uid for r in res.busmap if r.original_bus_uid == 1
    }
    gens[0]["bus"] = next(iter(other))
    assert "M3" in _rules(_verify(full, res))
    # a share that does not sum to 1
    res.aggregator.append(AggregatorRow("generator", int(gens[0]["uid"]), 1, 1, 0.5))
    assert any("shares sum" in i.message for i in _verify(full, res))
    # missing in the reduced case
    res.case.system["generator_array"] = []
    assert any("missing" in i.message for i in _verify(full, res))


def test_a1_a2_injection_sums(reduced: tuple[Case, ReduceResult]) -> None:
    full, res = reduced
    res.case.array("generator_array")[0]["capacity"] = 1.0e3
    res.case.array("demand_array")[0]["lmax"] = 7.0
    assert _rules(_verify(full, res)) >= {"A1", "A2"}
    # a schedule-valued field is reported, not compared
    res.case.array("demand_array")[0]["lmax"] = "lmax_file"
    warns = [i for i in _verify(full, res) if i.severity == "warning"]
    assert any(i.rule == "A2" for i in warns)


def test_a3_corridor(reduced: tuple[Case, ReduceResult]) -> None:
    full, res = reduced
    eq = next(
        ln
        for ln in res.case.array("line_array")
        if any(
            r.equivalent_line_uid == ln["uid"] and r.rule == "inter-cluster"
            for r in res.linemap
        )
    )
    eq["tmax_ab"] = float(eq["tmax_ab"]) + 1.0
    eq["reactance"] = float(eq["reactance"]) * (1.0 + 1e-6)
    a3 = [i for i in _verify(full, res) if i.rule == "A3"]
    assert len(a3) == 2


def _run(argv: list[str]) -> int | str | None:
    with pytest.raises(SystemExit) as exc:
        main(argv)
    return exc.value.code


def test_cli_verify_map(
    tmp_path: Path, ieee14_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    out = tmp_path / "r.json"
    with caplog.at_level(logging.INFO):
        assert _run(["reduce", str(ieee14_path), "-K", "5", "-o", str(out)]) == 0
    assert "network map: 0 error(s)" in caplog.text
    # strict / off on a valid map: exit 0
    raw = json.loads(ieee14_path.read_text(encoding="utf-8"))
    case_path = tmp_path / "c.json"
    case_path.write_text(json.dumps(raw), encoding="utf-8")
    for mode in ("strict", "off"):
        assert _run(["reduce", str(case_path), "-K", "5", "--verify-map", mode]) == 0


def test_cli_strict_exits_on_error(
    tmp_path: Path, ieee14_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    import gtopt_reduce_network.main as cli  # noqa: PLC0415

    def broken(*_args: object, **_kw: object) -> list[MapIssue]:
        return [MapIssue("M1", "error", "Bus", 1, "x")]

    monkeypatch.setattr(cli, "verify_network_map", broken)
    argv = ["reduce", str(ieee14_path), "-K", "5", "-o", str(tmp_path / "r.json")]
    assert _run([*argv, "--verify-map", "strict"]) == 1
    assert _run([*argv, "--verify-map", "warn"]) == 0


# --- network_map.json (gtopt-stability projection) -------------------------


def _netmap(full: Case, res: ReduceResult) -> dict:
    return network_map_document(full, res.case, res.busmap, res.linemap, name="t")


def _map_consistent(full: Case, res: ReduceResult, doc: dict) -> None:
    """Every full bus once; a line has a corridor iff it crosses groups,
    and the corridor joins exactly those groups."""
    group = {e["full_uid"]: e["reduced_uid"] for e in doc["bus_array"]}
    assert sorted(group) == sorted(full.bus_name_by_uid)
    red_lines = {int(ln["uid"]): ln for ln in res.case.array("line_array")}
    full_lines = {int(ln["uid"]): ln for ln in full.array("line_array")}

    def bus(case: Case, ref: object) -> int:
        return ref if isinstance(ref, int) else case.bus_uid_by_name[ref]

    for e in doc["line_array"]:
        ln = full_lines[e["full_uid"]]
        ga = group[bus(full, ln["bus_a"])]
        gb = group[bus(full, ln["bus_b"])]
        if "reduced_uid" not in e:
            assert ga == gb
            continue
        cor = red_lines[e["reduced_uid"]]
        ends = {bus(res.case, cor["bus_a"]), bus(res.case, cor["bus_b"])}
        assert ends == {ga, gb}


@pytest.mark.parametrize("k", [3, 7])
def test_network_map_document_ieee14(ieee14_path: Path, k: int) -> None:
    full = load_case(ieee14_path)
    res = reduce_case(full, ReduceConfig(target_buses=k))
    doc = _netmap(full, res)
    assert doc["name"] == "t"
    _map_consistent(full, res, doc)
    gens = {e["full_uid"] for e in doc["generator_array"]}
    assert gens == {int(g["uid"]) for g in full.array("generator_array")}
    assert all(e["full_uid"] == e["reduced_uid"] for e in doc["demand_array"])


def test_network_map_document_series_chain(tiny_chain_case: Case) -> None:
    """Merged chains: only the pieces crossing a group border are members."""
    res = reduce_case(tiny_chain_case, ReduceConfig(target_buses=2))
    doc = _netmap(tiny_chain_case, res)
    _map_consistent(tiny_chain_case, res, doc)
    assert any("reduced_uid" in e for e in doc["line_array"])


def test_network_map_document_pst_and_dc(reduced: tuple[Case, ReduceResult]) -> None:
    full, res = reduced
    full = full.deepcopy()
    tie = next(ln for ln in full.array("line_array") if int(ln["uid"]) == 3)
    tie["phase_shift_mode"] = "controllable"
    doc = _netmap(full, res)
    entry = next(e for e in doc["line_array"] if e["full_uid"] == 3)
    assert entry.get("pst") is True
    assert "reduced_uid" in entry
    # a DC link (no reactance) is not a branch of the AC map
    del tie["reactance"]
    doc = _netmap(full, res)
    assert all(e["full_uid"] != 3 for e in doc["line_array"])


def test_network_map_document_refuses_a_broken_map(
    reduced: tuple[Case, ReduceResult],
) -> None:
    full, res = reduced
    bad = dataclasses.replace(res)
    bad.busmap = [r for r in res.busmap if r.original_bus_uid != 2]
    with pytest.raises(ValueError, match="no busmap row"):
        _netmap(full, bad)
    bad = dataclasses.replace(res)
    bad.linemap = [
        LinemapRow(original_line_uid=3, equivalent_line_uid=None, rule="intra-cluster")
        if r.original_line_uid == 3
        else r
        for r in res.linemap
    ]
    with pytest.raises(ValueError, match="crosses reduced buses"):
        _netmap(full, bad)


def test_cli_writes_network_map(tmp_path: Path, ieee14_path: Path) -> None:
    out = tmp_path / "r.json"
    assert _run(["reduce", str(ieee14_path), "-K", "5", "-o", str(out)]) == 0
    doc = json.loads((tmp_path / "r.network_map.json").read_text(encoding="utf-8"))
    assert doc["name"] == "r"
    assert len(doc["bus_array"]) == 14
    full = load_case(ieee14_path)
    reduced_case = load_case(out)
    group = {e["full_uid"]: e["reduced_uid"] for e in doc["bus_array"]}
    assert set(group.values()) <= set(reduced_case.bus_name_by_uid)
    assert {e["full_uid"] for e in doc["line_array"]} <= {
        int(ln["uid"]) for ln in full.array("line_array")
    }


def test_cli_network_map_failure_is_a_warning(
    tmp_path: Path,
    ieee14_path: Path,
    monkeypatch: pytest.MonkeyPatch,
    caplog: pytest.LogCaptureFixture,
) -> None:
    import gtopt_reduce_network.main as cli  # noqa: PLC0415

    def broken(*_args: object, **_kw: object) -> dict:
        raise ValueError("x")

    monkeypatch.setattr(cli, "network_map_document", broken)
    out = tmp_path / "r.json"
    with caplog.at_level(logging.WARNING):
        assert _run(["reduce", str(ieee14_path), "-K", "5", "-o", str(out)]) == 0
    assert "network_map.json not written" in caplog.text
    assert not (tmp_path / "r.network_map.json").exists()
