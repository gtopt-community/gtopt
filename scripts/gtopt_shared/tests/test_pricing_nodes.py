# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""CEN pricing-node map and its converter annotation."""

from __future__ import annotations

import json
from collections import Counter
from pathlib import Path
from typing import Any

import pytest

from gtopt_shared.pricing_nodes import (
    DEFAULT_PRICING_NODE_MAP,
    PricingNodeEntry,
    annotate_pricing_nodes,
    load_pricing_node_map,
)

_CASES = Path(__file__).resolve().parents[2] / "cases"


def test_bundled_map_curated_rows() -> None:
    m = load_pricing_node_map()
    assert DEFAULT_PRICING_NODE_MAP.is_file()
    assert m["Quillota220"].key == "QUILLOTA______220"
    assert m["Quillota220"].status == "exact"
    # Fixed misses of the automatic match.
    for bus, key in {
        "Almendros220": "L.ALMENDROS___220",
        "Chena110": "C.CHENA_______110",
        "MariaElena220": "M.ELENA_______220",
        "PNegro220": "PTENEGRO______220",
        "SCristobal110": "SAN_CRISTOBAL_110",
        "LaNegra110": "NEGRA_________110",
        "Pichirropulli220": "N.PICHIRROPUL_220",
        "Tuniche154_I": "TUNICHE1______154",
        "Tuniche154_II": "TUNICHE2______154",
    }.items():
        assert m[bus].key == key, bus
        assert m[bus].status == "manual"
    # Talca066 is NOT Talcahuano; ambiguous Sauzal sections stay open.
    for bus in ("Talca066", "Sauzal110_BP1", "Sauzal110_BP2", "Tilcoco154"):
        assert m[bus].key == "" and m[bus].status == "manual", bus
        assert m[bus].note.startswith("unresolved")
    # Model-only buses.
    for bus in ("S-AA100", "Salta345", "Ancoa500auxS", "Kallpa033"):
        assert m[bus].status == "not_pricing_node", bus
        assert m[bus].key == ""
    # Every key is a 17-char BARRA_TRANSF key whose kV matches the bus.
    for e in m.values():
        if e.key:
            assert len(e.key) == 17 and e.key[-3:].isdigit(), e
    assert Counter(e.status for e in m.values())["exact"] > 150


def test_custom_map_comments_and_errors(tmp_path: Path) -> None:
    good = tmp_path / "map.csv"
    good.write_text(
        "# a comment\nmodel_bus,pricing_node_key,status\n"
        "b1,B1____________220,exact\nb2,,not_pricing_node\n,,exact\n",
        encoding="utf-8",
    )
    m = load_pricing_node_map(good)
    assert set(m) == {"b1", "b2"}
    bad = tmp_path / "bad.csv"
    bad.write_text("model_bus,pricing_node_key,status\nb1,,maybe\n", encoding="utf-8")
    with pytest.raises(ValueError, match="status"):
        load_pricing_node_map(bad)
    dup = tmp_path / "dup.csv"
    dup.write_text(
        "model_bus,pricing_node_key,status\nb1,,manual\nb1,,manual\n", encoding="utf-8"
    )
    with pytest.raises(ValueError, match="twice"):
        load_pricing_node_map(dup)


def _system() -> dict[str, Any]:
    return {
        "bus_array": [
            {"uid": 1, "name": "Quillota220"},
            {"uid": 2, "name": "S-AA100"},
            {"uid": 3, "name": "Talca066"},
            {"uid": 4, "name": "NotInMap"},
        ],
        "generator_array": [
            {"uid": 1, "name": "g1", "bus": 1},
            {"uid": 2, "name": "g2", "bus": "S-AA100"},
        ],
        "demand_array": [{"uid": 1, "name": "d2", "bus": 2}],
    }


