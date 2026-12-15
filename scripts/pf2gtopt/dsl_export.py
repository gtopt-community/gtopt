# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""PowerFactory DSL pass-through: block definitions -> a DSL model library.

A DGS export of a dynamic study carries the DSL source of every model:

* ``BlkDef`` -- a block definition: its interface (``sInput``,
  ``sOutput``, ``sStates``, ``sParams``, ``sIntern``, limiting
  parameters / inputs) and its equation rows ``sAddEquat``.  A
  definition that owns block elements is a *composite* (a block
  diagram), one that owns slots is a *frame*, else a *primitive*.
* the elements of a composite diagram: ``BlkRef`` (an instance of
  another ``BlkDef``, with the parent names bound to its parameters,
  states, internals and limits), ``BlkSum`` (summation point, one sign
  per port), ``BlkMul``, ``BlkDiv``, ``BlkFrom`` / ``BlkGoto`` (signal
  tags), ``BlkSlot`` (a frame slot), and ``BlkSig`` (a wire between two
  ports).
* ``ElmComp`` -- a composite model instance (a frame with its slots
  filled by elements), ``ElmDsl`` -- a DSL model instance (parameter
  values), ``IntMat`` -- table data of ``oarray_*`` parameters.

Nothing of it is interpreted here: gtopt-stability compiles the DSL.
This module only reconstructs the diagrams (the DGS export omits
``fold_id`` of many elements: their owner is recovered from the wires)
and splits the content in two, like a gtopt model library:

* the **library** (:func:`build_dsl_library`): one entry per block
  definition, keyed by ``(name, version)``; ``version`` is a content
  hash (sub-blocks referenced by ``name@version``), so equal
  definitions exported from different studies get the same key and one
  library serves several cases.  Each entry keeps its provenance
  (source file, PowerFactory object id).
* the **instances** (``dsl_model_array`` / ``dsl_frame_array`` of the
  ``*.dyn.json`` side-car): parameter values of every ``ElmDsl`` and the
  slot wiring of every ``ElmComp``, by uid.

Merging libraries (:func:`merge_libraries`) fails loudly when two
entries share ``name`` and ``version`` with different content.

