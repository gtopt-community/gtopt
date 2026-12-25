# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Read a CSV/xlsx feeder in the IEEE European LV Test Feeder layout.

The IEEE PES European Low Voltage Test Feeder (and the reduced 116-bus
model of Khan & Hayes, IEEE DataPort doi:10.21227/0d2n-j565) is
distributed as a directory of tables, not as an OpenDSS script:

================  ====================================================
``LineCodes.csv``  ``Name,nphases,R1,X1,R0,X0,C1,C0,Units``
``Lines.csv``      ``Name,Bus1,Bus2,Phases,Length,Units,LineCode``
``Loads.csv``      ``Name,numPhases,Bus,phases,kV,Model,Connection,kW,PF,
                   Yearly``
``LoadShapes.csv`` ``Name,npts,minterval,File,useactual``
``Source.csv``     ``Voltage=11 kV``, ``pu=1.05``, ``ISC3=3000 A``,
                   ``ISC1=5 A`` (``key=value`` lines)
``Transformer.csv`` ``Name, phases, bus1, bus2, kV_pri, kV_sec, MVA,
                   Conn_pri, Conn_sec, %XHL,% resistance``
``Buscoords.csv``  ``Busname, x, y`` (optional)
load profiles      ``time,mult`` CSV, one per shape, in ``Load Profiles/``
                   or ``Load_Profiles/``
================  ====================================================

Any table may come as ``.xlsx`` instead of ``.csv`` (the reduced model
ships ``Lines.xlsx`` and ``Loads.xlsx``).  Comment rows start with
``#``.

:func:`to_dss` writes the feeder as an OpenDSS script, so the existing
parser (:mod:`opendss2gtopt.dss_parser`) and network reduction are
reused, and the same text runs in OpenDSS for a reference power flow.
Mapping choices (each one is what the IEEE feeder's own ``Master.dss``
does):

* the source is a ``Vsource`` at ``SourceBus`` with ``MVAsc3`` /
  ``MVAsc1`` = ``sqrt(3) kV Isc / 1000`` (OpenDSS's own conversion of
  ``Isc3`` / ``Isc1``);
* the substation transformer's ``% resistance`` is the total winding
  resistance (``%LoadLoss``), ``%XHL`` the leakage reactance;
* a load on bus ``34`` with ``phases = B`` connects to node ``34.2``; a
  bus written ``29.2`` (the reduced model) already names its node;
* ``useactual = TRUE`` shapes hold kW: the load gets ``kW`` = the shape
  peak and the shape is normalised to it, which both OpenDSS and the
  converter read the same way.