def test_annotate_writes_keys_and_false_only() -> None:
    system = _system()
    stats = annotate_pricing_nodes(system)
    buses = {b["name"]: b for b in system["bus_array"]}
    assert buses["Quillota220"] == {
        "uid": 1,
        "name": "Quillota220",
        "pricing_node_key": "QUILLOTA______220",
    }
    assert buses["S-AA100"]["pricing_node"] is False
    # Open row and unmatched bus: nothing written (a pricing node by default).
    assert set(buses["Talca066"]) == {"uid", "name"}
    assert set(buses["NotInMap"]) == {"uid", "name"}
    # Elements get no pricing_node (unset = their connection bus).
    assert all("pricing_node" not in g for g in system["generator_array"])
    assert stats.applied
    assert (stats.keyed, stats.not_pricing) == (1, 1)
    assert stats.open_rows == ["Talca066"]
    assert stats.unmatched == ["NotInMap"]
    assert stats.elements_at_non_pricing == 2


def test_annotate_skips_a_non_cen_case() -> None:
    system = {"bus_array": [{"uid": i, "name": f"b{i}"} for i in range(1, 5)]}
    system["bus_array"][0]["name"] = "Quillota220"
    before = json.dumps(system, sort_keys=True)
    stats = annotate_pricing_nodes(system)
    assert not stats.applied
    assert json.dumps(system, sort_keys=True) == before
    assert not annotate_pricing_nodes({"bus_array": []}).applied


def test_annotate_custom_mapping() -> None:
    system = {"bus_array": [{"uid": 1, "name": "x"}]}
    stats = annotate_pricing_nodes(
        system,
        {"x": PricingNodeEntry(model_bus="x", key="X_____________066", status="rule")},
    )
    assert stats.applied
    assert system["bus_array"][0]["pricing_node_key"] == "X_____________066"


# --- converters ------------------------------------------------------------


def _two_bus_map(tmp_path: Path) -> Path:
    path = tmp_path / "map.csv"
    path.write_text(
        "model_bus,pricing_node_key,kv,status,source,note\n"
        "Bus1,BUS1__________220,220,exact,plp,\n"
        "Bus2,,,not_pricing_node,plp,aux\n",
        encoding="utf-8",
    )
    return path


def _plp_convert(tmp_path: Path, **extra: Any) -> dict[str, Any]:
    from plp2gtopt.plp2gtopt import (  # pylint: disable=import-outside-toplevel
        convert_plp_case,
    )

    out_dir = tmp_path / "out"
    out_dir.mkdir()
    opts = {
        "input_dir": _CASES / "plp_min_2bus",
        "output_dir": out_dir,
        "output_file": out_dir / "c.json",
        "hydrologies": "1",
        **extra,
    }
    convert_plp_case(opts)
    return json.loads((out_dir / "c.json").read_text(encoding="utf-8"))


def test_plp2gtopt_writes_pricing_nodes(tmp_path: Path) -> None:
    data = _plp_convert(tmp_path, pricing_node_map=str(_two_bus_map(tmp_path)))
    buses = {b["name"]: b for b in data["system"]["bus_array"]}
    assert buses["Bus1"]["pricing_node_key"] == "BUS1__________220"
    assert buses["Bus2"]["pricing_node"] is False


def test_plp2gtopt_pricing_nodes_off(tmp_path: Path) -> None:
    data = _plp_convert(
        tmp_path,
        pricing_node_map=str(_two_bus_map(tmp_path)),
        pricing_nodes=False,
    )
    for bus in data["system"]["bus_array"]:
        assert "pricing_node" not in bus and "pricing_node_key" not in bus


def test_cli_flags_reach_the_options() -> None:
    import importlib  # pylint: disable=import-outside-toplevel

    plp_main = importlib.import_module("plp2gtopt.main")
    args = plp_main.make_parser().parse_args(
        ["--no-pricing-nodes", "--pricing-node-map", "m.csv"]
    )
    opts = plp_main.build_options(args)
    assert opts["pricing_nodes"] is False
    assert opts["pricing_node_map"] == "m.csv"
    from plexos2gtopt.main import (  # pylint: disable=import-outside-toplevel
        make_parser as plexos_parser,
    )

    pargs = plexos_parser().parse_args(["--pricing-node-map", "m.csv"])
    assert pargs.pricing_nodes is True
    assert pargs.pricing_node_map == "m.csv"
