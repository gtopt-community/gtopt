# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Full AC reader of PSS/E RAW files, revisions 30 to 35.

:mod:`psse2gtopt.raw_parser` reads what the DC planning needs (rev 32 /
33 / 36; it takes the other revisions from this reader).  The stability
network case needs the whole AC model: the solved bus voltages, ZIP
loads, fixed and switched shunts, generator Q and source impedance,
branch end shunts, and transformer ratios, shifts, impedance /
magnetising codes and 3-winding data.  This reader keeps those fields
for revisions 30-35:

* rev 30 has no fixed shunt section (the bus record carries ``GL, BL``
  after ``IDE``, and ``OWNER`` last) and puts the switched shunts after
  the VSC DC lines; rev 30 / 31 switched shunts have no ``ADJM, STAT``
  (MATPOWER ``psse_parse.m``, PowerFlowData.jl ``Buses30``);
* rev 34 / 35 add a system-wide data block before the buses, a system
  switching device section after the branches, ``NREG`` in the
  generator record, a branch ``NAME`` and 12 ratings, and ``@!``
  column-header comment lines (v35);
* sections are located by the ``0 / END OF X DATA, BEGIN Y DATA``
  comments when present, else by the fixed order of the revision;
  transformer records (4 / 5 lines) are read record by record, so a
  line starting with ``0`` inside a record is never a terminator.

