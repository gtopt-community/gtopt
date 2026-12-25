# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""PSS/E ``.dyr`` dynamic data: reader, side-car builder and writer.

A dyr record is ``IBUS 'MODEL' ID data... /`` (free format, any number
of lines, ``/`` ends it).  Models of the gtopt-stability schema
(:data:`gtopt_shared.dyn_schema.MODELS`: GENCLS, GENROU, GENSAL, GENROE, GENSAE,
REGCA1, REECA1, REECB1, REPCA1, CSVGN1, SEXS, IEEET1, ESST1A, ESST4B, TGOV1, HYGOV,
GGOV1, IEEEG1, IEEEG3, STAB1, IEEEST, PSS1A, PSS2A) become side-car records with
the parameters in ICON / CON order; every other record is listed in
``unmapped_array`` by model, with the reason.

WECC renewables (PSS/E REGCA1 + REECA1 / REECB1 + REPCA1 on one unit):

* REECA1 / REECB1 drive the REGCA1 of the same bus and id.  The first
  ICON (remote bus of the voltage control) has no counterpart in
  gtopt-stability: a remote bus is a warning, the terminal voltage is
  used.  PFLAG = 1 (Pref times the drive-train speed, a WTDTA1 model)
  is written as 0 with a warning (speed 1 p.u.); Thld / Thld2 / Iqfrz
  > 0 are warnings (not modelled, taken as 0).  VDL1 / VDL2 points PSS/E
  data zero-pads after the last used one are moved past it, flat.
* REPCA1 drives the REEC of its unit (``reec``).  ICONs: the regulated
  bus (``busr``; 0 = the unit's bus) and the measured branch (``line``,
  measured at its from bus ``line_end``).  Without a branch PSS/E
  measures the unit's own output: exact for a radial unit bus (the bus's
  only line, the unit its only injection), refused otherwise
  (gtopt-stability measures a line).  ``vref`` = 0: solved at
  initialisation, as PSS/E.
* GGOV1: 33 CONs (PSS/E) or 34 (with DELT).  ``teng`` > 0 and ``dm`` < 0
  are refused (not modelled by gtopt-stability), limiting ``rup`` /
  ``rdown`` are warnings.

Flags outside 0 / 1 and orphans (a controller without the device it
drives on the unit: an exciter / governor / PSS without a machine
model, a PSS without an exciter, a REEC without a REGCA1, a REPCA1
without a REEC) go to ``unmapped_array``; nothing is dropped silently.

The machine members PSS/E keeps in the RAW generator record are taken
from there: ``mbase`` (``MBASE``), ``ra`` (``ZR`` of ``ZSORCE``) and, for
GENCLS, ``xdp`` (``ZX``).  A GENCLS with H = 0 is, in PSS/E, an EMF of
infinite inertia behind ZSORCE: it is written with ``infinite_inertia:
true`` (gtopt-stability's plain ``h = 0`` would hold the terminal
voltage instead).  CSVGN1 takes ``mbase`` (the reactor Mvar) from the
RAW too.

