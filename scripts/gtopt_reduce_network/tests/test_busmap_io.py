# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for busmap / linemap / aggregator CSV roundtrips and the
reducer config JSON writer."""

from __future__ import annotations

from pathlib import Path

from gtopt_reduce_network._busmap import (
    AggregatorRow,
    BusmapRow,
    LinemapRow,
    load_aggregator,
    load_busmap,
    load_linemap,
    load_reducer_config,
    save_aggregator,
    save_busmap,
    linemap_state_map_rows,
    save_linemap,
    save_reducer_config,
    save_state_map,
)


def test_busmap_roundtrip(tmp_path: Path) -> None:
    rows = [BusmapRow(1, 1), BusmapRow(2, 1), BusmapRow(3, 3)]
    p = tmp_path / "busmap.csv"
    save_busmap(rows, p)
    again = load_busmap(p)
    assert again == rows


def test_linemap_roundtrip_with_intra(tmp_path: Path) -> None:
    rows = [
        LinemapRow(10, 100, "inter-cluster"),
        LinemapRow(11, None, "intra-cluster"),
        LinemapRow(12, 100, "parallel-merge"),
    ]
    p = tmp_path / "linemap.csv"
    save_linemap(rows, p)
    again = load_linemap(p)
    assert again == rows


def test_state_map_rows_sum_rules_only() -> None:
    rows = [
        LinemapRow(10, 100, "inter-cluster"),
        LinemapRow(12, 100, "parallel-merge"),
        LinemapRow(11, None, "intra-cluster"),  # dropped: no state
        LinemapRow(20, 200, "series-merge"),  # min, not sum: unmapped
        LinemapRow(30, 30, "inter-cluster"),  # identity: no row needed
    ]
    out = linemap_state_map_rows(rows)
    assert out == [
        {
            "from_class": "Line",
            "from_var": "*",
            "from_uid": 100,
            "to_class": "Line",
            "to_var": "*",
            "to_uid": 10,
            "coeff": 1.0,
        },
        {
            "from_class": "Line",
            "from_var": "*",
            "from_uid": 100,
            "to_class": "Line",
            "to_var": "*",
            "to_uid": 12,
            "coeff": 1.0,
        },
    ]


def test_save_state_map_csv(tmp_path: Path) -> None:
    p = tmp_path / "sub" / "state_map.csv"
    save_state_map([LinemapRow(10, 100, "inter-cluster")], p)
    lines = p.read_text().splitlines()
    assert lines == [
        "from_class,from_var,from_uid,to_class,to_var,to_uid,coeff",
        "Line,*,100,Line,*,10,1.0",
    ]


def test_aggregator_roundtrip(tmp_path: Path) -> None:
    rows = [
        AggregatorRow("generator", 1, 5, 5, 1.0),
        AggregatorRow("demand", 2, 5, 5, 1.0),
        AggregatorRow("turbine", 3, 7, 5, 1.0),
    ]
    p = tmp_path / "agg.csv"
    save_aggregator(rows, p)
    again = load_aggregator(p)
    assert again == rows


def test_reducer_config_roundtrip(tmp_path: Path) -> None:
    cfg = {"target_buses": 50, "distance": "ptdf", "anchors": [1, 2, 3]}
    p = tmp_path / "cfg.json"
    save_reducer_config(cfg, p)
    again = load_reducer_config(p)
    assert again == cfg