Field layouts follow the PSS/E Program Operation Manual (POM) of each
revision, "Power Flow Raw Data File Contents".
"""

from __future__ import annotations

import re
from dataclasses import dataclass, field
from pathlib import Path

from gtopt_shared.compressed_open import find_compressed_path, read_text

#: Section order without (rev 31 to 33) and with (rev 34 / 35) the
#: system-wide block and the system switching devices.
_ORDER_33 = (
    "bus",
    "load",
    "fixed shunt",
    "generator",
    "branch",
    "transformer",
    "area",
    "two-terminal dc",
    "vsc dc line",
    "impedance correction",
    "multi-terminal dc",
    "multi-section line",
    "zone",
    "inter-area transfer",
    "owner",
    "facts device",
    "switched shunt",
    "gne",
    "induction machine",
    "substation",
)
_ORDER_34 = (
    ("system-wide",) + _ORDER_33[:5] + ("system switching device",) + _ORDER_33[5:]
)
#: rev 30: no fixed shunt section, switched shunts after the VSC lines
_ORDER_30 = (
    "bus",
    "load",
    "generator",
    "branch",
    "transformer",
    "area",
    "two-terminal dc",
    "vsc dc line",
    "switched shunt",
    "impedance correction",
    "multi-terminal dc",
    "multi-section line",
    "zone",
    "inter-area transfer",
    "owner",
    "facts device",
)
#: Oldest revision with the record layouts above (rev 27 and older keep
#: the transformers in the branch section).
MIN_REV = 30


def _order(rev: int) -> tuple[str, ...]:
    if rev >= 34:
        return _ORDER_34
    return _ORDER_33 if rev >= 31 else _ORDER_30


_BEGIN = re.compile(r"BEGIN\s+(.+?)\s+DATA", re.IGNORECASE)


@dataclass
class AcBus:
    """BUS: number, name, base kV, type, area, zone, solved voltage."""

    number: int
    name: str
    base_kv: float
    ide: int
    area: int = 1
    zone: int = 1
    vm: float = 1.0
    va: float = 0.0  # degrees
    gl: float = 0.0  # rev 30 bus shunt, MW / MVAr at 1 p.u.
    bl: float = 0.0


@dataclass
class AcLoad:
    """LOAD: ZIP parts, MW / MVAr at 1 p.u. (PSS/E signs)."""

    bus: int
    ident: str
    status: int
    pl: float = 0.0
    ql: float = 0.0
    ip: float = 0.0
    iq: float = 0.0
    yp: float = 0.0
    yq: float = 0.0  # negative = inductive (PSS/E)

    def pq(self, vm: float) -> tuple[float, float]:
        """Consumed P, Q [MW, MVAr] at ``vm`` [p.u.] (Q > 0 inductive)."""
        return (
            self.pl + self.ip * vm + self.yp * vm * vm,
            self.ql + self.iq * vm - self.yq * vm * vm,
        )


@dataclass
class AcShunt:
    """FIXED SHUNT (and a switched shunt at BINIT): MW / MVAr at 1 p.u."""

    bus: int
    ident: str
    status: int
    gl: float = 0.0
    bl: float = 0.0  # capacitive > 0
    switched: bool = False


@dataclass
class AcGen:
    """GENERATOR: dispatch, set-point, machine base, source impedance."""

    bus: int
    ident: str
    pg: float
    qg: float
    qt: float
    qb: float
    vs: float
    ireg: int
    mbase: float
    zr: float
    zx: float
    status: int
    pt: float
    pb: float
    rt: float = 0.0  # step-up transformer, p.u. on MBASE
    xt: float = 0.0


@dataclass
class AcBranch:
    """BRANCH (or a v34+ system switching device): pi section, p.u."""

    i: int
    j: int
    ckt: str
    r: float
    x: float
    b: float
    status: int
    gi: float = 0.0
    bi: float = 0.0
    gj: float = 0.0
    bj: float = 0.0
    rate_a: float = 0.0
    name: str = ""
    switch: bool = False
    rate_b: float = 0.0
    rate_c: float = 0.0


@dataclass
class AcWinding:
    """One winding: ratio (``CW`` units), nominal kV, angle [deg], rating."""

    windv: float
    nomv: float = 0.0
    ang: float = 0.0
    rate_a: float = 0.0
    rate_b: float = 0.0
    rate_c: float = 0.0


@dataclass
class AcTransformer:
    """TRANSFORMER, 2 or 3 windings, as written (codes not yet applied)."""

    i: int
    j: int
    k: int
    ckt: str
    cw: int
    cz: int
    cm: int
    mag1: float
    mag2: float
    status: int
    name: str
    r12: float
    x12: float
    sb12: float
    windings: list[AcWinding]
    r23: float = 0.0
    x23: float = 0.0
    sb23: float = 0.0
    r31: float = 0.0
    x31: float = 0.0
    sb31: float = 0.0
    vmstar: float = 1.0
    anstar: float = 0.0


@dataclass
class AcCase:
    """A PSS/E power-flow case with the AC data."""

    sbase: float = 100.0
    rev: int = 33
    base_freq: float = 60.0
    title: tuple[str, str] = ("", "")
    buses: list[AcBus] = field(default_factory=list)
    loads: list[AcLoad] = field(default_factory=list)
    shunts: list[AcShunt] = field(default_factory=list)
    gens: list[AcGen] = field(default_factory=list)
    branches: list[AcBranch] = field(default_factory=list)
    transformers: list[AcTransformer] = field(default_factory=list)
    #: record lines of sections the AC model does not represent
    #: (HVDC, FACTS, GNE, induction machines), by section
    unmodeled: dict[str, int] = field(default_factory=dict)


#: Sections with equipment that injects power but is not converted.
UNMODELED_SECTIONS = (
    "two-terminal dc",
    "vsc dc line",
    "multi-terminal dc",
    "facts device",
    "gne",
    "induction machine",
)


# -- tokens ------------------------------------------------------------------


def _cut(line: str) -> tuple[str, list[int], list[int]]:
    """The line before a ``/`` comment; comma and blank positions outside quotes."""
    quote = ""
    commas: list[int] = []
    blanks: list[int] = []
    for k, ch in enumerate(line):
        if quote:
            if ch == quote:
                quote = ""
        elif ch in "'\"":
            quote = ch
        elif ch == "/":
            return line[:k], commas, blanks
        elif ch == ",":
            commas.append(k)
        elif ch in " \t\r\n":
            blanks.append(k)
    return line, commas, blanks


def _split_at(text: str, cuts: list[int]) -> list[str]:
    out, start = [], 0
    for k in cuts:
        out.append(text[start:k])
        start = k + 1
    out.append(text[start:])
    return out


def tokens(line: str) -> list[str]:
    """Fields of a RAW / dyr record line.

    A ``/`` outside quotes starts a comment.  A line with a comma (outside
    quotes) is comma separated and keeps empty fields (``''``: the PSS/E
    default); otherwise blanks separate the fields.  Quoted strings stay
    one token, quotes kept.
    """
    text, commas, blanks = _cut(line)
    if commas:
        return [t.strip() for t in _split_at(text, commas)]
    return [t for t in _split_at(text, blanks) if t.strip()]


def unquote(token: str) -> str:
    """A name field without its quotes and padding."""
    return token.strip().strip("'\"").strip()


def _f(row: list[str], k: int, default: float = 0.0) -> float:
    if k >= len(row):
        return default
    text = unquote(row[k])
    if not text:
        return default
    try:
        return float(text)
    except ValueError:
        return default


def _i(row: list[str], k: int, default: int = 0) -> int:
    return int(_f(row, k, float(default)))


def _s(row: list[str], k: int, default: str = "") -> str:
    return unquote(row[k]) if k < len(row) else default


# -- sections ----------------------------------------------------------------


def _is_end(line: str) -> bool:
    row = tokens(line)
    return bool(row) and row[0] == "0"


def _next_section(line: str, order: tuple[str, ...], current: str) -> str:
    match = _BEGIN.search(line)
    if match is not None:
        return match.group(1).strip().lower()
    k = order.index(current) if current in order else len(order) - 1
    return order[k + 1] if k + 1 < len(order) else "end"


def _header(line: str) -> list[str]:
    """Column names of a ``@!`` header line (``'N A M E'`` -> ``NAME``)."""
    return [
        unquote(t).upper().replace(" ", "")
        for t in tokens(line.lstrip()[2:].replace("/", " "))
    ]


@dataclass
class Sections:
    """Record lines and ``@!`` column headers per section."""

    lines: dict[str, list[str]] = field(default_factory=dict)
    headers: dict[str, list[list[str]]] = field(default_factory=dict)


def split_sections(lines: list[str], rev: int) -> Sections:
    """Record lines per section (transformers kept multi-line)."""
    order = _order(rev)
    out = Sections()
    current = order[0]
    pos = 0
    while pos < len(lines):
        line = lines[pos]
        stripped = line.strip()
        if stripped.startswith("@!"):
            out.headers.setdefault(current, []).append(_header(stripped))
            pos += 1
            continue
        if stripped.upper() == "Q":
            break
        if current == "transformer" and not _is_end(line):
            width = 5 if _i(tokens(line), 2) != 0 else 4
            block = [ln for ln in lines[pos:] if not ln.strip().startswith("@!")]
            out.lines.setdefault(current, []).extend(block[:width])
            # skip the record's lines (and any header lines among them)
            taken = 0
            while pos < len(lines) and taken < width:
                if not lines[pos].strip().startswith("@!"):
                    taken += 1
                pos += 1
            continue
        if _is_end(line):
            current = _next_section(line, order, current)
            if current == "end":
                break
        elif stripped:
            out.lines.setdefault(current, []).append(line)
        pos += 1
    return out


class Cols:
    """Field positions of a section: from its ``@!`` header, else defaults."""

    def __init__(self, header: list[str] | None, defaults: dict[str, int]) -> None:
        self._pos = dict(defaults)
        if header:
            for k, name in enumerate(header):
                self._pos.setdefault(name, k)
                if name in defaults:
                    self._pos[name] = k

    def k(self, *names: str) -> int:
        """Position of the first known name (-1: absent)."""
        for name in names:
            if name in self._pos:
                return self._pos[name]
        return -1

    def f(self, row: list[str], *names: str, default: float = 0.0) -> float:
        """Real field by name."""
        k = self.k(*names)
        return _f(row, k, default) if k >= 0 else default

    def i(self, row: list[str], *names: str, default: int = 0) -> int:
        """Integer field by name."""
        return int(self.f(row, *names, default=float(default)))

    def s(self, row: list[str], *names: str, default: str = "") -> str:
        """Text field by name."""
        k = self.k(*names)
        return _s(row, k, default) if k >= 0 else default


def _first(headers: dict[str, list[list[str]]], name: str) -> list[str] | None:
    found = headers.get(name)
    return found[0] if found else None


def _positions(text: str) -> dict[str, int]:
    return {name: k for k, name in enumerate(text.split())}


#: Default (rev 33) positions; rev 34 / 35 files carry ``@!`` headers.
_BUS30 = _positions("I NAME BASKV IDE GL BL AREA ZONE VM VA OWNER")
_BUS = _positions("I NAME BASKV IDE AREA ZONE OWNER VM VA")
_LOAD = _positions("I ID STAT AREA ZONE PL QL IP IQ YP YQ")
_FSH = _positions("I ID STATUS GL BL")
_GEN33 = _positions("I ID PG QG QT QB VS IREG MBASE ZR ZX RT XT GTAP STAT RMPCT PT PB")
_GEN35 = _positions(
    "I ID PG QG QT QB VS IREG NREG MBASE ZR ZX RT XT GTAP STAT RMPCT PT PB"
)
_BR33 = _positions("I J CKT R X B RATEA RATEB RATEC GI BI GJ BJ ST")
_BR34 = _positions(
    "I J CKT R X B NAME RATE1 RATE2 RATE3 RATE4 RATE5 RATE6 RATE7 RATE8 "
    "RATE9 RATE10 RATE11 RATE12 GI BI GJ BJ STAT"
)
_SWD = _positions(
    "I J CKT X RATE1 RATE2 RATE3 RATE4 RATE5 RATE6 RATE7 RATE8 RATE9 "
    "RATE10 RATE11 RATE12 STAT NSTAT MET STYPE NAME"
)
_TR1 = _positions("I J K CKT CW CZ CM MAG1 MAG2 NMETR NAME STAT")


def _buses(rows: list[list[str]], c: Cols) -> list[AcBus]:
    return [
        AcBus(
            number=c.i(r, "I"),
            name=c.s(r, "NAME"),
            base_kv=c.f(r, "BASKV"),
            ide=c.i(r, "IDE", default=1),
            area=c.i(r, "AREA", default=1),
            zone=c.i(r, "ZONE", default=1),
            vm=c.f(r, "VM", default=1.0),
            va=c.f(r, "VA"),
            gl=c.f(r, "GL"),
            bl=c.f(r, "BL"),
        )
        for r in rows
        if len(r) >= 4
    ]


def _loads(rows: list[list[str]], c: Cols) -> list[AcLoad]:
    return [
        AcLoad(
            bus=c.i(r, "I"),
            ident=c.s(r, "ID", default="1"),
            status=c.i(r, "STAT", "STATUS", default=1),
            pl=c.f(r, "PL"),
            ql=c.f(r, "QL"),
            ip=c.f(r, "IP"),
            iq=c.f(r, "IQ"),
            yp=c.f(r, "YP"),
            yq=c.f(r, "YQ"),
        )
        for r in rows
        if len(r) >= 7
    ]


def _fixed_shunts(rows: list[list[str]], c: Cols) -> list[AcShunt]:
    return [
        AcShunt(
            c.i(r, "I"),
            c.s(r, "ID", default="1"),
            c.i(r, "STATUS", "STAT", default=1),
            c.f(r, "GL"),
            c.f(r, "BL"),
        )
        for r in rows
        if len(r) >= 5
    ]


def _bus_shunts(buses: list[AcBus]) -> list[AcShunt]:
    """The ``GL, BL`` of the rev 30 bus records as fixed shunts."""
    return [AcShunt(b.number, "bus", 1, b.gl, b.bl) for b in buses if b.gl or b.bl]


def _switched_shunts(
    rows: list[list[str]], header: list[str] | None, rev: int
) -> list[AcShunt]:
    """BINIT [MVAr at 1 p.u.] (from the header, else after ``'RMIDNT'``).

    rev 32 / 33: ``I, MODSW, ADJM, STAT, ..., 'RMIDNT', BINIT, N1, B1,
    ...``; rev 30 / 31 have no ``ADJM, STAT`` (always in service);
    rev 34 appends ``NREG``, rev 35 inserts ``'ID'`` after ``I``.
    """
    c = Cols(header, {})
    out: list[AcShunt] = []
    for r in rows:
        quoted = [k for k, t in enumerate(r) if t[:1] in "'\""]
        has_id = bool(quoted) and quoted[0] == 1
        if header:
            stat = c.i(r, "STAT", "ST", default=1)
            binit = c.f(r, "BINIT")
        else:
            stat = _i(r, 4 if has_id else 3, 1) if rev >= 32 else 1
            binit = _f(r, quoted[-1] + 1 if quoted else 9 if rev >= 32 else 7)
        out.append(
            AcShunt(
                bus=_i(r, 0),
                ident=_s(r, 1) if has_id else "sw",
                status=stat,
                bl=binit,
                switched=True,
            )
        )
    return out


def _gens(rows: list[list[str]], c: Cols) -> list[AcGen]:
    return [
        AcGen(
            bus=c.i(r, "I"),
            ident=c.s(r, "ID", default="1"),
            pg=c.f(r, "PG"),
            qg=c.f(r, "QG"),
            qt=c.f(r, "QT"),
            qb=c.f(r, "QB"),
            vs=c.f(r, "VS", default=1.0),
            ireg=c.i(r, "IREG"),
            mbase=c.f(r, "MBASE"),
            zr=c.f(r, "ZR"),
            zx=c.f(r, "ZX", default=1.0),
            status=c.i(r, "STAT", default=1),
            pt=c.f(r, "PT"),
            rt=c.f(r, "RT"),
            xt=c.f(r, "XT"),
            pb=c.f(r, "PB"),
        )
        for r in rows
        if len(r) >= 15
    ]


def _branches(rows: list[list[str]], c: Cols) -> list[AcBranch]:
    """BRANCH records; a negative ``J`` only marks the metered end."""
    return [
        AcBranch(
            i=c.i(r, "I"),
            j=abs(c.i(r, "J")),
            ckt=c.s(r, "CKT", default="1"),
            r=c.f(r, "R"),
            x=c.f(r, "X"),
            b=c.f(r, "B"),
            gi=c.f(r, "GI"),
            bi=c.f(r, "BI"),
            gj=c.f(r, "GJ"),
            bj=c.f(r, "BJ"),
            status=c.i(r, "STAT", "ST", default=1),
            rate_a=c.f(r, "RATE1", "RATEA"),
            name=c.s(r, "NAME"),
            rate_b=c.f(r, "RATE2", "RATEB"),
            rate_c=c.f(r, "RATE3", "RATEC"),
        )
        for r in rows
    ]


def _switching_devices(rows: list[list[str]], c: Cols) -> list[AcBranch]:
    """rev 34+: ``I, J, CKT, X, RATE1..RATE12, STAT, NSTAT, ...``."""
    return [
        AcBranch(
            i=c.i(r, "I"),
            j=c.i(r, "J"),
            ckt=c.s(r, "CKT", default="1"),
            r=0.0,
            x=c.f(r, "X"),
            b=0.0,
            status=c.i(r, "STAT", default=1),
            rate_a=c.f(r, "RATE1"),
            name=c.s(r, "NAME"),
            switch=True,
        )
        for r in rows
    ]


def _winding(row: list[str]) -> AcWinding:
    return AcWinding(
        _f(row, 0, 1.0), _f(row, 1), _f(row, 2), _f(row, 3), _f(row, 4), _f(row, 5)
    )


def _transformers(lines: list[str], header: list[str] | None) -> list[AcTransformer]:
    c = Cols(header, _TR1)
    out: list[AcTransformer] = []
    pos = 0
    while pos < len(lines):
        r1 = tokens(lines[pos])
        three = _i(r1, 2) != 0
        width = 5 if three else 4
        rows = [tokens(ln) for ln in lines[pos : pos + width]]
        pos += width
        if len(rows) < width:
            break
        r2 = rows[1]
        tr = AcTransformer(
            i=_i(r1, 0),
            j=_i(r1, 1),
            k=_i(r1, 2),
            ckt=_s(r1, 3, "1"),
            cw=c.i(r1, "CW", default=1),
            cz=c.i(r1, "CZ", default=1),
            cm=c.i(r1, "CM", default=1),
            mag1=c.f(r1, "MAG1"),
            mag2=c.f(r1, "MAG2"),
            status=c.i(r1, "STAT", default=1),
            name=c.s(r1, "NAME"),
            r12=_f(r2, 0),
            x12=_f(r2, 1),
            sb12=_f(r2, 2),
            windings=[_winding(rows[2]), _winding(rows[3])],
        )
        if three:
            tr.r23, tr.x23, tr.sb23 = _f(r2, 3), _f(r2, 4), _f(r2, 5)
            tr.r31, tr.x31, tr.sb31 = _f(r2, 6), _f(r2, 7), _f(r2, 8)
            tr.vmstar, tr.anstar = _f(r2, 9, 1.0), _f(r2, 10)
            tr.windings.append(_winding(rows[4]))
        out.append(tr)
    return out


def _case_id(line: str) -> tuple[float, int, float]:
    row = tokens(line)
    sbase = _f(row, 1, 100.0) or 100.0
    rev = _i(row, 2, 33) or 33
    freq = _f(row, 5, 60.0) or 60.0
    return sbase, rev, freq


def parse_ac_raw_text(text: str) -> AcCase:
    """Parse the text of a RAW file (revisions 30-35)."""
    lines = text.splitlines()
    while lines and lines[0].lstrip().startswith("@!"):
        lines = lines[1:]
    if len(lines) < 3:
        raise ValueError("not a PSS/E RAW file (fewer than 3 lines)")
    sbase, rev, freq = _case_id(lines[0])
    if rev < MIN_REV:
        raise ValueError(
            f"PSS/E RAW revision {rev} is older than the supported range "
            f"({MIN_REV} and later): its record layouts differ. Export the "
            "case as PSS/E v33 RAW."
        )
    case = AcCase(
        sbase=sbase,
        rev=rev,
        base_freq=freq,
        title=(lines[1].strip(), lines[2].strip()),
    )
    sec = split_sections(lines[3:], rev)

    def rows(name: str) -> list[list[str]]:
        return [tokens(ln) for ln in sec.lines.get(name, [])]

    def cols(name: str, defaults: dict[str, int]) -> Cols:
        return Cols(_first(sec.headers, name), defaults)

    gen_defaults = _GEN35 if rev >= 35 else _GEN33  # rev 34: NREG at the end
    case.buses = _buses(rows("bus"), cols("bus", _BUS if rev >= 31 else _BUS30))
    case.loads = _loads(rows("load"), cols("load", _LOAD))
    case.shunts = (
        _bus_shunts(case.buses)
        + _fixed_shunts(rows("fixed shunt"), cols("fixed shunt", _FSH))
        + _switched_shunts(
            rows("switched shunt"), _first(sec.headers, "switched shunt"), rev
        )
    )
    case.gens = _gens(rows("generator"), cols("generator", gen_defaults))
    case.branches = _branches(
        rows("branch"), cols("branch", _BR34 if rev >= 34 else _BR33)
    ) + _switching_devices(
        rows("system switching device"), cols("system switching device", _SWD)
    )
    case.transformers = _transformers(
        sec.lines.get("transformer", []), _first(sec.headers, "transformer")
    )
    case.unmodeled = {
        name: len(sec.lines[name]) for name in UNMODELED_SECTIONS if sec.lines.get(name)
    }
    return case


def parse_ac_raw(path: str | Path) -> AcCase:
    """Parse a RAW file (compressed copies are read transparently)."""
    path = Path(path)
    if find_compressed_path(path) is None:
        raise FileNotFoundError(f"PSS/E RAW file not found: {path}")
    return parse_ac_raw_text(read_text(path, encoding="latin-1", errors="replace"))
