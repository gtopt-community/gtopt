# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""DSL pass-through: library (definitions) vs instances (models, frames)."""

from __future__ import annotations

import json

import pytest

from pf2gtopt.dgs_reader import parse_dgs_text, read_dgs
from pf2gtopt.dsl_export import (
    LIBRARY_SCHEMA,
    DslLibraryError,
    build_dsl_library,
    content_version,
    export_dsl,
    merge_libraries,
    split_names,
)
from pf2gtopt.dynamics import dsl_parameters

from .conftest import external_dgs
from .dgs_builder import DgsBuilder

_DEF_COLS = [
    "ID(a:40)",
    "loc_name(a:40)",
    "isMacro(i)",
    "sInput:SIZEROW(i)",
    "sInput:0(a:80)",
    "sOutput:SIZEROW(i)",
    "sOutput:0(a:80)",
    "sParams:SIZEROW(i)",
    "sParams:0(a:80)",
    "sAddEquat:SIZEROW(i)",
    "sAddEquat:0(a:80)",
    "sAddEquat:1(a:80)",
]
_SIG_COLS = [
    "ID(a:40)",
    "loc_name(a:40)",
    "fold_id(p)",
    "pnodfrom(p)",
    "pnodto(p)",
    "inodfrom(i)",
    "inodto(i)",
    "iconfrom(i)",
    "iconto(i)",
]


def _case(gain_equation: str = "yo = K*yi") -> DgsBuilder:
    """Gain (twice, equal), a loop composite, a frame, an ElmDsl, an ElmComp."""
    b = DgsBuilder()
    b.add(
        "BlkDef",
        _DEF_COLS,
        [1, "Gain", 1, 1, "yi", 1, "yo", 1, "K", 2, gain_equation, " "],
        [4, "Gain", 1, 1, "yi", 1, "yo", 1, "K", 2, gain_equation, ""],
        [2, "Loop", 0, 1, "u", 1, "y", 1, "Ka", 0, None, None],
        [3, "Frame", 0, 0, None, 0, None, 0, None, 0, None, None],
        [5, "Old", None, None, None, None, None, None, None, None, None, None],
    )
    b.add(
        "BlkSum",
        ["ID(a:40)", "loc_name(a:40)", "fold_id(p)"]
        + [f"iInput{k}(i)" for k in range(4)],
        [10, "sum", 2, 0, 1, 2, 2],
    )
    b.add(
        "BlkRef",
        [
            "ID(a:40)",
            "loc_name(a:40)",
            "fold_id(p)",
            "typ_id(p)",
            "sParams:SIZEROW(i)",
            "sParams:0(a:80)",
            "cdisName(a:40)",
        ],
        [11, "gain", 2, 1, 1, "Ka", "K"],
    )
    b.add(
        "BlkSig",
        _SIG_COLS,
        [12, "u", 2, 2, 10, 0, 0, 1, 0],
        [13, "e", None, 10, 11, 0, 0, 0, 0],
        [14, "y", None, 11, 2, 0, 0, 2, 2],
        [15, "y(1)", None, 11, 10, 0, 1, 2, 0],
    )
    b.add(
        "BlkSlot",
        [
            "ID(a:40)",
            "loc_name(a:40)",
            "fold_id(p)",
            "sInput:SIZEROW(i)",
            "sInput:0(a:80)",
            "sOutput:SIZEROW(i)",
            "sOutput:0(a:80)",
            "filtmod(a:40)",
        ],
        [20, "ctrl", 3, 1, "u", 1, "y", "ElmDsl"],
    )
    b.add(
        "ElmDsl",
        [
            "ID(a:40)",
            "loc_name(a:40)",
            "typ_id(p)",
            "params:SIZEROW(i)",
            "params:0(r)",
            "matrix:SIZEROW(i)",
            "matrix:SIZECOL(i)",
            "matrix:0:0(r)",
            "matrix:0:1(r)",
        ],
        [30, "loop1", 2, 1, 2.5, 1, 2, 0.5, 1.5],
        [31, "orphan", 99, 0, None, None, None, None, None],
    )
    b.add(
        "ElmComp",
        [
            "ID(a:40)",
            "loc_name(a:40)",
            "typ_id(p)",
            "pblk:SIZEROW(i)",
            "pblk:0(p)",
            "pelm:SIZEROW(i)",
            "pelm:0(p)",
        ],
        [40, "plant", 3, 1, 20, 1, 30],
        [41, "untyped", None, 0, None, 0, None],
    )
    return b


def test_split_names_keeps_vector_ports() -> None:
    assert split_names(["a, b", "ur;ui,", " "]) == ["a", "b", "ur;ui"]


