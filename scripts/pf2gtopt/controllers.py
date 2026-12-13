# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Controllers and converter models for a pf2gtopt side-car, flagged.

A PowerFactory DGS export carries the machines (``TypSym``) but, in the
CEN exports, no controller (no ``ElmDsl`` / ``ElmComp``) and no model of
the static generators (PV, wind, BESS).  This step completes the
``<name>.dyn.json`` written by pf2gtopt for gtopt-stability:

* every machine record (GENROU / GENSAL / GENCLS / sixth order) gets an
  exciter and a governor from a **plant-type library** (the
  gtopt-stability ``lib/plant_types`` format, e.g. ``sen_typical.json``)
  chosen by the generator ``type`` of the planning (``hydro`` ->
  ``<prefix>hydro``, any other machine -> ``<prefix>thermal``);
* with ``--census``, the governor droop of the CEN Infotécnica sheet
  (``droop_pct`` of the controller census, matched by the DGS machine
  name ``dgs_name``) replaces the typical ``r`` / ``r_perm``: the only
  controller value of the census that is a complete, unambiguous
  parameter of the standard models used here;
* with ``--ibr``, every ``solar`` / ``wind`` / ``battery`` generator gets
  the converter models of ``<prefix>ibr_pv|wind|bess`` (REGCA1 + REECB1),
  ``mbase`` = the generator capacity.  Real data win: the REGC_A /
  REEC_B parameters of the unit's own ``ElmDsl`` (``<name>.ibr_dsl.json``
  of pf2gtopt, ``--ibr-dsl``) are used, and only the missing ones are
  typical.  ``--ibr-typical`` picks the typical values: ``wecc``
  (default) = the published set of :mod:`pf2gtopt.ibr_typical` (EPRI
  3002027129 Tables 4-2 / 4-4, WECC 2019 Table 10) over the library
  type; ``legacy`` = the library values unchanged (voltage-dip logic off,
  no reactive current injection: kept to reproduce earlier runs only).

