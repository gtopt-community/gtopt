# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Bus-branch model of a gtopt case in PowerFactory's physical units.

:func:`build_network` reads one (scenario, stage, block) of a gtopt
planning (:class:`gtopt_shared.case_reader.GtoptCase`) and returns a
:class:`PfNetwork` whose quantities already have the units of the
PowerFactory attributes :mod:`gtopt2pf.dgs` writes:

========================  ==============================================
gtopt                     PowerFactory
========================  ==============================================
``Bus.voltage`` [kV]      ``ElmTerm.uknom`` [kV]
``Line`` (AC)             ``ElmLne`` + ``TypLne``: R, X [ohm/km],
                          B [uS/km], rated current [kA], length 1 km
``Line`` transformer      ``ElmTr2`` + ``TypTr2``: ``uktr`` [%],
                          ``pcutr`` [kW], tap ``dutap`` [%] / ``phitr``
``Line`` X = 0            ``ElmCoup`` (closed breaker)
``Line`` without X (DC)   two ``ElmGenstat`` (category HVDC), +/- flow
``Generator``             ``ElmSym`` + ``TypSym`` or ``ElmGenstat``
``Battery`` (with bus)    ``ElmGenstat`` (category Storage)
``Demand``                ``ElmLod`` (P, Q)
``Bus.shunt_q``           ``ElmShnt`` (capacitor / reactor)
========================  ==============================================

Impedance units
---------------

gtopt's DC power flow uses ``X / V²`` (``V`` = ``Line.voltage``).  Two
conventions exist (``docs/formulation/mathematical-formulation.md``
§5.6):

* ``voltage`` given: ``R`` / ``X`` in ohm at ``V`` [kV];
* ``voltage`` omitted: ``R`` / ``X`` in per unit on the system base
  (``base_mva``, 100 MVA: the IEEE / MATPOWER data the cases come from).