:func:`write_dyr` writes a side-car back as dyr text.  The round trip is
exact: ``read(write(read(dyr)))`` gives the records of ``read(dyr)`` and
``write`` is a fixed point (``repr`` floats, one canonical layout), so
``dyr -> json -> dyr`` is identical after the first canonicalisation.
"""

from __future__ import annotations

import argparse
import json
import re
from collections import defaultdict
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from gtopt_shared.atomic_write import write_text_atomic
from gtopt_shared.compressed_open import read_text
from gtopt_shared.dyn_schema import (
    ARRAY_ORDER,
    MODELS,
    SchemaError,
    empty_sidecar,
    make_record,
    provenance,
    prune_empty,
)

from .ac_raw import AcCase, tokens, unquote

_BY_ARRAY = {spec.array: (key, spec) for key, spec in MODELS.items()}
#: schema key by lower-case PSS/E model name (REGCA1 -> regca)
_BY_PSSE = {
    spec.psse.lower(): key for key, spec in MODELS.items() if spec.kind != "load"
}
_VALUES_PER_LINE = 5


@dataclass
class DyrRecord:
    """One dyr record: bus, model (upper case), machine id, data tokens."""

    bus: int
    model: str
    ident: str
    data: list[str]


@dataclass
class DyrResult:
    """The side-car, plus the mapping statistics."""

    sidecar: dict[str, Any]
    mapped: dict[str, int] = field(default_factory=dict)
    unmapped: list[dict[str, Any]] = field(default_factory=list)
    #: changes made to mapped records (unsupported flags, options)
    warnings: list[str] = field(default_factory=list)


def _records_text(text: str) -> list[str]:
    """dyr text split into records at ``/`` (outside quotes)."""
    out: list[str] = []
    cur: list[str] = []
    quote = ""
    for line in text.splitlines():
        if line.lstrip().startswith("@!"):
            continue
        for ch in line:
            if quote:
                cur.append(ch)
                quote = "" if ch == quote else quote
            elif ch in "'\"":
                quote = ch
                cur.append(ch)
            elif ch == "/":
                out.append("".join(cur))
                cur = []
                break  # the rest of the line is a comment
            else:
                cur.append(ch)
        else:
            cur.append(" ")
    if "".join(cur).strip():
        out.append("".join(cur))
    return out


def parse_dyr_text(text: str) -> list[DyrRecord]:
    """Every record of a dyr file, in file order."""
    out: list[DyrRecord] = []
    for rec in _records_text(text):
        row = tokens(rec)
        if len(row) < 2 or row[1][:1] not in "'\"":
            continue
        try:
            bus = int(float(row[0]))
        except ValueError:
            continue
        ident = unquote(row[2]) if len(row) > 2 else ""
        data = row[3:]
        while data and not data[-1].strip():  # "..., 0.0, /": a trailing comma
            data.pop()
        out.append(DyrRecord(bus, unquote(row[1]).upper(), ident, data))
    return out


def parse_dyr(path: str | Path) -> list[DyrRecord]:
    """Read a (possibly compressed) dyr file."""
    return parse_dyr_text(read_text(Path(path), encoding="latin-1", errors="replace"))


#: dyr ICONs that are strings (REPCA1's branch circuit id)
_STRING_ICONS = frozenset({"brckt"})
#: the 0 / 1 flags of each controller (any other value is refused)
_FLAGS = {
    "reeca": ("pfflag", "vflag", "qflag", "pflag", "pqflag"),
    "reecb": ("pfflag", "vflag", "qflag", "pqflag"),
    "repca": ("vcflag", "refflag", "fflag"),
    "ggov1": ("flag",),
}
#: GGOV1 droop feedback (PSS/E Rselect)
_GGOV1_RSELECT = (1, 0, -1, -2)
#: a REEC/REPC/GGOV1 rate of this size (p.u./s) is "no limit" in PSS/E data
_NO_RATE_LIMIT = 99.0
#: VDL tables of REECA1: (voltage, current) CON names, in order
_VDL = {
    "VDL1": (("vq1", "iq1"), ("vq2", "iq2"), ("vq3", "iq3"), ("vq4", "iq4")),
    "VDL2": (("vp1", "ip1"), ("vp2", "ip2"), ("vp3", "ip3"), ("vp4", "ip4")),
}
#: prefix of a provenance note on an exact rewrite (not a warning)
EXACT = "exact: "
#: processing phase by kind: a controller needs the record it drives
_PHASE = {"exciter": 1, "governor": 1, "electrical": 1, "pss": 2, "plant": 2}
_MACHINE_KINDS = ("machine", "converter", "facts")
_PLANT_NO_BRANCH = (
    "no measured branch in the record and the unit's bus is not radial "
    "(gtopt-stability measures a line; PSS/E then uses the unit's own output)"
)


class _Unmapped(ValueError):
    """A record left out, with the reason (an ``unmapped_array`` entry)."""


def _params(spec_key: str, data: list[str]) -> dict[str, Any]:
    """The dyr values of a record by name (reader-only ICONs included)."""
    spec = MODELS[spec_key]
    names = spec.dyr_names
    n_icons = len(names) - len(spec.cons)
    if not len(names) - spec.dyr_tail <= len(data) <= len(names):
        need = str(len(names))
        if spec.dyr_tail:
            need = f"{len(names) - spec.dyr_tail} to {need}"
        raise SchemaError(f"{len(data)} values, {spec.psse} has {need}")
    out: dict[str, Any] = {}
    for k, (name, tok) in enumerate(zip(names, data, strict=False)):
        if name in _STRING_ICONS:
            out[name] = unquote(tok)
            continue
        value = float(unquote(tok))
        out[name] = int(value) if k < n_icons else value
    return out


@dataclass
class _Net:
    """What the dyr reader needs of the stability network case."""

    buses: set[int] = field(default_factory=set)
    #: line name -> (uid, bus_a, bus_b)
    lines: dict[str, tuple[int, int, int]] = field(default_factory=dict)
    #: bus -> uids of the lines at it
    at_bus: dict[int, list[int]] = field(default_factory=lambda: defaultdict(list))
    #: bus -> number of injections (generators, demands, a bus shunt)
    injections: dict[int, int] = field(default_factory=lambda: defaultdict(int))

    @classmethod
    def of(cls, case: dict[str, Any] | None) -> _Net | None:
        """The index of a network case (``None``: no case given)."""
        if case is None:
            return None
        out = cls()
        for b in case.get("bus_array", []):
            out.buses.add(b["uid"])
            if b.get("b_shunt") or b.get("g_shunt"):
                out.injections[b["uid"]] += 1
        for ln in case.get("line_array", []):
            out.lines[ln["name"]] = (ln["uid"], ln["bus_a"], ln["bus_b"])
            out.at_bus[ln["bus_a"]].append(ln["uid"])
            out.at_bus[ln["bus_b"]].append(ln["uid"])
        for e in case.get("generator_array", []) + case.get("demand_array", []):
            out.injections[e["bus"]] += 1
        return out

    def branch(self, i: int, j: int, ckt: str) -> tuple[int, int, int] | None:
        """The line of PSS/E branch ``i - j ckt`` (either orientation)."""
        for a, b in ((i, j), (j, i)):
            for name in (f"l{a}_{b}_{ckt}", f"l{a}_{b}_sw{ckt}", f"t{a}_{b}_{ckt}"):
                if name in self.lines:
                    return self.lines[name]
        return None

    def radial_line(self, bus: int) -> int | None:
        """The only line of ``bus`` when the unit is the bus's only injection.

        Then the flow into that line at ``bus`` is exactly the unit's
        output: PSS/E's REPCA1 measurement without a branch.
        """
        lines = self.at_bus.get(bus, [])
        if len(lines) == 1 and self.injections.get(bus, 0) == 1:
            return lines[0]
        return None


@dataclass
class _Ctx:
    """Mapping state of one side-car build."""

    #: unit -> mapped machine / converter / facts model key
    machine: dict[tuple[int, str], str] = field(default_factory=dict)
    #: unit -> (model key, uid) of its mapped REEC
    reec: dict[tuple[int, str], tuple[str, int]] = field(default_factory=dict)
    #: units with a mapped exciter (a PSS drives it)
    exciter: set[tuple[int, str]] = field(default_factory=set)
    warnings: list[str] = field(default_factory=list)


def _check_flags(key: str, params: dict[str, Any]) -> None:
    for name in _FLAGS.get(key, ()):
        if params.get(name, 0) not in (0, 1):
            raise _Unmapped(f"bad record: {name} = {params[name]} is not 0 | 1")


def _vdl(params: dict[str, Any], notes: list[str]) -> None:
    """VDL1 / VDL2 of REECA1: PSS/E zero-pads the unused trailing points.

    gtopt-stability needs four points of increasing voltage: unused
    points (``(0, 0)`` after the last used one) are moved past it, flat
    (the table holds its last value beyond the end, so this is exact).
    """
    for table, pts in _VDL.items():
        v = [params[a] for a, _ in pts]
        i = [params[b] for _, b in pts]
        used = 1
        while used < len(pts) and v[used] > v[used - 1]:
            used += 1
        if used < 2:
            raise _Unmapped(f"bad record: {table} has fewer than 2 points")
        if used == len(pts):
            continue
        if any(v[k] != 0.0 or i[k] != 0.0 for k in range(used, len(pts))):
            raise _Unmapped(f"bad record: {table} voltages not increasing")
        for k in range(used, len(pts)):
            params[pts[k][0]] = v[used - 1] + float(k - used + 1)
            params[pts[k][1]] = i[used - 1]
        notes.append(
            f"{EXACT}{table}: points {used + 1}..{len(pts)} unused (zero padding), "
            "written flat past the last point"
        )


def _reec(key: str, bus: int, params: dict[str, Any], notes: list[str]) -> None:
    """REECA1 / REECB1: the remote bus, the flags, the hold timers."""
    ireg = params.pop("ireg")
    if ireg not in (0, bus):
        notes.append(
            f"ireg {ireg}: remote voltage control not supported, "
            "the converter terminal voltage is used"
        )
    if params.get("pflag") == 1:
        params["pflag"] = 0
        notes.append(
            "pflag 1 (Pref times the drive-train speed) written as 0: no drive "
            "train model, speed 1 p.u."
        )
    if key == "reeca":
        for name in ("thld", "thld2", "iqfrz"):
            if params[name] != 0.0:
                notes.append(f"{name} = {params[name]!r} not modelled (taken as 0)")
        _vdl(params, notes)


def _repca(
    unit: tuple[int, str],
    params: dict[str, Any],
    net: _Net | None,
    notes: list[str],
) -> None:
    """REPCA1: the regulated bus and the measured line, from the ICONs."""
    if net is None:
        raise _Unmapped("no network case given (REPCA1 needs the measured line)")
    bus = unit[0]
    ireg = params.pop("ireg")
    i, j, ckt = params.pop("brfrom"), params.pop("brto"), params.pop("brckt")
    if ireg not in (0, bus):
        if ireg not in net.buses:
            raise _Unmapped("regulated bus not in the network case")
        params["busr"] = ireg
    if i == 0 and j == 0:
        line = net.radial_line(bus)
        if line is None:
            raise _Unmapped(_PLANT_NO_BRANCH)
        params["line"], params["line_end"] = line, bus
        notes.append(
            f"{EXACT}no measured branch: the radial bus's only line, at the unit's "
            "bus (exactly the unit's output)"
        )
    else:
        hit = net.branch(i, j, ckt) if i and j else None
        if hit is None:
            raise _Unmapped("measured branch not in the network case")
        params["line"], params["line_end"] = hit[0], i
    params["vref"] = 0.0


def _ggov1(params: dict[str, Any], notes: list[str]) -> None:
    """GGOV1: Rselect, the unsupported options, the rate limits."""
    if params.get("rselect", 1) not in _GGOV1_RSELECT:
        raise _Unmapped(
            f"bad record: rselect = {params['rselect']} is not 1 | 0 | -1 | -2"
        )
    if params["teng"] > 0.0:
        raise _Unmapped("unsupported by gtopt-stability: teng > 0 (transport delay)")
    if params["dm"] < 0.0:
        raise _Unmapped("unsupported by gtopt-stability: dm < 0")
    for name in ("rup", "rdown"):
        if params[name] != 0.0 and abs(params[name]) < _NO_RATE_LIMIT:
            notes.append(f"{name} = {params[name]!r} not modelled (as OpenIPSL)")
    if "delt" not in params:
        notes.append("DELT absent (33 CONs): the gtopt-stability default 0.005 s")


def _link(key: str, kind: str, unit: tuple[int, str], ctx: _Ctx) -> None:
    """A controller needs the device it drives on the same unit."""
    machine = ctx.machine.get(unit)
    if kind in ("exciter", "governor", "pss"):
        if machine is None:
            raise _Unmapped("orphan: no machine model mapped on the unit")
        if MODELS[machine].kind != "machine":
            raise _Unmapped(
                f"orphan: the unit is a {MODELS[machine].psse} "
                "(no exciter, governor or PSS)"
            )
        if kind == "pss" and unit not in ctx.exciter:
            raise _Unmapped("orphan: no exciter mapped on the unit (a PSS drives it)")
    elif kind == "electrical":
        if machine != "regca":
            raise _Unmapped("orphan: no REGCA1 mapped on the unit")
        if unit in ctx.reec:
            raise _Unmapped("a second electrical control on the converter")
    elif kind == "plant" and unit not in ctx.reec:
        raise _Unmapped("orphan: no REECA1 / REECB1 mapped on the unit")


def build_sidecar(  # noqa: PLR0913, PLR0915
    records: list[DyrRecord],
    ac: AcCase,
    units: dict[int, tuple[int, str]],
    *,
    source_file: str = "",
    planning: str = "",
    network: str = "",
    unmodeled_generator: str = "constant_power",
    network_case: dict[str, Any] | None = None,
) -> DyrResult:
    """The schema v2 side-car of ``records`` for the units of a network case.

    ``units`` maps generator uid -> (PSS/E bus, machine id), see
    :class:`psse2gtopt.stab_case.StabCase`; ``network_case`` is that
    case (:attr:`StabCase.case`): REPCA1 needs its lines.  A controller
    is linked to the device it drives on the same unit (bus, id): an
    exciter / governor / PSS to a machine, a REECA1 / REECB1 to a
    REGCA1, a REPCA1 to the REEC; one without it is an orphan, listed
    in ``unmapped_array``.  Changes of a record (an unsupported flag
    or option) are notes of its ``provenance_array`` entry and
    :attr:`DyrResult.warnings`; exact rewrites (VDL padding, the radial
    REPCA1 line) are notes starting with :data:`EXACT` only.
    """
    side = empty_sidecar(
        source_format="PSS/E dyr",
        source_version="",
        source_file=source_file,
        planning=planning,
        network=network,
        unmodeled_generator=unmodeled_generator,
    )
    uid_of = {key: uid for uid, key in units.items()}
    gen_raw = {(g.bus, g.ident): g for g in ac.gens}
    net = _Net.of(network_case)
    ctx = _Ctx()
    counters: dict[str, int] = defaultdict(int)
    mapped: dict[str, int] = defaultdict(int)
    unmapped: dict[tuple[str, str], list[str]] = defaultdict(list)

    def phase(rec: DyrRecord) -> int:
        spec = MODELS.get(_BY_PSSE.get(rec.model.lower(), ""))
        return _PHASE.get(spec.kind, 0) if spec else 0

    for rec in sorted(records, key=phase):
        key = _BY_PSSE.get(rec.model.lower(), "")
        unit = (rec.bus, rec.ident)
        label = f"{rec.bus} '{rec.ident}'"
        spec = MODELS.get(key)
        if spec is None:
            unmapped[(rec.model, "model not in the gtopt-stability schema")].append(
                label
            )
            continue
        gen_uid = uid_of.get(unit)
        if gen_uid is None:
            unmapped[
                (rec.model, "unit not in the network case (out of service or island)")
            ].append(label)
            continue
        notes: list[str] = []
        try:
            params = _params(key, rec.data)
            _check_flags(key, params)
            _link(key, spec.kind, unit, ctx)
            if spec.kind == "electrical":
                _reec(key, rec.bus, params, notes)
            elif key == "repca":
                params["reec"] = [ctx.reec[unit][1]]
                _repca(unit, params, net, notes)
            elif key == "ggov1":
                _ggov1(params, notes)
        except (SchemaError, ValueError) as err:
            reason = str(err) if isinstance(err, _Unmapped) else f"bad record: {err}"
            unmapped[(rec.model, reason)].append(label)
            continue
        if spec.kind in _MACHINE_KINDS:
            gen = gen_raw[unit]
            params["mbase"] = gen.mbase if gen.mbase > 0.0 else ac.sbase
            ctx.machine[unit] = key
        if spec.kind == "machine":
            gen = gen_raw[unit]
            if gen.zr:
                params["ra"] = gen.zr
            if key == "gencls":
                params["xdp"] = gen.zx
                if params["h"] == 0.0:
                    params["infinite_inertia"] = True
        counters[spec.array] += 1
        uid = counters[spec.array]
        if spec.kind == "electrical":
            ctx.reec[unit] = (key, uid)
        elif spec.kind == "exciter":
            ctx.exciter.add(unit)
        side[spec.array].append(
            make_record(key, uid, f"{spec.psse} {label}", gen_uid, params)
        )
        side["provenance_array"].append(
            provenance(spec.array, uid, block=spec.psse, frame=label, notes=notes)
        )
        ctx.warnings += [
            f"{spec.psse} {label}: {n}" for n in notes if not n.startswith(EXACT)
        ]
        mapped[spec.kind] += 1
    side["unmapped_array"] = [
        {"block": model, "reason": reason, "count": len(names), "units": names}
        for (model, reason), names in sorted(unmapped.items())
    ]
    return DyrResult(
        prune_empty(side), dict(mapped), side["unmapped_array"], ctx.warnings
    )


def _fmt(value: Any) -> str:
    return str(value) if isinstance(value, int) else repr(float(value))


_LINE_NAME = re.compile(r"^[lt](\d+)_(\d+)_(?:sw)?([^_]+)$")


def _dyr_icon(
    name: str,
    rec: dict[str, Any],
    bus: int,
    net: _Net | None,
    branch: dict[int, tuple[int, int, str]],
) -> str:
    """A reader-only dyr ICON of a record (inverse of :func:`_repca`)."""
    if name == "ireg":
        return str(rec.get("busr", 0))
    line = rec["line"]
    end = rec.get("line_end") or 0
    if net is not None and end == bus and net.radial_line(bus) == line:
        ends: tuple[int, int, str] = (0, 0, "0")  # the unit's own output
    elif line in branch:
        a, b, ckt = branch[line]
        ends = (b, a, ckt) if end == b else (a, b, ckt)
    else:
        raise SchemaError(f"REPCA1 '{rec['name']}': line {line} is no PSS/E branch")
    i, j, ckt = ends
    return {"brfrom": str(i), "brto": str(j)}.get(name, f"'{ckt}'")


def write_dyr(
    sidecar: dict[str, Any],
    units: dict[int, tuple[int, str]],
    network_case: dict[str, Any] | None = None,
) -> str:
    """dyr text of a side-car's model records (canonical layout).

    ``units`` maps generator uid -> (PSS/E bus, machine id).  Machine
    extras (``mbase``, ``ra``, ``xdp``, ``swing``) live in the RAW, not in
    the dyr, and are not written.  REPCA1's measured branch comes from
    ``network_case`` (the line of a radial unit bus is written as no
    branch, the unit's own output); REECA1's remote bus is always 0.
    """
    net = _Net.of(network_case)
    branch: dict[int, tuple[int, int, str]] = {}
    for ln in (network_case or {}).get("line_array", []):
        m = _LINE_NAME.match(ln["name"])
        if m:
            branch[ln["uid"]] = (int(m.group(1)), int(m.group(2)), m.group(3))
    lines: list[str] = []
    for array in ARRAY_ORDER:
        key, spec = _BY_ARRAY[array]
        if spec.kind == "load":
            continue  # static load models: no dyr record (the RAW load)
        for rec in sidecar.get(array, []):
            bus, ident = units[rec[spec.ref]]
            names = spec.dyr_names
            if spec.dyr_tail and all(
                rec.get(n) is None for n in names[-spec.dyr_tail :]
            ):
                names = names[: -spec.dyr_tail]
            values = []
            for n in names:
                if n in rec:
                    values.append(_fmt(rec[n]))
                elif n == "ireg" and key != "repca":
                    values.append("0")
                elif key == "repca" and n in ("ireg", "brfrom", "brto", "brckt"):
                    values.append(_dyr_icon(n, rec, bus, net, branch))
            if len(values) != len(names):
                raise SchemaError(
                    f"{key} '{rec['name']}': optional parameters missing, "
                    "a dyr record needs every ICON and CON"
                )
            head = [str(bus), f"'{spec.psse}'", f"'{ident}'"]
            chunks = [
                values[k : k + _VALUES_PER_LINE]
                for k in range(0, len(values), _VALUES_PER_LINE)
            ]
            first = " ".join(head + (chunks[0] if chunks else []))
            body = [first] + ["    " + " ".join(c) for c in chunks[1:]]
            body[-1] += " /"
            lines += body
    return "\n".join(lines) + ("\n" if lines else "")


def units_from_network(case: dict[str, Any]) -> dict[int, tuple[int, str]]:
    """generator uid -> (bus, id) from a network case written by psse2gtopt.

    Generator names are ``g<bus>_<id>`` and bus uids the PSS/E numbers.
    """
    out: dict[int, tuple[int, str]] = {}
    for g in case.get("generator_array", []):
        prefix = f"g{g['bus']}_"
        if g["name"].startswith(prefix):
            out[g["uid"]] = (g["bus"], g["name"][len(prefix) :])
    return out


def main(argv: list[str] | None = None) -> int:
    """``python -m psse2gtopt.dyr SIDE.dyn.json NET.net.json -o OUT.dyr``."""
    parser = argparse.ArgumentParser(
        prog="python -m psse2gtopt.dyr",
        description="write a gtopt-stability side-car back as PSS/E dyr",
    )
    parser.add_argument("sidecar", type=Path)
    parser.add_argument("network", type=Path)
    parser.add_argument("-o", "--output", type=Path, required=True)
    args = parser.parse_args(argv)
    side = json.loads(read_text(args.sidecar))
    net = json.loads(read_text(args.network))
    write_text_atomic(args.output, write_dyr(side, units_from_network(net), net))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
