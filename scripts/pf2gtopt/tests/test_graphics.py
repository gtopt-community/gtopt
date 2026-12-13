# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of the diagram side-car (:mod:`pf2gtopt.graphics`).

A small synthetic DGS export (built with :class:`DgsBuilder`) holds a
network page, a substation page, an overview page and a controller
block diagram; the external VeraGrid exports (IEEE 39, nine-bus, CEN)
are used when present (see ``conftest.external_dgs``).
"""

from __future__ import annotations

import json
import math
from pathlib import Path
from typing import Any

import pytest

from pf2gtopt.dgs_reader import DgsObject, parse_dgs_text, read_dgs
from pf2gtopt.graphics import (
    COORDINATES,
    DIAGRAM_FORMAT,
    DIAGRAM_REPORT_MD,
    DiagramCoverage,
    build_diagram,
    connector_side,
    parse_conpoint,
    port_position,
    render_diagram_markdown,
)
from pf2gtopt.gtopt_writer import WriterOptions, build_planning
from pf2gtopt.main import main
from pf2gtopt.network import extract_network
from pf2gtopt.pf2gtopt import convert_pf_case
from pf2gtopt.tests.conftest import SYNTHETIC, external_dgs
from pf2gtopt.tests.dgs_builder import LINE_COLS, LOAD_COLS, STAT_COLS, DgsBuilder

GRF_COLS = [
    "ID(a:40)",
    "loc_name(a:40)",
    "fold_id(p)",
    "iVis(i)",
    "iLevel(i)",
    "rCenterX(r)",
    "rCenterY(r)",
    "sSymNam(a:40)",
    "pDataObj(p)",
    "iRot(i)",
    "rSizeX(r)",
    "rSizeY(r)",
    "sAttr:SIZEROW(i)",
    "sAttr:0(a:80)",
    "sAttr:1(a:80)",
    "sAttr:2(a:80)",
]
CON_COLS = [
    "ID(a:40)",
    "loc_name(a:40)",
    "fold_id(p)",
    "rX:SIZEROW(i)",
    "rX:0(r)",
    "rX:1(r)",
    "rX:2(r)",
    "rY:SIZEROW(i)",
    "rY:0(r)",
    "rY:1(r)",
    "rY:2(r)",
    "iDatConNr(i)",
]
TERM_COLS = [
    "ID(a:40)",
    "loc_name(a:40)",
    "fold_id(p)",
    "uknom(r)",
    "GPSlat(r)",
    "GPSlon(r)",
]


def _sym(  # noqa: PLR0913 - one symbol row
    oid: int,
    page: int,
    x: float,
    y: float,
    name: str,
    obj: object,
    *,
    rot: int = 0,
    w: float = 1.0,
    h: float = 1.0,
    vis: int = 1,
    attrs: tuple[str, ...] = (),
) -> list[object]:
    cells: list[object] = [*attrs, *([None] * (3 - len(attrs)))]
    return [
        oid,
        f"GNO{oid}",
        page,
        vis,
        1,
        x,
        y,
        name,
        obj,
        rot,
        w,
        h,
        len(attrs),
        *cells,
    ]


def _con(
    oid: int, owner: int, name: str, pts: list[tuple[float, float]], side: int = -1
) -> list[object]:
    xs: list[object] = [p[0] for p in pts] + [None] * (3 - len(pts))
    ys: list[object] = [p[1] for p in pts] + [None] * (3 - len(pts))
    return [oid, name, owner, len(pts), *xs, len(pts), *ys, side]


def graphics_case() -> DgsBuilder:  # noqa: PLR0915 - one flat fixture description
    """Synthetic export: 4 buses, 2 lines (one in a branch), 4 pages."""
    b = DgsBuilder()
    b.add(
        "ElmNet",
        ["ID(a:40)", "loc_name(a:40)", "fold_id(p)", "frnom(r)"],
        [10, "Grid", None, 50],
    )
    b.add(
        "ElmSubstat",
        ["ID(a:40)", "loc_name(a:40)", "fold_id(p)", "GPSlat(r)", "GPSlon(r)"],
        [11, "S1", 10, -33.5, -70.6],
        [13, "S2", 10, 0, 0],
    )
    b.add(
        "ElmSite",
        ["ID(a:40)", "loc_name(a:40)", "fold_id(p)", "GPSlat(r)", "GPSlon(r)"],
        [12, "Site", 10, -30.0, -71.0],
    )
    b.add(
        "ElmTerm",
        TERM_COLS,
        [101, "B1", 11, 220, None, None],
        [102, "B1b", 11, 220, None, None],
        [103, "B2", 10, 220, -34.0, -71.0],
        [104, "Dead", 10, 66, None, None],
        [105, "B3", 10, 220, None, None],
    )
    b.add(
        "ElmCoup",
        ["ID(a:40)", "loc_name(a:40)", "fold_id(p)", "on_off(i)", "outserv(i)"],
        [201, "CB1", 11, 1, 0],
    )
    b.connect(201, 0, 101).connect(201, 1, 102)
    b.add(
        "ElmBranch",
        ["ID(a:40)", "loc_name(a:40)", "fold_id(p)"],
        [701, "Br1", 10],
    )
    b.add(
        "ElmLne",
        LINE_COLS,
        [301, "L1", 10, None, 10, 1, 1, 1, 0, 1.0, 10.0, 50.0],
        [302, "L2", 701, None, 10, 1, 1, 1, 0, 1.0, 10.0, 50.0],
    )
    b.connect(301, 0, 101).connect(301, 1, 103)
    b.connect(302, 0, 103).connect(302, 1, 105)
    b.add(
        "ElmLnesec",
        ["ID(a:40)", "loc_name(a:40)", "fold_id(p)"],
        [801, "L1 sec", 301],
    )
    b.add(
        "ElmXnet",
        ["ID(a:40)", "loc_name(a:40)", "fold_id(p)", "bustp(a:2)", "pgini(r)"],
        [401, "Ext", 10, "SL", 0],
    )
    b.connect(401, 0, 103)
    b.add(
        "ElmGenstat",
        STAT_COLS,
        [402, "WF", 10, 50, 1.0, 1, 20, 0, "constq", 1.0, None, None, "Wind"],
    )
    b.connect(402, 0, 105)
    b.add(
        "ElmLod",
        LOAD_COLS,
        [501, "Ld1", 10, "PQ", 40, 10, None, None, 0, None, 0],
        [502, "LdDead", 10, "PQ", 5, 1, None, None, 0, None, 0],
        [503, "LdNeg", 10, "PQ", -5, 0, None, None, 0, None, 0],
    )
    b.connect(501, 0, 101).connect(502, 0, 104).connect(503, 0, 105)
    b.add(
        "ElmShnt",
        [
            "ID(a:40)",
            "loc_name(a:40)",
            "fold_id(p)",
            "shtype(i)",
            "qcapn(r)",
            "ncapa(i)",
        ],
        [601, "Cap", 10, 2, 10, 1],
        [602, "CapDead", 10, 2, 10, 1],
    )
    b.connect(601, 0, 101).connect(602, 0, 104)
    # -- controller definitions and instances -----------------------------
    b.add(
        "BlkDef",
        [
            "ID(a:40)",
            "loc_name(a:40)",
            "fold_id(p)",
            "sInput:SIZEROW(i)",
            "sInput:0(a:80)",
            "sOutput:SIZEROW(i)",
            "sOutput:0(a:80)",
            "sUpLimInp:SIZEROW(i)",
            "sUpLimInp:0(a:80)",
        ],
        [2001, "ctrl", None, 1, "u,v", 1, "y", 0, None],
        [2002, "K", None, 1, "yi", 1, "yo", 1, "ymax"],
    )
    b.add(
        "BlkRef",
        ["ID(a:40)", "typ_id(p)", "cdisName(a:40)"],
        [2101, 2002, "Gain"],
    )
    b.add(
        "BlkSig",
        [
            "ID(a:40)",
            "loc_name(a:40)",
            "pnodfrom(p)",
            "inodfrom(i)",
            "iconfrom(i)",
            "pnodto(p)",
            "inodto(i)",
            "iconto(i)",
        ],
        [2201, "u", 2001, 0, 1, 2101, 0, 1],
        [2202, "y", 2101, 0, 2, 2001, 0, 2],
        [2203, "v", 2001, 1, 1, 2101, 0, 4],
        [2204, "loose", 2101, 0, 2, None, -1, 0],
    )
    b.add(
        "ElmComp",
        [
            "ID(a:40)",
            "loc_name(a:40)",
            "fold_id(p)",
            "pelm:SIZEROW(i)",
            "pelm:0(p)",
        ],
        [2401, "Plant WF", 10, 1, 402],
    )
    b.add(
        "ElmDsl",
        ["ID(a:40)", "loc_name(a:40)", "fold_id(p)", "typ_id(p)", "outserv(i)"],
        [2301, "ctrl WF", 2401, 2001, 0],
        [2302, "ctrl other", None, 2002, 0],
    )
    # -- diagram pages ------------------------------------------------------
    b.add(
        "IntFolder",
        ["ID(a:40)", "loc_name(a:40)", "fold_id(p)"],
        [950, "Graf Loads", 900],
        [951, "Loose", None],
    )
    b.add(
        "IntGrfnet",
        ["ID(a:40)", "loc_name(a:40)", "fold_id(p)", "pDataFolder(p)"],
        [900, "Network", None, 10],
        [901, "S1 220 kV", None, 11],
        [902, "Graphic ctrl", 2001, 2001],
        [903, "Overview", None, None],
        [904, "Empty", None, 12],
    )
    b.add(
        "IntGrf",
        GRF_COLS,
        # network page
        _sym(1001, 900, 10, 20, "TermStrip", 101, w=2.0),
        _sym(1002, 900, 50, 20, "TermStrip", 103),
        _sym(1003, 900, 30, 10, "d_lin", 301, rot=90),
        _sym(1004, 900, 50, 40, "d_xnet", 401),
        _sym(1005, 900, 10, 40, "d_load", 501, rot=180),
        _sym(1006, 900, 15, 40, "d_shunt", 601),
        _sym(1007, 900, 70, 10, "Compd_lin", 701),
        _sym(1008, 1003, 30, 12, "d_lin", 801),
        _sym(1009, 900, 0, 0, "__COLGRAF__", None, vis=0),
        _sym(1010, 900, 90, 90, "d_load", 502),
        _sym(1011, 900, 95, 90, "PointTerm", 104),
        _sym(1012, 900, 99, 99, "d_ghost", 9999),
        _sym(1013, 900, 90, 20, "TermStrip", 105),
        _sym(1014, 900, 90, 40, "d_genstat", 402),
        _sym(1015, 900, 95, 40, "d_load", 503),
        _sym(1016, 900, 96, 96, "d_shunt", 602),
        _sym(1017, 950, 12, 45, "d_load", 501),
        _sym(1018, 951, 0, 0, "TBDummy", None),
        _sym(1019, 10, 0, 0, "TBDummy", None),
        # substation page: only B1b drawn, the line ends on it by bus
        _sym(1101, 901, 10, 10, "TermStrip", 102),
        _sym(1102, 901, 20, 10, "d_couple", 201),
        _sym(1103, 901, 10, 30, "d_lin", 301),
        # overview page: substation symbol + B2
        _sym(1201, 903, 10, 10, "GeneralCompRect", 11),
        _sym(1202, 903, 60, 10, "PointTerm", 103),
        _sym(1203, 903, 35, 10, "d_lin", 301),
        _sym(1204, 903, 60, 30, "d_nec", None),
        # controller page
        _sym(
            1301,
            902,
            100,
            50,
            "ThisBlock",
            2001,
            attrs=(
                "CONPOINT,2,0,3,-90.000,-10.000",
                "CONPOINT,2,1,3,-90.000,10.000",
                "CONPOINT,1,0,9,90.000,0.000",
            ),
        ),
        _sym(
            1302,
            902,
            100,
            50,
            "QBlock",
            2101,
            rot=90,
            h=1.5,
            attrs=(
                "CONPOINT,2,0,3,-10.000,0.000",
                "CONPOINT,1,0,9,10.000,0.000",
                "CONPOINT,4,0,5,0.000,10.000",
            ),
        ),
        _sym(1303, 902, 50, 50, "Connector", 2201),
        _sym(1304, 902, 150, 50, "Connector", 2202),
        _sym(1305, 902, 70, 70, "Connector", 2203),
        _sym(1306, 902, 120, 70, "Connector", 2204),
        _sym(1307, 902, 5, 5, "Text", None, attrs=("T,-1,0,1",)),
    )
    b.add(
        "IntGrfcon",
        CON_COLS,
        _con(5001, 1003, "GCO_1", [(30, 10), (10, 20)], 0),
        _con(5002, 1003, "GCO_2", [(30, 10), (50, 20)]),
        _con(5003, 1004, "GCO", [(50, 40), (50, 20)], 0),
        _con(5004, 1007, "GCO_1", [(70, 10), (50, 20)]),
        _con(5005, 1007, "GCO_2", [(70, 10), (90, 20)]),
        _con(5006, 1005, "GCO", [(10, 40), (10, 20)], 0),
        _con(5007, 1009, "GCO", [], 0),
        _con(5101, 1103, "GCO_1", [(10, 30), (10, 10)], 0),
        _con(5102, 1102, "GCO_2", [(20, 10), (10, 10)], 1),
        _con(5201, 1203, "GCO_1", [(35, 10), (10, 10)], 0),
        _con(5202, 1203, "GCO_2", [(35, 10), (60, 10)], 1),
        _con(5203, 1204, "GCO", [(60, 30), (60, 10)], 0),
        _con(5204, 1012, "GCO", [(99, 99), (95, 90)], 0),
        _con(5301, 1303, "GCO_1", [(50, 50), (10, 40)], 2),
        _con(5302, 1303, "GCO_2", [(50, 50), (100, 40)], 2),
        _con(5303, 1304, "GCO_1", [(150, 50), (100, 60)]),
        _con(5304, 1304, "GCO_2", [(150, 50), (190, 50)]),
        _con(5305, 1305, "GCO_2", [(70, 70), (85, 50)]),
        _con(5306, 1306, "GCO_2", [(120, 70), (130, 70)]),
        _con(5307, 1306, "GCO", [(120, 70), (125, 70)]),
    )
    return b


def _build() -> tuple[Any, ...]:
    dgs = parse_dgs_text(graphics_case().render())
    net = extract_network(dgs)
    _planning, maps = build_planning(net, WriterOptions())
    result = build_diagram(dgs, net, maps, source_file="g.dgs", planning_file="g.json")
    return dgs, net, maps, result


@pytest.fixture(name="diagram")
def fixture_diagram() -> dict[str, Any]:
    """The side-car dict of the synthetic graphics case."""
    sidecar: dict[str, Any] = _build()[3].sidecar
    return sidecar


def _page(diagram: dict[str, Any], name: str) -> dict[str, Any]:
    page: dict[str, Any] = next(p for p in diagram["pages"] if p["name"] == name)
    return page


def _by_id(items: list[dict[str, Any]]) -> dict[str, dict[str, Any]]:
    return {str(i["id"]): i for i in items}


# ── helpers ────────────────────────────────────────────────────────────


def test_parse_conpoint() -> None:
    """CONPOINT texts: kinds, bad arity, bad numbers, other attributes."""
    port = parse_conpoint("CONPOINT,2,1,3,-10.000,5.5")
    assert port is not None
    assert (port.kind, port.index, port.anchor, port.dx, port.dy) == (
        "input",
        1,
        3,
        -10.0,
        5.5,
    )
    out = parse_conpoint("CONPOINT,1,0,9,10,0")
    assert out is not None and out.kind == "output"
    lim = parse_conpoint("CONPOINT,3,0,17,0,-10")
    assert lim is not None and lim.kind == "lower_limit"
    odd = parse_conpoint("CONPOINT,7,0,1,0,0")
    assert odd is not None and odd.kind == "7"
    assert parse_conpoint("CONPOINT,1,0,9,x,0") is None
    assert parse_conpoint("CONPOINT,1,0") is None
    assert parse_conpoint("T,-16777216,0,108,1,6.4") is None


def test_port_position_scaled_and_rotated() -> None:
    """Ports scale with w / h and rotate about the centre."""
    sym = DgsObject(
        "IntGrf",
        "1",
        {
            "rCenterX": "120",
            "rCenterY": "75",
            "iRot": "90",
            "rSizeX": "1",
            "rSizeY": "1",
        },
    )
    port = parse_conpoint("CONPOINT,2,1,9,10.000,-5.000")
    assert port is not None
    x, y = port_position(sym, port)
    assert math.isclose(x, 125.0) and math.isclose(y, 85.0)
    sym.attrs.update({"iRot": "0", "rSizeX": "1.75", "rSizeY": "4.5"})
    port = parse_conpoint("CONPOINT,2,0,3,-10.000,6.667")
    assert port is not None
    x, y = port_position(sym, port)
    assert math.isclose(x, 102.5) and math.isclose(y, 75 + 6.667 * 4.5)


def test_connector_side() -> None:
    """iDatConNr first, else the GCO_<k> name; by_name for signals."""

    def con(name: str, nr: str | None) -> DgsObject:
        attrs = {"loc_name": name}
        if nr is not None:
            attrs["iDatConNr"] = nr
        return DgsObject("IntGrfcon", "1", attrs)

    assert connector_side(con("GCO_1", "1")) == 1
    assert connector_side(con("GCO_2", "-1")) == 1
    assert connector_side(con("GCO_2", None)) == 1
    assert connector_side(con("GCO", "")) is None
    assert connector_side(con("GCO_1(2)", "3"), by_name=True) == 0
    assert connector_side(con("GCO_0", None)) == 0


def test_coverage_pct_empty_total() -> None:
    """An empty total counts as fully drawn."""
    assert DiagramCoverage.pct((0, 0)) == 100.0
    assert DiagramCoverage.pct((1, 4)) == 25.0


# ── synthetic case ─────────────────────────────────────────────────────


def test_sidecar_header(diagram: dict[str, Any]) -> None:
    """Format, version, source, coordinate convention."""
    assert diagram["format"] == DIAGRAM_FORMAT
    assert diagram["version"] == 1
    assert diagram["source"]["file"] == "g.dgs"
    assert diagram["planning"] == "g.json"
    assert diagram["coordinates"] == COORDINATES
    assert diagram["coordinates"]["y_axis"] == "down"


def test_page_kinds_and_owners(diagram: dict[str, Any]) -> None:
    """Network / substation / controller / site pages and their owners."""
    kinds = {p["name"]: p["kind"] for p in diagram["pages"]}
    assert kinds == {
        "Network": "network",
        "S1 220 kV": "substation",
        "Graphic ctrl": "controller",
        "Overview": "network",
        "Empty": "site",
    }
    sub = _page(diagram, "S1 220 kV")
    assert sub["substation"] == "S1"
    assert sub["owner"] == {"pf_class": "ElmSubstat", "pf_object": "11", "name": "S1"}
    assert "owner" not in _page(diagram, "Overview")
    empty = _page(diagram, "Empty")
    assert empty["extent"] is None and empty["symbols"] == []
    net = _page(diagram, "Network")
    assert net["extent"] == [0.0, 0.0, 99.0, 99.0]


def test_network_symbols_keyed_by_gtopt_uid(diagram: dict[str, Any]) -> None:
    """Every converted class maps to its gtopt array and uid."""
    syms = _by_id(_page(diagram, "Network")["symbols"])
    bus = syms["1001"]
    assert bus["element"]["class"] == "bus"
    assert bus["element"]["array"] == "bus_array"
    assert isinstance(bus["element"]["uid"], int)
    assert bus["w"] == 2.0 and bus["visible"] is True and bus["level"] == 1
    line = syms["1003"]["element"]
    assert (line["class"], line["array"], line["pf_class"]) == (
        "line",
        "line_array",
        "ElmLne",
    )
    assert syms["1003"]["rot"] == 90.0
    sec = syms["1008"]
    assert sec["parent"] == "1003"
    assert sec["element"]["uid"] == line["uid"]
    assert sec["element"]["section_of"] == "301"
    xnet = syms["1004"]["element"]
    assert xnet["array"] == "generator_array" and xnet["kind"] == "xnet"
    load = syms["1005"]["element"]
    assert (load["class"], load["array"]) == ("demand", "demand_array")
    neg = syms["1015"]["element"]
    assert (neg["class"], neg["array"]) == ("demand", "generator_array")
    shunt = syms["1006"]["element"]
    assert (shunt["class"], shunt["array"], shunt["uid"]) == (
        "shunt",
        "bus_array",
        bus["element"]["uid"],
    )
    group = syms["1007"]["element"]
    assert group["class"] == "branch_group" and len(group["uids"]) == 1
    legend = syms["1009"]
    assert legend["element"] is None and legend["pf_object"] is None
    assert legend["visible"] is False
    assert syms["1012"]["element"] is None and syms["1012"]["pf_object"] == "9999"


def test_layer_folders_and_orphans(diagram: dict[str, Any]) -> None:
    """IntFolder layers keep their page; symbols outside pages are counted."""
    syms = _by_id(_page(diagram, "Network")["symbols"])
    assert syms["1017"]["layer"] == "Graf Loads"
    assert syms["1017"]["element"]["class"] == "demand"
    assert "layer" not in syms["1001"]
    assert diagram["coverage"]["symbols_outside_pages"] == 2
    every = {s["id"] for p in diagram["pages"] for s in p["symbols"]}
    assert not {"1018", "1019"} & every


def test_dead_island_symbols(diagram: dict[str, Any]) -> None:
    """Symbols of dropped elements carry the skip reason, no uid."""
    syms = _by_id(_page(diagram, "Network")["symbols"])
    for sid in ("1010", "1011", "1016"):
        elem = syms[sid]["element"]
        assert elem["uid"] is None
        assert elem["skipped"] == "de-energised island"


def test_switch_and_substation_symbols(diagram: dict[str, Any]) -> None:
    """Couplers keep their state; substation symbols list their buses."""
    sw = _by_id(_page(diagram, "S1 220 kV")["symbols"])["1102"]["element"]
    assert sw == {
        "class": "switch",
        "array": None,
        "uid": None,
        "name": "CB1",
        "pf_class": "ElmCoup",
        "closed": True,
    }
    sub = _by_id(_page(diagram, "Overview")["symbols"])["1201"]["element"]
    assert sub["class"] == "substation" and len(sub["buses"]) == 1


def test_connector_end_matching(diagram: dict[str, Any]) -> None:
    """cubicle / bus / substation / position / unresolved ends."""
    cons = _by_id(_page(diagram, "Network")["connectors"])
    assert cons["5001"]["from"] == "1003" and cons["5001"]["to"] == "1001"
    assert cons["5001"]["match"] == "cubicle" and cons["5001"]["side"] == 0
    assert cons["5002"]["to"] == "1002" and cons["5002"]["side"] == 1
    assert cons["5002"]["points"] == [[30.0, 10.0], [50.0, 20.0]]
    assert cons["5002"]["element"]["class"] == "line"
    assert cons["5003"]["to"] == "1002"
    assert cons["5004"]["to"] == "1002" and cons["5005"]["to"] == "1013"
    assert cons["5007"]["to"] is None and "match" not in cons["5007"]
    sub = _by_id(_page(diagram, "S1 220 kV")["connectors"])
    assert sub["5101"]["to"] == "1101" and sub["5101"]["match"] == "bus"
    assert sub["5102"]["match"] == "cubicle"
    over = _by_id(_page(diagram, "Overview")["connectors"])
    assert over["5201"]["to"] == "1201" and over["5201"]["match"] == "substation"
    assert over["5202"]["to"] == "1202" and over["5202"]["match"] == "cubicle"
    assert over["5203"]["to"] == "1202" and over["5203"]["match"] == "position"
    ghost = _by_id(_page(diagram, "Network")["connectors"])["5204"]
    assert ghost["to"] == "1011" and ghost["match"] == "position"


def test_controller_page(diagram: dict[str, Any]) -> None:
    """Block symbols, named ports, signals and the units using the def."""
    page = _page(diagram, "Graphic ctrl")
    assert page["owner"]["pf_class"] == "BlkDef"
    used = {u["name"]: u for u in page["used_by"]}
    assert set(used) == {"ctrl WF"}
    assert used["ctrl WF"]["frame"] == "Plant WF"
    assert len(used["ctrl WF"]["generators"]) == 1
    syms = _by_id(page["symbols"])
    frame_ports = {(p["kind"], p["index"]): p for p in syms["1301"]["ports"]}
    assert frame_ports[("input", 1)]["name"] == "v"
    assert frame_ports[("output", 0)]["name"] == "y"
    assert (frame_ports[("input", 0)]["x"], frame_ports[("input", 0)]["y"]) == (
        10.0,
        40.0,
    )
    block = syms["1302"]
    assert block["element"]["class"] == "block"
    assert block["element"]["name"] == "Gain"
    assert block["element"]["definition"] == {"pf_object": "2002", "name": "K"}
    ports = {(p["kind"], p["index"]): p for p in block["ports"]}
    assert ports[("upper_limit", 0)]["name"] == "ymax"
    # rot 90: (dx, dy) = (-10, 0) -> (0, -10)
    assert (ports[("input", 0)]["x"], ports[("input", 0)]["y"]) == (100.0, 40.0)
    assert syms["1303"]["element"]["class"] == "signal"
    assert "ports" not in syms["1307"]
    cons = _by_id(page["connectors"])
    assert cons["5301"]["to"] == "1301" and cons["5301"]["side"] == 0
    assert cons["5301"]["port"] == {"kind": "input", "index": 0, "node": "2001"}
    assert cons["5302"]["to"] == "1302" and cons["5302"]["match"] == "signal"
    assert cons["5304"]["to"] == "1301"
    assert cons["5304"]["port"]["kind"] == "output"
    assert cons["5305"]["port"]["kind"] == "upper_limit"
    assert cons["5306"]["to"] is None and "port" not in cons["5306"]
    assert cons["5307"]["to"] is None and cons["5307"]["side"] is None


def test_geo(diagram: dict[str, Any]) -> None:
    """Substations / sites with GPS and their buses; bus coordinates."""
    geo = diagram["geo"]
    subs = {s["name"]: s for s in geo["substations"]}
    assert set(subs) == {"S1", "Site"}
    assert subs["S1"]["lat"] == -33.5 and len(subs["S1"]["buses"]) == 1
    assert subs["Site"]["pf_class"] == "ElmSite"
    lats = sorted(b["lat"] for b in geo["buses"])
    assert lats == [-34.0, -33.5]


def test_coverage(diagram: dict[str, Any]) -> None:
    """Drawn shares and reference counts."""
    cov = diagram["coverage"]
    assert cov["pages"] == {"controller": 1, "network": 2, "site": 1, "substation": 1}
    assert cov["buses"] == {"drawn": 3, "total": 3, "pct": 100.0}
    assert cov["branches"]["pct"] == 100.0
    assert cov["units"] == {"drawn": 3, "total": 3, "pct": 100.0}
    assert cov["demands"]["pct"] == 100.0
    assert cov["unresolved_pf_refs"] == 1
    assert cov["unconverted_pf_refs"] == 3
    assert cov["symbols_without_object"] == 3
    assert cov["substations_with_pages"] == 1
    assert cov["pages_per_substation"] == {"1": 1}
    assert cov["geo_substations"] == 2 and cov["geo_buses"] == 2
    assert cov["symbols"] == sum(len(p["symbols"]) for p in diagram["pages"])


def test_markdown_report() -> None:
    """Coverage table rendering."""
    cov = _build()[3].coverage
    text = render_diagram_markdown(cov, case_name="g")
    assert text.startswith("# pf2gtopt diagram coverage: g")
    assert "| buses with a symbol | 3 / 3 (100.0 %) |" in text
    assert "1 page(s): 1" in text
    empty = render_diagram_markdown(DiagramCoverage(), case_name="e")
    assert "| pages | 0 |" in empty


# ── façade / CLI ───────────────────────────────────────────────────────


def _write_case(tmp_path: Path) -> Path:
    path = tmp_path / "grf.dgs"
    path.write_text(graphics_case().render(), encoding="utf-8")
    return path


def test_convert_writes_diagram(tmp_path: Path) -> None:
    """convert_pf_case writes <name>.diagram.json and the report."""
    out = tmp_path / "out"
    paths = convert_pf_case({"input": _write_case(tmp_path), "output_dir": out})
    assert paths["diagram"] == out / "grf.diagram.json"
    assert paths["diagram_report"] == out / DIAGRAM_REPORT_MD
    data = json.loads(paths["diagram"].read_text(encoding="utf-8"))
    assert data["planning"] == "grf.json"
    assert len(data["pages"]) == 5
    report = (out / "pf2gtopt_classes.csv").read_text(encoding="utf-8")
    assert "graphics (diagram side-car)" in report


def test_cli_no_diagram(tmp_path: Path) -> None:
    """--no-diagram skips the side-car."""
    out = tmp_path / "out"
    main([str(_write_case(tmp_path)), "-o", str(out), "--no-diagram"])
    assert (out / "grf.json").is_file()
    assert not (out / "grf.diagram.json").exists()
    assert not (out / DIAGRAM_REPORT_MD).exists()


def test_no_pages_no_sidecar(tmp_path: Path) -> None:
    """An export without diagram pages writes no side-car."""
    paths = convert_pf_case({"input": SYNTHETIC, "output_dir": tmp_path / "o"})
    assert "diagram" not in paths
    assert not list((tmp_path / "o").glob("*.diagram.json"))


# ── public exports (skipped when absent) ──────────────────────────────


def _convert_external(name: str, tmp_path: Path) -> dict[str, Any]:
    paths = convert_pf_case({"input": external_dgs(name), "output_dir": tmp_path})
    data: dict[str, Any] = json.loads(paths["diagram"].read_text(encoding="utf-8"))
    return data


@pytest.mark.parametrize(
    ("name", "symbols", "connectors"),
    [("IEEE_39.dgs", 115, 121), ("nine_bus_avr_pss.dgs", 30, 24)],
)
def test_external_single_page(
    name: str, symbols: int, connectors: int, tmp_path: Path
) -> None:
    """IEEE 39 / nine-bus: one network page, everything drawn and linked."""
    data = _convert_external(name, tmp_path)
    cov = data["coverage"]
    assert cov["pages"] == {"network": 1}
    assert (cov["symbols"], cov["connectors"]) == (symbols, connectors)
    assert cov["connectors_with_end_symbol"] == connectors
    for key in ("buses", "branches", "units", "demands"):
        assert cov[key]["pct"] == 100.0, key
    assert cov["unresolved_pf_refs"] == 0


def _subset_text(path: Path, page_names: tuple[str, ...]) -> str:
    """DGS text of ``path`` keeping only the graphics of ``page_names``.

    The network sections are kept whole (the conversion needs them);
    ``IntGrfnet`` / ``IntGrf`` / ``IntGrfcon`` rows of other pages are
    dropped, so the side-car stays small.
    """
    dgs = read_dgs(path)
    pages = {p.oid for p in dgs.objects("IntGrfnet") if p.name in page_names}
    keep_sym = {s.oid for s in dgs.objects("IntGrf") if s.ref("fold_id") in pages}
    for sym in dgs.objects("IntGrf"):
        if sym.ref("fold_id") in keep_sym:
            keep_sym.add(sym.oid)
    for cls, keep in (
        ("IntGrfnet", pages),
        ("IntGrf", keep_sym),
        ("IntGrfcon", None),
    ):
        dgs.classes[cls] = [
            o
            for o in dgs.objects(cls)
            if (o.oid in keep if keep is not None else o.ref("fold_id") in keep_sym)
        ]
    builder = DgsBuilder(version=dgs.version)
    for cls, objs in dgs.classes.items():
        if cls == "General":
            continue
        cols = [f"{c.name}({c.kind})" for c in dgs.columns[cls]]
        builder.add(
            cls,
            cols,
            *([o.attrs.get(c.name, "") for c in dgs.columns[cls]] for o in objs),
        )
    return builder.render()


def test_cen_subset(tmp_path: Path) -> None:
    """CEN SEN: two substation pages resolved against the full network."""
    names = ("Andalien 66 kV", "CH El Paso 220 kV")
    text = _subset_text(external_dgs("CEN_dgs_v2.dgs"), names)
    src = tmp_path / "cen_subset.dgs"
    src.write_text(text, encoding="utf-8")
    paths = convert_pf_case({"input": src, "output_dir": tmp_path / "o"})
    data = json.loads(paths["diagram"].read_text(encoding="utf-8"))
    assert {p["name"] for p in data["pages"]} == set(names)
    for page in data["pages"]:
        assert page["kind"] == "substation"
        assert page["owner"]["pf_class"] == "ElmSubstat"
        drawn = [s for s in page["symbols"] if s["element"] is not None]
        assert drawn
        assert any(s["element"]["class"] == "bus" for s in drawn)
        resolved = [c for c in page["connectors"] if c["to"] is not None]
        assert len(resolved) >= 0.9 * len(page["connectors"])
    cov = data["coverage"]
    assert cov["unresolved_pf_refs"] == 0
    assert cov["geo_substations"] > 500