Either way the branch impedance is ``z_pu = Z · S_base / V²`` and its
value in ohm at the bus voltage ``U`` is ``z_pu · U² / S_base``, the
same per-unit network PowerFactory solves.  ``Line.shunt_q`` (MVAr at
nominal voltage, MATPOWER ``BR_B`` x base) is ``B = Q / U²`` [S].
"""

from __future__ import annotations

import cmath
import logging
import math
from collections import Counter
from collections.abc import Mapping
from dataclasses import dataclass, field
from typing import Any

import numpy as np

from gtopt_shared.bus_kv import parse_bus_kv
from gtopt_shared.case_reader import GtoptCase

logger = logging.getLogger(__name__)

#: Relative voltage-level gap above which a line becomes a transformer
#: (same threshold as gtopt2pp: 100 vs 110 kV = 9 % is a transformer).
VOLTAGE_THRESHOLD = 0.05
#: Generator ``type`` substrings mapped to a static generator, with the
#: ElmGenstat category written for them (first match wins).
STATIC_CATEGORIES: tuple[tuple[str, tuple[str, ...]], ...] = (
    ("Storage", ("bat", "bess", "storage", "almacen")),
    ("Photovoltaic", ("solar", "pv", "fotov", "photo")),
    ("Wind", ("wind", "eolic")),
)
#: Generator ``type`` substrings -> ElmSym ``cCategory`` (first match wins).
SYNC_CATEGORIES: tuple[tuple[str, tuple[str, ...]], ...] = (
    ("Hydro", ("hydro", "hidro", "embalse", "pasada", "serie")),
    ("Nuclear", ("nuclear",)),
    ("Geothermal", ("geot",)),
    ("Biogas", ("biom", "biogas")),
    ("Coal", ("coal", "carb")),
    ("Oil", ("diesel", "oil", "fuel", "petrol")),
    ("Gas", ("gas", "gnl", "lng", "ccgt", "ocgt")),
)
#: Category of synchronous machines no rule matches.
DEFAULT_SYNC_CATEGORY = "Others"


@dataclass(frozen=True)
class ExportOptions:  # pylint: disable=too-many-instance-attributes
    """Choices of the export (all have the CLI defaults)."""

    #: System base [MVA] of per-unit impedances (``voltage`` omitted).
    base_mva: float = 100.0
    #: Bus voltage [kV] when neither ``Bus.voltage`` nor the bus name
    #: gives one.
    default_kv: float = 110.0
    #: Nominal frequency [Hz] (``ElmNet.frnom``, ``TypLne.frnom``).
    frequency_hz: float = 50.0
    #: Scenario / stage / block UIDs of the exported operating point
    #: (``None``: the first one).
    scenario: int | None = None
    stage: int | None = None
    block: int | None = None
    #: DC links (lines without reactance): ``genstat`` (two static
    #: generators, injection = flow) or ``skip``.
    dc_link_mode: str = "genstat"
    #: Generator ``type`` values not exported (fictitious units).
    skip_generator_types: tuple[str, ...] = ("falla",)
    #: Rated power factor of synchronous machines without ``smax``.
    sync_cosn: float = 0.85
    #: Rated power factor of static generators without ``smax``.
    static_cosn: float = 0.95
    #: Network (``ElmNet``) name; ``None``: the case's ``system.name``.
    grid_name: str | None = None


@dataclass
class OperatingPoint:
    """Dispatch of one block read from a gtopt solution [MW]."""

    generation: dict[int, float] = field(default_factory=dict)
    load: dict[int, float] = field(default_factory=dict)
    line_flow: dict[int, float] = field(default_factory=dict)
    label: str = ""


@dataclass
class PfBus:
    """A terminal (``ElmTerm``)."""

    uid: int
    name: str
    kv: float
    kv_source: str = "bus"
    lat: float | None = None
    lon: float | None = None
    vmin_pu: float | None = None
    vmax_pu: float | None = None
    shunt_q: float = 0.0
    reference: bool = False


@dataclass
class PfLine:
    """An AC line (``ElmLne`` + ``TypLne``), totals for its 1 km length."""

    uid: int
    name: str
    bus_a: int
    bus_b: int
    kv: float
    r_ohm: float
    x_ohm: float
    b_us: float = 0.0
    rate_mva: float | None = None
    outserv: bool = False

    @property
    def rate_ka(self) -> float | None:
        """Rated current [kA] of the thermal rating at ``kv``."""
        if self.rate_mva is None or self.kv <= 0.0:
            return None
        return self.rate_mva / (math.sqrt(3.0) * self.kv)


@dataclass
class PfTrafo:  # pylint: disable=too-many-instance-attributes
    """A two-winding transformer (``ElmTr2`` + ``TypTr2``), tap at HV."""

    uid: int
    name: str
    bus_hv: int
    bus_lv: int
    kv_hv: float
    kv_lv: float
    strn_mva: float
    uk_pct: float
    ur_pct: float
    tap_du_pct: float = 0.0
    tap_phi_deg: float = 0.0
    outserv: bool = False
    swapped: bool = False

    @property
    def has_tap(self) -> bool:
        """True when the ratio / phase shift is off nominal."""
        return abs(self.tap_du_pct) > 1e-12

    @property
    def pcu_kw(self) -> float:
        """Copper losses [kW] at rated current: ``ur% · 10 · S_n``."""
        return self.ur_pct * 10.0 * self.strn_mva


@dataclass
class PfCoupler:
    """A zero-impedance tie (``ElmCoup``, closed)."""

    uid: int
    name: str
    bus_a: int
    bus_b: int
    outserv: bool = False


@dataclass
class PfGen:  # pylint: disable=too-many-instance-attributes
    """A synchronous (``ElmSym``) or static (``ElmGenstat``) generator."""

    gtopt_class: str
    uid: int
    name: str
    bus: int
    kind: str  # sync | static
    category: str
    pmin: float
    pmax: float
    p0: float
    sgn_mva: float
    cosn: float
    kv: float
    qmin: float | None = None
    qmax: float | None = None
    vset: float | None = None
    reference: bool = False
    outserv: bool = False

    @property
    def q_limits_pu(self) -> tuple[float | None, float | None]:
        """``(q_min, q_max)`` in p.u. of the rated power ``sgn``."""
        if self.sgn_mva <= 0.0:
            return None, None
        lo = None if self.qmin is None else self.qmin / self.sgn_mva
        hi = None if self.qmax is None else self.qmax / self.sgn_mva
        return lo, hi


@dataclass
class PfLoad:
    """A load (``ElmLod``), positive P = consumption."""

    uid: int
    name: str
    bus: int
    p: float
    q: float
    outserv: bool = False


@dataclass
class PfNetwork:  # pylint: disable=too-many-instance-attributes
    """Everything written to the DGS file, plus the export bookkeeping."""

    name: str
    frequency_hz: float
    buses: list[PfBus] = field(default_factory=list)
    lines: list[PfLine] = field(default_factory=list)
    trafos: list[PfTrafo] = field(default_factory=list)
    couplers: list[PfCoupler] = field(default_factory=list)
    gens: list[PfGen] = field(default_factory=list)
    loads: list[PfLoad] = field(default_factory=list)
    skipped: list[tuple[str, str, str]] = field(default_factory=list)
    notes: Counter[str] = field(default_factory=Counter)
    point: str = ""

    def skip(self, cls: str, name: str, reason: str) -> None:
        """Record an element that is not exported."""
        self.skipped.append((cls, name, reason))
        logger.warning("%s %s not exported: %s", cls, name, reason)

    def bus_by_uid(self) -> dict[int, PfBus]:
        """Buses keyed by gtopt uid."""
        return {b.uid: b for b in self.buses}


# ── unit conversions ────────────────────────────────────────────────────


def impedance_pu(value: float, line_kv: float | None, base_mva: float) -> float:
    """Per unit on ``base_mva`` of a gtopt ``resistance`` / ``reactance``.

    ``line_kv`` is ``Line.voltage``; ``None`` means the value is already
    per unit on the system base.
    """
    if line_kv is None:
        return value
    if line_kv <= 0.0:
        raise ValueError(f"line voltage must be positive, got {line_kv}")
    return value * base_mva / (line_kv * line_kv)


def pu_to_ohm(z_pu: float, kv: float, base_mva: float) -> float:
    """Ohm at ``kv`` of an impedance in p.u. on ``base_mva``."""
    return z_pu * kv * kv / base_mva


def charging_us(q_mvar: float, kv: float) -> float:
    """Shunt susceptance [uS] of ``q_mvar`` MVAr at ``kv``: ``Q / U²``."""
    return q_mvar / (kv * kv) * 1e6


def transformer_uk_ur(
    r_pu: float, x_pu: float, strn_mva: float, base_mva: float
) -> tuple[float, float]:
    """``(uk, ur)`` [%] on the rating ``strn_mva`` of a system-base impedance."""
    scale = strn_mva / base_mva
    return math.hypot(r_pu, x_pu) * scale * 100.0, r_pu * scale * 100.0


def tap_changer(ratio: float, shift_deg: float) -> tuple[float, float]:
    """``(dutap [%], phitr [deg])`` of a one-step tap giving ``ratio∠shift``.

    PowerFactory's tap factor at ``n`` steps off neutral is
    ``1 + n · dutap/100 · e^{j·phitr}``; one step reproduces the complex
    ratio ``t·e^{jφ}`` with ``dutap·e^{j·phitr} = 100 (t·e^{jφ} - 1)``.
    """
    delta = (ratio * cmath.exp(1j * math.radians(shift_deg)) - 1.0) * 100.0
    if abs(delta) < 1e-12:
        return 0.0, 0.0
    return abs(delta), math.degrees(cmath.phase(delta))


def reactive_from_pf(p_mw: float, power_factor: float) -> float:
    """Q [MVAr] of ``p_mw`` at a signed power factor (sign = Q sign)."""
    pf = abs(power_factor)
    if pf <= 0.0 or pf >= 1.0:
        return 0.0
    return math.copysign(p_mw * math.tan(math.acos(pf)), power_factor)


def classify_generator(gen_type: str, storage: bool = False) -> tuple[str, str]:
    """``(kind, category)`` of a generator from its gtopt ``type``."""
    folded = gen_type.lower()
    if storage:
        return "static", "Storage"
    for category, keys in STATIC_CATEGORIES:
        if any(k in folded for k in keys):
            return "static", category
    for category, keys in SYNC_CATEGORIES:
        if any(k in folded for k in keys):
            return "sync", category
    return "sync", DEFAULT_SYNC_CATEGORY


def _finite(value: float | None) -> float | None:
    return None if value is None or not math.isfinite(value) else float(value)


# ── builder ────────────────────────────────────────────────────────────


@dataclass(frozen=True)
class BlockIndex:
    """0-based (scenario, stage, global block) of the exported block."""

    scenario: int
    stage: int
    block: int
    label: str


def select_block(case: GtoptCase, opts: ExportOptions) -> BlockIndex:
    """Resolve the (scenario, stage, block) UIDs of ``opts`` to indices."""
    grid = case.grid
    if opts.scenario is None:
        s_idx = 0
    elif opts.scenario in grid.scenario_uids:
        s_idx = grid.scenario_uids.index(opts.scenario)
    else:
        raise ValueError(
            f"scenario uid {opts.scenario} not in {list(grid.scenario_uids)}"
        )
    if opts.stage is None:
        t_idx = None
    else:
        uids = [st.uid for st in grid.stages]
        if opts.stage not in uids:
            raise ValueError(f"stage uid {opts.stage} not in {uids}")
        t_idx = uids.index(opts.stage)
    if opts.block is None:
        b_idx = grid.stages[t_idx].first_block if t_idx is not None else 0
    elif opts.block in grid.block_uids:
        b_idx = grid.block_uids.index(opts.block)
    else:
        raise ValueError(f"block uid {opts.block} not in {list(grid.block_uids)}")
    owner = int(grid.stage_of_block()[b_idx]) if grid.n_blocks else 0
    if t_idx is not None and owner != t_idx:
        raise ValueError(
            f"block uid {grid.block_uids[b_idx]} does not belong to stage uid "
            f"{grid.stages[t_idx].uid}"
        )
    label = (
        f"scenario {grid.scenario_uids[s_idx]}, stage {grid.stages[owner].uid}, "
        f"block {grid.block_uids[b_idx]}"
    )
    return BlockIndex(s_idx, owner, b_idx, label)


def _is_active(value: Any, stage_idx: int) -> bool:
    """``active`` flag (scalar or per-stage list) at ``stage_idx``."""
    if value is None:
        return True
    if isinstance(value, list):
        if not value:
            return True
        return bool(value[min(stage_idx, len(value) - 1)])
    return bool(value)


class _Builder:  # pylint: disable=too-many-instance-attributes
    """Single-use extraction of a :class:`PfNetwork`."""

    def __init__(
        self,
        case: GtoptCase,
        opts: ExportOptions,
        point: OperatingPoint | None,
    ) -> None:
        self.case = case
        self.opts = opts
        self.point = point
        self.at = select_block(case, opts)
        name = opts.grid_name or str(case.system.get("name") or "gtopt")
        self.net = PfNetwork(name=name, frequency_hz=opts.frequency_hz)
        self.net.point = (point.label if point else "") or self.at.label
        self.bus_ref: dict[Any, PfBus] = {}

    # -- field access ---------------------------------------------------

    def value(
        self, cls: str, elem: Mapping[str, Any], name: str, default: float = math.nan
    ) -> float:
        """``elem[name]`` at the exported (scenario, block)."""
        arr = self.case.field(cls, elem, name, default)
        return float(arr[self.at.scenario, self.at.block])

    def opt_value(self, cls: str, elem: Mapping[str, Any], name: str) -> float | None:
        """Like :meth:`value`; ``None`` when not given."""
        return _finite(self.value(cls, elem, name))

    def scalar(self, elem: Mapping[str, Any], name: str) -> float | None:
        """A plain (non-scheduled) numeric attribute."""
        value = elem.get(name)
        if isinstance(value, bool) or not isinstance(value, (int, float)):
            return None
        return _finite(float(value))

    def active(self, elem: Mapping[str, Any]) -> bool:
        """Element activation at the exported stage."""
        return _is_active(elem.get("active"), self.at.stage)

    def bus_of(self, ref: Any) -> PfBus | None:
        """Bus of a gtopt reference (uid, name or uid as string)."""
        if ref in self.bus_ref:
            return self.bus_ref[ref]
        if isinstance(ref, str) and ref.strip().lstrip("-").isdigit():
            return self.bus_ref.get(int(ref))
        return None

    # -- buses ------------------------------------------------------------

    def buses(self) -> None:
        """Terminals with their nominal voltage and bus shunts."""
        defaulted = 0
        for k, bus in enumerate(self.case.elements("bus_array")):
            uid = int(bus.get("uid", k + 1))
            name = str(bus.get("name") or f"b{uid}")
            kv = self.scalar(bus, "voltage")
            source = "bus"
            if kv is None or kv <= 0.0:
                kv = parse_bus_kv(name)
                source = "name"
            if kv is None:
                kv = self.opts.default_kv
                source = "default"
                defaulted += 1
            pf_bus = PfBus(
                uid=uid,
                name=name,
                kv=kv,
                kv_source=source,
                lat=self.scalar(bus, "lat"),
                lon=self.scalar(bus, "lon"),
                vmin_pu=self.scalar(bus, "vmin_pu"),
                vmax_pu=self.scalar(bus, "vmax_pu"),
                shunt_q=self.scalar(bus, "shunt_q") or 0.0,
                reference="reference_theta" in bus,
            )
            self.net.buses.append(pf_bus)
            self.bus_ref[uid] = pf_bus
            self.bus_ref[name] = pf_bus
        if defaulted:
            self.net.notes[f"bus voltage defaulted to {self.opts.default_kv} kV"] += (
                defaulted
            )
            logger.warning(
                "%d bus(es) without voltage: %.6g kV assumed (--default-kv); "
                "impedances keep their per-unit value",
                defaulted,
                self.opts.default_kv,
            )

    # -- branches ---------------------------------------------------------

    def branches(self) -> None:
        """Lines, transformers, ties and DC links."""
        for k, line in enumerate(self.case.elements("line_array")):
            uid = int(line.get("uid", k + 1))
            name = str(line.get("name") or f"l{uid}")
            bus_a = self.bus_of(line.get("bus_a"))
            bus_b = self.bus_of(line.get("bus_b"))
            if bus_a is None or bus_b is None:
                self.net.skip("Line", name, "bus_a / bus_b not found")
                continue
            outserv = not self.active(line)
            x_raw = self.opt_value("Line", line, "reactance")
            if x_raw is None:
                self.dc_link(line, uid, name, bus_a, bus_b, outserv)
                continue
            line_kv = self.opt_value("Line", line, "voltage")
            if line_kv is not None and line_kv <= 0.0:
                line_kv = None
            base = self.opts.base_mva
            x_pu = impedance_pu(x_raw, line_kv, base)
            r_pu = impedance_pu(
                self.opt_value("Line", line, "resistance") or 0.0, line_kv, base
            )
            rate = self.rating(line)
            tap = self.opt_value("Line", line, "tap_ratio")
            tap = tap if tap is not None and tap > 0.0 else 1.0
            shift = self.opt_value("Line", line, "phase_shift_deg") or 0.0
            gap = abs(bus_a.kv - bus_b.kv) / max(bus_a.kv, bus_b.kv)
            is_trafo = (
                str(line.get("type") or "").lower() == "transformer"
                or gap > VOLTAGE_THRESHOLD
                or abs(tap - 1.0) > 1e-12
                or abs(shift) > 1e-12
            )
            if is_trafo:
                self.trafo(uid, name, (bus_a, bus_b), (r_pu, x_pu), rate, (tap, shift))
                self.net.trafos[-1].outserv = outserv
            elif x_pu == 0.0 and r_pu == 0.0:
                self.net.couplers.append(
                    PfCoupler(uid, name, bus_a.uid, bus_b.uid, outserv)
                )
            else:
                if x_pu < 0.0:
                    self.net.notes["negative reactance (series capacitor)"] += 1
                q_mvar = self.scalar(line, "shunt_q") or 0.0
                self.net.lines.append(
                    PfLine(
                        uid=uid,
                        name=name,
                        bus_a=bus_a.uid,
                        bus_b=bus_b.uid,
                        kv=bus_a.kv,
                        r_ohm=pu_to_ohm(r_pu, bus_a.kv, base),
                        x_ohm=pu_to_ohm(x_pu, bus_a.kv, base),
                        b_us=charging_us(q_mvar, bus_a.kv),
                        rate_mva=rate,
                        outserv=outserv,
                    )
                )

    def rating(self, line: Mapping[str, Any]) -> float | None:
        """Thermal rating [MVA]: ``smax``, else the larger of the tmax."""
        smax = self.scalar(line, "smax")
        if smax is not None and smax > 0.0:
            return smax
        limits = [
            v
            for v in (
                self.opt_value("Line", line, "tmax_ab"),
                self.opt_value("Line", line, "tmax_ba"),
            )
            if v is not None
        ]
        best = max((abs(v) for v in limits), default=0.0)
        return best if best > 0.0 else None

    def trafo(  # pylint: disable=too-many-arguments,too-many-positional-arguments
        self,
        uid: int,
        name: str,
        ends: tuple[PfBus, PfBus],
        z_pu: tuple[float, float],
        rate: float | None,
        tap: tuple[float, float],
    ) -> None:
        """A two-winding transformer with the tap on its HV winding.

        gtopt's tap (``tap_ratio`` t, ``phase_shift_deg`` φ) sits at
        ``bus_a`` with the impedance toward ``bus_b`` (MATPOWER).  When
        ``bus_a`` is the LV side the from / to ends are swapped: the
        HV-side tap is ``1/t ∠ -φ`` and the impedance ``Z · t²``.
        """
        bus_a, bus_b = ends
        r_pu, x_pu = z_pu
        ratio, shift = tap
        swapped = bus_b.kv > bus_a.kv
        if swapped:
            bus_a, bus_b = bus_b, bus_a
            r_pu, x_pu = r_pu * ratio * ratio, x_pu * ratio * ratio
            ratio, shift = 1.0 / ratio, -shift
        if x_pu < 0.0:
            self.net.notes["transformer with negative reactance (|X| used)"] += 1
        strn = rate if rate is not None else self.opts.base_mva
        uk, ur = transformer_uk_ur(r_pu, x_pu, strn, self.opts.base_mva)
        du, phi = tap_changer(ratio, shift)
        self.net.trafos.append(
            PfTrafo(
                uid=uid,
                name=name,
                bus_hv=bus_a.uid,
                bus_lv=bus_b.uid,
                kv_hv=bus_a.kv,
                kv_lv=bus_b.kv,
                strn_mva=strn,
                uk_pct=uk,
                ur_pct=ur,
                tap_du_pct=du,
                tap_phi_deg=phi,
                swapped=swapped,
            )
        )

    def dc_link(  # pylint: disable=too-many-arguments,too-many-positional-arguments
        self,
        line: Mapping[str, Any],
        uid: int,
        name: str,
        bus_a: PfBus,
        bus_b: PfBus,
        outserv: bool,
    ) -> None:
        """A line without reactance: two HVDC-category static generators."""
        if self.opts.dc_link_mode == "skip":
            self.net.skip("Line", name, "DC link (no reactance), --dc-link-mode skip")
            return
        rate = self.rating(line) or 0.0
        flow = (self.point.line_flow.get(uid, 0.0)) if self.point else 0.0
        self.net.notes["DC link as a pair of static generators"] += 1
        for suffix, bus, p0 in (("dc_a", bus_a, -flow), ("dc_b", bus_b, flow)):
            self.net.gens.append(
                PfGen(
                    gtopt_class="Line",
                    uid=uid,
                    name=f"{name}_{suffix}",
                    bus=bus.uid,
                    kind="static",
                    category="HVDC",
                    pmin=-rate,
                    pmax=rate,
                    p0=p0,
                    sgn_mva=max(rate, 1.0),
                    cosn=1.0,
                    kv=bus.kv,
                    qmin=0.0,
                    qmax=0.0,
                    outserv=outserv,
                )
            )

    # -- injections -------------------------------------------------------

    def generators(self) -> None:
        """Generators and batteries with their own bus."""
        storage_gens = {
            c.get("generator") for c in self.case.elements("converter_array")
        }
        skip_types = {t.lower() for t in self.opts.skip_generator_types}
        for k, gen in enumerate(self.case.elements("generator_array")):
            uid = int(gen.get("uid", k + 1))
            name = str(gen.get("name") or f"g{uid}")
            gtype = str(gen.get("type") or "")
            if gtype.lower() in skip_types:
                self.net.skip("Generator", name, f"type {gtype!r} not exported")
                continue
            bus = self.bus_of(gen.get("bus"))
            if bus is None:
                self.net.skip("Generator", name, "bus not found")
                continue
            pmax = self.opt_value("Generator", gen, "pmax")
            if pmax is None:
                pmax = self.opt_value("Generator", gen, "capacity")
            if pmax is None:
                self.net.notes["generator without pmax / capacity (0 MW)"] += 1
                pmax = 0.0
            pmin = self.opt_value("Generator", gen, "pmin") or 0.0
            kind, category = classify_generator(
                gtype, gen.get("uid") in storage_gens or name in storage_gens
            )
            self.add_gen(
                "Generator",
                gen,
                uid,
                name,
                bus,
                (kind, category),
                (pmin, pmax),
            )
        for k, bat in enumerate(self.case.elements("battery_array")):
            uid = int(bat.get("uid", k + 1))
            name = str(bat.get("name") or f"bat{uid}")
            if bat.get("bus") is None:
                continue  # converter form: its generator / demand are exported
            bus = self.bus_of(bat.get("bus"))
            if bus is None:
                self.net.skip("Battery", name, "bus not found")
                continue
            p_dis = self.opt_value("Battery", bat, "pmax_discharge")
            if p_dis is None:
                p_dis = self.opt_value("Battery", bat, "power_capacity") or 0.0
            p_ch = self.opt_value("Battery", bat, "pmax_charge")
            p_ch = p_dis if p_ch is None else p_ch
            self.add_gen(
                "Battery", bat, uid, name, bus, ("static", "Storage"), (-p_ch, p_dis)
            )

    def add_gen(  # pylint: disable=too-many-arguments,too-many-positional-arguments
        self,
        cls: str,
        elem: Mapping[str, Any],
        uid: int,
        name: str,
        bus: PfBus,
        kind_cat: tuple[str, str],
        limits: tuple[float, float],
    ) -> None:
        """Append one generator with its rating and reactive data."""
        kind, category = kind_cat
        pmin, pmax = limits
        pf = self.scalar(elem, "power_factor")
        cosn = abs(pf) if pf else 0.0
        if not 0.0 < cosn <= 1.0:
            cosn = self.opts.sync_cosn if kind == "sync" else self.opts.static_cosn
        smax = self.scalar(elem, "smax")
        span = max(abs(pmax), abs(pmin))
        sgn = smax if smax and smax > 0.0 else span / cosn
        p0 = None
        if self.point is not None and cls == "Generator":
            p0 = self.point.generation.get(uid)
        self.net.gens.append(
            PfGen(
                gtopt_class=cls,
                uid=uid,
                name=name,
                bus=bus.uid,
                kind=kind,
                category=category,
                pmin=pmin,
                pmax=pmax,
                p0=math.nan if p0 is None else p0,
                sgn_mva=max(sgn, 1e-3),
                cosn=cosn,
                kv=bus.kv,
                qmin=self.scalar(elem, "qmin"),
                qmax=self.scalar(elem, "qmax"),
                vset=self.scalar(elem, "vset"),
                outserv=not self.active(elem),
            )
        )

    def loads(self) -> None:
        """Demands at the exported block (served load with a solution)."""
        for k, dem in enumerate(self.case.elements("demand_array")):
            uid = int(dem.get("uid", k + 1))
            name = str(dem.get("name") or f"d{uid}")
            bus = self.bus_of(dem.get("bus"))
            if bus is None:
                self.net.skip("Demand", name, "bus not found")
                continue
            lmax = self.opt_value("Demand", dem, "lmax")
            if lmax is None:
                lmax = self.opt_value("Demand", dem, "capacity") or 0.0
            p = lmax
            if self.point is not None and uid in self.point.load:
                p = self.point.load[uid]
            qload = self.opt_value("Demand", dem, "qload")
            if qload is not None:
                q = qload * (p / lmax) if lmax else qload
            else:
                q = reactive_from_pf(p, self.scalar(dem, "power_factor") or 1.0)
            self.net.loads.append(
                PfLoad(uid, name, bus.uid, p, q, outserv=not self.active(dem))
            )

    # -- operating point --------------------------------------------------

    def dispatch(self) -> None:
        """Fill missing set-points and pick the reference machine.

        With a solution, a generator without a row is at 0 MW (gtopt
        writes sparse result streams).  Without one, the in-service
        generators share the load in proportion to ``pmax`` (a load-flow
        starting point, not an optimum) and storage starts at 0 MW.  The
        reference machine (``ip_ctrl``) is the largest synchronous unit
        at a bus with ``reference_theta``, else the largest synchronous
        unit of the case.
        """
        units = [g for g in self.net.gens if g.gtopt_class != "Line"]
        load = sum(ld.p for ld in self.net.loads if not ld.outserv)
        cap = sum(max(g.pmax, 0.0) for g in units if not g.outserv)
        share = min(load / cap, 1.0) if cap > 0.0 else 0.0
        for g in units:
            if not math.isnan(g.p0):
                continue
            if self.point is not None or g.category == "Storage":
                g.p0 = 0.0
            else:
                g.p0 = max(g.pmax, 0.0) * share
        if self.point is None and units:
            self.net.notes["set-points: load shared in proportion to pmax"] += 1
        refs = {b.uid for b in self.net.buses if b.reference}
        candidates = [g for g in units if g.kind == "sync" and not g.outserv]
        at_ref = [g for g in candidates if g.bus in refs]
        pool = at_ref or candidates
        if pool:
            max(pool, key=lambda g: (g.pmax, -g.uid)).reference = True
        else:
            self.net.notes["no synchronous unit: no reference machine"] += 1

    def build(self) -> PfNetwork:
        """Run every step."""
        self.buses()
        self.branches()
        self.generators()
        self.loads()
        self.dispatch()
        return self.net


def build_network(
    case: GtoptCase,
    opts: ExportOptions | None = None,
    point: OperatingPoint | None = None,
) -> PfNetwork:
    """Bus-branch PowerFactory model of ``case`` at one block."""
    return _Builder(case, opts or ExportOptions(), point).build()


def network_summary(net: PfNetwork) -> dict[str, Any]:
    """Counts and bookkeeping of an exported network (for the report)."""
    return {
        "name": net.name,
        "operating_point": net.point,
        "buses": len(net.buses),
        "lines": len(net.lines),
        "transformers": len(net.trafos),
        "couplers": len(net.couplers),
        "generators_sync": sum(1 for g in net.gens if g.kind == "sync"),
        "generators_static": sum(1 for g in net.gens if g.kind == "static"),
        "loads": len(net.loads),
        "shunts": sum(1 for b in net.buses if abs(b.shunt_q) > 1e-12),
        "load_mw": float(np.sum([ld.p for ld in net.loads])) if net.loads else 0.0,
        "generation_mw": float(
            np.sum([g.p0 for g in net.gens if g.gtopt_class != "Line"])
        )
        if net.gens
        else 0.0,
        "skipped": [{"class": c, "name": n, "reason": r} for c, n, r in net.skipped],
        "notes": dict(net.notes),
    }
