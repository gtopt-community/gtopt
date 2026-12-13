# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Static network model extracted from a PowerFactory DGS file.

Maps the PowerFactory element classes onto a small bus-branch model
(:class:`Network`) that :mod:`pf2gtopt.gtopt_writer` turns into gtopt
JSON.  Every impedance is kept in physical units: series ``R`` / ``X``
in ohm at the branch's ``kv`` (gtopt's per unit is ``X / V²``), line
charging as MVAr at that voltage.

Element classes and their parameters (PowerFactory attribute names):

* ``ElmTerm``: ``uknom`` [kV], ``outserv``, ``systype`` (1 = DC),
  ``cpZone`` / ``cpArea``, ``GPSlat`` / ``GPSlon``, ``vmin`` / ``vmax``.
* ``ElmLne`` + ``TypLne``: ``dline`` [km], ``nlnum`` parallel systems,
  ``fline`` derating; ``rline`` / ``xline`` [ohm/km], ``bline``
  [uS/km] or ``cline`` [uF/km], ``sline`` [kA].  Tower types
  (``TypTow``) and tower couplings (``ElmTow``) use the positive
  sequence matrices PowerFactory exports (``R_c1`` / ``X_c1`` /
  ``B_c1``); route sections (``ElmLnesec``) are summed; calculated
  totals ``c:R1`` / ``c:X1`` / ``c:B1`` win when exported.
* ``ElmTr2`` + ``TypTr2``: ``strn`` [MVA], ``utrn_h`` / ``utrn_l`` [kV],
  ``uktr`` [%], ``pcutr`` [kW] (or ``uktrr`` [%]), taps (``tap_side``,
  ``dutap`` [%], ``phitr`` [deg], ``nntap0``; ``nntap`` on the element),
  ``ntnum`` parallel units, ``nt2ag`` vector group (x 30 deg).
* ``ElmTr3`` + ``TypTr3``: star equivalent with a synthetic star bus.
* ``ElmZpu`` (``r_pu`` / ``x_pu`` on ``Sn``), ``ElmSind`` (``uk``,
  ``Pcu``, ``Sn``, ``ucn``), ``ElmScap`` (``xcap`` [ohm], ``Curn`` [kA]).
* ``ElmSym`` + ``TypSym``, ``ElmGenstat``, ``ElmPvsys``, ``ElmXnet``,
  ``ElmAsm``, ``ElmSvs``: units.
* ``ElmLod`` / ``ElmLodlv`` / ``ElmLodmv``: loads; ``ElmShnt``: fixed
  shunt MVAr lumped into the bus (filters as series R-L-C, see
  :func:`shunt_q_step`).

