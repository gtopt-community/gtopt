# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Diagram side-car ``<name>.diagram.json`` of a PowerFactory DGS export.

A DGS export carries the single-line and block diagrams of the project:

* ``IntGrfnet`` -- one diagram page.  ``pDataFolder`` (or ``fold_id``)
  says what the page draws: an ``ElmSubstat`` (substation page), an
  ``ElmSite``, an ``ElmNet`` (network overview) or a ``BlkDef`` (the
  block diagram of a controller definition).
* ``IntGrf`` -- one symbol: ``fold_id`` = its page (or, for the
  sub-symbols of a composite symbol, the parent ``IntGrf``),
  ``rCenterX`` / ``rCenterY`` centre, ``sSymNam`` symbol name,
  ``pDataObj`` the drawn object, ``iRot`` rotation [deg],
  ``rSizeX`` / ``rSizeY`` scale factors (1 = the symbol's default size),
  ``iLevel`` drawing layer, ``iVis`` visibility.  Block-diagram symbols
  list their ports in ``sAttr`` as
  ``CONPOINT,<1 output | 2 input>,<index>,<anchor>,<dx>,<dy>``.
* ``IntGrfcon`` -- one connection polyline (``rX`` / ``rY`` vertices)
  owned by the symbol in ``fold_id``; ``iDatConNr`` is the element side
  it draws (0-based; ``-1`` = not given, then the ``GCO_<k>`` name).

Coordinates are written as found in the export: PowerFactory drawing
units (millimetres of the drawing sheet), **y growing downwards**
(screen / SVG orientation; the GB reduced model's overview page has
zone 1, North Scotland, at the top).  A port lies at ``(x + dx * w,
y + dy * h)`` rotated by ``rot`` degrees about the symbol centre
(``x' = dx cos(rot) - dy sin(rot)``, ``y' = dx sin(rot) + dy cos(rot)``,
already applied in the written ``x`` / ``y`` of every port).

Every symbol is keyed to the converted gtopt element through
``pDataObj`` (terminals -> their bus after the node-breaker collapse,
branches -> ``line_array`` uids, units -> ``generator_array``, loads ->
``demand_array``, shunts -> the bus they were lumped into).  Connector
end symbols are resolved through the element's cubicles (``StaCubic``):
the side drawn by the connector -> the terminal -> that terminal's
symbol on the same page.  Signal connectors of block diagrams
(``BlkSig``) are resolved through ``pnodfrom`` / ``pnodto`` and the
port indices ``inodfrom`` / ``inodto``.

The JSON is written with :mod:`json` (compact separators: national
exports hold ~10^5 symbols and connectors).
"""

from __future__ import annotations

import json
import logging
import math
import re
from collections import Counter, defaultdict
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from .dgs_reader import DgsFile, DgsObject
from .gtopt_writer import UidMaps
from .network import Network

logger = logging.getLogger(__name__)

DIAGRAM_FORMAT = "gtopt-diagram"
DIAGRAM_VERSION = 1
DIAGRAM_REPORT_MD = "pf2gtopt_diagram.md"

#: Coordinate convention written into the side-car.
COORDINATES = {
    "units": "PowerFactory drawing units (mm of the drawing sheet)",
    "y_axis": "down",
    "rotation": "degrees, x' = dx cos(rot) - dy sin(rot), "
    "y' = dx sin(rot) + dy cos(rot)",
    "size": "w / h are scale factors of the symbol's default size",
}

#: Classes drawn as a gtopt generator.
_UNIT_CLASSES = frozenset(
    {"ElmSym", "ElmGenstat", "ElmPvsys", "ElmXnet", "ElmAsm", "ElmSvs"}
)
_LOAD_CLASSES = frozenset({"ElmLod", "ElmLodlv", "ElmLodmv"})
_MACHINE_CLASSES = frozenset({"ElmSym", "ElmGenstat", "ElmPvsys", "ElmAsm"})
#: Container / bookkeeping classes drawn on overview pages.
_CONTAINER_KIND = {
    "ElmSubstat": "substation",
    "ElmSite": "site",
    "ElmNet": "grid",
    "ElmZone": "zone",
    "ElmArea": "area",
    "ElmCoup": "switch",
    "ElmBranch": "branch_group",
}
_PAGE_KIND = {
    "BlkDef": "controller",
    "ElmSubstat": "substation",
    "ElmSite": "site",
    "ElmNet": "network",
}
#: ``CONPOINT`` port kinds of block symbols.
_CONPOINT_KIND = {1: "output", 2: "input", 3: "lower_limit", 4: "upper_limit"}
#: ``BlkSig`` ``iconfrom`` / ``iconto`` port kinds (note: 1 / 2 swapped
#: with respect to ``CONPOINT``; 0 = a sum / multiply / cross point slot).
SIGNAL_PORT_KIND = {
    0: "node",
    1: "input",
    2: "output",
    3: "lower_limit",
    4: "upper_limit",
}
#: Block-definition attribute naming the ports of each kind.
_PORT_NAME_ATTR = {
    "input": "sInput",
    "output": "sOutput",
    "lower_limit": "sLowLimInp",
    "upper_limit": "sUpLimInp",
}
_SIDE_RE = re.compile(r"_(\d+)")
_MAX_DEPTH = 16
#: Tolerance [drawing units] of the ``position`` end-symbol match.
_SNAP = 0.5


def _num(value: float) -> float:
    """Coordinate rounded to 4 decimals (stable, compact JSON)."""
    out = round(value, 4)
    return 0.0 if out == 0.0 else out


@dataclass
class Port:
    """One ``CONPOINT`` of a block-diagram symbol."""

    kind: str
    index: int
    anchor: int
    dx: float
    dy: float


def parse_conpoint(text: str) -> Port | None:
    """``CONPOINT,<kind>,<index>,<anchor>,<dx>,<dy>`` -> :class:`Port`.

    ``kind`` 1 is an output, 2 an input; other texts give ``None``.
    """
    parts = [p.strip() for p in text.split(",")]
    if len(parts) != 6 or parts[0].upper() != "CONPOINT":
        return None
    try:
        kind, index, anchor = int(parts[1]), int(parts[2]), int(parts[3])
        dx, dy = float(parts[4]), float(parts[5])
    except ValueError:
        return None
    return Port(_CONPOINT_KIND.get(kind, str(kind)), index, anchor, dx, dy)


def port_position(sym: DgsObject, port: Port) -> tuple[float, float]:
    """Absolute position of ``port`` of symbol ``sym`` (scaled, rotated)."""
    dx = port.dx * sym.real("rSizeX", 1.0)
    dy = port.dy * sym.real("rSizeY", 1.0)
    rot = math.radians(sym.real("iRot", 0.0))
    cos, sin = math.cos(rot), math.sin(rot)
    return (
        sym.real("rCenterX") + dx * cos - dy * sin,
        sym.real("rCenterY") + dx * sin + dy * cos,
    )


def connector_side(con: DgsObject, *, by_name: bool = False) -> int | None:
    """Element side drawn by an ``IntGrfcon`` (0-based), ``None`` if unknown.

    ``iDatConNr`` when given (>= 0), else the ``GCO_<k>`` name.  Signal
    connectors (``by_name``) always use the name: ``GCO_1`` is the
    source half, ``GCO_2`` the sink half.
    """
    if not by_name and con.has("iDatConNr"):
        side = con.integer("iDatConNr", -1)
        if side >= 0:
            return side
    match = _SIDE_RE.search(con.name)
    if match is not None:
        return max(int(match.group(1)) - 1, 0)
    return None


def _points(con: DgsObject) -> list[list[float]]:
    xs, ys = con.vector("rX"), con.vector("rY")
    out: list[list[float]] = []
    for x, y in zip(xs, ys, strict=False):
        if x.strip() and y.strip():
            try:
                out.append([_num(float(x)), _num(float(y))])
            except ValueError:
                continue
    return out


@dataclass
class DiagramCoverage:
    """Coverage numbers of the diagram side-car."""

    pages: Counter[str] = field(default_factory=Counter)
    symbols: int = 0
    connectors: int = 0
    buses: tuple[int, int] = (0, 0)
    branches: tuple[int, int] = (0, 0)
    units: tuple[int, int] = (0, 0)
    demands: tuple[int, int] = (0, 0)
    substation_pages: Counter[int] = field(default_factory=Counter)
    substations_with_pages: int = 0
    unresolved_refs: int = 0
    unconverted_refs: int = 0
    blank_refs: int = 0
    orphan_symbols: int = 0
    connectors_resolved: int = 0
    geo_substations: int = 0
    geo_buses: int = 0

    @staticmethod
    def pct(pair: tuple[int, int]) -> float:
        """Percentage ``drawn / total`` (100 for an empty total)."""
        drawn, total = pair
        return round(100.0 * drawn / total, 2) if total else 100.0

    def as_dict(self) -> dict[str, Any]:
        """JSON form (stored in the side-car)."""

        def entry(pair: tuple[int, int]) -> dict[str, Any]:
            return {"drawn": pair[0], "total": pair[1], "pct": self.pct(pair)}

        return {
            "pages": dict(sorted(self.pages.items())),
            "symbols": self.symbols,
            "connectors": self.connectors,
            "connectors_with_end_symbol": self.connectors_resolved,
            "buses": entry(self.buses),
            "branches": entry(self.branches),
            "units": entry(self.units),
            "demands": entry(self.demands),
            "substations_with_pages": self.substations_with_pages,
            "pages_per_substation": {
                str(k): v for k, v in sorted(self.substation_pages.items())
            },
            "unresolved_pf_refs": self.unresolved_refs,
            "unconverted_pf_refs": self.unconverted_refs,
            "symbols_without_object": self.blank_refs,
            "symbols_outside_pages": self.orphan_symbols,
            "geo_substations": self.geo_substations,
            "geo_buses": self.geo_buses,
        }

    def summary_rows(self) -> list[tuple[str, str]]:
        """``(metric, value)`` rows of the Markdown / log summary."""

        def frac(pair: tuple[int, int]) -> str:
            return f"{pair[0]} / {pair[1]} ({self.pct(pair):.1f} %)"

        hist = ", ".join(
            f"{k} page(s): {v}" for k, v in sorted(self.substation_pages.items())
        )
        return [
            (
                "pages",
                ", ".join(f"{k} {v}" for k, v in sorted(self.pages.items())) or "0",
            ),
            ("symbols", str(self.symbols)),
            (
                "connectors (with end symbol)",
                f"{self.connectors} ({self.connectors_resolved})",
            ),
            ("buses with a symbol", frac(self.buses)),
            ("branches with a symbol", frac(self.branches)),
            ("units with a symbol", frac(self.units)),
            ("demands with a symbol", frac(self.demands)),
            (
                "substations with pages",
                f"{self.substations_with_pages}" + (f" ({hist})" if hist else ""),
            ),
            ("unresolved pDataObj references", str(self.unresolved_refs)),
            ("symbols of unconverted objects", str(self.unconverted_refs)),
            ("symbols without object", str(self.blank_refs)),
            ("symbols outside any page", str(self.orphan_symbols)),
            (
                "geo: substations / buses with lat-lon",
                f"{self.geo_substations} / {self.geo_buses}",
            ),
        ]


@dataclass
class DiagramResult:
    """The side-car dict and its coverage."""

    sidecar: dict[str, Any]
    coverage: DiagramCoverage


class _Builder:  # pylint: disable=too-many-instance-attributes
    """Resolves DGS graphics against the converted network."""

    def __init__(self, dgs: DgsFile, net: Network, maps: UidMaps) -> None:
        self.dgs = dgs
        self.net = net
        self.maps = maps
        self.cov = DiagramCoverage()
        self.term_bus: dict[str, int] = {}
        for bus in net.buses.values():
            uid = maps.bus.get(bus.key)
            if uid is None:
                continue
            for tid in bus.terminals:
                self.term_bus[tid] = uid
        self.branch_kind = {(b.pf_class, b.pf_id): b.kind for b in net.branches}
        self.unit_kind = {(u.pf_class, u.pf_id): u.kind for u in net.units}
        self.load_bus = {ld.pf_id: ld.bus for ld in net.loads}
        self.skipped = {(s.pf_class, s.pf_id): s.reason for s in net.skipped}
        self.cubicles: dict[str, list[tuple[int, str]]] = defaultdict(list)
        for cub in dgs.objects("StaCubic"):
            elem, term = cub.ref("obj_id"), cub.ref("fold_id")
            if elem and term:
                self.cubicles[elem].append((cub.integer("obj_bus", 0), term))
        self.children: dict[str, list[str]] = defaultdict(list)
        for cls in ("ElmLne", "ElmTr2", "ElmTr3"):
            for obj in dgs.objects(cls):
                parent = obj.ref("fold_id")
                if parent:
                    self.children[parent].append(obj.oid)
        self.sub_buses: dict[str, set[int]] = defaultdict(set)
        for tid, uid in self.term_bus.items():
            tobj = dgs.get(tid)
            sub = dgs.ancestor(tobj, "ElmSubstat") if tobj is not None else None
            if sub is not None:
                self.sub_buses[sub.oid].add(uid)
        self.drawn: dict[str, set[int]] = defaultdict(set)
        self._elements: dict[str, dict[str, Any] | None] = {}

    # -- element resolution ------------------------------------------------

    def _bus_of_element(self, oid: str) -> int | None:
        for _side, term in self.cubicles.get(oid, ()):
            if term in self.term_bus:
                return self.term_bus[term]
        return None

    def _line_element(self, obj: DgsObject) -> dict[str, Any] | None:
        uids = self.maps.line.get((obj.cls, obj.oid))
        if not uids:
            return None
        kind = self.branch_kind.get((obj.cls, obj.oid), "line")
        return {
            "class": kind,
            "array": "line_array",
            "uid": uids[0],
            **({"uids": list(uids)} if len(uids) > 1 else {}),
            "name": self.maps.names.get(("line", uids[0]), obj.name),
        }

    def element(self, oid: str | None) -> dict[str, Any] | None:
        """gtopt element drawn by PowerFactory object ``oid`` (cached)."""
        if not oid:
            return None
        if oid not in self._elements:
            obj = self.dgs.get(oid)
            self._elements[oid] = None if obj is None else self._resolve(obj)
        return self._elements[oid]

    def _resolve(  # noqa: PLR0911 - one return per class family
        self, obj: DgsObject
    ) -> dict[str, Any]:
        cls = obj.cls
        if cls == "ElmTerm":
            uid = self.term_bus.get(obj.oid)
            out = self._ref("bus", "bus_array", uid, obj, "bus")
            if uid is None and "skipped" not in out:
                out["skipped"] = "de-energised island"
            return out
        if cls == "ElmLnesec":
            parent = self.dgs.deref(obj, "fold_id")
            if parent is not None:
                line = self._line_element(parent)
                if line is not None:
                    return {**line, "pf_class": cls, "section_of": parent.oid}
        line = self._line_element(obj)
        if line is not None:
            return {**line, "pf_class": cls}
        if cls in _UNIT_CLASSES:
            uid = self.maps.generator.get((cls, obj.oid))
            out = self._ref("generator", "generator_array", uid, obj, "generator")
            kind = self.unit_kind.get((cls, obj.oid))
            if kind is not None:
                out["kind"] = kind
            return out
        if cls in _LOAD_CLASSES:
            if (cls, obj.oid) in self.maps.demand:
                uid = self.maps.demand[(cls, obj.oid)]
                return self._ref("demand", "demand_array", uid, obj, "demand")
            uid = self.maps.generator.get((cls, obj.oid))
            return self._ref("demand", "generator_array", uid, obj, "generator")
        if cls == "ElmShnt":
            uid = self._bus_of_element(obj.oid) if self._converted(obj) else None
            out = self._ref("shunt", "bus_array", uid, obj, "bus")
            out["name"] = obj.name
            if uid is None and "skipped" not in out:
                out["skipped"] = "de-energised island"
            return out
        if cls == "ElmBranch":
            return self._group(obj)
        if cls == "ElmSubstat":
            out = self._ref("substation", None, None, obj, "")
            out["buses"] = sorted(self.sub_buses.get(obj.oid, ()))
            return out
        if cls == "ElmCoup":
            out = self._ref("switch", None, None, obj, "")
            out["closed"] = obj.integer("on_off", 1) == 1 and not obj.out_of_service
            return out
        if cls.startswith("Blk"):
            return self._block(obj)
        return self._ref(_CONTAINER_KIND.get(cls, "other"), None, None, obj, "")

    def _converted(self, obj: DgsObject) -> bool:
        return (obj.cls, obj.oid) not in self.skipped

    def _ref(
        self,
        kind: str,
        array: str | None,
        uid: int | None,
        obj: DgsObject,
        name_key: str,
    ) -> dict[str, Any]:
        out: dict[str, Any] = {
            "class": kind,
            "array": array,
            "uid": uid,
            "name": self.maps.names.get((name_key, uid), obj.name)
            if uid is not None
            else obj.name,
            "pf_class": obj.cls,
        }
        reason = self.skipped.get((obj.cls, obj.oid))
        if reason is not None:
            out["skipped"] = reason
        return out

    def _group(self, obj: DgsObject) -> dict[str, Any]:
        uids: list[int] = []
        for child in self.children.get(obj.oid, ()):
            cobj = self.dgs.get(child)
            if cobj is not None:
                uids.extend(self.maps.line.get((cobj.cls, cobj.oid), ()))
        return {
            "class": "branch_group",
            "array": "line_array" if uids else None,
            "uid": uids[0] if uids else None,
            "uids": uids,
            "name": obj.name,
            "pf_class": obj.cls,
        }

    def _block(self, obj: DgsObject) -> dict[str, Any]:
        out: dict[str, Any] = {
            "class": "block",
            "array": None,
            "uid": None,
            "name": obj.text("cdisName") or obj.name,
            "pf_class": obj.cls,
        }
        definition = self.dgs.deref(obj, "typ_id") if obj.cls == "BlkRef" else None
        if obj.cls == "BlkDef":
            definition = obj
        if definition is not None:
            out["definition"] = {"pf_object": definition.oid, "name": definition.name}
        if obj.cls == "BlkSig":
            out["class"] = "signal"
        return out

    # -- coverage bookkeeping -----------------------------------------------

    def mark_drawn(self, elem: dict[str, Any] | None) -> None:
        """Record the gtopt uids drawn by one symbol."""
        if elem is None or elem.get("array") is None:
            return
        array = str(elem["array"])
        if elem["class"] == "shunt":
            return
        uids = elem.get("uids") or ([elem["uid"]] if elem["uid"] is not None else [])
        self.drawn[array].update(int(u) for u in uids)


@dataclass(frozen=True)
class Placement:
    """Where a symbol sits: page, parent composite symbol, layer folder."""

    page: str | None
    parent: str | None = None
    layer: str | None = None


def _page_of(dgs: DgsFile, sym: DgsObject) -> Placement:
    """Page of symbol ``sym`` along its ``fold_id`` chain.

    Composite symbols nest ``IntGrf`` in ``IntGrf`` (``parent`` = the
    outermost-but-one owner, i.e. the direct parent); some exports group
    a page's symbols in ``IntFolder`` layers (``layer`` = the folder).
    """
    parent: str | None = None
    layer: str | None = None
    cur: DgsObject | None = sym
    for _ in range(_MAX_DEPTH):
        fold = dgs.deref(cur, "fold_id") if cur is not None else None
        if fold is None:
            break
        if fold.cls == "IntGrfnet":
            return Placement(fold.oid, parent, layer)
        if fold.cls == "IntGrf":
            parent = parent or fold.oid
        elif fold.cls == "IntFolder":
            layer = layer or fold.name
        else:
            break
        cur = fold
    return Placement(None, parent, layer)


def _page_owner(dgs: DgsFile, page: DgsObject) -> DgsObject | None:
    owner = dgs.deref(page, "pDataFolder")
    if owner is None:
        owner = dgs.deref(page, "fold_id")
    return owner


class _PageBuilder:
    """Symbols and connectors of one diagram page."""

    def __init__(self, b: _Builder, page: DgsObject, syms: list[DgsObject]) -> None:
        self.b = b
        self.page = page
        self.syms = syms
        self.by_obj: dict[str, list[DgsObject]] = defaultdict(list)
        for sym in syms:
            ref = sym.ref("pDataObj")
            if ref:
                self.by_obj[ref].append(sym)
        self.bus_syms: dict[int, list[DgsObject]] = defaultdict(list)
        self.term_at: dict[tuple[int, int], list[DgsObject]] = defaultdict(list)
        for sym in syms:
            ref = sym.ref("pDataObj")
            if ref is None or b.dgs.class_of(ref) != "ElmTerm":
                continue
            if ref in b.term_bus:
                self.bus_syms[b.term_bus[ref]].append(sym)
            self.term_at[
                (
                    round(sym.real("rCenterX") / _SNAP),
                    round(sym.real("rCenterY") / _SNAP),
                )
            ].append(sym)
        owner = _page_owner(b.dgs, page)
        self.owner = owner
        self.kind = _PAGE_KIND.get(owner.cls, "network") if owner else "network"
        self.frame = owner if owner is not None and owner.cls == "BlkDef" else None
        self.this_block = [
            s
            for s in syms
            if s.text("sSymNam") == "ThisBlock"
            or (self.frame is not None and s.ref("pDataObj") == self.frame.oid)
        ]

    # -- symbols ------------------------------------------------------------

    def symbol(self, sym: DgsObject, place: Placement) -> dict[str, Any]:
        """JSON record of one symbol."""
        b = self.b
        ref = sym.ref("pDataObj")
        target = b.dgs.get(ref)
        elem = b.element(ref) if target is not None else None
        if ref and target is None:
            b.cov.unresolved_refs += 1
        elif not ref:
            b.cov.blank_refs += 1
        elif elem is not None and elem.get("array") and elem.get("uid") is None:
            b.cov.unconverted_refs += 1
        b.mark_drawn(elem)
        out: dict[str, Any] = {
            "id": sym.oid,
            "symbol": sym.text("sSymNam"),
            "x": _num(sym.real("rCenterX")),
            "y": _num(sym.real("rCenterY")),
            "rot": _num(sym.real("iRot", 0.0)),
            "w": _num(sym.real("rSizeX", 1.0)),
            "h": _num(sym.real("rSizeY", 1.0)),
            "level": sym.integer("iLevel", 0),
            "visible": sym.integer("iVis", 1) != 0,
            "element": elem,
            "pf_object": ref,
        }
        if place.parent is not None:
            out["parent"] = place.parent
        if place.layer is not None:
            out["layer"] = place.layer
        ports = self._ports(sym, elem)
        if ports:
            out["ports"] = ports
        return out

    def _port_names(
        self, elem: dict[str, Any] | None, sym: DgsObject
    ) -> dict[str, list[str]]:
        definition_id = None
        if elem is not None and "definition" in elem:
            definition_id = elem["definition"]["pf_object"]
        elif sym in self.this_block and self.frame is not None:
            definition_id = self.frame.oid
        definition = self.b.dgs.get(definition_id)
        if definition is None:
            return {}
        names: dict[str, list[str]] = {}
        for kind, attr in _PORT_NAME_ATTR.items():
            cells = ",".join(c for c in definition.vector(attr) if c)
            names[kind] = [n.strip() for n in cells.split(",") if n.strip()]
        return names

    def _ports(
        self, sym: DgsObject, elem: dict[str, Any] | None
    ) -> list[dict[str, Any]]:
        ports = [
            p for p in (parse_conpoint(a) for a in sym.vector("sAttr")) if p is not None
        ]
        if not ports:
            return []
        names = self._port_names(elem, sym)
        out: list[dict[str, Any]] = []
        for port in sorted(ports, key=lambda p: (p.kind, p.index)):
            x, y = port_position(sym, port)
            rec: dict[str, Any] = {
                "kind": port.kind,
                "index": port.index,
                "x": _num(x),
                "y": _num(y),
                "dx": _num(port.dx),
                "dy": _num(port.dy),
                "anchor": port.anchor,
            }
            kind_names = names.get(port.kind, [])
            if port.index < len(kind_names):
                rec["name"] = kind_names[port.index]
            out.append(rec)
        return out

    # -- connectors ---------------------------------------------------------

    def _nearest(
        self, cands: list[DgsObject], point: list[float] | None
    ) -> DgsObject | None:
        if not cands:
            return None
        if point is None or len(cands) == 1:
            return cands[0]
        return min(
            cands,
            key=lambda s: (
                (s.real("rCenterX") - point[0]) ** 2
                + (s.real("rCenterY") - point[1]) ** 2
            ),
        )

    def _end_symbol(
        self, owner: DgsObject, con: DgsObject, end: list[float] | None
    ) -> tuple[DgsObject | None, int | None, dict[str, Any] | None, str | None]:
        """``(end symbol, side, port, match)`` of connector ``con``.

        ``match`` says how the end symbol was found: ``cubicle`` (the
        terminal of that element side), ``bus`` (another terminal of the
        same gtopt bus), ``substation`` (the substation / site symbol of
        an overview page), ``position`` (a terminal symbol centred on
        the end vertex) or ``signal`` (``BlkSig`` node).
        """
        b = self.b
        target = b.dgs.get(owner.ref("pDataObj"))
        if target is not None and target.cls == "BlkSig":
            side = connector_side(con, by_name=True)
            sym, port = self._signal_end(target, side, end)
            return sym, side, port, "signal" if sym is not None else None
        side = connector_side(con)
        terms: list[str] = []
        if target is not None:
            cubs = b.cubicles.get(target.oid, [])
            if not cubs and target.cls == "ElmBranch":
                # A branch has no cubicles: its members' ends, any side.
                cubs = [
                    (-1, t)
                    for child in b.children.get(target.oid, ())
                    for _s, t in b.cubicles.get(child, ())
                ]
            terms = [t for s, t in cubs if side is None or s in (side, -1)] or [
                t for _s, t in cubs
            ]
        for match, cands in (
            ("cubicle", lambda: self._term_cands(terms)),
            ("bus", lambda: self._bus_cands(terms)),
            ("substation", lambda: self._container_cands(terms)),
            ("position", lambda: self._position_cands(end)),
        ):
            found = [c for c in cands() if c is not owner]
            if found:
                return self._nearest(found, end), side, None, match
        return None, side, None, None

    def _term_cands(self, terms: list[str]) -> list[DgsObject]:
        return [s for t in terms for s in self.by_obj.get(t, ())]

    def _bus_cands(self, terms: list[str]) -> list[DgsObject]:
        uids = {self.b.term_bus[t] for t in terms if t in self.b.term_bus}
        return [s for u in uids for s in self.bus_syms.get(u, ())]

    def _container_cands(self, terms: list[str]) -> list[DgsObject]:
        """Overview pages draw the substation / site, not the terminal."""
        out: list[DgsObject] = []
        for term in terms:
            tobj = self.b.dgs.get(term)
            for cls in ("ElmSubstat", "ElmSite"):
                anc = self.b.dgs.ancestor(tobj, cls) if tobj is not None else None
                if anc is not None:
                    out += self.by_obj.get(anc.oid, [])
        return out

    def _position_cands(self, end: list[float] | None) -> list[DgsObject]:
        if end is None:
            return []
        key = (round(end[0] / _SNAP), round(end[1] / _SNAP))
        return [
            s
            for s in self.term_at.get(key, ())
            if abs(s.real("rCenterX") - end[0]) <= _SNAP
            and abs(s.real("rCenterY") - end[1]) <= _SNAP
        ]

    def _signal_end(
        self, sig: DgsObject, side: int | None, end: list[float] | None
    ) -> tuple[DgsObject | None, dict[str, Any] | None]:
        """End symbol and port of side 0 (source) / 1 (sink) of a signal."""
        if side not in (0, 1):
            return None, None
        tag = "from" if side == 0 else "to"
        node = sig.ref(f"pnod{tag}")
        if node is None:
            return None, None
        index = sig.integer(f"inod{tag}", 0)
        icon = sig.integer(f"icon{tag}", 0)
        if self.frame is not None and node == self.frame.oid:
            cands = list(self.this_block)
        else:
            cands = list(self.by_obj.get(node, ()))
        sym = self._nearest(cands, end)
        port: dict[str, Any] = {
            "kind": SIGNAL_PORT_KIND.get(icon, str(icon)),
            "index": index,
            "node": node,
        }
        return sym, port

    def connector(self, con: DgsObject, owner: DgsObject) -> dict[str, Any]:
        """JSON record of one ``IntGrfcon``."""
        points = _points(con)
        end = points[-1] if points else None
        to_sym, side, port, match = self._end_symbol(owner, con, end)
        out: dict[str, Any] = {
            "id": con.oid,
            "points": points,
            "from": owner.oid,
            "to": to_sym.oid if to_sym is not None else None,
            "side": side,
            "element": self.b.element(owner.ref("pDataObj")),
        }
        if port is not None:
            out["port"] = port
        if match is not None:
            out["match"] = match
        if to_sym is not None:
            self.b.cov.connectors_resolved += 1
        return out


def _used_by(b: _Builder, definition: DgsObject) -> list[dict[str, Any]]:
    """ElmDsl instances of a block definition and the units they drive."""
    out: list[dict[str, Any]] = []
    for dsl in b.dgs.objects("ElmDsl"):
        if dsl.ref("typ_id") != definition.oid:
            continue
        frame = b.dgs.deref(dsl, "fold_id")
        cands = [b.dgs.get(x) for x in dsl.vector("pelm")]
        if frame is not None and frame.cls == "ElmComp":
            cands += [b.dgs.get(x) for x in frame.vector("pelm")]
        gens = sorted(
            {
                b.maps.generator[(o.cls, o.oid)]
                for o in cands
                if o is not None
                and o.cls in _MACHINE_CLASSES
                and (o.cls, o.oid) in b.maps.generator
            }
        )
        out.append(
            {
                "pf_object": dsl.oid,
                "name": dsl.name,
                "frame": frame.name if frame is not None else None,
                "generators": gens,
            }
        )
    return out


def _geo(b: _Builder) -> dict[str, Any]:
    subs: list[dict[str, Any]] = []
    for cls in ("ElmSubstat", "ElmSite"):
        for obj in b.dgs.objects(cls):
            lat, lon = obj.opt_real("GPSlat"), obj.opt_real("GPSlon")
            if not lat or not lon or not (-90 <= lat <= 90 and -180 <= lon <= 180):
                continue
            subs.append(
                {
                    "pf_object": obj.oid,
                    "pf_class": cls,
                    "name": obj.name,
                    "lat": lat,
                    "lon": lon,
                    "buses": sorted(b.sub_buses.get(obj.oid, ())),
                }
            )
    buses = [
        {"uid": b.maps.bus[bus.key], "lat": bus.lat, "lon": bus.lon}
        for bus in b.net.buses.values()
        if bus.lat is not None and bus.lon is not None and bus.key in b.maps.bus
    ]
    b.cov.geo_substations = len(subs)
    b.cov.geo_buses = len(buses)
    return {"substations": subs, "buses": buses}


def _coverage_totals(b: _Builder) -> None:
    buses = {
        b.maps.bus[bus.key]
        for bus in b.net.buses.values()
        if not bus.synthetic and bus.key in b.maps.bus
    }
    lines = {u for uids in b.maps.line.values() for u in uids}
    units = set(b.maps.generator.values())
    demands = set(b.maps.demand.values())
    b.cov.buses = (len(buses & b.drawn["bus_array"]), len(buses))
    b.cov.branches = (len(lines & b.drawn["line_array"]), len(lines))
    b.cov.units = (len(units & b.drawn["generator_array"]), len(units))
    b.cov.demands = (len(demands & b.drawn["demand_array"]), len(demands))


def build_diagram(
    dgs: DgsFile,
    net: Network,
    maps: UidMaps,
    *,
    source_file: str = "",
    planning_file: str = "",
) -> DiagramResult:
    """Build the ``*.diagram.json`` side-car of a converted DGS case."""
    b = _Builder(dgs, net, maps)
    page_syms: dict[str, list[tuple[DgsObject, Placement]]] = defaultdict(list)
    for sym in dgs.objects("IntGrf"):
        place = _page_of(dgs, sym)
        if place.page is not None:
            page_syms[place.page].append((sym, place))
        else:
            b.cov.orphan_symbols += 1
    cons_of: dict[str, list[DgsObject]] = defaultdict(list)
    for con in dgs.objects("IntGrfcon"):
        owner = con.ref("fold_id")
        if owner:
            cons_of[owner].append(con)

    pages: list[dict[str, Any]] = []
    sub_pages: Counter[str] = Counter()
    for page in dgs.objects("IntGrfnet"):
        entries = page_syms.get(page.oid, [])
        pb = _PageBuilder(b, page, [s for s, _p in entries])
        symbols = [pb.symbol(s, place) for s, place in entries]
        connectors = [
            pb.connector(con, s) for s, _p in entries for con in cons_of.get(s.oid, ())
        ]
        rec: dict[str, Any] = {
            "id": page.oid,
            "name": page.name,
            "kind": pb.kind,
        }
        if pb.owner is not None:
            rec["owner"] = {
                "pf_class": pb.owner.cls,
                "pf_object": pb.owner.oid,
                "name": pb.owner.name,
            }
            if pb.kind == "substation":
                rec["substation"] = pb.owner.name
                sub_pages[pb.owner.oid] += 1
            if pb.frame is not None:
                rec["used_by"] = _used_by(b, pb.frame)
        xs = [s["x"] for s in symbols] + [p[0] for c in connectors for p in c["points"]]
        ys = [s["y"] for s in symbols] + [p[1] for c in connectors for p in c["points"]]
        rec["extent"] = [min(xs), min(ys), max(xs), max(ys)] if xs else None
        rec["symbols"] = symbols
        rec["connectors"] = connectors
        pages.append(rec)
        b.cov.pages[pb.kind] += 1
        b.cov.symbols += len(symbols)
        b.cov.connectors += len(connectors)

    b.cov.substation_pages = Counter(sub_pages.values())
    b.cov.substations_with_pages = len(sub_pages)
    _coverage_totals(b)
    geo = _geo(b)
    sidecar: dict[str, Any] = {
        "format": DIAGRAM_FORMAT,
        "version": DIAGRAM_VERSION,
        "source": {
            "format": "PowerFactory DGS",
            "dgs_version": dgs.version,
            "file": source_file,
        },
        "planning": planning_file,
        "coordinates": COORDINATES,
        "pages": pages,
        "geo": geo,
        "coverage": b.cov.as_dict(),
    }
    return DiagramResult(sidecar=sidecar, coverage=b.cov)


def render_diagram_markdown(cov: DiagramCoverage, *, case_name: str) -> str:
    """Markdown coverage report of the diagram side-car."""
    lines = [f"# pf2gtopt diagram coverage: {case_name}", ""]
    lines += ["| metric | value |", "|---|---|"]
    lines += [f"| {k} | {v} |" for k, v in cov.summary_rows()]
    lines.append("")
    return "\n".join(lines)


def write_diagram(
    out_dir: Path,
    name: str,
    result: DiagramResult,
) -> dict[str, Path]:
    """Write ``<name>.diagram.json`` and the coverage report."""
    out_dir.mkdir(parents=True, exist_ok=True)
    json_path = out_dir / f"{name}.diagram.json"
    with json_path.open("w", encoding="utf-8") as fh:
        json.dump(result.sidecar, fh, ensure_ascii=False, separators=(",", ":"))
        fh.write("\n")
    md_path = out_dir / DIAGRAM_REPORT_MD
    md_path.write_text(
        render_diagram_markdown(result.coverage, case_name=name), encoding="utf-8"
    )
    for metric, value in result.coverage.summary_rows():
        logger.info("diagram: %s: %s", metric, value)
    return {"diagram": json_path, "diagram_report": md_path}