"""

from __future__ import annotations

import csv
import math
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from .dss_values import DssValueError

SQRT3 = math.sqrt(3.0)
_PHASE_NODE = {"A": 1, "B": 2, "C": 3}
_PROFILE_DIRS = ("Load Profiles", "Load_Profiles", "LoadProfiles", ".")


@dataclass
class CsvLineCode:
    """Sequence impedances of a line code (per ``units`` length)."""

    name: str
    nphases: int
    r1: float
    x1: float
    r0: float
    x0: float
    c1: float
    c0: float
    units: str


@dataclass
class CsvLine:
    """A line section."""

    name: str
    bus1: str
    bus2: str
    phases: str
    length: float
    units: str
    linecode: str


@dataclass
class CsvLoad:
    """A (normally single-phase) load."""

    name: str
    bus: str
    node: int | None
    nphases: int
    kv: float
    model: int
    conn: str
    kw: float
    pf: float
    shape: str


@dataclass
class CsvTransformer:
    """The two-winding substation transformer."""

    name: str
    phases: int
    bus1: str
    bus2: str
    kv_pri: float
    kv_sec: float
    mva: float
    conn_pri: str
    conn_sec: str
    xhl_pct: float
    r_pct: float


@dataclass
class CsvFeeder:
    """A feeder read from the CSV/xlsx tables."""

    name: str
    source_kv: float
    source_pu: float
    isc3_a: float
    isc1_a: float
    frequency: float
    linecodes: list[CsvLineCode] = field(default_factory=list)
    lines: list[CsvLine] = field(default_factory=list)
    loads: list[CsvLoad] = field(default_factory=list)
    transformers: list[CsvTransformer] = field(default_factory=list)
    #: shape name (lower case) -> multipliers (as read)
    shapes: dict[str, list[float]] = field(default_factory=dict)
    #: shape name (lower case) -> ``useactual``
    shape_actual: dict[str, bool] = field(default_factory=dict)
    #: shape name (lower case) -> minutes per point
    shape_minutes: dict[str, float] = field(default_factory=dict)
    buscoords: dict[str, tuple[float, float]] = field(default_factory=dict)

    @property
    def secondary_kv(self) -> float:
        """Line-to-line kV of the LV side (the first transformer's)."""
        return self.transformers[0].kv_sec if self.transformers else self.source_kv


def is_csv_feeder(path: Path) -> bool:
    """True when *path* is a directory holding a ``Lines`` table."""
    return path.is_dir() and _table_file(path, "Lines") is not None


def _table_file(folder: Path, stem: str) -> Path | None:
    for ext in (".csv", ".xlsx"):
        for p in folder.iterdir():
            if p.is_file() and p.name.lower() == f"{stem.lower()}{ext}":
                return p
    return None


def _cell(v: Any) -> str:
    if v is None:
        return ""
    if isinstance(v, float) and v.is_integer():
        return str(int(v))
    return str(v).strip()


def _rows(path: Path) -> list[list[str]]:
    """The non-empty rows of a CSV or the first xlsx sheet, as text."""
    if path.suffix.lower() == ".xlsx":
        import openpyxl  # noqa: PLC0415  # pylint: disable=import-outside-toplevel

        wb = openpyxl.load_workbook(path, read_only=True, data_only=True)
        try:
            raw = [list(r) for r in wb.worksheets[0].iter_rows(values_only=True)]
        finally:
            wb.close()
        rows = [[_cell(v) for v in r] for r in raw]
    else:
        with path.open(encoding="utf-8-sig", newline="") as fh:
            rows = [[c.strip() for c in r] for r in csv.reader(fh)]
    return [r for r in rows if any(r)]


def _records(path: Path) -> list[dict[str, str]]:
    """Rows after the header (the first non-``#`` row), keyed by header.

    Keys are lower case with blanks and ``%`` removed (``% resistance``
    -> ``resistance``).
    """
    rows = [r for r in _rows(path) if not r[0].startswith("#")]
    if not rows:
        return []
    head = [h.replace("%", "").replace(" ", "").lower() for h in rows[0]]
    return [
        {h: (r[i] if i < len(r) else "") for i, h in enumerate(head) if h}
        for r in rows[1:]
    ]


def _num(rec: dict[str, str], key: str, default: float | None = None) -> float:
    raw = rec.get(key, "")
    if raw == "":
        if default is None:
            raise DssValueError(f"missing value '{key}' in {rec}")
        return default
    try:
        return float(raw)
    except ValueError as exc:
        raise DssValueError(f"bad number '{raw}' for '{key}'") from exc


def _source(path: Path | None) -> dict[str, float]:
    """``Source.csv``: ``key=value [unit]`` lines -> lower-case floats."""
    out: dict[str, float] = {}
    if path is None:
        return out
    for row in _rows(path):
        for cell in row:
            key, sep, val = cell.partition("=")
            if not sep:
                continue
            words = val.split()
            if words:
                try:
                    out[key.strip().lower()] = float(words[0])
                except ValueError:
                    continue
    return out


def _bus_node(raw: str, phases: str) -> tuple[str, int | None]:
    """Bus name and node of a load: ``29.2`` or bus ``34`` + phase ``B``."""
    bus, _, node_txt = raw.partition(".")
    letter = phases.strip().upper()[:1]
    node = _PHASE_NODE.get(letter)
    if node_txt:
        try:
            explicit = int(node_txt)
        except ValueError as exc:
            raise DssValueError(f"bad load bus '{raw}'") from exc
        if node is not None and explicit != node:
            raise DssValueError(f"load bus '{raw}' contradicts phase '{phases}'")
        node = explicit
    return bus.strip(), node


def _read_shape(folder: Path, file_name: str) -> list[float]:
    for sub in _PROFILE_DIRS:
        p = folder / sub / file_name
        if p.is_file():
            recs = _records(p)
            if recs and "mult" in recs[0]:
                return [float(r["mult"]) for r in recs if r.get("mult", "") != ""]
            return [float(r[-1]) for r in _rows(p) if _is_number(r[-1])]
    raise FileNotFoundError(f"load profile '{file_name}' not found under {folder}")


def _is_number(text: str) -> bool:
    try:
        float(text)
    except ValueError:
        return False
    return True


def read_csv_feeder(
    folder: Path, *, name: str | None = None, frequency: float = 50.0
) -> CsvFeeder:
    """Read the feeder tables of *folder* (see the module docstring)."""
    folder = Path(folder)
    lines_file = _table_file(folder, "Lines") if folder.is_dir() else None
    if lines_file is None:
        raise FileNotFoundError(f"{folder}: no Lines.csv / Lines.xlsx")
    src = _source(_table_file(folder, "Source"))
    feeder = CsvFeeder(
        name=name or folder.name.lower().replace(" ", "_"),
        source_kv=src.get("voltage", 11.0),
        source_pu=src.get("pu", 1.0),
        isc3_a=src.get("isc3", 3000.0),
        isc1_a=src.get("isc1", src.get("isc3", 3000.0)),
        frequency=frequency,
    )
    lc_file = _table_file(folder, "LineCodes")
    for r in _records(lc_file) if lc_file else []:
        feeder.linecodes.append(
            CsvLineCode(
                name=r["name"],
                nphases=int(_num(r, "nphases", 3.0)),
                r1=_num(r, "r1"),
                x1=_num(r, "x1"),
                r0=_num(r, "r0", _num(r, "r1")),
                x0=_num(r, "x0", _num(r, "x1")),
                c1=_num(r, "c1", 0.0),
                c0=_num(r, "c0", 0.0),
                units=r.get("units", "") or "km",
            )
        )
    for r in _records(lines_file):
        feeder.lines.append(
            CsvLine(
                name=r["name"],
                bus1=r["bus1"],
                bus2=r["bus2"],
                phases=r.get("phases", "ABC") or "ABC",
                length=_num(r, "length"),
                units=r.get("units", "") or "m",
                linecode=r["linecode"],
            )
        )
    xf_file = _table_file(folder, "Transformer")
    for r in _records(xf_file) if xf_file else []:
        feeder.transformers.append(
            CsvTransformer(
                name=r["name"],
                phases=int(_num(r, "phases", 3.0)),
                bus1=r["bus1"],
                bus2=r["bus2"],
                kv_pri=_num(r, "kv_pri"),
                kv_sec=_num(r, "kv_sec"),
                mva=_num(r, "mva"),
                conn_pri=r.get("conn_pri", "delta") or "delta",
                conn_sec=r.get("conn_sec", "wye") or "wye",
                xhl_pct=_num(r, "xhl"),
                r_pct=_num(r, "resistance", 0.0),
            )
        )
    shapes_file = _table_file(folder, "LoadShapes")
    for r in _records(shapes_file) if shapes_file else []:
        key = r["name"].lower()
        feeder.shapes[key] = _read_shape(folder, r["file"])
        feeder.shape_actual[key] = r.get("useactual", "").lower() in ("true", "yes")
        feeder.shape_minutes[key] = _num(r, "minterval", 60.0)
    loads_file = _table_file(folder, "Loads")
    for r in _records(loads_file) if loads_file else []:
        bus, node = _bus_node(r["bus"], r.get("phases", ""))
        feeder.loads.append(
            CsvLoad(
                name=r["name"],
                bus=bus,
                node=node,
                nphases=int(_num(r, "numphases", 1.0)),
                kv=_num(r, "kv", 0.23),
                model=int(_num(r, "model", 1.0)),
                conn=r.get("connection", "wye") or "wye",
                kw=_num(r, "kw", 1.0),
                pf=_num(r, "pf", 1.0),
                shape=(r.get("yearly", "") or r.get("daily", "")).lower(),
            )
        )
    coords = _table_file(folder, "Buscoords")
    for r in _records(coords) if coords else []:
        if r.get("busname"):
            feeder.buscoords[r["busname"]] = (_num(r, "x"), _num(r, "y"))
    _check(feeder)
    return feeder


def _check(feeder: CsvFeeder) -> None:
    codes = {c.name.lower() for c in feeder.linecodes}
    for ln in feeder.lines:
        if ln.linecode.lower() not in codes:
            raise DssValueError(f"line {ln.name}: unknown linecode '{ln.linecode}'")
    for ld in feeder.loads:
        if ld.shape and ld.shape not in feeder.shapes:
            raise DssValueError(f"load {ld.name}: unknown load shape '{ld.shape}'")


def load_kw(feeder: CsvFeeder, load: CsvLoad) -> tuple[float, list[float] | None]:
    """The load's ``kW`` and normalised shape (``useactual`` folded in)."""
    mult = feeder.shapes.get(load.shape) if load.shape else None
    if mult is None:
        return load.kw, None
    if feeder.shape_actual.get(load.shape, False):
        peak = max((abs(m) for m in mult), default=0.0)
        if peak <= 0.0:
            return 0.0, [0.0] * len(mult)
        return peak, [m / peak for m in mult]
    return load.kw, list(mult)


def _fmt(v: float) -> str:
    return f"{v:.10g}"


def to_dss(feeder: CsvFeeder, *, shapes: bool = True) -> str:
    """The feeder as an OpenDSS script (see the module docstring).

    *shapes* False drops the load shapes (a snapshot at ``kW``).
    """
    kv = feeder.source_kv
    mvasc3 = SQRT3 * kv * feeder.isc3_a / 1000.0
    mvasc1 = SQRT3 * kv * feeder.isc1_a / 1000.0
    out = [
        f"! {feeder.name}: written by opendss2gtopt.csv_feeder",
        "Clear",
        f"Set DefaultBaseFrequency={_fmt(feeder.frequency)}",
        f"New Circuit.{feeder.name} bus1=SourceBus basekv={_fmt(kv)}"
        f" pu={_fmt(feeder.source_pu)} phases=3"
        f" MVAsc3={_fmt(mvasc3)} MVAsc1={_fmt(mvasc1)}",
    ]
    for c in feeder.linecodes:
        out.append(
            f"New LineCode.{c.name} nphases={c.nphases} r1={_fmt(c.r1)}"
            f" x1={_fmt(c.x1)} r0={_fmt(c.r0)} x0={_fmt(c.x0)}"
            f" c1={_fmt(c.c1)} c0={_fmt(c.c0)} units={c.units}"
        )
    for t in feeder.transformers:
        kva = t.mva * 1000.0
        out.append(
            f"New Transformer.{t.name} phases={t.phases} windings=2"
            f" buses=[{t.bus1} {t.bus2}] conns=[{t.conn_pri} {t.conn_sec}]"
            f" kVs=[{_fmt(t.kv_pri)} {_fmt(t.kv_sec)}]"
            f" kVAs=[{_fmt(kva)} {_fmt(kva)}] XHL={_fmt(t.xhl_pct)}"
            f" %LoadLoss={_fmt(t.r_pct)}"
        )
    for ln in feeder.lines:
        nodes = ".".join(str(_PHASE_NODE[p]) for p in ln.phases.upper() if p in "ABC")
        n = len(nodes.split("."))
        out.append(
            f"New Line.{ln.name} bus1={ln.bus1}.{nodes} bus2={ln.bus2}.{nodes}"
            f" phases={n} length={_fmt(ln.length)} units={ln.units}"
            f" linecode={ln.linecode}"
        )
    used = {ld.shape for ld in feeder.loads if ld.shape} if shapes else set()
    norm: dict[str, tuple[list[float], float]] = {}
    for ld in feeder.loads:
        kw, mult = load_kw(feeder, ld)
        shape_prop = ""
        if ld.shape in used and mult is not None:
            sname = f"{ld.shape}_{ld.name}".lower()
            norm[sname] = (mult, feeder.shape_minutes.get(ld.shape, 60.0))
            shape_prop = f" yearly={sname}"
        bus = ld.bus if ld.node is None else f"{ld.bus}.{ld.node}"
        out.append(
            f"New Load.{ld.name} phases={ld.nphases} bus1={bus} kV={_fmt(ld.kv)}"
            f" kW={_fmt(kw if shapes else ld.kw)} PF={_fmt(ld.pf)}"
            f" model={ld.model} conn={ld.conn}{shape_prop}"
        )
    for sname, (mult, minutes) in norm.items():
        vals = " ".join(_fmt(m) for m in mult)
        out.append(
            f"New LoadShape.{sname} npts={len(mult)} minterval={_fmt(minutes)}"
            f" mult=[{vals}]"
        )
    out.append(f"Set voltagebases=[{_fmt(kv)} {_fmt(feeder.secondary_kv)}]")
    out.append("Calcvoltagebases")
    return "\n".join(out) + "\n"