Attribute meanings follow the PowerFactory technical references; the
element / attribute mapping was cross-checked against pandapower's
PowerFactory importer (BSD-3-Clause,
``pandapower/converter/powerfactory/pp_import_functions.py``) and
VeraGrid's DGS importer (MPL-2.0).  No code is copied from either.
"""

from __future__ import annotations

import cmath
import csv
import io
import logging
import math
import unicodedata
from collections import Counter, defaultdict
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from gtopt_shared.compressed_open import read_text

from .carson import Conductor, Wire, circuit_params
from .dgs_reader import DgsFile, DgsObject
from .topology import Topology, build_topology, islands

logger = logging.getLogger(__name__)

#: Load classes converted to gtopt demands.
LOAD_CLASSES = ("ElmLod", "ElmLodlv", "ElmLodmv")
#: HVDC / power-electronics classes reported as not converted.
HVDC_CLASSES = (
    "ElmVsc",
    "ElmVscmono",
    "ElmRec",
    "ElmRecmono",
    "ElmHvdc",
    "ElmDcdc",
    "ElmDcbi",
)
#: Containers and bookkeeping classes (no electrical model of their own).
CONTAINER_CLASSES = (
    "General",
    "ElmNet",
    "ElmSubstat",
    "ElmSite",
    "ElmBranch",
    "ElmZone",
    "ElmArea",
    "ElmFeeder",
    "ElmBoundary",
    "ElmComp",
    "ElmTow",
    "IntFolder",
    "IntRef",
    "IntTemplate",
    "IntMat",
    "IntQlim",
    "ChaRef",
    "ChaVec",
    "Matrix",
    "StaCubic",
    "StaSwitch",
    "StaVt",
    "StaCt",
    "StaVmea",
    "StaImea",
    "StaPqmea",
    "ElmStactrl",
    "ElmCoup",
)
#: Prefixes of graphics / dynamic-block classes ignored by the static model.
IGNORED_PREFIXES = ("IntGrf", "Blk", "Typ")
#: Classes handled by the dynamic side-car, not by the static model.
DYNAMIC_CLASSES = ("ElmDsl",)

#: Source-unit kinds that energise an island.
SOURCE_KINDS = ("sync", "static", "pv", "xnet", "asm_gen")


@dataclass
class Bus:
    """One gtopt bus: a group of coupled terminals."""

    key: str
    name: str
    kv: float
    terminals: list[str]
    substation: str = ""
    zone: str = ""
    area: str = ""
    grid: str = ""
    lat: float | None = None
    lon: float | None = None
    vmin_pu: float | None = None
    vmax_pu: float | None = None
    shunt_q: float = 0.0
    reference: bool = False
    energized: bool = True
    synthetic: bool = False
    uid: int = 0


@dataclass
class Oltc:
    """Automatic on-load tap changer of a transformer branch.

    From the DGS controller data (``ntrcn`` = 1 "automatic tap changing";
    controlled node ``t2ldc`` 0 HV / 1 LV, ``t3ldc`` 0 HV / 1 MV / 2 LV;
    3-winding tap ``ictrlside``), used only by ``--oltc-adjust``.
    ``i_auto`` / ``i_auto_hl`` are the autotransformer flags, not
    controllers.
    """

    pos: int  #: current position (the export's)
    pos_min: int
    pos_max: int
    neutral: int
    du_pct: float  #: additional voltage per step [%] (negative for phi 180)
    #: the tap factor multiplies the branch ratio (tap at ``bus_a``);
    #: False: it divides it (tap at the ``bus_b`` winding)
    tap_at_a: bool
    bus: str  #: key of the controlled bus
    #: the controlled bus is on the ``bus_a`` side of this branch
    side_a: bool
    v_set: float
    v_low: float
    v_up: float

    def factor(self, pos: int) -> float:
        """Tap factor at position ``pos``."""
        return 1.0 + (pos - self.neutral) * self.du_pct / 100.0


@dataclass
class Branch:
    """A series element between two buses (physical units)."""

    pf_class: str
    pf_id: str
    name: str
    kind: str  # line | transformer | impedance | series_reactor | series_capacitor
    bus_a: str
    bus_b: str
    kv: float
    r_ohm: float
    x_ohm: float
    charging_mvar: float = 0.0
    rate_mva: float | None = None
    tap_ratio: float = 1.0
    phase_shift_deg: float = 0.0
    note: str = ""
    uid: int = 0
    oltc: Oltc | None = None


@dataclass
class Unit:
    """A power injection: generator, external grid, SVC, ..."""

    pf_class: str
    pf_id: str
    name: str
    kind: str  # sync | static | pv | xnet | asm_gen | svc
    bus: str
    pmin: float
    pmax: float
    p0: float
    q0: float = 0.0
    qmin: float | None = None
    qmax: float | None = None
    vset: float | None = None
    category: str = ""
    tech: str = ""
    reference: bool = False
    sn_mva: float = 0.0
    storage: bool = False
    uid: int = 0


@dataclass
class Load:
    """A load (positive P = consumption)."""

    pf_class: str
    pf_id: str
    name: str
    bus: str
    p: float
    q: float
    uid: int = 0


@dataclass
class Skip:
    """An element not converted, with the reason."""

    pf_class: str
    pf_id: str
    name: str
    reason: str


@dataclass(frozen=True)
class LineData:
    """Positive-sequence data per km of one line, with its citation."""

    r_ohm_km: float
    x_ohm_km: float
    b_us_km: float
    i_ka: float | None
    source: str


def read_line_data(path: Path) -> dict[str, LineData]:
    """A ``--line-data`` CSV: ``name`` (ElmLne name or ID), ``r_ohm_km``,
    ``x_ohm_km``, ``b_us_km``, optional ``i_ka`` (thermal limit, kA) and
    ``source`` (citation).

    Other columns (e.g. the ``match`` note of :mod:`pf2gtopt.line_data`)
    are ignored."""
    out: dict[str, LineData] = {}
    for row in csv.DictReader(io.StringIO(read_text(path))):
        name = (row.get("name") or "").strip()
        if not name:
            continue
        i_ka = (row.get("i_ka") or "").strip()
        out[name] = LineData(
            r_ohm_km=float(row["r_ohm_km"]),
            x_ohm_km=float(row["x_ohm_km"]),
            b_us_km=float(row.get("b_us_km") or 0.0),
            i_ka=float(i_ka) if i_ka else None,
            source=(row.get("source") or path.name).strip(),
        )
    return out


@dataclass
class ConvertOptions:
    """Knobs of the static extraction."""

    keep_dead_islands: bool = False
    vector_group_shift: bool = False
    #: ``skip`` (default) or ``tie``: a line whose impedance is not in the
    #: export becomes a zero-impedance tie that keeps the connectivity.
    missing_impedance: str = "skip"
    #: Per-km data for lines without impedance (``--line-data``): line
    #: name or ID -> :class:`LineData`; wins over ``missing_impedance``.
    line_data: dict[str, LineData] = field(default_factory=dict)
    #: Names or IDs of the reference (slack) machines; empty = the
    #: PowerFactory flags (``ip_ctrl``, external grid ``SL``), else the
    #: largest unit of each island.
    reference_units: tuple[str, ...] = ()
    frequency_hz: float | None = None


@dataclass
class Network:
    """The extracted bus-branch model."""

    buses: dict[str, Bus] = field(default_factory=dict)
    branches: list[Branch] = field(default_factory=list)
    units: list[Unit] = field(default_factory=list)
    loads: list[Load] = field(default_factory=list)
    skipped: list[Skip] = field(default_factory=list)
    converted: Counter[str] = field(default_factory=Counter)
    merged: Counter[str] = field(default_factory=Counter)
    approximations: Counter[str] = field(default_factory=Counter)
    topology: Topology = field(default_factory=Topology)
    frequency_hz: float = 50.0
    class_counts: dict[str, int] = field(default_factory=dict)
    dead_buses: int = 0
    dead_load_mw: float = 0.0

    def skip(self, obj: DgsObject, reason: str) -> None:
        """Record ``obj`` as not converted."""
        self.skipped.append(Skip(obj.cls, obj.oid, obj.name, reason))


# ── helpers ─────────────────────────────────────────────────────────────


def strip_accents(text: str) -> str:
    """Lower-case ASCII folding of ``text`` (for category matching)."""
    norm = unicodedata.normalize("NFKD", text)
    return "".join(c for c in norm if not unicodedata.combining(c)).lower()


#: (technology, substrings of the folded PowerFactory category); first match wins.
_TECH_RULES: tuple[tuple[str, tuple[str, ...]], ...] = (
    ("battery", ("bat", "storage", "almacen", "bess")),
    ("solar", ("photo", "fotov", "solar", "pv")),
    ("wind", ("wind", "eolic")),
    ("hydro", ("hydro", "hidro", "hidra", "embalse", "pasada")),
    ("nuclear", ("nuclear",)),
    ("geothermal", ("geot",)),
    ("biomass", ("biom", "bio")),
    ("coal", ("coal", "carb")),
    ("diesel", ("diesel", "oil", "petrol", "fuel")),
    ("gas", ("gas", "gnl", "lng", "ccgt", "ocgt")),
    ("thermal", ("therm", "termo")),
)


def technology(category: str, default: str) -> str:
    """gtopt generator ``type`` from a PowerFactory ``cCategory`` text."""
    folded = strip_accents(category)
    for tech, keys in _TECH_RULES:
        if any(k in folded for k in keys):
            return tech
    return default


def is_reactive_compensation(category: str) -> bool:
    """Category of a reactive-only device (STATCOM, VSC compensator)."""
    folded = strip_accents(category)
    return "statcom" in folded or ("comp" in folded and "reactiv" in folded)


def _clean_num(value: float, digits: int = 9) -> float:
    """Round to ``digits`` significant digits (stable JSON)."""
    if value == 0.0 or not math.isfinite(value):
        return 0.0 if not math.isfinite(value) else value
    return float(f"{value:.{digits}g}")


def series_from_uk(uk_pct: float, ur_pct: float) -> tuple[float, float]:
    """``(r, x)`` in p.u. of the rated impedance from ``uk`` / ``ur`` [%].

    ``x = sqrt(uk² − ur²)``; a negative ``uk`` keeps its sign (a
    negative-reactance leg of a 3-winding star).
    """
    z = abs(uk_pct) / 100.0
    r = ur_pct / 100.0
    x = math.sqrt(max(z * z - r * r, 0.0))
    return r, math.copysign(x, uk_pct) if uk_pct != 0.0 else 0.0


def refer_transformer(
    z_ohm_hv: complex,
    u_h: float,
    u_l: float,
    v_h: float,
    v_l: float,
    tap_h: float = 1.0,
    tap_l: float = 1.0,
) -> tuple[complex, float]:
    """Transformer branch in the MATPOWER convention.

    The ideal ratio ``t`` sits at the HV end (bus_a) and the series
    impedance is referred to the LV end (bus_b): ``Z_lv = Z_hv (u_l /
    u_h)²``.  ``t`` combines the rated / nominal mismatch of both
    windings and the tap position factors.

    Args:
        z_ohm_hv: Series impedance [ohm] referred to the HV rated voltage.
        u_h, u_l: Rated winding voltages [kV].
        v_h, v_l: Nominal voltages of the connected buses [kV].
        tap_h, tap_l: Tap factors of the HV / LV winding.

    Returns:
        ``(z_ohm_lv, tap_ratio)``.
    """
    k = (u_l / u_h) ** 2 if u_h > 0.0 else 1.0
    num = u_h * tap_h / v_h if v_h > 0.0 else 1.0
    den = u_l * tap_l / v_l if v_l > 0.0 else 1.0
    return z_ohm_hv * k, (num / den if den != 0.0 else 1.0)


def wrap_angle(deg: float) -> float:
    """Angle in ``(-180, 180]`` degrees (330 -> -30)."""
    out = math.fmod(deg, 360.0)
    if out > 180.0:
        out -= 360.0
    elif out <= -180.0:
        out += 360.0
    return out


def tap_factor(steps: int, du_pct: float, phi_deg: float) -> tuple[float, float]:
    """``(magnitude, angle [deg])`` of a tap changer ``steps`` off neutral.

    PowerFactory gives the additional voltage per tap ``du`` [%] and its
    phase ``phi`` [deg] (``dutap`` / ``phitr``): 0 deg is an in-phase
    tap, 90 deg a quadrature booster, 180 deg an in-phase tap of opposite
    sign.  The complex ratio is ``1 + steps * du/100 * e^{j phi}``.
    """
    ratio = 1.0 + steps * du_pct / 100.0 * cmath.exp(1j * math.radians(phi_deg))
    if abs(ratio) < 1e-9:  # degenerate data: ignore the tap
        return 1.0, 0.0
    return abs(ratio), math.degrees(cmath.phase(ratio))


# ── extraction ──────────────────────────────────────────────────────────


def shunt_q_step(  # pylint: disable=too-many-arguments,too-many-positional-arguments
    shtype: int,
    qcapn: float,
    qrean: float,
    qtotn: float = 0.0,
    fres: float = 0.0,
    freq: float = 50.0,
) -> float:
    """Fundamental-frequency MVAr of one ``ElmShnt`` step (+ = capacitive).

    ``shtype`` 2 (C) is ``qcapn``, 1 (R-L) is ``-qrean``.  The filter
    types put the reactor and the capacitor in SERIES, so their MVAr do
    not add: 0 (R-L-C) gives ``V^2 / (X_C - X_L)``, i.e.
    ``1 / (1/qcapn - 1/qrean)`` (PowerFactory's ``qtotn``; a filter tuned
    above the fundamental is capacitive).  The damped types 3 / 4 take
    ``qtotn``, capacitive when ``fres`` is above ``freq``, else the R-L-C
    rule.  The CEN export's harmonic filters (e.g. qcapn 79.6, qrean
    1959 MVAr, qtotn +83) came out as -1879 MVAr reactors under the old
    ``qcapn - qrean``, and collapsed the AC voltages around them.
    """
    if shtype == 2:
        return qcapn
    if shtype == 1:
        return -qrean
    if shtype in (3, 4) and qtotn > 0.0 and fres > 0.0:
        return qtotn if fres > freq else -qtotn
    if qcapn > 0.0 and qrean > 0.0:
        x_net = 1.0 / qcapn - 1.0 / qrean  # (X_C - X_L) / V^2
        if abs(x_net) > 1e-12:
            return 1.0 / x_net
        return 0.0  # series resonance at the fundamental: not a shunt
    return qcapn - qrean


class _Extractor:  # pylint: disable=too-many-instance-attributes
    """Stateful single-use extraction of a :class:`Network`."""

    def __init__(self, dgs: DgsFile, options: ConvertOptions) -> None:
        self.dgs = dgs
        self.opt = options
        self.net = Network(class_counts=dgs.counts())
        self.topo = build_topology(dgs)
        self.net.topology = self.topo
        self.freq = options.frequency_hz or self._frequency()
        self.net.frequency_hz = self.freq
        self.tower_of: dict[str, tuple[DgsObject, int]] = {}
        self.sections: dict[str, list[DgsObject]] = defaultdict(list)
        self.cubicle_count: Counter[str] = Counter(
            c.ref("fold_id") or "" for c in dgs.objects("StaCubic")
        )

    # -- setup -----------------------------------------------------------

    def _frequency(self) -> float:
        for grid in self.dgs.objects("ElmNet"):
            f = grid.real("frnom", 0.0)
            if f > 0.0:
                return f
        return 50.0

    def _index_lines(self) -> None:
        for tow in self.dgs.objects("ElmTow"):
            for k, lid in enumerate(tow.vector("plines")):
                if lid:
                    self.tower_of[lid] = (tow, k)
        for sec in self.dgs.objects("ElmLnesec"):
            parent = sec.ref("fold_id")
            if parent is not None:
                self.sections[parent].append(sec)

    # -- buses -------------------------------------------------------------

    def _build_buses(self) -> None:
        names: Counter[str] = Counter()
        for key, members in self.topo.members.items():
            terms = [t for t in (self.dgs.get(m) for m in members) if t is not None]
            rep = self._representative(terms)
            sub = self.dgs.ancestor(rep, "ElmSubstat")
            grid = self.dgs.ancestor(rep, "ElmNet")
            kvs = {
                round(t.real("uknom", 0.0), 6)
                for t in terms
                if t.real("uknom", 0.0) > 0
            }
            kv = rep.real("uknom", 0.0) or (max(kvs) if kvs else 0.0)
            if len(kvs) > 1:
                self.net.approximations["bus with mixed terminal kV"] += 1
            name = rep.name or key
            names[name] += 1
            bus = Bus(
                key=key,
                name=name,
                kv=kv,
                terminals=sorted(members),
                substation=sub.name if sub is not None else "",
                zone=self._ptr_name(rep, "cpZone"),
                area=self._ptr_name(rep, "cpArea"),
                grid=grid.name if grid is not None else "",
            )
            lat, lon = rep.opt_real("GPSlat"), rep.opt_real("GPSlon")
            if (not lat and not lon) and sub is not None:
                lat, lon = sub.opt_real("GPSlat"), sub.opt_real("GPSlon")
            if lat and lon and -90.0 <= lat <= 90.0 and -180.0 <= lon <= 180.0:
                bus.lat, bus.lon = lat, lon
            vmin, vmax = rep.opt_real("vmin"), rep.opt_real("vmax")
            if vmin and vmax and 0.0 < vmin < vmax:
                bus.vmin_pu, bus.vmax_pu = vmin, vmax
            self.net.buses[key] = bus
        self._dedupe_names(names)
        self.net.converted["ElmTerm"] = sum(
            len(b.terminals) for b in self.net.buses.values()
        )
        for tid, reason in self.topo.dropped_terminals.items():
            obj = self.dgs.get(tid)
            if obj is not None:
                self.net.skip(obj, reason)

    def _representative(self, terms: list[DgsObject]) -> DgsObject:
        """Busbar (``iUsage == 0``) with the most cubicles, then by name."""
        cubs = self.cubicle_count
        return min(
            terms,
            key=lambda t: (t.integer("iUsage", 0) != 0, -cubs[t.oid], t.name, t.oid),
        )

    def _ptr_name(self, obj: DgsObject, attr: str) -> str:
        target = self.dgs.deref(obj, attr)
        return target.name if target is not None else ""

    def _dedupe_names(self, counts: Counter[str]) -> None:
        seen: Counter[str] = Counter()
        for bus in self.net.buses.values():
            if counts[bus.name] > 1:
                label = f"{bus.substation}/{bus.name}" if bus.substation else bus.name
                seen[label] += 1
                bus.name = label if seen[label] == 1 else f"{label}#{seen[label]}"
        final: Counter[str] = Counter(b.name for b in self.net.buses.values())
        tally: Counter[str] = Counter()
        for bus in self.net.buses.values():
            if final[bus.name] > 1:
                tally[bus.name] += 1
                if tally[bus.name] > 1:
                    bus.name = f"{bus.name}#{tally[bus.name]}"

    # -- connection helpers -----------------------------------------------

    def _ends(self, obj: DgsObject, sides: tuple[int, ...]) -> list[str] | None:
        """Bus keys of ``sides`` of ``obj``; records a skip and returns None."""
        if obj.out_of_service:
            self.net.skip(obj, "out of service")
            return None
        known = self.topo.ends.get(obj.oid, {})
        out: list[str] = []
        for side in sides:
            conn = known.get(side)
            if conn is None:
                self.net.skip(obj, f"side {side} not connected")
                return None
            if not conn.closed:
                self.net.skip(obj, f"side {side} switched open")
                return None
            if conn.terminal in self.topo.dropped_terminals:
                self.net.skip(
                    obj,
                    f"side {side} on a dropped terminal "
                    f"({self.topo.dropped_terminals[conn.terminal]})",
                )
                return None
            out.append(self.topo.group_of[conn.terminal])
        return out

    def _kv(self, key: str) -> float:
        return self.net.buses[key].kv

    # -- lines ---------------------------------------------------------------

    def _line_type_per_km(
        self, typ: DgsObject, in_air: bool
    ) -> tuple[complex, float, float | None] | None:
        """``(z [ohm/km], b [uS/km], rating [kA])`` of a TypLne."""
        if typ.integer("systp", 0) == 1:
            return None
        z = complex(typ.real("rline"), typ.real("xline"))
        b = typ.real("bline", 0.0)
        if b <= 0.0:
            f = typ.real("frnom", 0.0) or self.freq
            b = 2.0 * math.pi * f * typ.real("cline", 0.0)  # uF/km -> uS/km
        amps = (
            typ.opt_real("InomAir") if in_air and typ.integer("cohl_", 1) == 0 else None
        )
        if not amps:
            amps = typ.opt_real("sline")
        return z, b, amps

    def _tower_per_km(
        self, typ: DgsObject, k: int
    ) -> tuple[complex, float, float | None] | None:
        """Positive-sequence self terms of circuit ``k`` of a TypTow."""
        r = typ.matrix_entry("R_c1", k, k)
        x = typ.matrix_entry("X_c1", k, k)
        if r is None or x is None:
            return None
        b = typ.matrix_entry("B_c1", k, k) or 0.0
        cond = self.dgs.get(typ.text(f"pcond_c:{k}") or typ.text("pcond_c:0"))
        amps = cond.opt_real("sline") if cond is not None else None
        return complex(r, x), b, amps

    def _con(self, oid: str) -> Conductor | None:
        """A TypCon as a Carson conductor (None when not exported)."""
        con = self.dgs.get(oid) if oid else None
        if con is None or con.cls != "TypCon":
            return None
        r, gmr, dia = con.real("rpha"), con.real("erpha"), con.real("diaco")
        if gmr <= 0.0 or dia <= 0.0:
            return None
        return Conductor(
            r=r * 1e-3,  # ohm/km -> ohm/m
            gmr=gmr * 1e-3,  # mm -> m
            radius=dia * 0.5e-3,  # diameter mm -> radius m
            n_sub=max(con.integer("ncsub", 1), 1),
            d_sub=con.real("dsubc"),  # m
        )

    def _geo_per_km(
        self, tow: DgsObject, geo: DgsObject, k: int
    ) -> tuple[complex, float, float | None] | None:
        """Circuit ``k`` of a tower coupling on a TypGeo (Carson).

        TypGeo ``xy_c`` row k = ``[n_phases, x1..x3, y1..y3]`` [m],
        ``xy_e`` rows ``[x, y]`` of the earth wires; the ElmTow gives the
        conductor types (``pCon_c:k``, ``pCon_e:k``) and the sag
        (``sag_c:k``).  Earth resistivity 100 ohm·m (not exported).
        """
        if k >= geo.integer("nlcir", 0) or geo.integer(f"xy_c:{k}:0", 0) != 3:
            return None
        cond = self._con(tow.text(f"pCon_c:{k}"))
        if cond is None:
            return None
        sag = tow.real(f"sag_c:{k}", 0.0)
        phases = [
            Wire(
                geo.real(f"xy_c:{k}:{1 + p}"),
                geo.real(f"xy_c:{k}:{4 + p}") - 2.0 * sag / 3.0,
                cond,
            )
            for p in range(3)
        ]
        earth: list[Wire] = []
        for e in range(geo.integer("nlear", 0)):
            econ = self._con(tow.text(f"pCon_e:{e}"))
            if econ is None:
                self.net.approximations[
                    "TypGeo earth wire without a conductor type (left out)"
                ] += 1
                continue
            earth.append(Wire(geo.real(f"xy_e:{e}:0"), geo.real(f"xy_e:{e}:1"), econ))
        self.net.approximations[
            "TypGeo by modified Carson, earth resistivity 100 ohm-m"
        ] += 1
        par = circuit_params(phases, earth, self.freq)
        con = self.dgs.get(tow.text(f"pCon_c:{k}"))
        amps = con.opt_real("sline") if con is not None else None
        return par.z, par.b, amps

    def _line_totals(
        self, line: DgsObject
    ) -> tuple[complex, float, float | None, str] | None:
        """Total ``(Z [ohm], B [uS], I_rated [kA], source)`` of one circuit."""
        length = line.real("dline", 0.0)
        in_air = line.integer("inAir", 0) == 1
        if line.has("c:X1"):
            amps = None
            typ = self.dgs.deref(line, "typ_id")
            if typ is not None and typ.cls == "TypLne":
                per_type = self._line_type_per_km(typ, in_air)
                amps = per_type[2] if per_type is not None else None
            return (
                complex(line.real("c:R1"), line.real("c:X1")),
                line.real("c:B1"),
                amps,
                "calculated c:R1/c:X1",
            )
        typ = self.dgs.deref(line, "typ_id")
        per: tuple[complex, float, float | None] | None = None
        source = ""
        if typ is not None and typ.cls == "TypLne":
            per, source = self._line_type_per_km(typ, in_air), "TypLne"
            if per is None:
                return None
        elif typ is not None and typ.cls == "TypTow":
            per, source = self._tower_per_km(typ, 0), "TypTow"
        elif line.oid in self.tower_of:
            tow, k = self.tower_of[line.oid]
            geo = self.dgs.get(tow.text("pGeo:0"))
            if geo is not None and geo.cls == "TypGeo":
                per, source = self._geo_per_km(tow, geo, k), "ElmTow/TypGeo"
            elif geo is not None and geo.cls == "TypTow":
                per, source = self._tower_per_km(geo, k), "ElmTow/TypTow"
                if per is not None and tow.integer("ngeo", 1) > 1:
                    self.net.approximations[
                        "tower coupling with several geometries (first used)"
                    ] += 1
                cond = self.dgs.get(tow.text(f"pCon_c:{k}"))
                if per is not None and cond is not None and cond.opt_real("sline"):
                    per = (per[0], per[1], cond.opt_real("sline"))
        if per is None and self.sections.get(line.oid):
            return self._section_totals(line)
        if per is None:
            return None
        if source.startswith("ElmTow/"):
            self.net.approximations["mutual coupling of tower circuits ignored"] += 1
        z, b, amps = per
        return z * length, b * length, amps, source

    def _no_impedance_reason(self, line: DgsObject) -> str:
        typ = self.dgs.deref(line, "typ_id")
        if typ is not None and typ.cls == "TypLne" and typ.integer("systp", 0) == 1:
            return "DC line type (HVDC not converted)"
        if typ is not None and typ.cls == "TypGeo":
            return "tower geometry type (TypGeo): no exported impedance matrix"
        if line.oid in self.tower_of:
            tow, k = self.tower_of[line.oid]
            geo = self.dgs.get(tow.text("pGeo:0"))
            if geo is not None and geo.cls == "TypGeo":
                return (
                    "tower coupling on a TypGeo geometry: no exported impedance matrix"
                )
            return (
                f"tower coupling circuit {k} not in the tower type's impedance matrix"
            )
        if typ is None:
            return "no line type (typ_id empty or not exported)"
        return f"line type {typ.cls} without impedance data"

    def _section_totals(
        self, line: DgsObject
    ) -> tuple[complex, float, float | None, str] | None:
        z_tot, b_tot, amps_min = 0j, 0.0, None
        for sec in self.sections[line.oid]:
            typ = self.dgs.deref(sec, "typ_id")
            if typ is None or typ.cls != "TypLne":
                return None
            per = self._line_type_per_km(typ, sec.integer("inAir", 0) == 1)
            if per is None:
                return None
            length = sec.real("dline", 0.0)
            z_tot += per[0] * length
            b_tot += per[1] * length
            if per[2]:
                amps_min = per[2] if amps_min is None else min(amps_min, per[2])
        return z_tot, b_tot, amps_min, "ElmLnesec"

    def _lines(self) -> None:
        self._index_lines()
        for line in self.dgs.objects("ElmLne"):
            ends = self._ends(line, (0, 1))
            if ends is None:
                continue
            totals = self._line_totals(line)
            data = self.opt.line_data.get(line.name) or self.opt.line_data.get(line.oid)
            if totals is None and data is not None:
                length = line.real("dline", 0.0)
                self.net.approximations["line data from --line-data"] += 1
                totals = (
                    complex(data.r_ohm_km, data.x_ohm_km) * length,
                    data.b_us_km * length,
                    data.i_ka,
                    f"line-data: {data.source}",
                )
            if totals is None:
                reason = self._no_impedance_reason(line)
                if self.opt.missing_impedance != "tie" or reason.startswith("DC"):
                    self.net.skip(line, reason)
                    continue
                self.net.approximations[
                    "zero-impedance tie for a line without impedance data"
                ] += 1
                totals = (0j, 0.0, None, "tie (no impedance data)")
            z, b_us, amps, source = totals
            n = max(line.integer("nlnum", 1), 1)
            kv = self._kv(ends[0])
            z_eq = z / n
            rate = None
            if amps:
                derate = line.real("fline", 1.0) or 1.0
                rate = math.sqrt(3.0) * kv * amps * n * derate
            self.net.branches.append(
                Branch(
                    pf_class="ElmLne",
                    pf_id=line.oid,
                    name=line.name,
                    kind="line",
                    bus_a=ends[0],
                    bus_b=ends[1],
                    kv=kv,
                    r_ohm=z_eq.real,
                    x_ohm=z_eq.imag,
                    charging_mvar=kv * kv * b_us * n * 1e-6,
                    rate_mva=rate,
                    note=source,
                )
            )
            self.net.converted["ElmLne"] += 1

    # -- transformers ----------------------------------------------------

    def _tr2(self) -> None:
        for tr in self.dgs.objects("ElmTr2"):
            ends = self._ends(tr, (0, 1))
            if ends is None:
                continue
            typ = self.dgs.deref(tr, "typ_id")
            if typ is None or typ.cls != "TypTr2" or typ.real("strn", 0.0) <= 0.0:
                self.net.skip(tr, "missing TypTr2 type")
                continue
            sn = typ.real("strn")
            u_h, u_l = typ.real("utrn_h"), typ.real("utrn_l")
            uk = typ.real("uktr")
            ur = typ.opt_real("uktrr")
            if ur is None:
                ur = typ.real("pcutr", 0.0) / (10.0 * sn)
            r_pu, x_pu = series_from_uk(uk, ur)
            z_hv = complex(r_pu, x_pu) * (u_h * u_h / sn)
            n = max(tr.integer("ntnum", 1), 1)
            neutral = typ.integer("nntap0", 0)
            delta = tr.integer("nntap", neutral) - neutral
            if typ.integer("itapch", 1) == 0:
                delta = 0
            factor, tap_angle = tap_factor(
                delta, typ.real("dutap", 0.0), typ.real("phitr", 0.0)
            )
            on_lv = typ.integer("tap_side", 0) == 1
            hv, lv = ends[0], ends[1]
            z_lv, tau = refer_transformer(
                z_hv / n,
                u_h,
                u_l,
                self._kv(hv),
                self._kv(lv),
                tap_h=1.0 if on_lv else factor,
                tap_l=factor if on_lv else 1.0,
            )
            shift = tap_angle * (-1.0 if on_lv else 1.0)
            if typ.real("nt2ag", 0.0) % 12 != 0:
                if self.opt.vector_group_shift:
                    shift += typ.real("nt2ag") * 30.0
                else:
                    self.net.approximations["vector-group phase shift ignored"] += 1
            oltc = None
            if tr.integer("ntrcn", 0) == 1 and typ.integer("itapch", 1) != 0:
                ctrl_lv = tr.integer("t2ldc", 0) == 1
                oltc = self._oltc(
                    tr,
                    (
                        typ.real("dutap", 0.0),
                        typ.real("phitr", 0.0),
                        tr.integer("nntap", neutral),
                        neutral,
                        typ.integer("ntpmn", neutral),
                        typ.integer("ntpmx", neutral),
                    ),
                    tap_at_a=not on_lv,
                    bus=lv if ctrl_lv else hv,
                    side_a=not ctrl_lv,
                )
            self.net.branches.append(
                Branch(
                    pf_class="ElmTr2",
                    pf_id=tr.oid,
                    name=tr.name,
                    kind="transformer",
                    bus_a=hv,
                    bus_b=lv,
                    kv=self._kv(lv),
                    r_ohm=z_lv.real,
                    x_ohm=z_lv.imag,
                    rate_mva=sn * n,
                    tap_ratio=tau,
                    phase_shift_deg=wrap_angle(shift),
                    oltc=oltc,
                )
            )
            self.net.converted["ElmTr2"] += 1

    def _oltc(  # pylint: disable=too-many-arguments
        self,
        tr: DgsObject,
        tap: tuple[float, float, int, int, int, int],
        *,
        tap_at_a: bool,
        bus: str,
        side_a: bool,
    ) -> Oltc | None:
        """The automatic tap changer of ``tr``; ``tap`` = (du [%], phi
        [deg], position, neutral, min, max).  ``None`` (counted) when it
        cannot move: no step, no range, or a phase-shifting tap."""
        du, phi, pos, neutral, pmin, pmax = tap
        if du == 0.0 or pmin >= pmax:
            self.net.approximations["automatic tap changer without range"] += 1
            return None
        if phi % 180.0 != 0.0:
            self.net.approximations["automatic phase-shifting tap not adjusted"] += 1
            return None
        v_set = tr.real("usetp", 1.0) or 1.0
        v_low, v_up = tr.real("usp_low", 0.0), tr.real("usp_up", 0.0)
        if not v_low < v_set < v_up:
            half = abs(du) / 200.0
            v_low, v_up = v_set - half, v_set + half
        return Oltc(
            pos=pos,
            pos_min=pmin,
            pos_max=pmax,
            neutral=neutral,
            du_pct=du if phi % 360.0 == 0.0 else -du,
            tap_at_a=tap_at_a,
            bus=bus,
            side_a=side_a,
            v_set=v_set,
            v_low=v_low,
            v_up=v_up,
        )

    def _tr3(self) -> None:
        for tr in self.dgs.objects("ElmTr3"):
            ends = self._ends(tr, (0, 1, 2))
            if ends is None:
                continue
            typ = self.dgs.deref(tr, "typ_id")
            if typ is None or typ.cls != "TypTr3":
                self.net.skip(tr, "missing TypTr3 type")
                continue
            self._tr3_star(tr, typ, ends)
            self.net.converted["ElmTr3"] += 1

    def _tr3_star(self, tr: DgsObject, typ: DgsObject, ends: list[str]) -> None:
        w = ("h", "m", "l")
        sn = [typ.real(f"strn3_{s}") for s in w]
        un = [typ.real(f"utrn3_{s}") for s in w]
        u_h = un[0]
        # Pairs HV-MV, MV-LV, LV-HV: uk on min of the two ratings.
        pairs = ((0, 1, "h"), (1, 2, "m"), (2, 0, "l"))
        z_pair: list[complex] = []
        for i, j, tag in pairs:
            s_ref = (
                min(sn[i], sn[j]) if min(sn[i], sn[j]) > 0 else max(sn[i], sn[j], 1.0)
            )
            ur = typ.opt_real(f"uktrr3_{tag}")
            if ur is None:
                ur = typ.real(f"pcut3_{tag}", 0.0) / (10.0 * s_ref)
            r_pu, x_pu = series_from_uk(typ.real(f"uktr3_{tag}"), ur)
            z_pair.append(complex(r_pu, x_pu) * (u_h * u_h / s_ref))
        z_hm, z_ml, z_lh = z_pair[0], z_pair[1], z_pair[2]
        z_star = (
            0.5 * (z_hm + z_lh - z_ml),
            0.5 * (z_hm + z_ml - z_lh),
            0.5 * (z_ml + z_lh - z_hm),
        )
        n = max(tr.integer("nt3nm", 1), 1)
        star_key = f"star:{tr.oid}"
        self.net.buses[star_key] = Bus(
            key=star_key,
            name=f"{tr.name}_star",
            kv=u_h,
            terminals=[],
            synthetic=True,
        )
        auto_k = self._tr3_auto_winding(tr, typ) if tr.integer("ntrcn", 0) else None
        ctrl_k = min(max(tr.integer("t3ldc", 0), 0), 2)
        for k, s in enumerate(w):
            pos = tr.integer(f"n3tap_{s}", typ.integer(f"n3tp0_{s}", 0))
            delta = pos - typ.integer(f"n3tp0_{s}", 0)
            factor, shift = tap_factor(
                delta, typ.real(f"du3tp_{s}", 0.0), typ.real(f"ph3tr_{s}", 0.0)
            )
            bus = ends[k]
            if k == 0:
                z, tau = refer_transformer(
                    z_star[0] / n, u_h, u_h, self._kv(bus), u_h, tap_h=factor
                )
                a, b, kv = bus, star_key, u_h
            else:
                z, tau = refer_transformer(
                    z_star[k] / n, u_h, un[k], u_h, self._kv(bus), tap_l=factor
                )
                a, b, kv = star_key, bus, self._kv(bus)
                shift = -shift
            ag = typ.real(f"nt3ag_{s}", 0.0) - typ.real("nt3ag_h", 0.0)
            if ag % 12 != 0:
                if self.opt.vector_group_shift:
                    shift += ag * 30.0
                else:
                    self.net.approximations["vector-group phase shift ignored"] += 1
            self.net.branches.append(
                Branch(
                    pf_class="ElmTr3",
                    pf_id=tr.oid,
                    name=f"{tr.name}_{s}v",
                    kind="transformer",
                    bus_a=a,
                    bus_b=b,
                    kv=kv,
                    r_ohm=z.real,
                    x_ohm=z.imag,
                    rate_mva=sn[k] * n if sn[k] > 0 else None,
                    tap_ratio=tau,
                    phase_shift_deg=wrap_angle(shift),
                    note="3-winding star leg",
                    oltc=None
                    if auto_k != k
                    else self._oltc(
                        tr,
                        (
                            typ.real(f"du3tp_{s}", 0.0),
                            typ.real(f"ph3tr_{s}", 0.0),
                            pos,
                            typ.integer(f"n3tp0_{s}", 0),
                            typ.integer(f"n3tmn_{s}", 0),
                            typ.integer(f"n3tmx_{s}", 0),
                        ),
                        tap_at_a=k == 0,
                        bus=ends[ctrl_k],
                        # HV leg: HV bus = bus_a; MV / LV legs: star = bus_a,
                        # so every other winding lies on the bus_a side
                        side_a=(ctrl_k == 0) if k == 0 else ctrl_k != k,
                    ),
                )
            )

    def _tr3_auto_winding(self, tr: DgsObject, typ: DgsObject) -> int | None:
        """Winding (0 HV, 1 MV, 2 LV) of the automatic tap: ``ictrlside``
        when it has a tap changer, else the only winding that has one."""
        tapped = [
            k
            for k, s in enumerate(("h", "m", "l"))
            if typ.real(f"du3tp_{s}", 0.0) != 0.0
            and typ.integer(f"n3tmn_{s}", 0) < typ.integer(f"n3tmx_{s}", 0)
        ]
        side = tr.integer("ictrlside", 0)
        if side in tapped:
            return side
        if len(tapped) == 1:
            return tapped[0]
        self.net.approximations["automatic 3-winding tap: winding unknown"] += 1
        return None

    # -- other series elements ------------------------------------------

    def _series_elements(self) -> None:
        for zpu in self.dgs.objects("ElmZpu"):
            ends = self._ends(zpu, (0, 1))
            if ends is None:
                continue
            sn = zpu.real("Sn", 0.0) or 100.0
            kv = self._kv(ends[1])
            zb = kv * kv / sn
            self._series(
                zpu,
                ends,
                "impedance",
                complex(zpu.real("r_pu"), zpu.real("x_pu")) * zb,
                kv,
                None,
            )
        for sind in self.dgs.objects("ElmSind"):
            ends = self._ends(sind, (0, 1))
            if ends is None:
                continue
            sn = sind.real("Sn", 0.0)
            ucn = sind.real("ucn", 0.0) or self._kv(ends[0])
            if sn <= 0.0:
                self.net.skip(sind, "series reactor without rating Sn")
                continue
            r_pu, x_pu = series_from_uk(
                sind.real("uk"), sind.real("Pcu", 0.0) / (10.0 * sn)
            )
            self._series(
                sind,
                ends,
                "series_reactor",
                complex(r_pu, x_pu) * (ucn * ucn / sn),
                ucn,
                sn,
            )
        for scap in self.dgs.objects("ElmScap"):
            ends = self._ends(scap, (0, 1))
            if ends is None:
                continue
            ucn = scap.real("ucn", 0.0) or self._kv(ends[0])
            amps = scap.opt_real("Curn")
            rate = math.sqrt(3.0) * ucn * amps if amps else None
            self._series(
                scap,
                ends,
                "series_capacitor",
                complex(0.0, -abs(scap.real("xcap"))),
                ucn,
                rate,
            )

    def _series(
        self,
        obj: DgsObject,
        ends: list[str],
        kind: str,
        z: complex,
        kv: float,
        rate: float | None,
    ) -> None:
        self.net.branches.append(
            Branch(
                pf_class=obj.cls,
                pf_id=obj.oid,
                name=obj.name,
                kind=kind,
                bus_a=ends[0],
                bus_b=ends[1],
                kv=kv,
                r_ohm=z.real,
                x_ohm=z.imag,
                rate_mva=rate,
            )
        )
        self.net.converted[obj.cls] += 1

    # -- units -------------------------------------------------------------

    def _q_limits(
        self, obj: DgsObject, s_total: float, n: int
    ) -> tuple[float | None, float | None]:
        if obj.has("cQ_min") or obj.has("cQ_max"):
            return obj.real("cQ_min") * n, obj.real("cQ_max") * n
        if (obj.has("q_min") or obj.has("q_max")) and s_total > 0.0:
            return obj.real("q_min") * s_total, obj.real("q_max") * s_total
        return None, None

    def _sync(self) -> None:
        for sym in self.dgs.objects("ElmSym"):
            ends = self._ends(sym, (0,))
            if ends is None:
                continue
            if sym.integer("i_mot", 0) == 1:
                self.net.skip(sym, "synchronous motor (not converted)")
                continue
            typ = self.dgs.deref(sym, "typ_id")
            n = max(sym.integer("ngnum", 1), 1)
            sgn = typ.real("sgn", 0.0) if typ is not None else 0.0
            cosn = typ.real("cosn", 1.0) if typ is not None else 1.0
            s_total = sgn * n
            # Dispatch and limits are per machine (``ngnum`` in parallel).
            p0 = sym.real("pgini", 0.0) * n * sym.real("scale0", 1.0)
            pmax = (sym.opt_real("Pmax_uc") or 0.0) * n or s_total * (cosn or 1.0)
            pmin = (sym.opt_real("Pmin_uc") or 0.0) * n
            qmin, qmax = self._q_limits(sym, s_total, n)
            if (
                qmin is None
                and typ is not None
                and (typ.has("Q_min") or typ.has("Q_max"))
            ):
                qmin, qmax = typ.real("Q_min") * n, typ.real("Q_max") * n
            av_mode = sym.text("av_mode").lower()
            vctrl = av_mode == "constv" or (
                not av_mode and sym.integer("iv_mode", 0) == 1
            )
            category = sym.text("cCategory")
            self._add_unit(
                sym,
                ends[0],
                kind="sync",
                pmin=pmin,
                pmax=pmax,
                p0=p0,
                q0=sym.real("qgini", 0.0) * n,
                qmin=qmin,
                qmax=qmax,
                vset=sym.real("usetp", 1.0) if vctrl else None,
                category=category,
                tech=technology(category, "thermal"),
                reference=sym.integer("ip_ctrl", 0) == 1,
                sn_mva=s_total,
            )

    def _static(self, cls: str, kind: str, default_tech: str) -> None:
        for gen in self.dgs.objects(cls):
            ends = self._ends(gen, (0,))
            if ends is None:
                continue
            n = max(gen.integer("ngnum", 1), 1)
            s_total = gen.real("sgn", 0.0) * n
            cosn = gen.real("cosn", 1.0) or 1.0
            pmax = (gen.opt_real("Pmax_uc") or 0.0) * n or s_total * cosn
            category = gen.text("cCategory")
            p0 = gen.real("pgini", 0.0) * n * gen.real("scale0", 1.0)
            pmin = (gen.opt_real("Pmin_uc") or 0.0) * n
            if is_reactive_compensation(category):
                # a STATCOM's MVA rating is reactive capability, not an
                # active source: the OPF must not dispatch it (CEN: a
                # 170 MVA STATCOM came out as a 170 MW generator)
                pmax = max(p0, 0.0)
                pmin = min(pmin, pmax)
            tech = technology(category, default_tech)
            qmin, qmax = self._q_limits(gen, s_total, n)
            vctrl = gen.text("av_mode").lower() == "constv"
            self._add_unit(
                gen,
                ends[0],
                kind=kind,
                pmin=pmin,
                pmax=pmax,
                p0=p0,
                q0=gen.real("qgini", 0.0) * n,
                qmin=qmin,
                qmax=qmax,
                vset=gen.real("usetp", 1.0) if vctrl else None,
                category=category,
                tech=tech,
                reference=gen.integer("ip_ctrl", 0) == 1,
                sn_mva=s_total,
                storage=tech == "battery",
            )

    def _xnet(self, xnet_pmax: float) -> None:
        for xnet in self.dgs.objects("ElmXnet"):
            ends = self._ends(xnet, (0,))
            if ends is None:
                continue
            bustp = xnet.text("bustp", "SL").upper()
            qmin, qmax = self._q_limits(xnet, 0.0, 1)
            self._add_unit(
                xnet,
                ends[0],
                kind="xnet",
                pmin=0.0,
                pmax=xnet_pmax,
                p0=xnet.real("pgini", 0.0),
                q0=xnet.real("qgini", 0.0),
                qmin=qmin,
                qmax=qmax,
                vset=xnet.real("usetp", 1.0) if bustp in ("SL", "PV") else None,
                category="external grid",
                tech="external_grid",
                reference=bustp == "SL",
            )

    def _asm(self) -> None:
        for asm in self.dgs.objects("ElmAsm"):
            ends = self._ends(asm, (0,))
            if ends is None:
                continue
            n = max(asm.integer("ngnum", 1), 1)
            p0 = asm.real("pgini", 0.0) * n
            if asm.integer("i_mot", 0) == 1:
                self.net.loads.append(
                    Load(
                        "ElmAsm",
                        asm.oid,
                        asm.name,
                        ends[0],
                        abs(p0),
                        asm.real("qgini", 0.0) * n,
                    )
                )
                self.net.converted["ElmAsm"] += 1
                continue
            category = asm.text("cCategory")
            self._add_unit(
                asm,
                ends[0],
                kind="asm_gen",
                pmin=p0,
                pmax=p0,
                p0=p0,
                q0=asm.real("qgini", 0.0) * n,
                category=category,
                tech=technology(category, "other"),
            )

    def _svs(self) -> None:
        for svs in self.dgs.objects("ElmSvs"):
            ends = self._ends(svs, (0,))
            if ends is None:
                continue
            self._add_unit(
                svs,
                ends[0],
                kind="svc",
                pmin=0.0,
                pmax=0.0,
                p0=0.0,
                qmin=svs.real("qmin"),
                qmax=svs.real("qmax"),
                vset=svs.real("usetp", 1.0),
                category="SVC",
                tech="svc",
            )

    def _add_unit(self, obj: DgsObject, bus: str, **kw: Any) -> None:
        unit = Unit(obj.cls, obj.oid, obj.name, bus=bus, **kw)
        if unit.kind not in ("xnet", "svc", "asm_gen"):
            if unit.p0 > unit.pmax:
                self.net.approximations[
                    "pmax raised to the load-flow dispatch pgini"
                ] += 1
                unit.pmax = unit.p0
            unit.pmin = min(max(unit.pmin, 0.0), unit.pmax)
        self.net.units.append(unit)
        self.net.converted[obj.cls] += 1

    # -- loads and shunts ----------------------------------------------------

    @staticmethod
    def load_pq(load: DgsObject) -> tuple[float, float]:
        """Active / reactive power of a load from its input mode."""
        mode = load.text("mode_inp").upper()
        scale = load.real("scale0", 1.0) if load.has("scale0") else 1.0
        cos = load.real("coslini", 1.0) or 1.0
        sign = -1.0 if load.integer("pf_recap", 0) == 1 else 1.0
        if mode == "SC":
            p = load.real("slini") * cos
            q = sign * load.real("slini") * math.sqrt(max(1.0 - cos * cos, 0.0))
        elif mode in ("PC", "IC"):
            p = load.real("plini")
            q = sign * p * math.tan(math.acos(min(abs(cos), 1.0)))
        elif mode == "SP":
            p = load.real("plini")
            s = load.real("slini")
            q = sign * math.sqrt(max(s * s - p * p, 0.0))
        else:
            p, q = load.real("plini"), load.real("qlini")
        return p * scale, q * scale

    def _loads(self) -> None:
        for cls in LOAD_CLASSES:
            for load in self.dgs.objects(cls):
                ends = self._ends(load, (0,))
                if ends is None:
                    continue
                p, q = self.load_pq(load)
                self.net.loads.append(Load(cls, load.oid, load.name, ends[0], p, q))
                self.net.converted[cls] += 1

    def _shunts(self) -> None:
        for sh in self.dgs.objects("ElmShnt"):
            ends = self._ends(sh, (0,))
            if ends is None:
                continue
            steps = sh.integer("ncapa", 1)
            shtype = sh.integer("shtype", 2)
            if shtype not in (1, 2):
                self.net.approximations["shunt filter: fundamental Q (qtotn)"] += 1
            q = (
                shunt_q_step(
                    shtype,
                    sh.real("qcapn", 0.0),
                    sh.real("qrean", 0.0),
                    sh.real("qtotn", 0.0),
                    sh.real("fres", 0.0),
                    self.freq,
                )
                * steps
            )
            bus = self.net.buses[ends[0]]
            ush = sh.real("ushnm", 0.0)
            if ush > 0.0 and bus.kv > 0.0:
                q *= (bus.kv / ush) ** 2
            bus.shunt_q += q
            self.net.merged["ElmShnt"] += 1

    # -- not converted -------------------------------------------------------

    def _unsupported(self) -> None:
        handled = {
            "ElmTerm",
            "ElmLne",
            "ElmLnesec",
            "ElmTr2",
            "ElmTr3",
            "ElmZpu",
            "ElmSind",
            "ElmScap",
            "ElmSym",
            "ElmGenstat",
            "ElmPvsys",
            "ElmXnet",
            "ElmAsm",
            "ElmSvs",
            "ElmShnt",
            *LOAD_CLASSES,
        }
        for cls, objs in self.dgs.classes.items():
            if cls in handled or cls in CONTAINER_CLASSES or cls in DYNAMIC_CLASSES:
                continue
            if cls.startswith(IGNORED_PREFIXES):
                continue
            reason = (
                "HVDC / power electronics not converted"
                if cls in HVDC_CLASSES
                else "class not supported by pf2gtopt"
            )
            for obj in objs:
                self.net.skip(obj, reason)

    # -- energisation ------------------------------------------------------

    def _energise(self) -> None:
        keys = set(self.net.buses)
        comp = islands(keys, [(b.bus_a, b.bus_b) for b in self.net.branches])
        live = {comp[u.bus] for u in self.net.units if u.kind in SOURCE_KINDS}
        dead = {k for k in keys if comp[k] not in live}
        for key in dead:
            self.net.buses[key].energized = False
        self.net.dead_buses = len(dead)
        self.net.dead_load_mw = sum(ld.p for ld in self.net.loads if ld.bus in dead)
        self._pick_references(comp)
        if self.opt.keep_dead_islands or not dead:
            return
        for key in dead:
            del self.net.buses[key]
        gone: dict[tuple[str, str], str] = {}
        self.net.branches = self._drop_dead(self.net.branches, dead, gone)
        self.net.units = self._drop_dead(self.net.units, dead, gone)
        self.net.loads = self._drop_dead(self.net.loads, dead, gone)
        for (cls, pf_id), name in gone.items():
            self.net.skipped.append(Skip(cls, pf_id, name, "de-energised island"))
            self.net.converted[cls] -= 1
        logger.info(
            "dropped %d de-energised bus(es) (%.1f MW of load)",
            len(dead),
            self.net.dead_load_mw,
        )

    @staticmethod
    def _drop_dead(
        items: list, dead: set[str], gone: dict[tuple[str, str], str]
    ) -> list:
        """Items with no end in ``dead``; the others are recorded in ``gone``."""
        kept = []
        for item in items:
            ends = (item.bus_a, item.bus_b) if isinstance(item, Branch) else (item.bus,)
            if any(e in dead for e in ends):
                gone[(item.pf_class, item.pf_id)] = item.name
            else:
                kept.append(item)
        return kept

    def _pick_references(self, comp: dict[str, str]) -> None:
        """One reference unit (and bus) per energised island.

        ``reference_units`` overrides the PowerFactory flags; an island
        without any flagged unit takes its largest source unit.
        """
        wanted = set(self.opt.reference_units)
        if wanted:
            found = set()
            for unit in self.net.units:
                unit.reference = unit.name in wanted or unit.pf_id in wanted
                if unit.reference:
                    found.update({unit.name, unit.pf_id})
            for missing in sorted(wanted - found):
                logger.warning("reference unit %r not found among the units", missing)
        flagged = {comp[u.bus] for u in self.net.units if u.reference}
        largest: dict[str, Unit] = {}
        for unit in self.net.units:
            island = comp[unit.bus]
            if unit.kind not in SOURCE_KINDS or island in flagged:
                continue
            cur = largest.get(island)
            if cur is None or unit.pmax > cur.pmax:
                largest[island] = unit
        for unit in largest.values():
            unit.reference = True
            self.net.approximations["reference machine chosen as the largest unit"] += 1
        best: dict[str, Unit] = {}
        for unit in self.net.units:
            if not unit.reference:
                continue
            island = comp[unit.bus]
            cur = best.get(island)
            if cur is None or unit.pmax > cur.pmax:
                best[island] = unit
        for island, unit in best.items():
            self.net.buses[unit.bus].reference = True
            for other in self.net.units:
                if other.reference and other is not unit and comp[other.bus] == island:
                    other.reference = False

    # -- driver --------------------------------------------------------------

    def run(self, xnet_pmax: float) -> Network:
        """Extract the network."""
        self._build_buses()
        self._lines()
        self._tr2()
        self._tr3()
        self._series_elements()
        self._sync()
        self._static("ElmGenstat", "static", "static")
        self._static("ElmPvsys", "pv", "solar")
        self._xnet(xnet_pmax)
        self._asm()
        self._svs()
        self._loads()
        self._shunts()
        self._unsupported()
        self._energise()
        for br in self.net.branches:
            br.r_ohm = _clean_num(br.r_ohm)
            br.x_ohm = _clean_num(br.x_ohm)
        return self.net


def filter_q(sh: DgsObject) -> float:
    """Fundamental reactive power [MVAr] of one step of a filter shunt.

    ``shtype`` 0 (R-L-C), 3 (R-L-C-Rp) and 4 (R-L-C1-C2-Rp) are series
    resonant branches: ``qcapn`` and ``qrean`` are the ratings of the
    capacitor and of the reactor **alone**, so ``qcapn − qrean`` is not
    the branch's power (on CEN's Polpaico 5th-harmonic filter it gives
    −1,879 MVAr instead of +83 MVAr capacitive).  PowerFactory exports
    the fundamental-frequency total ``qtotn``; without it the series
    impedance ``1/(j·bcap) + j·xrea`` (``bcap`` in µS, ``xrea`` in Ω) at
    ``ushnm`` gives ``Q = U² / (1/B − X)`` (capacitive > 0), and with the
    ratings only ``Q = qc·ql / (ql − qc)`` (``Xc = U²/qc``, ``Xl = U²/ql``).
    """
    qtot = sh.opt_real("qtotn")
    if qtot is not None and qtot != 0.0:
        return qtot
    b_s = sh.real("bcap") * 1e-6
    if b_s > 0.0 and sh.real("ushnm") > 0.0:
        x_net = 1.0 / b_s - sh.real("xrea")
        return sh.real("ushnm") ** 2 / x_net if x_net != 0.0 else 0.0
    # ratings only: Xc = U²/qc, Xl = U²/ql  ->  Q = qc·ql / (ql − qc)
    qc, ql = sh.real("qcapn"), sh.real("qrean")
    if qc > 0.0 and ql > 0.0 and ql != qc:
        return qc * ql / (ql - qc)
    return qc if ql <= 0.0 else -ql


def extract_network(
    dgs: DgsFile,
    options: ConvertOptions | None = None,
    *,
    xnet_pmax: float = 99999.0,
) -> Network:
    """Extract the static bus-branch :class:`Network` from a DGS file."""
    return _Extractor(dgs, options or ConvertOptions()).run(xnet_pmax)