The DGS files are untrusted data: everything is read as text; nothing
in them is executed.
"""

from __future__ import annotations

import hashlib
import json
from collections import defaultdict
from dataclasses import dataclass, field
from typing import Any

from .dgs_reader import DgsFile, DgsObject, to_float

#: Element classes that live inside a block definition's diagram.
BLOCK_CLASSES = (
    "BlkRef",
    "BlkSum",
    "BlkMul",
    "BlkDiv",
    "BlkFrom",
    "BlkGoto",
    "BlkSlot",
    "BlkConst",
)

#: ``BlkSum`` port codes (``iInputK``): 0 = '+', 1 = '-', 2 = unused.
SUM_SIGN = {0: "+", 1: "-"}

LIBRARY_SCHEMA = "gtopt-dsl-library/1"


class DslLibraryError(ValueError):
    """Inconsistent DSL content (a name / version collision)."""


def split_names(cells: list[str]) -> list[str]:
    """Comma-separated DGS name cells -> names (``a;b`` kept as one port)."""
    out: list[str] = []
    for cell in cells:
        for part in cell.split(","):
            name = part.strip()
            if name:
                out.append(name)
    return out


def _canonical(obj: Any) -> str:
    return json.dumps(obj, sort_keys=True, separators=(",", ":"), ensure_ascii=True)


def content_version(entry: dict[str, Any]) -> str:
    """Content hash of a library entry (provenance excluded)."""
    body = {k: v for k, v in entry.items() if k not in ("version", "provenance")}
    return hashlib.sha256(_canonical(body).encode()).hexdigest()[:12]


@dataclass
class DslExport:
    """Library + instances of one DGS export."""

    library: dict[str, Any]
    models: list[dict[str, Any]] = field(default_factory=list)
    frames: list[dict[str, Any]] = field(default_factory=list)
    report: list[dict[str, Any]] = field(default_factory=list)


class _Owners:
    """Owner (``BlkDef`` id) of every diagram element and wire."""

    def __init__(self, dgs: DgsFile) -> None:
        self.dgs = dgs
        self.defs = {d.oid for d in dgs.objects("BlkDef")}
        self.owner: dict[str, str] = {}
        parent: dict[str, str] = {}

        def find(x: str) -> str:
            while parent.get(x, x) != x:
                parent[x] = parent.get(parent[x], parent[x])
                x = parent[x]
            return x

        def union(a: str, b: str) -> None:
            ra, rb = find(a), find(b)
            if ra != rb:
                parent[ra] = rb

        known: dict[str, str] = {}
        for cls in BLOCK_CLASSES:
            for obj in dgs.objects(cls):
                parent.setdefault(obj.oid, obj.oid)
                fold = obj.ref("fold_id")
                if fold in self.defs:
                    known[obj.oid] = fold
        for comp in dgs.objects("ElmComp"):  # a frame owns its slots
            frame = comp.ref("typ_id")
            if frame in self.defs:
                for slot in comp.vector("pblk"):
                    if slot and dgs.class_of(slot) == "BlkSlot":
                        known.setdefault(slot, frame)
        for sig in dgs.objects("BlkSig"):
            parent.setdefault(sig.oid, sig.oid)
            fold = sig.ref("fold_id")
            if fold in self.defs:
                known[sig.oid] = fold
            for end in (sig.ref("pnodfrom"), sig.ref("pnodto")):
                if not end:
                    continue
                if end in self.defs:
                    known.setdefault(sig.oid, end)
                else:
                    parent.setdefault(end, end)
                    union(sig.oid, end)
        root_owner: dict[str, str] = {}
        for oid, own in known.items():
            root_owner.setdefault(find(oid), own)
        for oid in list(parent):
            found = known.get(oid) or root_owner.get(find(oid))
            if found is not None:
                self.owner[oid] = found

    def members(self) -> dict[str, list[DgsObject]]:
        out: dict[str, list[DgsObject]] = defaultdict(list)
        for cls in (*BLOCK_CLASSES, "BlkSig"):
            for obj in self.dgs.objects(cls):
                own = self.owner.get(obj.oid)
                if own is not None:
                    out[own].append(obj)
        return out


def _element(obj: DgsObject, ref_key: dict[str, str]) -> dict[str, Any]:
    """Library form of one diagram element (ids stay file-local)."""
    kind = obj.cls[3:].lower()  # BlkRef -> ref
    out: dict[str, Any] = {"id": obj.oid, "type": kind}
    if obj.name:
        out["name"] = obj.name
    if obj.cls == "BlkRef":
        target = obj.ref("typ_id") or ""
        out["def"] = ref_key.get(target, f"?{target}")
        for key, attr in (
            ("params", "sParams"),
            ("states", "sStates"),
            ("internals", "sIntern"),
            ("up_limits", "sUpLimPar"),
            ("low_limits", "sLowLimPar"),
        ):
            names = split_names(obj.vector(attr))
            if names:
                out[key] = names
        if obj.text("cdisName"):
            out["display"] = obj.text("cdisName")
    elif obj.cls == "BlkSum":
        signs: list[str] = []
        for k in range(4):
            code = obj.integer(f"iInput{k}", 2)
            signs.append(SUM_SIGN.get(code, ""))
        out["signs"] = signs
    elif obj.cls in ("BlkFrom", "BlkGoto"):
        tags = split_names(obj.vector("sSig"))
        out["tag"] = tags[0] if tags else obj.name
    elif obj.cls == "BlkSlot":
        out["inputs"] = split_names(obj.vector("sInput"))
        out["outputs"] = split_names(obj.vector("sOutput"))
        out["filter"] = obj.text("filtmod")
    elif obj.cls == "BlkConst":
        out["value"] = to_float(obj.text("value"), 0.0)
    return out


def _signal(sig: DgsObject) -> dict[str, Any]:
    return {
        "name": sig.name,
        "from": sig.ref("pnodfrom") or "",
        "from_port": sig.integer("inodfrom", -1),
        "from_side": sig.integer("iconfrom", -1),
        "to": sig.ref("pnodto") or "",
        "to_port": sig.integer("inodto", -1),
        "to_side": sig.integer("iconto", -1),
    }


def _definition(
    dgs: DgsFile,
    blk: DgsObject,
    members: list[DgsObject],
    ref_key: dict[str, str],
) -> dict[str, Any]:
    elements = [_element(o, ref_key) for o in members if o.cls != "BlkSig"]
    signals = [_signal(o) for o in members if o.cls == "BlkSig"]
    if any(e["type"] == "slot" for e in elements):
        kind = "frame"
    elif elements:
        kind = "composite"
    else:
        kind = "primitive"
    entry: dict[str, Any] = {
        "name": blk.name,
        "kind": kind,
        "is_macro": blk.integer("isMacro", 0) == 1,
        "self_id": blk.oid,
    }
    for key, attr in (
        ("inputs", "sInput"),
        ("outputs", "sOutput"),
        ("states", "sStates"),
        ("params", "sParams"),
        ("internals", "sIntern"),
        ("up_limit_params", "sUpLimPar"),
        ("low_limit_params", "sLowLimPar"),
        ("up_limit_inputs", "sUpLimInp"),
        ("low_limit_inputs", "sLowLimInp"),
    ):
        names = split_names(blk.vector(attr))
        if names:
            entry[key] = names
    rows = blk.vector("sAddEquat")
    while rows and not rows[-1].strip():
        rows.pop()
    if rows:
        entry["equations"] = rows
    if not blk.has("sAddEquat:SIZEROW") and not blk.has("sInput:SIZEROW"):
        entry["exported"] = False  # DGS 5 name-only rows (IEEE_39)
    if elements:
        entry["block_array"] = sorted(
            elements,
            key=lambda e: (
                e["type"],
                e.get("name", ""),
                e.get("def", ""),
                e.get("tag", ""),
                e["id"].zfill(12),
            ),
        )
    if signals:
        entry["signal_array"] = sorted(
            signals, key=lambda s: (s["from"], s["to"], s["name"])
        )
    return entry


def _localise_ids(entry: dict[str, Any]) -> dict[str, Any]:
    """Replace DGS ids by stable local ones (``$self``, ``b1``...).

    Content hashes then depend on the definition only, not on the file
    it came from.
    """
    mapping = {entry["self_id"]: "$self"}
    for k, el in enumerate(entry.get("block_array", []), start=1):
        mapping[el["id"]] = f"b{k}"
    out = dict(entry)
    out.pop("self_id")
    if "block_array" in out:
        out["block_array"] = [
            {**el, "id": mapping[el["id"]]} for el in out["block_array"]
        ]
    if "signal_array" in out:
        sigs = []
        for s in out["signal_array"]:
            sigs.append(
                {
                    **s,
                    "from": mapping.get(s["from"], f"?{s['from']}"),
                    "to": mapping.get(s["to"], f"?{s['to']}"),
                }
            )
        out["signal_array"] = sorted(
            sigs, key=lambda s: (s["from"], s["to"], s["from_port"], s["name"])
        )
    return out


def _order(dgs: DgsFile, members: dict[str, list[DgsObject]]) -> list[DgsObject]:
    """Block definitions, every referenced one before its users."""
    defs = {d.oid: d for d in dgs.objects("BlkDef")}
    done: set[str] = set()
    out: list[DgsObject] = []

    def visit(oid: str, depth: int = 0) -> None:
        if oid in done or oid not in defs or depth > 64:
            return
        done.add(oid)
        for el in members.get(oid, []):
            if el.cls == "BlkRef":
                visit(el.ref("typ_id") or "", depth + 1)
        out.append(defs[oid])

    for d in dgs.objects("BlkDef"):
        visit(d.oid)
    return out


def build_dsl_library(
    dgs: DgsFile,
    *,
    source_file: str = "",
    library_name: str = "",
) -> tuple[dict[str, Any], dict[str, str]]:
    """The library of every ``BlkDef`` and the map DGS id -> ``name@version``."""
    owners = _Owners(dgs)
    members = owners.members()
    ref_key: dict[str, str] = {}
    entries: dict[str, dict[str, Any]] = {}
    for blk in _order(dgs, members):
        raw = _definition(dgs, blk, members.get(blk.oid, []), ref_key)
        entry = _localise_ids(raw)
        entry["version"] = content_version(entry)
        key = f"{entry['name']}@{entry['version']}"
        ref_key[blk.oid] = key
        prov = {"source_file": source_file, "source_id": blk.oid}
        if key in entries:
            entries[key]["provenance"]["source_ids"].append(blk.oid)
            continue
        entry["provenance"] = {**prov, "source_ids": [blk.oid]}
        del entry["provenance"]["source_id"]
        entries[key] = entry
    library = {
        "schema": LIBRARY_SCHEMA,
        "name": library_name,
        "provenance": {
            "source_format": "PowerFactory DGS",
            "source_version": dgs.version or "",
            "source_file": source_file,
            "powerfactory": dgs.banner.get("PowerFactory", ""),
        },
        "block_def_array": sorted(
            entries.values(), key=lambda e: (e["name"], e["version"])
        ),
    }
    return library, ref_key


def merge_libraries(libraries: list[dict[str, Any]]) -> dict[str, Any]:
    """Union of libraries; same ``name@version`` must have equal content."""
    seen: dict[str, dict[str, Any]] = {}
    merged: list[dict[str, Any]] = []
    for lib in libraries:
        for entry in lib.get("block_def_array", []):
            key = f"{entry['name']}@{entry['version']}"
            body = {k: v for k, v in entry.items() if k != "provenance"}
            if key in seen:
                if _canonical(seen[key]) != _canonical(body):
                    raise DslLibraryError(
                        f"DSL library collision: '{key}' defined twice with "
                        f"different content ({lib.get('name', '?')})"
                    )
                continue
            seen[key] = body
            merged.append(entry)
    return {
        "schema": LIBRARY_SCHEMA,
        "name": "+".join(lib.get("name", "") for lib in libraries),
        "sources": [lib["provenance"] for lib in libraries if "provenance" in lib],
        "block_def_array": merged,
    }


def _arrays(dgs: DgsFile, dsl: DgsObject) -> list[dict[str, Any]]:
    """Table data of an ``ElmDsl``: ``matrix*`` attributes and ``IntMat``."""
    out: list[dict[str, Any]] = []
    k = 0
    while True:
        attr = "matrix" if k == 0 else f"matrix{k + 1}"
        if f"{attr}:SIZEROW" not in dsl.attrs:
            break
        rows = dsl.integer(f"{attr}:SIZEROW", 0)
        cols = dsl.integer(f"{attr}:SIZECOL", 0)
        values = [
            dsl.matrix_entry(attr, r, c) or 0.0
            for r in range(rows)
            for c in range(cols)
        ]
        out.append({"source": attr, "rows": rows, "cols": cols, "values": values})
        k += 1
    for k, oid in enumerate(dsl.vector("oarrmat")):
        mat = dgs.get(oid)
        if mat is None or mat.cls != "IntMat":
            continue
        rows = mat.integer("M:SIZEROW", 0)
        cols = mat.integer("M:SIZECOL", 0)
        values = [
            mat.matrix_entry("M", r, c) or 0.0 for r in range(rows) for c in range(cols)
        ]
        out.append(
            {
                "source": f"oarrmat:{k}",
                "name": mat.name,
                "rows": rows,
                "cols": cols,
                "values": values,
            }
        )
    return out


def build_dsl_instances(
    dgs: DgsFile,
    ref_key: dict[str, str],
    *,
    generator_uid: dict[str, int] | None = None,
    bus_uid: dict[str, int] | None = None,
    parameters: Any = None,
) -> tuple[list[dict[str, Any]], list[dict[str, Any]], list[dict[str, Any]]]:
    """``dsl_model_array``, ``dsl_frame_array`` and the report rows.

    ``parameters(dgs, dsl)`` returns ``(name -> value, source)`` (the
    converter's :func:`pf2gtopt.dynamics.dsl_parameters`).
    """
    gen_uid = generator_uid or {}
    buses = bus_uid or {}
    models: list[dict[str, Any]] = []
    report: list[dict[str, Any]] = []
    model_uid: dict[str, int] = {}
    for dsl in dgs.objects("ElmDsl"):
        typ = dsl.ref("typ_id") or ""
        key = ref_key.get(typ)
        uid = len(models) + 1
        rec: dict[str, Any] = {
            "uid": uid,
            "name": dsl.name,
            "model": key.split("@", 1)[0] if key else "",
            "version": key.split("@", 1)[1] if key else "",
            "out_of_service": dsl.out_of_service,
            "source_id": dsl.oid,
        }
        if parameters is not None:
            values, source = parameters(dgs, dsl)
            rec["parameter_array"] = [
                {"name": n, "value": v} for n, v in values.items()
            ]
            rec["parameter_source"] = source
        arrays = _arrays(dgs, dsl)
        if arrays:
            rec["array_array"] = arrays
        if key is None:
            report.append(
                {"element": dsl.name, "reason": "block definition not exported"}
            )
        models.append(rec)
        model_uid[dsl.oid] = uid
    frames: list[dict[str, Any]] = []
    for comp in dgs.objects("ElmComp"):
        typ = comp.ref("typ_id") or ""
        key = ref_key.get(typ)
        slots: list[dict[str, Any]] = []
        pblk = comp.vector("pblk")
        pelm = comp.vector("pelm")
        for k, slot_id in enumerate(pblk):
            slot = dgs.get(slot_id)
            elem_id = pelm[k] if k < len(pelm) else ""
            elem = dgs.get(elem_id)
            row: dict[str, Any] = {
                "slot": slot.name if slot is not None else slot_id,
                "element_class": elem.cls if elem is not None else "",
                "element": elem.name if elem is not None else "",
            }
            if elem is not None:
                if elem.oid in model_uid:
                    row["dsl_model"] = model_uid[elem.oid]
                if elem.oid in gen_uid:
                    row["generator"] = gen_uid[elem.oid]
                bus = _element_bus(dgs, elem)
                if bus is not None and bus in buses:
                    row["bus"] = buses[bus]
            slots.append(row)
        frames.append(
            {
                "uid": len(frames) + 1,
                "name": comp.name,
                "frame": key.split("@", 1)[0] if key else "",
                "version": key.split("@", 1)[1] if key else "",
                "out_of_service": comp.out_of_service,
                "source_id": comp.oid,
                "slot_array": slots,
            }
        )
        if key is None:
            report.append(
                {"element": comp.name, "reason": "frame definition not exported"}
            )
    return models, frames, report


def _element_bus(dgs: DgsFile, elem: DgsObject) -> str | None:
    """Terminal id of an element (its cubicle's terminal)."""
    for attr in ("bus1", "pbusbar", "cpCtrlNode"):
        cub = dgs.deref(elem, attr)
        if cub is not None and cub.cls == "StaCubic":
            term = cub.ref("fold_id")
            if term:
                return term
        if cub is not None and cub.cls == "ElmTerm":
            return cub.oid
    fold = dgs.deref(elem, "fold_id")  # StaVmea lives in a cubicle
    if fold is not None and fold.cls == "StaCubic":
        return fold.ref("fold_id")
    return None


def export_dsl(
    dgs: DgsFile,
    *,
    source_file: str = "",
    library_name: str = "",
    generator_uid: dict[str, int] | None = None,
    bus_uid: dict[str, int] | None = None,
    parameters: Any = None,
) -> DslExport:
    """Library and instances of a DGS export."""
    library, ref_key = build_dsl_library(
        dgs, source_file=source_file, library_name=library_name
    )
    models, frames, report = build_dsl_instances(
        dgs,
        ref_key,
        generator_uid=generator_uid,
        bus_uid=bus_uid,
        parameters=parameters,
    )
    return DslExport(library=library, models=models, frames=frames, report=report)