Nothing is silent: every record carries a ``provenance_array`` entry
whose ``fallback_params`` list the values taken from the library
(``fallback_source`` = the plant type's reference), and the coverage
table (CSV + Markdown) gives, per generator and in MW, which part of its
model is source data (DGS, Infotécnica) and which is typical.  A
controller transcription from the census annexes is never guessed: the
census rarely maps a full parameter set to a standard model, so this step
uses only the droop.

    python -m pf2gtopt.controllers --dyn X.dyn.json --planning X.json \\
        --library sen_typical.json [--census census.csv] [--ibr] \\
        [--ibr-typical wecc|legacy] [--ibr-dsl X.ibr_dsl.json] \\
        -o X.ctl.dyn.json --coverage coverage
"""

from __future__ import annotations

import argparse
import csv
import io
import json
import logging
from collections.abc import Mapping, Sequence
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from gtopt_shared.atomic_write import write_text_atomic
from gtopt_shared.compressed_open import read_text
from gtopt_shared.dyn_schema import INTEGER_PARAMS, MODELS

from .dynamics import IBR_DSL_FORMAT
from .ibr_typical import IBR_TYPICAL_SETS, typical_overlay, typical_reference

logger = logging.getLogger(__name__)

#: Machine arrays of the side-car (records keyed by ``generator``).
MACHINE_ARRAYS = ("genrou_array", "gensal_array", "gencls_array", "sixth_array")
#: Planning generator types that get converter models with ``--ibr``.
IBR_TYPES = {"solar": "pv", "wind": "wind", "battery": "bess"}
#: Plausible governor droop of a sheet [%] (outside: kept typical, noted).
DROOP_RANGE = (1.0, 20.0)
#: Droop parameter of each governor model (fraction, machine base).
#: Governor upper limit [p.u. of the machine base] per model: raised to
#: the turbine rating / mbase when the sheet's turbine is larger.
GOV_LIMIT = {"tgov1": "vmax", "hygov": "gmax"}
DROOP_PARAM = {
    "tgov1": "r",
    "hygov": "r_perm",
    "ggov1": "r",
    "pidgov": "rperm",
    "ieeeg3": "sigma",
}
#: Least converter mbase over |P| (keeps |P| <= 0.95 mbase, REECB Pmax 1).
MIN_MBASE_OVER_P = 1.0 / 0.95

ROLES_SYNC = ("exciter", "governor", "pss")
ROLES_IBR = ("converter", "electrical", "plant")
#: Role of each converter model of ``<name>.ibr_dsl.json``.
IBR_DSL_ROLE = {"regca": "converter", "reecb": "electrical"}
#: Converter origins of the coverage that carry a model built here.
IBR_BUILT = ("typical", "dsl", "dsl+typical")


@dataclass
class Coverage:
    """Model provenance of one generator."""

    uid: int
    name: str
    gtype: str
    pgen: float
    machine: str = "none"
    exciter: str = "none"
    governor: str = "none"
    pss: str = "none"
    converter: str = "none"
    notes: list[str] = field(default_factory=list)


def load_library(text: str) -> dict[str, dict[str, Any]]:
    """Plant types of a library document by name."""
    doc = json.loads(text)
    types = doc.get("plant_type_array")
    if not isinstance(types, list):
        raise ValueError("library: no plant_type_array")
    out: dict[str, dict[str, Any]] = {}
    for t in types:
        name = t.get("name")
        if not isinstance(name, str) or name in out:
            raise ValueError(f"library: missing or duplicate plant type {name!r}")
        for dev in t.get("devices", []):
            model = MODELS.get(str(dev.get("model")))
            if model is None:
                raise ValueError(f"{name}: unknown model {dev.get('model')!r}")
            missing = [p for p in model.required if p not in dev.get("values", {})]
            if missing:
                raise ValueError(f"{name}.{dev['model']}: missing {missing}")
        out[name] = t
    return out


def read_census(text: str) -> dict[str, dict[str, str]]:
    """Census rows by DGS machine name (first row of a name wins)."""
    out: dict[str, dict[str, str]] = {}
    for row in csv.DictReader(io.StringIO(text)):
        name = (row.get("dgs_name") or "").strip()
        if name and name not in out:
            out[name] = row
    return out


def sheet_droop(row: Mapping[str, str] | None) -> tuple[float | None, str]:
    """``(droop fraction, note)`` from a census row (None: none usable)."""
    if not row:
        return None, ""
    text = (row.get("droop_pct") or "").strip()
    if not text:
        return None, ""
    try:
        pct = float(text)
    except ValueError:
        return None, f"droop '{text}' not a number"
    unit = f"{row.get('unit_name', '')} (Infotécnica id {row.get('infotecnica_id')})"
    if not DROOP_RANGE[0] <= pct <= DROOP_RANGE[1]:
        return (
            None,
            f"sheet droop {pct:g} % of {unit} outside {DROOP_RANGE} %, kept typical",
        )
    return pct / 100.0, f"droop {pct:g} % from the Infotécnica sheet of {unit}"


def load_ibr_dsl(text: str) -> dict[int, dict[str, dict[str, Any]]]:
    """``{generator uid: {model: entry}}`` of a pf2gtopt
    ``<name>.ibr_dsl.json`` (REGC_A / REEC_B parameters of the DGS)."""
    doc = json.loads(text)
    if doc.get("format") != IBR_DSL_FORMAT:
        raise ValueError(f"ibr_dsl: format {doc.get('format')!r} != {IBR_DSL_FORMAT!r}")
    out: dict[int, dict[str, dict[str, Any]]] = {}
    for e in doc.get("ibr_dsl_array", []):
        if e.get("model") not in IBR_DSL_ROLE:
            raise ValueError(f"ibr_dsl: unknown model {e.get('model')!r}")
        out.setdefault(int(e["generator"]), {})[str(e["model"])] = e
    return out


def ibr_real(
    entries: Mapping[str, Mapping[str, Any]] | None,
) -> dict[str, tuple[Any, str]]:
    """``Builder.add`` ``real`` map of a unit's REGC_A / REEC_B DSLs."""
    out: dict[str, tuple[Any, str]] = {}
    for model, e in (entries or {}).items():
        params = e.get("params", {})
        note = (
            f"ElmDsl {e.get('dsl', '')} ({e.get('block', model)}): "
            f"{', '.join(sorted(params))} from the DGS"
        )
        for p, v in params.items():
            out[f"{IBR_DSL_ROLE[model]}.{p}"] = (v, note)
    return out


def _next_uid(dyn: Mapping[str, Any], array: str) -> int:
    return 1 + max((int(r["uid"]) for r in dyn.get(array, [])), default=0)


class Builder:
    """Adds library records to a side-car and tracks the coverage."""

    def __init__(
        self,
        dyn: dict[str, Any],
        library: Mapping[str, dict[str, Any]],
        library_name: str,
    ) -> None:
        self.dyn = dyn
        self.library = library
        self.library_name = library_name
        self.dyn.setdefault("provenance_array", [])
        #: fallback (typical) parameters of each role of the last ``add``
        self.last_fallback: dict[str, list[str]] = {}

    def plant_type(self, name: str) -> dict[str, Any]:
        """A plant type of the library (``KeyError`` names the type)."""
        try:
            return self.library[name]
        except KeyError:
            raise KeyError(f"plant type {name!r} not in {self.library_name}") from None

    def add(
        self,
        gen: Mapping[str, Any],
        ptype: str,
        roles: Sequence[str],
        real: Mapping[str, tuple[Any, str]] | None = None,
        extra: Mapping[str, Mapping[str, Any]] | None = None,
        typical: Mapping[str, Mapping[str, Any]] | None = None,
        typical_source: str | None = None,
    ) -> dict[str, str]:
        """Records of ``roles`` of ``ptype`` for ``gen``; ``real`` maps
        ``"<role>.<param>"`` to (value, note) from source data, ``extra``
        ``{role: {param: value}}`` to network-source values (e.g. the
        converter ``mbase``); neither is listed as a fallback.
        ``typical`` ``{role: {param: value}}`` replaces library values
        (still typical; ``typical_source`` is then the fallback source).
        Returns ``{role: "typical" | "typical+<param>"}``."""
        t = self.plant_type(ptype)
        real = real or {}
        out: dict[str, str] = {}
        self.last_fallback = {}
        for dev in t.get("devices", []):
            role = str(dev.get("role"))
            if role not in roles:
                continue
            model = MODELS[str(dev["model"])]
            values = dict(dev.get("values", {}))
            values.update((typical or {}).get(role, {}))
            given = dict((extra or {}).get(role, {}))
            values.update(given)
            notes: list[str] = []
            own: list[str] = []
            for key, (value, note) in real.items():
                r, _, p = key.partition(".")
                if r == role and (p in values or p in model.params):
                    values[p] = int(value) if p in INTEGER_PARAMS else value
                    own.append(p)
                    if note not in notes:
                        notes.append(note)
            uid = _next_uid(self.dyn, model.array)
            rec = {
                "uid": uid,
                "name": f"{gen['name']}.{dev.get('suffix', role)}",
                model.ref: gen["uid"],
                **values,
            }
            self.dyn.setdefault(model.array, []).append(rec)
            fallback = sorted(p for p in values if p not in own and p not in given)
            prov: dict[str, Any] = {
                "array": model.array,
                "uid": uid,
                "block": f"plant type {ptype} ({role})",
                "frame": self.library_name,
                "fallback_params": fallback,
                "fallback_source": typical_source
                or f"typical: {t.get('reference', '')}",
            }
            if notes:
                prov["notes"] = list(notes)
            self.dyn["provenance_array"].append(prov)
            self.last_fallback[role] = fallback
            out[role] = "typical+" + "+".join(sorted(own)) if own else "typical"
        return out


def _machines(dyn: Mapping[str, Any]) -> dict[int, tuple[str, dict[str, Any]]]:
    out: dict[int, tuple[str, dict[str, Any]]] = {}
    for arr in MACHINE_ARRAYS:
        for rec in dyn.get(arr, []):
            out[int(rec["generator"])] = (arr, rec)
    return out


def _machine_source(dyn: Mapping[str, Any], array: str, rec: Mapping[str, Any]) -> str:
    for p in dyn.get("provenance_array", []):
        if p.get("array") == array and p.get("uid") == rec.get("uid"):
            fb = p.get("fallback_params") or []
            if not fb:
                return "source"
            src = str(p.get("fallback_source") or "")
            kind = src.split(":", 1)[0].strip() or "fallback"
            return f"source+{'+'.join(fb)}:{kind}"
    return "source"


def _turbine_limit(
    ptype: Mapping[str, Any],
    gov: str,
    machine: Mapping[str, Any],
    turbine: Mapping[str, tuple[float, str]] | None,
    name: str,
) -> tuple[float, str] | None:
    """(governor upper limit, note) when the turbine rating / mbase is
    above the library value; ``None`` otherwise."""
    param = GOV_LIMIT.get(gov)
    mbase = float(machine.get("mbase") or 0.0)
    if param is None or not turbine or name not in turbine or mbase <= 0.0:
        return None
    rating, source = turbine[name]
    typical = next(
        float(d["values"].get(param, 0.0))
        for d in ptype["devices"]
        if d["role"] == "governor"
    )
    value = rating / mbase
    if value <= typical:
        return None
    return (
        round(value, 6),
        f"{param} = turbine rating {rating:g} MW / mbase {mbase:g} MVA ({source})",
    )


def read_turbine(text: str) -> dict[str, tuple[float, str]]:
    """``name, p_max_mw, source`` CSV -> {name: (MW, source)}."""
    out: dict[str, tuple[float, str]] = {}
    for row in csv.DictReader(io.StringIO(text)):
        value = (row.get("p_max_mw") or "").strip()
        if row.get("name") and value:
            out[row["name"]] = (float(value), (row.get("source") or "").strip())
    return out


def complete(
    dyn: dict[str, Any],
    generators: Sequence[Mapping[str, Any]],
    library: Mapping[str, dict[str, Any]],
    library_name: str,
    census: Mapping[str, Mapping[str, str]] | None = None,
    ibr: bool = False,
    prefix: str = "sen_typ_",
    turbine: Mapping[str, tuple[float, str]] | None = None,
    ibr_typical: str = IBR_TYPICAL_SETS[0],
    ibr_dsl: Mapping[int, Mapping[str, Mapping[str, Any]]] | None = None,
) -> list[Coverage]:
    """Add controllers (and, with ``ibr``, converter models) to ``dyn``.

    ``generators`` are the planning generators (``uid``, ``name``,
    ``type``, ``capacity``, ``pmax``); ``pgen`` of the coverage comes from
    the network case when ``dyn`` names one, else 0.  Existing controller
    records of a generator are kept (the role is skipped, noted).
    ``turbine`` = machine name -> (turbine rating [MW], source): the
    governor upper limit becomes rating / mbase where that is above the
    library value (a turbine larger than the generator rating).
    ``ibr_typical`` names the typical converter set
    (:data:`pf2gtopt.ibr_typical.IBR_TYPICAL_SETS`); ``ibr_dsl`` (see
    :func:`load_ibr_dsl`) gives the units' own REGC_A / REEC_B
    parameters, which win over it.  The coverage ``converter`` is
    ``dsl`` (every parameter from the DGS), ``dsl+typical`` or
    ``typical``.
    """
    if ibr and ibr_typical not in IBR_TYPICAL_SETS:
        raise ValueError(f"unknown IBR typical set {ibr_typical!r}")
    b = Builder(dyn, library, library_name)
    machines = _machines(dyn)
    have: dict[int, set[str]] = {}
    for arr, model in ((m.array, m) for m in MODELS.values()):
        for rec in dyn.get(arr, []):
            if model.kind in ROLES_SYNC + ROLES_IBR:
                have.setdefault(int(rec.get(model.ref, -1)), set()).add(model.kind)
    rows: list[Coverage] = []
    for g in generators:
        uid = int(g["uid"])
        cov = Coverage(uid, str(g["name"]), str(g.get("type") or ""), 0.0)
        rows.append(cov)
        if uid in machines:
            arr, rec = machines[uid]
            cov.machine = (
                f"{arr.removesuffix('_array')}:{_machine_source(dyn, arr, rec)}"
            )
            ptype = prefix + ("hydro" if cov.gtype == "hydro" else "thermal")
            real: dict[str, tuple[Any, str]] = {}
            droop, note = sheet_droop((census or {}).get(cov.name))
            gov = next(
                (
                    d["model"]
                    for d in b.plant_type(ptype)["devices"]
                    if d["role"] == "governor"
                ),
                None,
            )
            if droop is not None and gov in DROOP_PARAM:
                real[f"governor.{DROOP_PARAM[gov]}"] = (droop, note)
            elif note:
                cov.notes.append(note)
            if gov is not None:
                limit = _turbine_limit(b.plant_type(ptype), gov, rec, turbine, cov.name)
                if limit is not None:
                    real[f"governor.{GOV_LIMIT[gov]}"] = limit
            roles = [r for r in ROLES_SYNC if r not in have.get(uid, set())]
            for r in ROLES_SYNC:
                if r in have.get(uid, set()):
                    setattr(cov, r, "source")
            for role, src in b.add(g, ptype, roles, real).items():
                setattr(cov, role, src)
        elif ibr and cov.gtype in IBR_TYPES:
            if have.get(uid, set()) & set(ROLES_IBR):
                cov.converter = "source"
                continue
            cap = float(g.get("capacity") or g.get("pmax") or 0.0)
            cov.notes.append(f"mbase = capacity {cap:g} MVA")
            extra = {"converter": {"mbase": cap}} if cap > 0 else {}
            kind = IBR_TYPES[cov.gtype]
            ptype = prefix + "ibr_" + kind
            real = ibr_real((ibr_dsl or {}).get(uid))
            got = b.add(
                g,
                ptype,
                ROLES_IBR,
                real=real,
                extra=extra,
                typical=typical_overlay(ibr_typical, kind),
                typical_source=typical_reference(
                    ibr_typical, str(b.plant_type(ptype).get("reference", ""))
                ),
            )
            if "converter" not in got:
                continue
            if not real:
                cov.converter = "typical"
                cov.notes.append(f"converter parameters: typical set {ibr_typical}")
            elif any(b.last_fallback.values()):
                cov.converter = "dsl+typical"
                n_fb = sum(len(v) for v in b.last_fallback.values())
                cov.notes.append(
                    f"converter parameters: {len(real)} from the DGS ElmDsl, "
                    f"{n_fb} from typical set {ibr_typical}"
                )
            else:
                cov.converter = "dsl"
    return rows


def apply_pgen(rows: Sequence[Coverage], network: Mapping[str, Any]) -> list[str]:
    """Set ``pgen`` from the network case; raise converter ``mbase`` where
    |P| > 0.95 mbase.  Returns the notes of the raised ones."""
    pg = {
        int(g["uid"]): float(g.get("pgen") or 0.0)
        for g in network.get("generator_array", [])
    }
    for r in rows:
        r.pgen = pg.get(r.uid, 0.0)
    return [r.name for r in rows if r.uid not in pg]


def drop_charging_converters(
    dyn: dict[str, Any], rows: Sequence[Coverage], network: Mapping[str, Any]
) -> list[str]:
    """Remove the REGCA / REECB records of units that absorb power
    (charging BESS): REEC_B's active current is limited to [0, Ipmax]
    (WECC REEC_B has no charging; REEC_C is not available), so they stay
    to the side-car's ``unmodeled_generator`` policy.  Returns names."""
    charging = {
        int(g["uid"])
        for g in network.get("generator_array", [])
        if float(g.get("pgen") or 0.0) < 0.0
    }
    dropped: dict[str, set[int]] = {}
    names: list[str] = []
    for arr in ("regca_array", "reecb_array"):
        keep = []
        for rec in dyn.get(arr, []):
            if int(rec["generator"]) in charging:
                dropped.setdefault(arr, set()).add(int(rec["uid"]))
                if arr == "regca_array":
                    names.append(str(rec["name"]).rsplit(".", 1)[0])
            else:
                keep.append(rec)
        if arr in dyn:
            dyn[arr] = keep
    dyn["provenance_array"] = [
        p
        for p in dyn.get("provenance_array", [])
        if int(p.get("uid", -1)) not in dropped.get(str(p.get("array")), set())
    ]
    for r in rows:
        if r.uid in charging and r.converter in IBR_BUILT:
            r.converter = "none"
            r.notes.append(
                "charging (P < 0): REEC_B cannot absorb power (Ipmin = 0); "
                "left to unmodeled_generator"
            )
    return names


def fix_converter_bases(dyn: dict[str, Any], network: Mapping[str, Any]) -> list[str]:
    """REGCA ``mbase`` >= |P|/0.95 and >= |Q| (else the REECB P / Q
    limits of 1 / 0.5 p.u. clamp the load-flow point).  Returns notes."""
    pq = {
        int(g["uid"]): (float(g.get("pgen") or 0.0), float(g.get("qgen") or 0.0))
        for g in network.get("generator_array", [])
    }
    notes: list[str] = []
    reec = {int(r["generator"]): r for r in dyn.get("reecb_array", [])}
    prov = {
        int(p["uid"]): p
        for p in dyn.get("provenance_array", [])
        if p.get("array") == "regca_array"
    }
    for rec in dyn.get("regca_array", []):
        p, q = pq.get(int(rec["generator"]), (0.0, 0.0))
        rq = reec.get(int(rec["generator"]))
        qlim = float(rq.get("qmax", 0.5)) if rq else 0.5
        need = max(abs(p) * MIN_MBASE_OVER_P, abs(q) / qlim if qlim > 0 else 0.0, 1.0)
        mb = float(rec.get("mbase") or 0.0)
        if mb < need:
            note = f"mbase {mb:g} -> {need:.6g} MVA (P {p:g} MW, Q {q:g} Mvar)"
            notes.append(f"{rec['name']}: {note}")
            entry = prov.get(int(rec["uid"]))
            if entry is not None:
                entry.setdefault("notes", []).append(note)
            rec["mbase"] = float(f"{need:.6g}")
    return notes


def coverage_csv(rows: Sequence[Coverage]) -> str:
    """Per-generator coverage table."""
    buf = io.StringIO()
    w = csv.writer(buf, lineterminator="\n")
    w.writerow(
        [
            "uid",
            "name",
            "type",
            "pgen_mw",
            "machine",
            "exciter",
            "governor",
            "pss",
            "converter",
            "notes",
        ]
    )
    for r in rows:
        w.writerow(
            [
                r.uid,
                r.name,
                r.gtype,
                f"{r.pgen:.6g}",
                r.machine,
                r.exciter,
                r.governor,
                r.pss,
                r.converter,
                "; ".join(r.notes),
            ]
        )
    return buf.getvalue()


def _bucket(value: str) -> str:
    if value == "none":
        return "none"
    if value.startswith("typical+"):
        return "typical+sheet"
    if value == "typical":
        return "typical"
    if value == "dsl+typical":
        return "source+typical"
    if ":" in value and "+" in value.split(":", 1)[1]:
        return "source+" + value.rsplit(":", 1)[1]
    return "source"


#: Coverage groups by planning generator type, with the roles that apply.
GROUPS: tuple[tuple[str, frozenset[str], tuple[str, ...]], ...] = (
    (
        "synchronous",
        frozenset({"thermal", "hydro"}),
        ("machine", "exciter", "governor", "pss"),
    ),
    ("inverter-based", frozenset(IBR_TYPES), ("converter",)),
)


def _group(gtype: str) -> tuple[str, tuple[str, ...]]:
    for name, types, roles in GROUPS:
        if gtype in types:
            return name, roles
    return "other", ("machine", "converter")


def coverage_summary(
    rows: Sequence[Coverage],
) -> dict[str, dict[str, dict[str, float]]]:
    """``{group: {role: {origin: MW}}}`` over |pgen| (charging BESS
    counted); groups: synchronous, inverter-based, other."""
    out: dict[str, dict[str, dict[str, float]]] = {}
    for r in rows:
        group, roles = _group(r.gtype)
        mw = abs(r.pgen)
        for role in roles:
            bucket = _bucket(getattr(r, role))
            d = out.setdefault(group, {}).setdefault(role, {})
            d[bucket] = d.get(bucket, 0.0) + mw
    return out


def ibr_origin_counts(rows: Sequence[Coverage]) -> dict[str, int]:
    """Inverter-based units by converter origin (``source``, ``dsl``,
    ``dsl+typical``, ``typical``, ``none``)."""
    out: dict[str, int] = {}
    for r in rows:
        if r.gtype in IBR_TYPES:
            out[r.converter] = out.get(r.converter, 0) + 1
    return out


def ibr_typical_md(rows: Sequence[Coverage], ibr_typical: str) -> str:
    """Markdown list of the inverter-based units whose converter model
    has typical parameters (all or some), with the counts by origin."""
    ibr = [r for r in rows if r.gtype in IBR_TYPES]
    if not ibr:
        return ""
    lines = [
        "## Inverter-based units: converter parameters",
        "",
        f"Typical set: `{ibr_typical}` (`pf2gtopt.controllers --ibr-typical`; "
        "sources in `pf2gtopt/ibr_typical.py`).  `source` = REGCA1/REECB1 "
        "records already in the side-car; `dsl` = every parameter from the "
        "unit's DGS `ElmDsl`; `dsl+typical` = DGS parameters, the missing "
        "ones typical; `typical` = no converter data in the DGS; `none` = "
        "no converter model (charging storage).",
        "",
        "| origin | units | MW |",
        "|---|---:|---:|",
    ]
    for origin, n in sorted(ibr_origin_counts(ibr).items(), key=lambda kv: -kv[1]):
        mw = sum(abs(r.pgen) for r in ibr if r.converter == origin)
        lines.append(f"| {origin} | {n} | {mw:.1f} |")
    typ = [r for r in ibr if r.converter in ("typical", "dsl+typical")]
    lines += [
        "",
        f"### Units on typical converter parameters ({len(typ)})",
        "",
        "| uid | name | type | P MW | origin |",
        "|---:|---|---|---:|---|",
    ]
    lines += [
        f"| {r.uid} | {r.name} | {r.gtype} | {r.pgen:.1f} | {r.converter} |"
        for r in sorted(typ, key=lambda r: (r.gtype, r.name))
    ]
    return "\n".join(lines) + "\n"


def coverage_md(rows: Sequence[Coverage], ibr_typical: str | None = None) -> str:
    """Markdown summary: MW by group, role and data origin; with
    ``ibr_typical``, the inverter-based units on typical parameters
    (:func:`ibr_typical_md`)."""
    total = sum(abs(r.pgen) for r in rows)
    lines = [
        "# Dynamic data coverage",
        "",
        f"Generators: {len(rows)}; dispatched |P| {total:.1f} MW (charging",
        "storage counted).  Origins: `source` = the network export (DGS",
        "TypSym); `source+infotecnica_h` / `source+infotecnica_j` /",
        "`source+typical` = DGS machine whose H comes from the Infotécnica",
        "sheet (H, or J and speed) or from Kundur's typical range;",
        "`typical` = plant-type library; `typical+sheet` = library model with",
        "the droop of the Infotécnica sheet; converter `source+typical` =",
        "DGS `ElmDsl` parameters completed with typical ones; `none` = no",
        "model (simulated with the side-car's `unmodeled_generator` policy).",
        "",
        "| group | role | origin | MW | % of group |P| |",
        "|---|---|---|---:|---:|",
    ]
    for group, roles in coverage_summary(rows).items():
        for role, d in roles.items():
            gmw = sum(d.values())
            for bucket, mw in sorted(d.items(), key=lambda kv: -kv[1]):
                pct = 100.0 * mw / gmw if gmw > 0 else 0.0
                lines.append(f"| {group} | {role} | {bucket} | {mw:.1f} | {pct:.1f} |")
    text = "\n".join(lines) + "\n"
    extra = ibr_typical_md(rows, ibr_typical) if ibr_typical else ""
    return text + ("\n" + extra if extra else "")


def main(argv: Sequence[str] | None = None) -> int:
    """CLI (see the module docstring)."""
    ap = argparse.ArgumentParser(
        prog="pf2gtopt-controllers",
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    ap.add_argument("--dyn", required=True, type=Path, help="pf2gtopt side-car")
    ap.add_argument(
        "--planning", required=True, type=Path, help="pf2gtopt planning JSON"
    )
    ap.add_argument(
        "--network",
        type=Path,
        default=None,
        help="stability network case (default: the side-car's 'network', "
        "next to it); gives pgen for the coverage",
    )
    ap.add_argument(
        "--library", required=True, type=Path, help="plant-type library JSON"
    )
    ap.add_argument("--prefix", default="sen_typ_", help="plant-type name prefix")
    ap.add_argument(
        "--census",
        type=Path,
        default=None,
        help="Infotécnica controller census CSV (droop_pct by dgs_name)",
    )
    ap.add_argument(
        "--turbine-rating",
        type=Path,
        default=None,
        help="CSV name, p_max_mw, source (pf2gtopt.inertia --turbine-out): "
        "governor upper limit = rating / mbase where above the library value",
    )
    ap.add_argument(
        "--ibr",
        action="store_true",
        help="REGCA1 + REECB1 typical models for solar / wind / battery",
    )
    ap.add_argument(
        "--ibr-typical",
        choices=IBR_TYPICAL_SETS,
        default=IBR_TYPICAL_SETS[0],
        help="typical converter parameters: wecc (default; EPRI 3002027129 "
        "Tables 4-2 / 4-4, WECC 2019 Table 10, see pf2gtopt.ibr_typical) or "
        "legacy (the library values: voltage-dip logic off, kqv 0; only to "
        "reproduce earlier runs)",
    )
    ap.add_argument(
        "--ibr-dsl",
        type=Path,
        default=None,
        help="REGC_A / REEC_B parameters of the DGS (pf2gtopt "
        "<name>.ibr_dsl.json; default: next to --dyn when it exists); "
        "they win over the typical set",
    )
    ap.add_argument("-o", "--output", required=True, type=Path)
    ap.add_argument(
        "--coverage",
        type=Path,
        default=None,
        help="write <stem>.csv and <stem>.md coverage tables",
    )
    a = ap.parse_args(argv)
    dyn = json.loads(read_text(a.dyn))
    planning = json.loads(read_text(a.planning))
    gens = planning.get("system", planning).get("generator_array", [])
    library = load_library(read_text(a.library))
    census = read_census(read_text(a.census)) if a.census else None
    turbine = read_turbine(read_text(a.turbine_rating)) if a.turbine_rating else None
    ibr_dsl_path = a.ibr_dsl or a.dyn.with_name(
        a.dyn.name.removesuffix(".json").removesuffix(".dyn") + ".ibr_dsl.json"
    )
    ibr_dsl = None
    if a.ibr and (a.ibr_dsl is not None or ibr_dsl_path.is_file()):
        ibr_dsl = load_ibr_dsl(read_text(ibr_dsl_path))
        logger.info(
            "IBR DSL parameters of %d units from %s", len(ibr_dsl), ibr_dsl_path
        )
    rows = complete(
        dyn,
        gens,
        library,
        a.library.name,
        census,
        a.ibr,
        a.prefix,
        turbine,
        ibr_typical=a.ibr_typical,
        ibr_dsl=ibr_dsl,
    )
    net_path = a.network or (a.dyn.parent / str(dyn.get("network") or ""))
    notes: list[str] = []
    if net_path.is_file():
        network = json.loads(read_text(net_path))
        apply_pgen(rows, network)
        charging = drop_charging_converters(dyn, rows, network)
        if charging:
            logger.warning(
                "%d charging units left without a converter model "
                "(REEC_B cannot absorb power): %s",
                len(charging),
                ", ".join(charging[:5]) + (" ..." if len(charging) > 5 else ""),
            )
        notes = fix_converter_bases(dyn, network)
    write_text_atomic(a.output, json.dumps(dyn, indent=1, ensure_ascii=False) + "\n")
    if a.coverage:
        write_text_atomic(a.coverage.with_suffix(".csv"), coverage_csv(rows))
        write_text_atomic(
            a.coverage.with_suffix(".md"),
            coverage_md(rows, a.ibr_typical if a.ibr else None),
        )
    print(
        json.dumps(
            {
                "generators": len(rows),
                "mbase_raised": len(notes),
                "ibr_typical": a.ibr_typical if a.ibr else None,
                "ibr_converter_origin": ibr_origin_counts(rows),
                "summary_mw": {
                    g: {
                        k: {b: round(v, 1) for b, v in d.items()}
                        for k, d in roles.items()
                    }
                    for g, roles in coverage_summary(rows).items()
                },
            }
        )
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