def test_library_definitions_and_dedup() -> None:
    dgs = parse_dgs_text(_case().render())
    lib, ref_key = build_dsl_library(dgs, source_file="x.dgs", library_name="t")
    assert lib["schema"] == LIBRARY_SCHEMA and lib["name"] == "t"
    by_name = {e["name"]: e for e in lib["block_def_array"]}
    gain = by_name["Gain"]
    assert gain["kind"] == "primitive" and gain["is_macro"]
    assert gain["equations"] == ["yo = K*yi"]  # trailing blank row dropped
    # equal definitions share one key, both ids in the provenance
    assert ref_key["1"] == ref_key["4"]
    assert gain["provenance"]["source_ids"] == ["1", "4"]
    assert gain["version"] == content_version(gain)
    loop = by_name["Loop"]
    assert loop["kind"] == "composite"
    types = {e["type"]: e for e in loop["block_array"]}
    assert types["ref"]["def"] == ref_key["1"]
    assert types["ref"]["params"] == ["Ka"] and types["ref"]["display"] == "K"
    assert types["sum"]["signs"] == ["+", "-", "", ""]
    # wires without fold_id are owned through the union-find
    assert {s["name"] for s in loop["signal_array"]} == {"u", "e", "y", "y(1)"}
    ids = {e["id"] for e in loop["block_array"]}
    assert ids == {"b1", "b2"}
    assert all(
        s["from"] in ids | {"$self"} and s["to"] in ids | {"$self"}
        for s in loop["signal_array"]
    )
    frame = by_name["Frame"]
    assert frame["kind"] == "frame"
    assert frame["block_array"][0]["inputs"] == ["u"]
    assert by_name["Old"]["exported"] is False
    # referenced definitions come first
    names = [e["name"] for e in lib["block_def_array"]]
    assert names == sorted(names)
    json.dumps(lib)  # serialisable


def test_versions_follow_content() -> None:
    a, ka = build_dsl_library(parse_dgs_text(_case().render()))
    b, kb = build_dsl_library(parse_dgs_text(_case("yo = 2*K*yi").render()))
    assert ka["1"] != kb["1"]
    # the composite references its child by version: it changes too
    assert ka["2"] != kb["2"]
    assert a["provenance"]["source_format"] == "PowerFactory DGS"
    assert b["block_def_array"]


def test_merge_libraries() -> None:
    a, _ = build_dsl_library(parse_dgs_text(_case().render()), library_name="A")
    b, _ = build_dsl_library(parse_dgs_text(_case().render()), library_name="B")
    merged = merge_libraries([a, b])
    assert merged["name"] == "A+B" and len(merged["sources"]) == 2
    assert len(merged["block_def_array"]) == len(a["block_def_array"])
    bad = json.loads(json.dumps(b))
    bad["block_def_array"][0]["equations"] = ["changed"]
    with pytest.raises(DslLibraryError, match="collision"):
        merge_libraries([a, bad])


def test_instances() -> None:
    dgs = parse_dgs_text(_case().render())
    out = export_dsl(dgs, source_file="x.dgs", parameters=dsl_parameters)
    models = {m["name"]: m for m in out.models}
    loop = models["loop1"]
    assert loop["model"] == "Loop" and loop["version"]
    assert loop["parameter_array"] == [{"name": "Ka", "value": 2.5}]
    assert loop["array_array"][0]["values"] == [0.5, 1.5]
    assert models["orphan"]["model"] == ""
    frames = {f["name"]: f for f in out.frames}
    slot = frames["plant"]["slot_array"][0]
    assert slot["slot"] == "ctrl" and slot["element_class"] == "ElmDsl"
    assert slot["dsl_model"] == loop["uid"]
    assert frames["untyped"]["frame"] == ""
    reasons = {r["element"]: r["reason"] for r in out.report}
    assert reasons == {
        "orphan": "block definition not exported",
        "untyped": "frame definition not exported",
    }


@pytest.mark.parametrize(
    ("name", "kinds"),
    [
        ("nine_bus_avr_pss.dgs", {"frame", "composite", "primitive"}),
        ("gb_reduced_complete_static_dynamic.dgs", {"frame", "composite"}),
    ],
)
def test_real_exports(name: str, kinds: set[str]) -> None:
    dgs = read_dgs(external_dgs(name))
    out = export_dsl(dgs, source_file=name, parameters=dsl_parameters)
    lib = out.library
    keys = {f"{e['name']}@{e['version']}" for e in lib["block_def_array"]}
    assert kinds <= {e["kind"] for e in lib["block_def_array"]}
    for entry in lib["block_def_array"]:
        for el in entry.get("block_array", []):
            if el["type"] == "ref":
                assert el["def"] in keys, (entry["name"], el)
    assert out.models and out.frames
    assert merge_libraries([lib, lib])["block_def_array"] == lib["block_def_array"]
