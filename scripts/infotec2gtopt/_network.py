# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Bus-branch AC model of the SEN rebuilt from Infotécnica records.

Topology
--------
Infotécnica connects equipment to *paños* (bays): a line section's ends
are paños (or line taps / points) named in ``tramo_extremo1/2``; a
transformer, unit, reactor or compensator points at a *conexión* that
references a paño (or a tap / bar).  Every paño belongs to a substation.
The public API does not expose which bus section a paño is switched to
(``/seccion-conexiones/`` and ``/secciones-barras/`` come back empty), so
a bus is one **(substation, voltage level)** node: bus sections of one
substation and voltage are always merged.  Voltage levels within
``bus_merge_tol`` (default 7 %, e.g. 66 / 69 kV, 13.2 / 13.8 kV) are one
bus; its nominal kV is the first one registered (bars, then lines).

Lines are the ``tramos`` (one circuit between two ends); their
``secciones`` are in series (R, X and B added).  Two-winding transformers
are branches with the off-nominal ratio of their rated voltages to the
bus voltages; three-winding transformers become a star (an internal star
bus and three legs).  Units, synchronous condensers, SVCs and active
compensators are generators (the last three with ``pmax = 0``); reactors
and capacitor banks are bus shunts (or switched reactive sources).
"""

from __future__ import annotations

import logging
import math
import re
from collections import defaultdict
from dataclasses import dataclass, field
from datetime import date
from typing import Any

from infotec2gtopt import _typical as typ
from infotec2gtopt._fetch import RawData
from infotec2gtopt._parse import (
    Ficha,
    Spec,
    Value,
    clock_to_phase_shift_deg,
    kv_from_name,
    kv_pair_from_name,
    mva_from_name,
    mvar_from_name,
    norm,
    norm_words,
    parse_date,
    parse_number,
    parse_tap_range,
    tap_range_from_steps,
    vector_group_clocks,
)
from infotec2gtopt._quality import Policy, Quality, outcome

logger = logging.getLogger(__name__)

SQRT3 = math.sqrt(3.0)


@dataclass
class BuildOptions:
    """Choices of the network builder."""

    policy: Policy = field(default_factory=Policy)
    as_of: date | None = None  # drop elements commissioned after this date
    season: str = "summer"  # summer | winter | min  (line thermal limit)
    bus_merge_tol: float = 0.07
    shunt_mode: str = "fixed"  # fixed | switched
    line_reactors: str = "elements"  # elements | ficha
    phase_shift: str = "none"  # none | vector-group
    qmin_ratio: float = 0.5  # synchronous units: qmin = -ratio * qmax
    #: Q capability of a unit whose sheet gives no usable one: "ntsycs"
    #: (the NTSyCS minimum: Art. 3-7 pf 0.92 for synchronous units,
    #: Art. 3-9 +-Q of pf 0.95 at 95 % Pnom for wind / PV / BESS, never
    #: 0-0 for an inverter unit) or "legacy" (Smax and the sheet / default
    #: power factor only).
    q_defaults: str = "ntsycs"
    implausible: str = "typical"  # typical | keep
    include_series_caps: bool = False  # not modelled (reported)
    merge_switchyards: bool = True  # see Builder._merge_switchyards
    #: Least reactance of a 3-winding star leg [% on the transformer base].
    #: The star equivalent often gives ~0 (or < 0) for the middle leg; a
    #: near-zero leg carrying an off-nominal ratio makes Newton-Raphson
    #: diverge on the real SEN, 0.5 % does not.
    min_leg_x_pct: float = 0.5
    #: User repairs (``_repair.Override`` rows: merge / tie / map_*).
    overrides: list[Any] = field(default_factory=list)
    #: Merge a small island's bus into the best-named main-island bus of
    #: the same voltage when the name score reaches ``island_min_score``.
    join_islands: bool = True
    island_min_score: float = 0.85
    #: Typical transformer between an island that is one voltage level of
    #: a substation and the substation's level in the main island.
    level_transformers: bool = True
    #: Open a transformer rated below this [MVA] that closes a loop (a
    #: 75 kVA station-service unit meshing a plant's 0.4 kV bus with a
    #: substation: 1.6 MW through it hit 90 degrees and capped the whole
    #: system at 79 % load).  0 = keep them.
    open_small_loops_mva: float = 1.0
    #: Replace a transformer impedance base that cannot be right (the
    #: impedance on the rating beyond 100 %: a base in kVA where MVA is
    #: meant) with the rating (``transformer_z_base_implausible``).
    fix_z_base: bool = True
    #: Substation names that only match a line end exactly, never as the
    #: prefix of a longer name: two registry substations are called just
    #: ``TAP OFF``, and every ``TAP OFF QUILPUE`` / ``TAP OFF ALTO
    #: HOSPICIO`` end matched them, one bus shorting Iquique, Valparaiso
    #: and Illapel 110 kV.  Empty = prefix-match every name.
    generic_site_names: tuple[str, ...] = ("TAP", "TAP OFF")
    #: A reactor / capacitor sheet rated "(Unidad Monofasica)" gives one
    #: phase of a three-phase bank: the bank is 3x (the 500 kV line
    #: reactors of Nueva Maitencillo, Nueva Cardones, Nueva Pan de Azucar
    #: and Polpaico: 25 / 58.3 MVAr sheets for the 75 / 175 MVAr line
    #: reactors their line sheets list).  False = the sheet value as is.
    single_phase_banks: bool = True
    #: A line end ``Tap: TAP MAURO C1`` with no tap record in the registry
    #: is the substation ``TAP OFF MAURO`` (else every circuit got its own
    #: unconnected tap bus: Mauro hung on one 145 km circuit at 0.6 p.u.).
    tap_name_substation: bool = True
    #: Leave out spare units (``K7Z-R``, ``R-R1``, ``KZR-1``): a spare
    #: single-phase unit or bank is not connected in normal operation.
    skip_spare_shunts: bool = True
    #: Leave out a shunt rated below 36 kV whose site has no bus at its
    #: voltage when it would land on a bus of 220 kV or more of a site
    #: with an SVC / STATCOM (the 24 kV branches of an SVC, which the SVC
    #: unit already models).  A sheet voltage below 36 kV under a name
    #: stating one of 36 kV or more is a data error: the name wins.
    skip_mv_shunt_at_hv: bool = True


@dataclass
class Bus:
    """One (substation, voltage) node."""

    uid: int
    name: str
    kv: float
    site: tuple[str, Any]
    site_name: str
    kind: str = "substation"  # substation | tap | point | star
    shunt_q: float = 0.0  # fixed shunts at 1 p.u. [MVAr], + capacitive
    charging_q: float = 0.0  # line charging lumped here [MVAr]
    barras: list[str] = field(default_factory=list)
    substation_id: int | None = None


@dataclass
class Branch:
    """A line, a 2-winding transformer or a 3-winding transformer leg."""

    uid: int
    name: str
    kind: str  # line | transformer | transformer3w
    bus_a: int
    bus_b: int
    kv: float  # reference voltage of the ohmic values (bus_a side)
    r_ohm: float
    x_ohm: float
    b_us: float = 0.0  # total charging susceptance [µS]
    rate_mva: float | None = None
    tap_ratio: float = 1.0
    tap_min: float | None = None
    tap_max: float | None = None
    tap_steps: int | None = None
    tap_side: str | None = None
    oltc: bool = False
    phase_shift_deg: float = 0.0
    vector_group: str | None = None
    in_service: bool = True
    commissioning: date | None = None
    length_km: float | None = None
    source_ids: list[int] = field(default_factory=list)
    sn_mva: float | None = None  # transformer rating used for impedances
    notes: list[str] = field(default_factory=list)


@dataclass
class Unit:
    """A generating unit or a reactive source."""

    uid: int
    name: str
    kind: str  # generator | svc | synchronous_condenser | statcom | switched_shunt
    bus: int
    pmax: float
    pmin: float = 0.0
    smax: float | None = None
    pf: float | None = None
    qmin: float | None = None
    qmax: float | None = None
    q_approx: bool = False
    vmin_pu: float | None = None
    vmax_pu: float | None = None
    kv: float | None = None
    tech: str | None = None
    central: str | None = None
    source_id: int | None = None
    commissioning: date | None = None


@dataclass
class Network:
    """The rebuilt network."""

    buses: list[Bus] = field(default_factory=list)
    branches: list[Branch] = field(default_factory=list)
    units: list[Unit] = field(default_factory=list)
    quality: Quality = field(default_factory=Quality)
    islands: list[dict[str, Any]] = field(default_factory=list)
    checks: dict[str, Any] = field(default_factory=dict)

    def bus(self, uid: int) -> Bus:
        """Bus by uid."""
        return self.buses[uid - 1]


# ---------------------------------------------------------------------------
# Field specs (concept ids from the live sheets, name patterns as fallback)
# ---------------------------------------------------------------------------

LINE = {
    "kv": Spec((1178,), (r"^1 1 tension nominal",)),
    "length": Spec((123,), (r"longitud conductor",)),
    "length_route": Spec((124,), (r"longitud estimada",)),
    "r": Spec((494,), (r"resistencia de secuencia positiva",)),
    "x": Spec((262,), (r"reactancia de secuencia positiva",)),
    "b": Spec((263,), (r"susceptancia de secuencia positiva",)),
    "i_summer": Spec((1081,), (r"limite termico permanente en verano",)),
    "i_winter": Spec((3080,), (r"limite termico permanente en invierno",)),
    "reactor_a": Spec((271,), (r"potencia nominal del reactor de linea en terminal",)),
    "reactor_b": Spec((273,), (r"potencia nominal reactor de linea terminal final",)),
    "date": Spec((1187,), (r"fecha de entrada en operacion",)),
}

TR2 = {
    "kv_hv": Spec((46,), (r"tension nominal at f f",)),
    "kv_lv": Spec((24,), (r"tension nominal bt f f",)),
    "s_nom": Spec((26,), (r"capacidad nominal at",)),
    # forced cooling: 2.2 (first stage) and 2.4 (ONAF II / OFAF II ...);
    # read apart, a "NO APLICA" 2.4 row must not hide the 2.2 value
    "s_max": Spec((25,), (r"capacidad maxima con refrigeracion forzada",)),
    "s_max2": Spec((553,), (r"capacidad nominal con refrigeracion forzada",)),
    "z": Spec((34,), (r"impedancia de secuencia positiva.*tap central",)),
    "z_base": Spec(
        (33,), (r"potencia utilizada para calcular.*positiva.*tap central",)
    ),
    "z_hi": Spec((38,), (r"impedancia de secuencia positiva.*tap maxima",)),
    "z_lo": Spec((36,), (r"impedancia de secuencia positiva.*tap minima",)),
    "pcu": Spec((), (r"perdidas en el cobre.*tap central",)),
    "tap_side": Spec((), (r"ubicacion cambiador de tap",)),
    "tap_type": Spec((), (r"tipo de cambiador de tap v en vacio",)),
    "steps": Spec((), (r"cantidad de pasos cambiador de tap",)),
    "range": Spec((), (r"rango de regulacion de tap",)),
    "step_pct": Spec((238,), (r"relacion tension tap",)),
    "vector": Spec((), (r"grupo de conexion",)),
    "state": Spec((487,), (r"estado del equipo de transformacion",)),
    "date": Spec((), (r"fecha de entrada en operacion",)),
}

TR3 = {
    "kv_h": Spec((1223,), (r"tension nominal at f f",)),
    "kv_m": Spec((101,), (r"tension nominal mt f f",)),
    "kv_l": Spec((1224,), (r"tension nominal bt f f",)),
    "s_h": Spec((1206,), (r"capacidad nominal at",)),
    "s_m": Spec((66,), (r"capacidad nominal mt",)),
    "s_l": Spec((1207,), (r"capacidad nominal bt",)),
    # forced cooling: 3.2 (first stage) and 3.3 (next stages) per winding
    "sf_h": Spec((1208,), (r"capacidad maxima con refrigeracion forzada at$",)),
    "sf_m": Spec((1209,), (r"capacidad maxima con refrigeracion forzada mt$",)),
    "sf_l": Spec((1210,), (r"capacidad maxima con refrigeracion forzada bt$",)),
    "sf2_h": Spec((1217,), (r"refrigeracion forzada at siguientes etapas",)),
    "sf2_m": Spec((1218,), (r"refrigeracion forzada mt siguientes etapas",)),
    "sf2_l": Spec((1219,), (r"refrigeracion forzada bt siguientes etapas",)),
    "z_hm": Spec((52,), (r"impedancia secuencia positiva at mt tap central",)),
    "zb_hm": Spec((51,), (r"potencia utilizada.*positiva at mt tap central",)),
    "z_ml": Spec((75,), (r"impedancia secuencia positiva mt bt tap central",)),
    "zb_ml": Spec((74,), (r"positiva mt bt tap central pbase",)),
    "z_lh": Spec((245,), (r"impedancia secuencia positiva bt at tap central",)),
    "zb_lh": Spec((246,), (r"positiva bt at tap central pbase",)),
    "pcu_hm": Spec((82,), (r"perdidas en el cobre at mt tap central",)),
    "pcu_ml": Spec((88,), (r"perdidas en el cobre mt bt tap central",)),
    "pcu_lh": Spec((85,), (r"perdidas en el cobre bt at tap central",)),
    "tap_type": Spec((242,), (r"tipo de cambiador at",)),
    "steps": Spec((1795,), (r"cantidad de pasos cambiador de tap at",)),
    "step_pct": Spec((102,), (r"relacion voltajes tap at",)),
    "vector": Spec((1230,), (r"grupo de conexion",)),
    "state": Spec((1237,), (r"estado del equipo de transformacion",)),
    "date": Spec((1236,), (r"fecha de entrada en operacion",)),
}

GEN = {
    "smax": Spec((1581,), (r"potencia aparente maxima",)),
    "pmax": Spec((311,), (r"potencia maxima bruta",)),
    "pnom": Spec((2999,), (r"potencia nominal del generador",)),
    "pmin": Spec((314,), (r"potencia minima tecnica",)),
    "kv": Spec((1417,), (r"^11 1 8 tension nominal", r"^tension nominal")),
    "pf": Spec((317,), (r"factor de potencia nominal",)),
    "vmin": Spec((618,), (r"tension minima admisible",)),
    "vmax": Spec((617,), (r"tension maxima admisible",)),
    "date": Spec((1418,), (r"fecha de entrada en operacion",)),
    "point": Spec((1580,), (r"puntos de conexion al si",)),
}

SHUNT = {
    "kv": Spec((1300, 1387), (r"tension nominal",)),
    "q_total": Spec(
        (187,),
        (
            r"capacidad total",
            r"potencia (reactiva )?total",
            r"potencia nominal",
            r"capacidad nominal",
        ),
    ),
    "q_step": Spec((196,), (r"reactivos por paso",)),
    "steps": Spec((195,), (r"numero de pasos",)),
    "q_abs": Spec((197,), (r"absorcion",)),
    "q_inj": Spec((198,), (r"inyeccion",)),
    "s": Spec((), (r"potencia aparente", r"capacidad nominal", r"potencia nominal")),
    "date": Spec((1307, 1392), (r"fecha de entrada en operacion",)),
}

_INVERTER = re.compile(r"solar|fotovolt|eolic|almacen|bater|bess|pv", re.IGNORECASE)


def _base_slip(z_pct: float, base: float, rating: float) -> bool:
    """True when the impedance base of a sheet cannot be right: the
    impedance on the rating, ``z_pct * rating / base``, beyond 100 %
    (a base in kVA where MVA is meant).  A genuinely low test base (a
    tertiary measured at a third of the rating) gives a plausible z."""
    return base > 0 and z_pct * rating / base > 100.0


def tech_type(text: Any) -> str:
    """gtopt ``type`` tag of an Infotécnica technology name."""
    t = norm(text)
    for key, tag in (
        ("hidro", "hydro"),
        ("hidra", "hydro"),
        ("solar", "solar"),
        ("fotovolt", "solar"),
        ("eolic", "wind"),
        ("almacen", "storage"),
        ("bater", "storage"),
        ("geoterm", "geothermal"),
        ("termo", "thermal"),
        ("carbon", "thermal"),
        ("diesel", "thermal"),
        ("gas", "thermal"),
        ("ciclo", "thermal"),
        ("biomasa", "thermal"),
        ("vapor", "thermal"),
        ("motor", "thermal"),
    ):
        if key in t:
            return tag
    return "other"


def _name_ends(name: str) -> tuple[str, str] | None:
    """The two end names of a line name (``"A - B 220KV C1"`` -> A, B)."""
    parts = re.split(r"\s+[-\u2013]\s+", name)
    if len(parts) != 2:
        return None
    b = re.sub(r"\s+\d+(?:[.,]\d+)?\s*kV\b.*$", "", parts[1], flags=re.IGNORECASE)
    return parts[0].strip(), b.strip()


#: spare shunt units: ``K7Z-R``, ``KZR``, ``KZR-1``, ``R-R1``, ``RESERVA``
_SPARE = re.compile(
    r"(?:\b[A-Z]*\d*Z-R\d*|\bKZR(?:-\d+)?|\bR-R\d*)(?:\s|$)|\bRESE\w*RVA\b",
    re.IGNORECASE,
)


def _bay_code(word: str) -> bool:
    """A bay code / tag after a substation name (``B1``, ``J10``, ``(50HZ)``)."""
    return bool(re.fullmatch(r"[A-Za-z]{0,3}\d+\w*|\(.*\)", word))


def _site_label(name: str) -> str:
    s = re.sub(r"^\s*(S/E|SE)\s+", "", str(name), flags=re.IGNORECASE).strip()
    return re.sub(r"\s+", " ", s)


class _Index:
    """Lookups over the raw lists."""

    def __init__(
        self,
        raw: RawData,
        generic: tuple[str, ...] = ("TAP", "TAP OFF"),
        tap_to_sub: bool = True,
    ) -> None:
        self.generic = frozenset(norm(g) for g in generic)
        self.tap_to_sub = tap_to_sub
        self.subs = {int(s["id"]): s for s in raw.items("subestaciones")}
        self.sub_by_norm: dict[str, int] = {}
        for sid, s in self.subs.items():
            self.sub_by_norm.setdefault(norm(_site_label(s.get("nombre", ""))), sid)
        self.panos = {int(p["id"]): p for p in raw.items("panos")}
        self.pano_by_nemo = {
            str(p.get("nemotecnico") or "").upper(): pid
            for pid, p in self.panos.items()
            if p.get("nemotecnico")
        }
        self.pano_by_norm: dict[str, int] = {}
        for pid, p in self.panos.items():
            self.pano_by_norm.setdefault(norm(p.get("nombre", "")), pid)
        self.conex = {int(c["id"]): c for c in raw.items("conexiones")}
        self.taps = {int(t["id"]): t for t in raw.items("taps")}
        self.tap_by_nemo = {
            str(t.get("nemotecnico") or "").upper(): tid
            for tid, t in self.taps.items()
            if t.get("nemotecnico")
        }
        self.tap_by_norm: dict[str, int] = {}
        for tid, t in self.taps.items():
            self.tap_by_norm.setdefault(norm(t.get("nombre", "")), tid)
        self.barras_by_sub: dict[int, list[dict[str, Any]]] = defaultdict(list)
        for b in raw.items("barras"):
            if b.get("id_subestacion") is not None:
                self.barras_by_sub[int(b["id_subestacion"])].append(b)
        self.barras = {int(b["id"]): b for b in raw.items("barras")}
        self._sub_norms = sorted(self.sub_by_norm, key=len, reverse=True)

    def sub_name(self, sid: int) -> str:
        return str(self.subs.get(sid, {}).get("nombre", f"S/E {sid}"))

    def site_of_pano(self, pid: int) -> tuple[str, Any] | None:
        p = self.panos.get(pid)
        if p is None or p.get("id_subestacion") is None:
            return None
        return ("sub", int(p["id_subestacion"]))

    def site_of_conexion(self, cid: Any) -> tuple[str, Any] | None:
        if cid is None:
            return None
        c = self.conex.get(int(cid))
        if c is None:
            return None
        if c.get("id_pano"):
            return self.site_of_pano(int(c["id_pano"]))
        if c.get("id_tap"):
            return ("tap", int(c["id_tap"]))
        if c.get("id_barra"):
            b = self.barras.get(int(c["id_barra"]))
            if b is not None and b.get("id_subestacion") is not None:
                return ("sub", int(b["id_subestacion"]))
        if c.get("id_punto"):
            return ("point", int(c["id_punto"]))
        return None

    def _tap_substation(self, name: str) -> int | None:
        """Substation of a tap the registry has no tap record for: ``Tap:
        TAP MAURO C1`` is the substation ``TAP OFF MAURO`` (the circuit
        suffix dropped, ``TAP`` read as ``TAP OFF``)."""
        base = re.sub(r"\s+C\d+$", "", name.strip(), flags=re.IGNORECASE)
        rest = re.sub(r"^TAP(?:\s+OFF)?\s+", "", base, flags=re.IGNORECASE)
        for k in (norm(base), norm("TAP OFF " + rest), norm("TAP " + rest)):
            if k and k not in self.generic and k in self.sub_by_norm:
                return self.sub_by_norm[k]
        return None

    def site_of_name_part(self, part: str) -> tuple[str, Any] | None:
        """Site named by one end of a line name (``"TAP OFF OESTE"``,
        ``"ALTO JAHUEL"``): a tap, else a substation."""
        key = norm(part)
        keys = [key, norm("TAP " + part), norm("TAP OFF " + part)]
        if key.startswith("tapoff"):  # "TAP OFF ESTRUCTURA N°248" names
            keys.append("tap" + key[6:])  # the tap "TAP ESTRUCTURA N°248"
        for k in keys:
            if k in self.tap_by_norm:
                return ("tap", self.tap_by_norm[k])
        return self.site_of_sub_text("S/E " + part) if key else None

    def site_of_sub_text(self, text: str) -> tuple[str, Any] | None:
        """Substation named in free text (``"S/E ALTO JAHUEL J10"``)."""
        t = re.sub(r"^\s*PA\s+", "", text.strip(), flags=re.IGNORECASE)
        words = _site_label(t).split()
        # Drop the bay code (last word) first, then try shorter prefixes.
        for k in range(len(words), 0, -1):
            key = norm(" ".join(words[:k]))
            if key in self.generic and not all(map(_bay_code, words[k:])):
                continue  # "TAP OFF" of "TAP OFF QUILPUE J1", not "TAP OFF B1"
            sid = self.sub_by_norm.get(key)
            if sid is not None:
                return ("sub", sid)
        n = norm(_site_label(t))
        for key in self._sub_norms:
            if key in self.generic and n != key:
                continue
            if len(key) >= 4 and n.startswith(key):
                return ("sub", self.sub_by_norm[key])
        return None

    def site_of_end(self, text: Any, kv: float | None = None) -> tuple[str, Any] | None:
        """Site of a line end ``"Paño : <name>/<nemo>"`` / ``"Tap: <name>"``.

        With the line voltage ``kv``, a paño whose name states another
        voltage (``"PA S/E 10A 13.8 KV"`` on a 220 kV line) is a data
        error: ``None`` is returned so the caller can try the line name."""
        if not text:
            return None
        m = re.match(r"\s*(Pa\w*|Tap|Punto)\s*:\s*(.*)$", str(text), re.IGNORECASE)
        if not m:
            return None
        kind = norm(m.group(1))
        body = m.group(2).strip()
        name, sep, nemo = body.rpartition("/")
        if not sep or " " in nemo.strip() or nemo.strip().upper() == "E":
            name, nemo = body, ""  # no "/<nemo>" suffix (only the "S/E" slash)
        name, nemo = name.strip(), nemo.strip().upper()
        if kind.startswith("pa"):
            pid = self.pano_by_nemo.get(nemo) if nemo else None
            if pid is None and name:
                pid = self.pano_by_norm.get(norm(name)) or self.pano_by_norm.get(
                    norm("PA " + name)
                )
            if pid is not None and kv:
                pkv = kv_from_name(self.panos[pid].get("nombre"))
                if pkv and abs(pkv - kv) > 0.07 * kv:
                    return None
            if pid is not None:
                site = self.site_of_pano(pid)
                if site is not None:
                    return site
            return self.site_of_sub_text(name)
        if kind == "tap":
            tid = self.tap_by_nemo.get(nemo) if nemo else None
            if tid is None:
                tid = self.tap_by_norm.get(norm(name))
            if tid is None and self.tap_to_sub:
                sub = self._tap_substation(name)
                if sub is not None:
                    return ("sub", sub)
            return ("tap", tid) if tid is not None else ("tapname", norm(name))
        return ("point", norm(name))


class _Buses:
    """Bus registry keyed by (site, voltage)."""

    def __init__(self, net: Network, idx: _Index, tol: float) -> None:
        self.net = net
        self.idx = idx
        self.tol = tol
        self.at: dict[tuple[str, Any], list[Bus]] = defaultdict(list)

    def site_name(self, site: tuple[str, Any]) -> str:
        kind, key = site
        if kind == "sub":
            return _site_label(self.idx.sub_name(int(key)))
        if kind == "tap" and int(key) in self.idx.taps:
            return str(self.idx.taps[int(key)].get("nombre", f"TAP {key}"))
        return f"{kind.upper()} {key}"

    def find(self, site: tuple[str, Any], kv: float) -> Bus | None:
        best: Bus | None = None
        for b in self.at.get(site, []):
            d = abs(b.kv - kv) / max(b.kv, kv, 1e-9)
            if d <= self.tol and (best is None or d < abs(best.kv - kv) / best.kv):
                best = b
        return best

    def get(self, site: tuple[str, Any], kv: float, kind: str | None = None) -> Bus:
        found = self.find(site, kv)
        if found is not None:
            return found
        label = self.site_name(site)
        uid = len(self.net.buses) + 1
        b = Bus(
            uid=uid,
            name=f"{label} {kv:g}",
            kv=kv,
            site=site,
            site_name=label,
            kind=kind
            or {"sub": "substation", "tap": "tap", "tapname": "tap"}.get(
                site[0], "point"
            ),
            substation_id=int(site[1]) if site[0] == "sub" else None,
        )
        self.net.buses.append(b)
        self.at[site].append(b)
        return b


class Builder:
    """Turns :class:`RawData` into a :class:`Network`."""

    def __init__(self, raw: RawData, opts: BuildOptions | None = None) -> None:
        self.raw = raw
        self.opts = opts or BuildOptions()
        self.net = Network(quality=Quality(policy=self.opts.policy))
        self.q = self.net.quality
        self._comp_sites: set[tuple[str, Any]] | None = None
        self.idx = _Index(
            raw, self.opts.generic_site_names, self.opts.tap_name_substation
        )
        self.buses = _Buses(self.net, self.idx, self.opts.bus_merge_tol)

    # -- helpers -----------------------------------------------------------

    def _val(
        self,
        kind: str,
        fname: str,
        f: Ficha,
        spec: Spec,
        typical: float | None = None,
        unit: str | None = None,
        fallback: Value | None = None,
        keep: bool = True,
    ) -> Value:
        """Ficha value after the policy; ``fallback`` (list / name data)
        then ``typical`` fill a missing one.  A value the ``fallback``
        policy removed is kept when nothing replaces it (a rejected kV
        must not drop a 750 MVA transformer from the topology).  Recorded
        in the quality."""
        orig = f.value(spec, unit)
        v, want = self.q.accept(kind, fname, orig)
        if want and fallback is not None and fallback.ok:
            v = fallback
        elif want and typical is not None and self.opts.policy.missing == "typical":
            v = Value(typical, "", "typical", v.text)
        elif keep and not v.ok and orig.ok and self.q.rule(orig.status) == "fallback":
            self.q.event(f"{kind}.{fname}.kept_no_alternative")
            v = orig
        self.q.record(kind, fname, v)
        return v

    def _tap_from_name(
        self,
        name: str,
        parts: tuple[str, str],
        site_a: tuple[str, Any],
        site_b: tuple[str, Any],
    ) -> tuple[tuple[str, Any], tuple[str, Any]]:
        """A section named ``"EST. N°86 - TAP OFF ENLACE"`` whose ends are
        the bays of the whole circuit (``ATACAMA J5`` / ``MIRAJE J6``)
        bypasses the tap (a tap or a substation named TAP ...): the end at
        the tap's place in the name becomes
        the tap (the name lists the ends in the same order).  Only a name
        part that says ``TAP`` counts (``ANTUCOYA`` is the substation, not
        ``TAP ANTUCOYA``)."""
        ends = (site_a, site_b)
        named = [
            self.idx.site_of_name_part(p) if re.match(r"TAP\b", p.upper()) else None
            for p in parts
        ]
        taps = [(i, t) for i, t in enumerate(named) if t is not None]
        if len(taps) != 1 or taps[0][1] in ends:
            return site_a, site_b
        i, tap = taps[0]
        other = self.idx.site_of_name_part(parts[1 - i])
        if other is not None and other != ends[1 - i]:
            return site_a, site_b
        self.q.event("line_tap_from_name", name)
        return (tap, site_b) if i == 0 else (site_a, tap)

    def _problem(self, name: str, problem: str, sec: dict[str, Any]) -> None:
        """Keep a line the topology lost, for the islands report."""
        self.net.checks.setdefault("line_problems", []).append(
            {
                "line": name,
                "problem": problem,
                "end1": str(sec.get("tramo_extremo1") or ""),
                "end2": str(sec.get("tramo_extremo2") or ""),
            }
        )

    def _too_new(self, d: date | None) -> bool:
        return d is not None and self.opts.as_of is not None and d > self.opts.as_of

    def _new_branch(self, **kw: Any) -> Branch:
        uid = max((b.uid for b in self.net.branches), default=0) + 1
        br = Branch(uid=uid, **kw)
        self.net.branches.append(br)
        return br

    # -- build -------------------------------------------------------------

    def build(self) -> Network:
        """Run every stage of the build."""
        self._seed_bars()
        self._lines()
        self._transformers_2w()
        self._transformers_3w()
        self._units()
        self._shunts()
        self._compensators()
        self._finish()
        return self.net

    def _seed_bars(self) -> None:
        for sid, bars in self.idx.barras_by_sub.items():
            for b in bars:
                kv = kv_from_name(b.get("nombre"))
                if kv is None or kv <= 0:
                    self.q.event("bar_without_kv", str(b.get("nombre")))
                    continue
                bus = self.buses.get(("sub", sid), kv)
                bus.barras.append(str(b.get("nombre")))

    def _lines(self) -> None:
        by_tramo: dict[int, list[dict[str, Any]]] = defaultdict(list)
        for s in self.raw.items("secciones_tramos"):
            if s.get("tramo_id") is not None:
                by_tramo[int(s["tramo_id"])].append(s)
        for tid, secs in sorted(by_tramo.items()):
            secs.sort(key=lambda s: (s.get("numero") or 0, s.get("id") or 0))
            self._line(tid, secs)

    def _line(self, tid: int, secs: list[dict[str, Any]]) -> None:
        first = secs[0]
        name = str(first.get("tramo_nombre") or first.get("nombre") or f"tramo {tid}")
        hint = kv_from_name(name)
        parts = _name_ends(name)
        site_a = self.idx.site_of_end(first.get("tramo_extremo1"), hint)
        site_b = self.idx.site_of_end(first.get("tramo_extremo2"), hint)
        if (site_a is None or site_b is None) and parts:
            got_a = site_a or self.idx.site_of_name_part(parts[0])
            got_b = site_b or self.idx.site_of_name_part(parts[1])
            if got_a is not None and got_b is not None:
                self.q.event("line_end_from_name", name)
            site_a, site_b = got_a, got_b
        if site_a is not None and site_b is not None and parts:
            site_a, site_b = self._tap_from_name(name, parts, site_a, site_b)
        if site_a is None or site_b is None:
            self.q.event("line_end_unresolved", name)
            self._problem(name, "end_unresolved", first)
            return
        chain = [site_a]
        groups: list[list[dict[str, Any]]] = [[]]
        for i, s in enumerate(secs):
            groups[-1].append(s)
            tap = self._section_tap(s, chain[-1], site_b)
            if tap is not None and i < len(secs) - 1:
                chain.append(tap)
                groups.append([])
        chain.append(site_b)
        if len(groups) > 1:
            self.q.event("line_split_at_tap", name, len(groups) - 1)
        for k, grp in enumerate(groups):
            seg = name if len(groups) == 1 else f"{name} [{k + 1}]"
            self._line_segment(seg, grp, chain[k], chain[k + 1], parts, first)

    def _section_tap(
        self, sec: dict[str, Any], start: tuple[str, Any], end: tuple[str, Any]
    ) -> tuple[str, Any] | None:
        """The tap a section of a circuit ends at, from the section name
        (``"EST. N°86 - TAP OFF ENLACE 220KV C1"``): the line is split
        there so the tap is connected (the section ends of the registry
        give the whole circuit's bays)."""
        parts = _name_ends(str(sec.get("nombre") or ""))
        if not parts or not re.match(r"TAP\b", parts[1].upper()):
            return None
        site = self.idx.site_of_name_part(parts[1])
        return site if site is not None and site not in (start, end) else None

    def _line_segment(
        self,
        name: str,
        secs: list[dict[str, Any]],
        site_a: tuple[str, Any],
        site_b: tuple[str, Any],
        parts: tuple[str, str] | None,
        first: dict[str, Any],
    ) -> None:
        hint = kv_from_name(name)
        r = x = b = 0.0
        length = 0.0
        rate: float | None = None
        kv: float | None = None
        when: date | None = None
        for s in secs:
            f = Ficha(self.raw.ficha("secciones-tramos", s["id"]))
            kv_list = Value(parse_number(s.get("tension_nominal")), "", "list")
            kv_v = self._val("line", "kv", f, LINE["kv"], fallback=kv_list)
            skv = kv_v.value or kv_from_name(s.get("nombre")) or hint
            if skv is None:
                self.q.event("line_section_without_kv", str(s.get("nombre")))
                continue
            kv = kv or skv
            ln_list = Value(parse_number(s.get("longitud_conductor")), "", "list")
            ln = self._val("line", "length_km", f, LINE["length"], fallback=ln_list)
            if not ln.ok:
                ln = f.value(LINE["length_route"])
            km = float(ln.value or 0.0) if ln.ok else 0.0
            if km <= 0:
                # keep the topology: a 1 km section of typical values
                self.q.event("line_section_length_assumed", str(s.get("nombre")))
                km = 1.0
            cls = typ.line_class(skv)
            rk = self._per_km("r", skv, f, cls.r_ohm_km, s)
            xk = self._per_km("x", skv, f, cls.x_ohm_km, s)
            bk = self._per_km("b", skv, f, cls.b_us_km, s)
            if rk is None or xk is None:
                self.q.event("line_section_dropped", str(s.get("nombre")))
                continue
            r += rk * km
            x += xk * km
            b += (bk or 0.0) * km
            length += km
            i_ka = self._thermal(f, s)
            if i_ka is not None:
                mva = SQRT3 * skv * i_ka
            else:
                mva = parse_number(s.get("capacidad_mva")) or 0.0
                if mva <= 0:
                    mva = SQRT3 * skv * cls.ampacity_ka
                    self.q.event("line_rate_typical", str(s.get("nombre")))
            rate = mva if rate is None else min(rate, mva)
            d = parse_date(f.text(LINE["date"])) or parse_date(
                s.get("fecha_inicio_operacion")
            )
            when = d if when is None or (d is not None and d > when) else when
            self._line_reactors(f, site_a, site_b, skv, s)
        if kv is None or length <= 0:
            self.q.event("line_dropped", name)
            self._problem(name, "no_voltage_or_sections", first)
            return
        if self._too_new(when):
            self.q.event("line_not_yet_commissioned", name)
            return
        bus_a = self.buses.get(site_a, kv)
        bus_b = self.buses.get(site_b, kv)
        if bus_a.uid == bus_b.uid and parts:
            alt_a = self.idx.site_of_name_part(parts[0])
            alt_b = self.idx.site_of_name_part(parts[1])
            if alt_a is not None and alt_b is not None and alt_a != alt_b:
                self.q.event("line_self_loop_fixed_by_name", name)
                bus_a = self.buses.get(alt_a, kv)
                bus_b = self.buses.get(alt_b, kv)
        if bus_a.uid == bus_b.uid:
            self.q.event("line_self_loop", name)
            self._problem(name, "self_loop", first)
            return
        self._new_branch(
            name=name,
            kind="line",
            bus_a=bus_a.uid,
            bus_b=bus_b.uid,
            kv=kv,
            r_ohm=r,
            x_ohm=x,
            b_us=b,
            rate_mva=rate,
            commissioning=when,
            length_km=length,
            source_ids=[int(s["id"]) for s in secs],
        )
        q_half = 0.5 * kv * kv * b * 1e-6
        bus_a.charging_q += q_half
        bus_b.charging_q += q_half

    def _per_km(
        self, kind: str, kv: float, f: Ficha, typical: float, s: dict[str, Any]
    ) -> float | None:
        spec = LINE[kind]
        v = self._val("line", f"{kind}_per_km", f, spec, typical)
        if not v.ok:
            return None
        val = float(v.value or 0.0)
        if v.source != "typical" and not typ.plausible(kind, kv, val):
            cable = kind in ("x", "b") and self._cable_like(f)
            self.q.event(
                f"line_{kind}_implausible{'_cable' if cable else ''}",
                f"{s.get('nombre')}: {val:g}",
            )
            if self.opts.implausible == "typical" and not cable:
                self.q.event(f"line_{kind}_implausible_replaced")
                counts = self.q.fields["line"][f"{kind}_per_km"]
                counts[outcome(v)] -= 1
                counts["typical"] += 1
                return typical
        return val

    @staticmethod
    def _cable_like(f: Ficha) -> bool:
        x = f.value(LINE["x"]).value
        b = f.value(LINE["b"]).value
        return (
            x is not None
            and b is not None
            and typ.CABLE_X.contains(x)
            and typ.CABLE_B.contains(b)
        )

    def _thermal(self, f: Ficha, s: dict[str, Any]) -> float | None:
        vals: list[float] = []
        seasons = {"summer": ("i_summer",), "winter": ("i_winter",)}.get(
            self.opts.season, ("i_summer", "i_winter")
        )
        for key in seasons:
            v = self._val("line", key, f, LINE[key], unit="kA", keep=False)
            if v.ok:
                ka = float(v.value or 0.0)
                if ka > 20.0:  # given in A
                    self.q.event("line_thermal_in_amperes", str(s.get("nombre")))
                    ka /= 1000.0
                if ka > 0.0:
                    vals.append(ka)
        return min(vals) if vals else None

    def _line_reactors(
        self,
        f: Ficha,
        site_a: tuple[str, Any],
        site_b: tuple[str, Any],
        kv: float,
        s: dict[str, Any],
    ) -> None:
        for key, site in (("reactor_a", site_a), ("reactor_b", site_b)):
            q = f.value(LINE[key]).value
            if q is None or q <= 0:
                continue
            self.q.event("line_reactor_in_ficha", str(s.get("nombre")))
            if self.opts.line_reactors == "ficha":
                self.buses.get(site, kv).shunt_q -= q

    # -- transformers ------------------------------------------------------

    @staticmethod
    def _state_in_service(text: Any) -> bool | None:
        """Ficha state -> in service (None = retired / drop)."""
        t = norm(text)
        if t.startswith("rs") or "retir" in t:
            return None
        if t.startswith("rf") or "frio" in t:
            return False
        return True

    def _transformers_2w(self) -> None:
        for rec in self.raw.items("transformadores_2d"):
            self._transformer_2w(rec)

    def _site_of(self, rec: dict[str, Any], *keys: str) -> tuple[str, Any] | None:
        if rec.get("id_subestacion") is not None:
            return ("sub", int(rec["id_subestacion"]))
        for k in keys:
            site = self.idx.site_of_conexion(rec.get(k))
            if site is not None:
                return site
        return None

    def _transformer_2w(self, rec: dict[str, Any]) -> None:
        name = str(rec.get("nombre") or f"T2 {rec.get('id')}")
        f = Ficha(self.raw.ficha("transformadores-2d", rec["id"]))
        site = self._site_of(rec, "id_conexion1", "id_conexion2")
        if site is None:
            self.q.event("transformer_site_unresolved", name)
            return
        pair = kv_pair_from_name(name)
        kv_hv = self._val(
            "transformer", "kv_hv", f, TR2["kv_hv"],
            fallback=Value(pair[0] if pair else None, "", "name"),
        ).value  # fmt: skip
        kv_lv = self._val(
            "transformer", "kv_lv", f, TR2["kv_lv"],
            fallback=Value(pair[1] if len(pair) > 1 else None, "", "name"),
        ).value  # fmt: skip
        if not kv_hv or not kv_lv:
            self.q.event("transformer_without_kv", name)
            return
        if kv_lv > kv_hv:
            kv_hv, kv_lv = kv_lv, kv_hv
        state = self._state_in_service(f.text(TR2["state"]))
        if state is None:
            self.q.event("transformer_retired", name)
            return
        when = parse_date(f.text(TR2["date"]))
        if self._too_new(when):
            self.q.event("transformer_not_yet_commissioned", name)
            return
        s_nom = self._val(
            "transformer", "s_nom", f, TR2["s_nom"],
            fallback=Value(mva_from_name(name), "", "name"),
        ).value  # fmt: skip
        s_max = max(
            (v for k in ("s_max", "s_max2") if (v := f.value(TR2[k]).value)),
            default=None,
        )
        z_pct, base = self._z_2w(f, kv_hv, s_nom or s_max)
        if base is None:
            self.q.event("transformer_without_rating", name)
            return
        pcu = f.value(TR2["pcu"]).value
        r_pct = self._r_pct(z_pct, pcu, base, kv_hv)
        x_pct = math.sqrt(max(z_pct * z_pct - r_pct * r_pct, 1e-12))
        bus_hv = self.buses.get(site, kv_hv)
        bus_lv = self.buses.get(site, kv_lv)
        if bus_hv.uid == bus_lv.uid:
            self.q.event("transformer_same_bus", name)
            return
        zb = kv_hv * kv_hv / base
        ratio = (kv_hv / kv_lv) / (bus_hv.kv / bus_lv.kv)
        br = self._new_branch(
            name=name,
            kind="transformer",
            bus_a=bus_hv.uid,
            bus_b=bus_lv.uid,
            kv=bus_hv.kv,
            r_ohm=r_pct / 100.0 * zb,
            x_ohm=x_pct / 100.0 * zb,
            rate_mva=max(v for v in (s_nom, s_max, base) if v) if s_nom else base,
            tap_ratio=round(ratio, 6),
            in_service=state,
            commissioning=when,
            source_ids=[int(rec["id"])],
            sn_mva=base,
        )
        if not state:
            self.q.event("transformer_cold_reserve_open", name)
        self._taps(br, f, TR2)
        self._vector(br, f.text(TR2["vector"]), 0)

    def _z_2w(
        self, f: Ficha, kv_hv: float, s_nom: float | None
    ) -> tuple[float, float | None]:
        z = self._val("transformer", "z_pct", f, TR2["z"], keep=False)
        if not z.ok:
            hi, lo = f.value(TR2["z_hi"]).value, f.value(TR2["z_lo"]).value
            got = [v for v in (hi, lo) if v]
            if got:
                z = Value(sum(got) / len(got), "", "derived")
        zb = f.value(TR2["z_base"]).value or s_nom
        if (
            self.opts.fix_z_base
            and zb
            and s_nom
            and z.ok
            and _base_slip(z.value or 0.0, zb, s_nom)
        ):
            # a base of 34 kVA for a 42 MVA unit (kVA / MVA slip): the
            # impedance on it is 1000x too large and isolates the bus
            self.q.event("transformer_z_base_implausible", f"{zb:g} vs {s_nom:g} MVA")
            zb = s_nom
        if not z.ok or not 0.5 <= (z.value or 0) <= 40.0:
            if z.ok:
                self.q.event("transformer_z_implausible", f"{z.value}")
            z = Value(typ.transformer_z_pct(kv_hv), "", "typical")
            self.q.event("transformer_z_typical")
        return float(z.value or 0.0), zb

    def _r_pct(
        self, z_pct: float, pcu_kw: float | None, base: float, kv: float
    ) -> float:
        if pcu_kw is not None and pcu_kw > 0:
            r = pcu_kw / (base * 1000.0) * 100.0
            if 0 < r < z_pct:
                self.q.fields["transformer"]["r_pct"]["derived"] += 1
                return r
        self.q.fields["transformer"]["r_pct"]["typical"] += 1
        xr = typ.transformer_x_over_r(kv)
        return z_pct / math.sqrt(1.0 + xr * xr)

    def _taps(self, br: Branch, f: Ficha, specs: dict[str, Spec]) -> None:
        rng = parse_tap_range(f.text(specs["range"])) if "range" in specs else None
        if rng is None:
            rng = tap_range_from_steps(
                f.text(specs["steps"]), f.text(specs["step_pct"])
            )
        side = norm(f.text(specs["tap_side"])) if "tap_side" in specs else "at"
        ttype = norm(f.text(specs["tap_type"]))
        if rng is None:
            self.q.fields["transformer"]["tap_range"]["missing"] += 1
            return
        self.q.fields["transformer"]["tap_range"]["validated"] += 1
        br.tap_steps = rng.steps - 1
        br.tap_side = "lv" if side.startswith("bt") else "hv"
        br.oltc = ttype.startswith("c")
        if br.tap_side == "hv":
            br.tap_min = round(br.tap_ratio * rng.ratio_min, 6)
            br.tap_max = round(br.tap_ratio * rng.ratio_max, 6)
        else:
            br.tap_min = round(br.tap_ratio / rng.ratio_max, 6)
            br.tap_max = round(br.tap_ratio / rng.ratio_min, 6)

    def _vector(self, br: Branch, text: Any, which: int) -> None:
        br.vector_group = str(text) if text else None
        clocks = vector_group_clocks(text)
        if not clocks:
            self.q.fields["transformer"]["vector_group"]["missing"] += 1
            return
        self.q.fields["transformer"]["vector_group"]["validated"] += 1
        clock = clocks[min(which, len(clocks) - 1)]
        br.notes.append(f"clock={clock}")
        if self.opts.phase_shift == "vector-group":
            br.phase_shift_deg = clock_to_phase_shift_deg(clock)

    def _transformers_3w(self) -> None:
        for rec in self.raw.items("transformadores_3d"):
            self._transformer_3w(rec)

    def _transformer_3w(self, rec: dict[str, Any]) -> None:
        name = str(rec.get("nombre") or f"T3 {rec.get('id')}")
        f = Ficha(self.raw.ficha("transformadores-3d", rec["id"]))
        site = self._site_of(rec, "id_conexion1", "id_conexion2", "id_conexion3")
        if site is None:
            self.q.event("transformer3w_site_unresolved", name)
            return
        trio = kv_pair_from_name(name)
        kvs = []
        for i, key in enumerate(("kv_h", "kv_m", "kv_l")):
            fb = Value(trio[i] if len(trio) > i else None, "", "name")
            kvs.append(self._val("transformer3w", key, f, TR3[key], fallback=fb).value)
        if not kvs[0] or not kvs[1]:
            self.q.event("transformer3w_without_kv", name)
            return
        kv_h, kv_m = float(kvs[0]), float(kvs[1])
        kv_l = float(kvs[2]) if kvs[2] else None
        state = self._state_in_service(f.text(TR3["state"]))
        if state is None:
            self.q.event("transformer3w_retired", name)
            return
        when = parse_date(f.text(TR3["date"]))
        if self._too_new(when):
            self.q.event("transformer3w_not_yet_commissioned", name)
            return
        s = [f.value(TR3[k]).value for k in ("s_h", "s_m", "s_l")]
        s_c = s[0] or mva_from_name(name) or max((v for v in s if v), default=None)
        # thermal rating of each winding: the largest of its nominal (ONAN)
        # and forced-cooling capacities, as for 2-winding units (``s_c``
        # stays the impedance base)
        rate = [
            max(
                (
                    v
                    for k in (f"s_{w}", f"sf_{w}", f"sf2_{w}")
                    if (v := f.value(TR3[k]).value)
                ),
                default=None,
            )
            for w in ("h", "m", "l")
        ]
        if not s_c:
            self.q.event("transformer3w_without_rating", name)
            return
        z = {}
        for pair in ("hm", "ml", "lh"):
            z[pair] = self._pair_z(f, pair, s_c, kv_h)
        zh, zm, zl = star_from_delta(z["hm"], z["ml"], z["lh"])
        bus_h = self.buses.get(site, kv_h)
        bus_m = self.buses.get(site, kv_m)
        if bus_m.uid == bus_h.uid:
            self.q.event("transformer3w_same_bus", name)
            return
        star = self.buses.get(("star", int(rec["id"])), bus_h.kv, kind="star")
        star.name = f"{name} *"
        star.site_name = bus_h.site_name
        zb = kv_h * kv_h / s_c
        clocks = vector_group_clocks(f.text(TR3["vector"]))
        legs: list[tuple[str, Bus, float, float | None, int]] = [
            ("H", bus_h, kv_h, rate[0] or s_c, -1),
            ("M", bus_m, kv_m, rate[1] or s_c, 0),
        ]
        if kv_l is not None:
            bus_l = self.buses.get(site, kv_l)
            if bus_l.uid not in (bus_h.uid, bus_m.uid):
                legs.append(("L", bus_l, kv_l, rate[2] or s_c, 1))
        zs = {"H": zh, "M": zm, "L": zl}
        for leg, bus, kv_w, leg_rate, which in legs:
            zr, zx = zs[leg]
            zmin = self.opts.min_leg_x_pct / 100.0
            if zx < zmin:
                self.q.event("transformer3w_leg_x_clamped", f"{name} {leg}")
                zx = zmin
            ratio = 1.0 if leg == "H" else (kv_h / kv_w) / (bus_h.kv / bus.kv)
            a, b = (bus.uid, star.uid) if leg == "H" else (star.uid, bus.uid)
            br = self._new_branch(
                name=f"{name} {leg}",
                kind="transformer3w",
                bus_a=a,
                bus_b=b,
                kv=bus_h.kv,
                r_ohm=max(zr, 0.0) * zb,
                x_ohm=zx * zb,
                rate_mva=leg_rate,
                tap_ratio=round(ratio, 6),
                in_service=state,
                commissioning=when,
                source_ids=[int(rec["id"])],
                sn_mva=s_c,
            )
            if leg == "H":
                self._taps(br, f, TR3)
            elif clocks:
                br.vector_group = f.text(TR3["vector"])
                clock = clocks[min(which, len(clocks) - 1)]
                br.notes.append(f"clock={clock}")
                if self.opts.phase_shift == "vector-group":
                    br.phase_shift_deg = clock_to_phase_shift_deg(clock)

    def _pair_z(
        self, f: Ficha, pair: str, s_c: float, kv: float
    ) -> tuple[float, float]:
        """(r, x) of one winding pair in p.u. on ``s_c``."""
        z = self._val("transformer3w", f"z_{pair}", f, TR3[f"z_{pair}"], keep=False)
        base = f.value(TR3[f"zb_{pair}"]).value or s_c
        if (
            self.opts.fix_z_base and z.ok and _base_slip(z.value or 0.0, base, s_c)
        ):  # see _z_2w
            self.q.event("transformer_z_base_implausible", f"{base:g} vs {s_c:g} MVA")
            base = s_c
        zv = z.value if z.ok and 0.5 <= (z.value or 0) <= 40 else None
        if zv is None:
            zv = typ.transformer_z_pct(kv)
            self.q.event("transformer3w_z_typical")
        pcu = f.value(TR3[f"pcu_{pair}"]).value
        r_pct = self._r_pct(zv, pcu, base, kv)
        x_pct = math.sqrt(max(zv * zv - r_pct * r_pct, 1e-12))
        scale = s_c / base / 100.0
        return r_pct * scale, x_pct * scale

    # -- units -------------------------------------------------------------

    def _q_capability(
        self,
        pmax: float,
        smax: float,
        smax_sheet: float | None,
        sheet_pf: float | None,
        pf: float,
        *,
        inverter: bool,
    ) -> tuple[float, str]:
        """Largest Q [MVAr] a unit delivers and the rule that gave it:
        ``sheet_pf`` (Smax and the sheet's power factor), ``smax``
        (sqrt(Smax^2 - Pmax^2) when the sheet has Smax but no power
        factor), ``ntsycs_synchronous`` / ``ntsycs_inverter`` (the
        NTSyCS minimum, see :class:`BuildOptions`), ``legacy``.  A
        power factor of 1 on the sheet is the nameplate, not a Q
        capability: the NTSyCS minimum still applies."""
        if self.opts.q_defaults == "legacy":
            return smax * math.sqrt(max(1.0 - pf * pf, 0.0)), "legacy"
        q, rule = 0.0, ""
        if sheet_pf is not None and 0.5 <= sheet_pf < 0.999:
            q, rule = smax * math.sqrt(1.0 - sheet_pf * sheet_pf), "sheet_pf"
        elif smax_sheet and smax_sheet > 1.01 * pmax:
            q, rule = math.sqrt(smax_sheet**2 - pmax**2), "smax"
        elif not inverter:
            phi = math.acos(typ.NTSYCS_PF_SYNCHRONOUS)
            q = smax_sheet * math.sin(phi) if smax_sheet else pmax * math.tan(phi)
            rule = "ntsycs_synchronous"
        if inverter:
            floor = (
                typ.NTSYCS_P_SHARE_INVERTER
                * pmax
                * math.tan(math.acos(typ.NTSYCS_PF_INVERTER))
            )
            if q < floor:
                q, rule = floor, "ntsycs_inverter"
        return q, rule

    def _units(self) -> None:
        for rec in self.raw.items("unidades"):
            self._unit(rec)

    def _unit(self, rec: dict[str, Any]) -> None:
        name = str(rec.get("nombre") or f"U {rec.get('id')}")
        fg = Ficha(self.raw.ficha("unidades-generadoras", rec["id"], "general"))
        fs = Ficha(self.raw.ficha("unidades-generadoras", rec["id"], "generadores"))
        both = Ficha([*_rows(fg), *_rows(fs)])
        tech = str(rec.get("tipo_tecnologia_nombre") or "")
        inverter = bool(_INVERTER.search(norm(tech)))
        site = self.idx.site_of_conexion(rec.get("id_conexion1"))
        point = both.text(GEN["point"])
        if site is None and point:
            site = self.idx.site_of_sub_text(str(point))
        if site is None:
            self.q.event("unit_site_unresolved", name)
            return
        when = parse_date(both.text(GEN["date"]))
        if self._too_new(when):
            self.q.event("unit_not_yet_commissioned", name)
            return
        pmax = self._val("unit", "pmax", both, GEN["pmax"]).value
        if pmax is None:
            pmax = both.value(GEN["pnom"]).value
        smax = self._val("unit", "smax", both, GEN["smax"]).value
        smax_sheet = smax
        pf_default = typ.DEFAULT_PF_INVERTER if inverter else typ.DEFAULT_PF
        pf_v = self._val("unit", "pf", both, GEN["pf"], pf_default)
        pf = pf_v.value if pf_v.value and 0.5 <= pf_v.value <= 1.0 else pf_default
        if pmax is None and smax:
            pmax = smax * pf
        if not pmax or pmax <= 0:
            self.q.event("unit_without_pmax", name)
            return
        if not smax or smax < pmax * 0.95:
            smax = pmax / pf
            self.q.event("unit_smax_derived")
        kv = self._val("unit", "kv", both, GEN["kv"]).value
        if kv is None:
            kv = kv_from_name(point)
        bus = self._unit_bus(site, kv)
        pmin = both.value(GEN["pmin"]).value or 0.0
        sheet_pf = pf_v.value if pf_v.source != "typical" else None
        q_rated, rule = self._q_capability(
            pmax, smax, smax_sheet, sheet_pf, pf, inverter=inverter
        )
        self.q.event(f"unit_q_{rule}", name)
        qmin = -q_rated if inverter else -self.opts.qmin_ratio * q_rated
        vmin = both.value(GEN["vmin"]).value
        vmax = both.value(GEN["vmax"]).value
        ukv = kv or bus.kv
        self.q.fields["unit"]["q_limits"]["derived"] += 1
        self.net.units.append(
            Unit(
                uid=len(self.net.units) + 1,
                name=name,
                kind="generator",
                bus=bus.uid,
                pmax=round(pmax, 4),
                pmin=round(min(pmin, pmax), 4),
                smax=round(smax, 4),
                pf=pf,
                qmin=round(qmin, 4),
                qmax=round(q_rated, 4),
                q_approx=True,
                vmin_pu=round(vmin / ukv, 4)
                if vmin and 0.5 < vmin / ukv < 1.0
                else None,
                vmax_pu=round(vmax / ukv, 4)
                if vmax and 1.0 < vmax / ukv < 1.5
                else None,
                kv=kv,
                tech=tech_type(tech),
                central=str(rec.get("central_nombre") or ""),
                source_id=int(rec["id"]),
                commissioning=when,
            )
        )

    def _unit_bus(self, site: tuple[str, Any], kv: float | None) -> Bus:
        if kv:
            return self.buses.get(site, kv)
        existing = self.buses.at.get(site, [])
        if existing:
            self.q.event("unit_kv_missing_site_bus")
            return max(existing, key=lambda b: b.kv)
        self.q.event("unit_kv_missing_new_bus")
        return self.buses.get(site, 13.8)

    # -- shunts and compensators -------------------------------------------

    def _shunts(self) -> None:
        for lst, element, sign, tag in (
            ("reactores", "reactores", -1.0, "reactor"),
            ("bancos_condensadores", "bancos-condensadores", 1.0, "capacitor"),
        ):
            for rec in self.raw.items(lst):
                self._shunt(rec, element, sign, tag)
        n_series = len(self.raw.items("condensadores_series"))
        if n_series:
            self.q.event("series_capacitors_not_modelled", n=n_series)

    def _shunt(self, rec: dict[str, Any], element: str, sign: float, tag: str) -> None:
        name = str(rec.get("nombre") or f"{tag} {rec.get('id')}")
        f = Ficha(self.raw.ficha(element, rec["id"]))
        site = self.idx.site_of_conexion(rec.get("id_conexion"))
        if site is None and rec.get("id_subestacion") is not None:
            site = ("sub", int(rec["id_subestacion"]))
        if site is None:
            self.q.event(f"{tag}_site_unresolved", name)
            return
        q = self._val(
            tag, "q_mvar", f, SHUNT["q_total"],
            fallback=Value(mvar_from_name(name), "", "name"),
        ).value  # fmt: skip
        if q is None:
            qs, n = f.value(SHUNT["q_step"]).value, f.value(SHUNT["steps"]).value
            q = qs * n if qs and n else None
        kv = f.value(SHUNT["kv"]).value or kv_from_name(name)
        kv_name = kv_from_name(name)
        if kv and kv_name and kv < 36.0 <= kv_name:
            # "RE S/E ANCOA KZ5 525KV 110MVAR" with a 7.2 kV sheet value
            self.q.event(f"{tag}_kv_from_name", f"{name}: {kv:g} -> {kv_name:g}")
            kv = kv_name
        if not q or q <= 0 or not kv:
            self.q.event(f"{tag}_without_q_or_kv", name)
            return
        if self._too_new(parse_date(f.text(SHUNT["date"]))):
            self.q.event(f"{tag}_not_yet_commissioned", name)
            return
        if self.opts.skip_spare_shunts and _SPARE.search(name):
            self.q.event(f"{tag}_spare_skipped", name)
            return
        if self.opts.single_phase_banks and "monofas" in norm(
            f.text(SHUNT["q_total"]) or ""
        ):
            q *= 3.0
            self.q.event(f"{tag}_single_phase_x3", name)
        bus = self._device_bus(site, kv, name)
        if (
            self.opts.skip_mv_shunt_at_hv
            and kv < 36.0
            and bus.kv >= 220.0
            and site in self._compensator_sites()
        ):
            self.q.event(f"{tag}_mv_at_hv_skipped", f"{name}: {kv:g} -> {bus.kv:g}")
            return
        # rated at kv, injected at 1 p.u. of the bus; a device moved to
        # another level of its site keeps its rating
        same_level = 0.85 * kv <= bus.kv <= kv / 0.85
        q_bus = q * (bus.kv / kv) ** 2 if same_level else q
        if self.opts.shunt_mode == "switched":
            lo, hi = (min(0.0, sign * q_bus), max(0.0, sign * q_bus))
            self._reactive(name, "switched_shunt", bus, lo, hi, rec, kv)
        else:
            bus.shunt_q += sign * q_bus
        self.q.event(f"{tag}_modelled")

    def _compensator_sites(self) -> set[tuple[str, Any]]:
        """Sites with an SVC / STATCOM / synchronous condenser record."""
        if self._comp_sites is None:
            self._comp_sites = set()
            for lst in ("cer", "condensadores_sincronos", "compensadores_activos"):
                for rec in self.raw.items(lst):
                    site = self.idx.site_of_conexion(rec.get("id_conexion"))
                    if site is None and rec.get("id_subestacion") is not None:
                        site = ("sub", int(rec["id_subestacion"]))
                    if site is not None:
                        self._comp_sites.add(site)
        return self._comp_sites

    def _device_bus(self, site: tuple[str, Any], kv: float, name: str) -> Bus:
        """Bus of a shunt / SVC: the sheet often gives the equipment's
        highest voltage (IEC Um: 123, 245, 72.5 kV) instead of the
        system's (110, 220, 66 kV), which no bus has within the merge
        tolerance.  Take the site bus at most 15 % below it rather than
        open a new, unconnected bus (``NUEVA PAN DE AZUCAR 123``)."""
        found = self.buses.find(site, kv)
        if found is not None:
            return found
        below = [b for b in self.buses.at.get(site, []) if 0.85 * kv <= b.kv < kv]
        if below:
            self.q.event(
                "device_kv_rated_mapped",
                f"{name}: {kv:g} -> {max(below, key=lambda b: b.kv).kv:g}",
            )
            return max(below, key=lambda b: b.kv)
        linked = [b for b in self.buses.at.get(site, []) if b.kind == "substation"]
        if linked:
            # no level of this voltage at the site: the highest one (a
            # reactor sheet at 123 kV in a 500/220/33 kV substation)
            to = max(linked, key=lambda b: b.kv)
            self.q.event("device_kv_not_at_site", f"{name}: {kv:g} -> {to.kv:g}")
            return to
        return self.buses.get(site, kv)

    def _reactive(
        self,
        name: str,
        kind: str,
        bus: Bus,
        qmin: float,
        qmax: float,
        rec: dict[str, Any],
        kv: float | None,
    ) -> None:
        self.net.units.append(
            Unit(
                uid=len(self.net.units) + 1,
                name=name,
                kind=kind,
                bus=bus.uid,
                pmax=0.0,
                qmin=round(qmin, 4),
                qmax=round(qmax, 4),
                kv=kv,
                tech=kind,
                source_id=int(rec["id"]) if rec.get("id") is not None else None,
            )
        )

    def _compensators(self) -> None:
        for lst, element, kind in (
            ("cer", "compensadores-estaticos-reactivos", "svc"),
            (
                "condensadores_sincronos",
                "condensadores-sincronos",
                "synchronous_condenser",
            ),
            ("compensadores_activos", "compensadores-activos", "statcom"),
        ):
            for rec in self.raw.items(lst):
                self._compensator(rec, element, kind)

    def _compensator(self, rec: dict[str, Any], element: str, kind: str) -> None:
        name = str(rec.get("nombre") or f"{kind} {rec.get('id')}")
        f = Ficha(self.raw.ficha(element, rec["id"]))
        site = self.idx.site_of_conexion(rec.get("id_conexion"))
        if site is None and rec.get("id_subestacion") is not None:
            site = ("sub", int(rec["id_subestacion"]))
        if site is None:
            self.q.event(f"{kind}_site_unresolved", name)
            return
        # the sheet unit counts: an active compensator (a battery PCS)
        # reports its rating in kW
        q_abs = self._val(kind, "q_absorb", f, SHUNT["q_abs"]).value
        q_inj = self._val(kind, "q_inject", f, SHUNT["q_inj"]).value
        q_abs = None if q_abs is None else q_abs * f.unit_factor(SHUNT["q_abs"])
        q_inj = None if q_inj is None else q_inj * f.unit_factor(SHUNT["q_inj"])
        if q_abs is None and q_inj is None:
            s = f.power(SHUNT["s"]).value or mvar_from_name(name) or mva_from_name(name)
            if s:
                q_abs, q_inj = s, s
                self.q.event(f"{kind}_q_from_rating", name)
        kv = f.value(SHUNT["kv"]).value or kv_from_name(name)
        if (q_abs is None and q_inj is None) or not kv:
            self.q.event(f"{kind}_without_q_or_kv", name)
            return
        bus = self._device_bus(site, kv, name)
        self._reactive(name, kind, bus, -abs(q_abs or 0.0), abs(q_inj or 0.0), rec, kv)

    # -- finish ------------------------------------------------------------

    def _merge_switchyards(self) -> None:
        """Join a plant's HV switchyard to the substation it really is.

        The registry sometimes lists one switchyard twice (``S/E CENTRAL
        RAPEL (ENEL GENERACION)`` 230 kV with the plant transformers,
        ``S/E RAPEL`` 220 kV with the lines).  An HV bus (>= 100 kV) that
        only transformers touch moves onto the one bus of another site
        with the same core name (no ``central``, owner, ``seccionadora``),
        a voltage within the merge tolerance and lines.  Every merge is
        logged."""
        lines: dict[int, int] = defaultdict(int)
        other: dict[int, int] = defaultdict(int)
        for br in self.net.branches:
            for end in (br.bus_a, br.bus_b):
                (lines if br.kind == "line" else other)[end] += 1
        by_core: dict[str, list[Bus]] = defaultdict(list)
        for b in self.net.buses:
            if b.kind == "substation" and lines[b.uid]:
                by_core[_core_name(b.site_name)].append(b)
        moved: dict[int, int] = {}
        for b in self.net.buses:
            if b.kind != "substation" or b.kv < 100 or lines[b.uid] or not other[b.uid]:
                continue
            cands = [
                c for c in by_core.get(_core_name(b.site_name), [])
                if c.site != b.site and abs(c.kv - b.kv) <= self.opts.bus_merge_tol * b.kv
            ]  # fmt: skip
            if len(cands) == 1:
                moved[b.uid] = cands[0].uid
                self.q.event("switchyard_merged", f"{b.name} -> {cands[0].name}")
        from infotec2gtopt._repair import move_buses  # noqa: PLC0415 - cycle

        move_buses(self.net, moved)

    def _finish(self) -> None:
        from infotec2gtopt import _repair as rep  # noqa: PLC0415 - cycle

        if self.opts.merge_switchyards:
            self._merge_switchyards()
        rep.apply_overrides(self.net, self.q, self.opts.overrides, self._new_branch)
        degree: dict[int, int] = defaultdict(int)
        for br in self.net.branches:
            degree[br.bus_a] += 1
            degree[br.bus_b] += 1
        for u in self.net.units:
            if degree[u.bus]:
                continue
            bus = self.net.bus(u.bus)
            cands = [b for b in self.buses.at.get(bus.site, []) if degree[b.uid]]
            if cands:
                dist = [_kv_distance(b, max(bus.kv, 1e-3)) for b in cands]
                to = cands[dist.index(min(dist))]
                self.q.event("unit_moved_to_connected_bus", f"{u.name} -> {to.name}")
                u.bus = to.uid
            else:
                self.q.event("unit_on_isolated_bus", u.name)
        tol = self.opts.bus_merge_tol
        if self.opts.join_islands:
            self.net.checks["island_joins"] = rep.join_islands(
                self.net, self.q, self.opts.island_min_score, tol
            )
        if self.opts.level_transformers:
            rep.add_level_transformers(self.net, self.q, self._new_branch)
        if self.opts.open_small_loops_mva > 0:
            rep.open_small_loops(self.net, self.q, self.opts.open_small_loops_mva)
        self.net.checks["islands_left"] = rep.island_rows(self.net, tol)
        self.net.islands = islands(self.net)
        self.net.checks["phase_shift_loops"] = phase_shift_consistency(self.net)


_CORE_DROP = {"central", "s", "e", "seccionadora", "subestacion", "se"}


def _core_name(site: str) -> str:
    """Site name without owner, ``central`` or ``seccionadora``."""
    words = norm_words(re.sub(r"\([^)]*\)", " ", site)).split()
    return "".join(w for w in words if w not in _CORE_DROP)


def _kv_distance(b: Bus, kv: float) -> float:
    return abs(math.log(b.kv / kv))


def _rows(f: Ficha) -> list[dict[str, Any]]:
    return [
        {
            "nombre_concepto": r.name,
            "id_concepto": r.concept_id,
            "valor_texto": r.text,
            "estado_certificacion_nombre": r.status,
            "unidad_nemo": r.unit,
        }
        for r in f.rows
    ]


def star_from_delta(
    z12: tuple[float, float], z23: tuple[float, float], z31: tuple[float, float]
) -> tuple[tuple[float, float], tuple[float, float], tuple[float, float]]:
    """Star impedances (r, x) of a 3-winding transformer from the pair
    (short-circuit) impedances on one base: ``z1 = (z12 + z31 - z23)/2``."""
    z1 = tuple(0.5 * (a + c - b) for a, b, c in zip(z12, z23, z31, strict=True))
    z2 = tuple(0.5 * (a + b - c) for a, b, c in zip(z12, z23, z31, strict=True))
    z3 = tuple(0.5 * (b + c - a) for a, b, c in zip(z12, z23, z31, strict=True))
    return (z1[0], z1[1]), (z2[0], z2[1]), (z3[0], z3[1])


class _DSU:
    def __init__(self, n: int) -> None:
        self.p = list(range(n + 1))

    def find(self, a: int) -> int:
        while self.p[a] != a:
            self.p[a] = self.p[self.p[a]]
            a = self.p[a]
        return a

    def union(self, a: int, b: int) -> None:
        self.p[self.find(a)] = self.find(b)


def islands(net: Network, in_service_only: bool = True) -> list[dict[str, Any]]:
    """Connected components, largest first: size, kV levels, units, pmax."""
    dsu = _DSU(len(net.buses))
    for br in net.branches:
        if br.in_service or not in_service_only:
            dsu.union(br.bus_a, br.bus_b)
    comp: dict[int, list[int]] = defaultdict(list)
    for b in net.buses:
        if b.kind != "merged":
            comp[dsu.find(b.uid)].append(b.uid)
    units_at: dict[int, list[Unit]] = defaultdict(list)
    for u in net.units:
        units_at[dsu.find(u.bus)].append(u)
    out: list[dict[str, Any]] = []
    for root, members in comp.items():
        us = units_at.get(root, [])
        out.append(
            {
                "buses": len(members),
                "kv": sorted({net.bus(m).kv for m in members}, reverse=True)[:6],
                "units": len(us),
                "pmax_mw": round(sum(u.pmax for u in us), 1),
                "example": net.bus(members[0]).name,
                "bus_uids": members if len(members) <= 20 else members[:20],
            }
        )
    out.sort(key=lambda i: (-i["buses"], -i["pmax_mw"]))
    return out


def phase_shift_consistency(net: Network) -> dict[str, int]:
    """Check that vector-group shifts are consistent around every loop.

    A spanning forest carries a potential (accumulated clock shift) per
    bus; a non-tree transformer branch whose clock does not match the
    potential difference closes an inconsistent loop (which, if the
    shifts were emitted, would drive a circulating flow)."""
    pot: dict[int, int] = {}
    adj: dict[int, list[tuple[int, int, int]]] = defaultdict(list)
    for br in net.branches:
        if not br.in_service:
            continue
        clock = 0
        for n in br.notes:
            if n.startswith("clock="):
                clock = int(n[6:])
        adj[br.bus_a].append((br.bus_b, clock, br.uid))
        adj[br.bus_b].append((br.bus_a, -clock, br.uid))
    tree: set[int] = set()
    for b in net.buses:
        if b.uid in pot:
            continue
        pot[b.uid] = 0
        stack = [b.uid]
        while stack:
            a = stack.pop()
            for nb, c, uid in adj[a]:
                if nb not in pot:
                    pot[nb] = (pot[a] + c) % 12
                    tree.add(uid)
                    stack.append(nb)
    bad = 0
    loops = 0
    for br in net.branches:
        if not br.in_service or br.uid in tree:
            continue
        loops += 1
        clock = next((int(n[6:]) for n in br.notes if n.startswith("clock=")), 0)
        if (pot[br.bus_a] + clock - pot[br.bus_b]) % 12:
            bad += 1
    return {"loops": loops, "inconsistent": bad}


def build_network(raw: RawData, opts: BuildOptions | None = None) -> Network:
    """Rebuild the AC network from fetched records."""
    return Builder(raw, opts).build()
