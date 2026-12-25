# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The audited gtopt case: buses, lines, generators, batteries, turbines.

Reads only the gtopt files (planning JSON + the ``<Class>/<field>``
tables it references), whatever converter wrote them.  Schedule fields
(``pmax``, ``tmax_ab``, ...) are reduced over the horizon with
:class:`gtopt_shared.field_sched.StageSchedResolver`: ``*_max`` is the
largest stage value, ``*_first`` the first stage.
"""

from __future__ import annotations

import json
import math
import re
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from gtopt_shared.case_files import load_case_planning
from gtopt_shared.field_sched import StageSchedResolver

#: System base of the per-unit values of the report [MVA].
BASE_MVA = 100.0


@dataclass(frozen=True)
class CaseBus:
    uid: int
    name: str
    voltage: float | None


@dataclass
class CaseLine:
    uid: int
    name: str
    bus_a: str
    bus_b: str
    kv: float | None  # nominal kV (line voltage, else the larger bus kV)
    r_pu: float | None  # p.u. on BASE_MVA
    x_pu: float | None
    tmax_ab: float | None  # largest stage value [MW]
    tmax_ba: float | None
    tmax_normal_ab: float | None = None
    tmax_normal_ba: float | None = None
    use_losses: bool = False
    active: bool = True
    description: str = ""
    voltage: float | None = None  # the line's own ``voltage`` field (impedance base)
    r_raw: float | None = None  # ``resistance`` as written in the case
    x_raw: float | None = None
    #: Penalised band between ``tmax_normal`` and ``tmax`` (a soft cap:
    #: the ratings are a modelling envelope, not the thermal rating).
    soft_cap: bool = False

    @property
    def tmax(self) -> float | None:
        vals = [v for v in (self.tmax_ab, self.tmax_ba) if v is not None]
        return max(vals) if vals else None

    def ohm(self, value_pu: float | None) -> float | None:
        """A p.u. impedance in Ω at the nominal kV."""
        if value_pu is None or not self.kv:
            return None
        return value_pu * self.kv * self.kv / BASE_MVA


@dataclass
class CaseGenerator:
    uid: int
    name: str
    bus: str
    type: str
    pmax: float | None  # largest stage value [MW]
    pmax_first: float | None
    pmin: float | None
    capacity: float | None
    commitment_pmin: float | None = None
    description: str = ""
    #: ``Generator.lossfactor``: the share of generation that does not
    #: reach the bus (station service, when a converter models it so).
    lossfactor: float | None = None


@dataclass
class CaseBattery:
    uid: int
    name: str
    bus: str
    emax: float | None
    pmax_discharge: float | None
    pmax_charge: float | None
    input_efficiency: float | None
    output_efficiency: float | None
    description: str = ""


@dataclass
class CaseTurbine:
    name: str
    generator: str
    production_factor: float | None


@dataclass
class SystemCase:
    """The elements of a gtopt case the checker compares."""

    path: Path
    name: str
    source_format: str
    buses: dict[str, CaseBus] = field(default_factory=dict)
    lines: list[CaseLine] = field(default_factory=list)
    generators: list[CaseGenerator] = field(default_factory=list)
    batteries: list[CaseBattery] = field(default_factory=list)
    turbines: list[CaseTurbine] = field(default_factory=list)
    missing_tables: list[str] = field(default_factory=list)


def _num(value: Any) -> float | None:
    if isinstance(value, bool) or value is None:
        return None
    if isinstance(value, (int, float)) and math.isfinite(float(value)):
        return float(value)
    return None


def _peak(vals: list[float | None]) -> float | None:
    got = [v for v in vals if v is not None]
    return max(got) if got else None


def _first(vals: list[float | None]) -> float | None:
    return next((v for v in vals if v is not None), None)


def detect_source_format(planning: dict[str, Any], case_dir: Path) -> str:
    """``plp`` / ``plexos`` / ``gtopt``: from the case metadata only
    (``system.version``, the converter state snapshot next to the JSON,
    element descriptions)."""
    sys_ = planning.get("system", {}) or {}
    version = str(sys_.get("version") or "").lower()
    for tag in ("plp", "plexos"):
        if f"{tag}2gtopt" in version or (case_dir / f"{tag}2gtopt_state.json").exists():
            return tag
    for arr in ("bus_array", "generator_array"):
        for el in (sys_.get(arr) or [])[:5]:
            desc = str(el.get("description") or "")
            if desc.startswith("PLEXOS"):
                return "plexos"
    return "gtopt"


def impedance_pu(
    value: Any, voltage: float | None, units: str | None, base_mva: float
) -> float | None:
    """A line R or X in p.u. on :data:`BASE_MVA` under the gtopt unit
    rule (``model_options.line_impedance_units``): Ω on ``voltage`` kV
    when the line has a voltage, else p.u. on ``ac_check_base_mva``
    (``"pu"``) or on 1 MVA (V = 1, the legacy per-line rule)."""
    z = _num(value)
    if z is None:
        return None
    if voltage:
        return z * BASE_MVA / (voltage * voltage)
    if units == "pu":
        return z * BASE_MVA / base_mva
    return z * BASE_MVA


def _bus_name(ref: Any, by_uid: dict[int, str]) -> str:
    if isinstance(ref, str):
        return ref
    if isinstance(ref, (int, float)) and not isinstance(ref, bool):
        return by_uid.get(int(ref), str(ref))
    return ""


def load_case(path: str | Path) -> SystemCase:
    """Read a gtopt planning JSON (and its input tables)."""
    p = Path(path)
    planning = load_case_planning(p)
    if not isinstance(planning, dict) or not isinstance(planning.get("system"), dict):
        raise ValueError(f"{p}: not a gtopt planning JSON (no 'system')")
    return case_from_planning(planning, p)


def _case_name(name: Any, path: Path) -> str:
    """The system name, else the file stem (converters often write the
    generic ``case``)."""
    text = str(name or "").strip()
    return path.stem if text.lower() in ("", "case", "system") else text


def case_from_planning(planning: dict[str, Any], path: Path) -> SystemCase:
    """Build the :class:`SystemCase` of an already loaded planning."""
    case_dir = path.parent
    sys_ = planning["system"]
    opts = planning.get("options", {}) or {}
    mopts = opts.get("model_options", {}) or {}
    units = mopts.get("line_impedance_units")
    base = _num(mopts.get("ac_check_base_mva")) or BASE_MVA
    res = StageSchedResolver.from_planning(planning, case_dir)
    case = SystemCase(
        path=path,
        name=_case_name(sys_.get("name"), path),
        source_format=detect_source_format(planning, case_dir),
    )
    by_uid: dict[int, str] = {}
    for b in sys_.get("bus_array") or []:
        name = str(b.get("name") or b.get("uid"))
        uid = int(b.get("uid", len(by_uid) + 1))
        by_uid[uid] = name
        case.buses[name] = CaseBus(uid, name, _num(b.get("voltage")))
    for ln in sys_.get("line_array") or []:
        case.lines.append(_line(ln, by_uid, case, res, units, base))
    commit = _commitment_pmin(sys_, res)
    for g in sys_.get("generator_array") or []:
        uid = int(g.get("uid", 0))
        pmax = res.per_stage("Generator", g.get("pmax", g.get("capacity")), uid)
        pmin = res.per_stage("Generator", g.get("pmin"), uid)
        case.generators.append(
            CaseGenerator(
                uid=uid,
                name=str(g.get("name") or uid),
                bus=_bus_name(g.get("bus"), by_uid),
                type=str(g.get("type") or ""),
                pmax=_peak(pmax),
                pmax_first=_first(pmax),
                pmin=_peak(pmin),
                capacity=_num(g.get("capacity")),
                commitment_pmin=commit.get(str(g.get("name"))) or commit.get(str(uid)),
                description=str(g.get("description") or ""),
                lossfactor=_peak(res.per_stage("Generator", g.get("lossfactor"), uid)),
            )
        )
    for b in sys_.get("battery_array") or []:
        uid = int(b.get("uid", 0))
        pdis = res.per_stage("Battery", b.get("pmax_discharge"), uid)
        pch = res.per_stage("Battery", b.get("pmax_charge"), uid)
        emax = res.per_stage("Battery", b.get("emax", b.get("capacity")), uid)
        case.batteries.append(
            CaseBattery(
                uid=uid,
                name=str(b.get("name") or uid),
                bus=_bus_name(b.get("bus"), by_uid),
                emax=_peak(emax),
                pmax_discharge=_peak(pdis),
                pmax_charge=_peak(pch),
                input_efficiency=_num(b.get("input_efficiency")),
                output_efficiency=_num(b.get("output_efficiency")),
                description=str(b.get("description") or ""),
            )
        )
    gen_by_uid = {g.uid: g.name for g in case.generators}
    for t in sys_.get("turbine_array") or []:
        case.turbines.append(
            CaseTurbine(
                name=str(t.get("name") or ""),
                generator=_bus_name(t.get("generator"), gen_by_uid),
                production_factor=_peak(
                    res.per_stage("Turbine", t.get("production_factor"), t.get("uid"))
                ),
            )
        )
    case.missing_tables = sorted(res.missing_files)
    return case


def _line(
    ln: dict[str, Any],
    by_uid: dict[int, str],
    case: SystemCase,
    res: StageSchedResolver,
    units: str | None,
    base: float,
) -> CaseLine:
    uid = int(ln.get("uid", 0))
    a, b = _bus_name(ln.get("bus_a"), by_uid), _bus_name(ln.get("bus_b"), by_uid)
    volt = _peak(res.per_stage("Line", ln.get("voltage"), uid))
    bus_kv: list[float] = [
        v for x in (a, b) if x in case.buses and (v := case.buses[x].voltage)
    ]
    # A line voltage that is no bus voltage (PLEXOS p.u. lines carry the
    # 10 kV = sqrt(100 MVA) trick) is an impedance base, not a level.
    kv = volt if volt and (not bus_kv or volt >= 0.5 * min(bus_kv)) else None
    kv = kv or (max(bus_kv) if bus_kv else None)
    r_raw = _peak(res.per_stage("Line", ln.get("resistance"), uid))
    x_raw = _peak(res.per_stage("Line", ln.get("reactance"), uid))
    act = res.per_stage("Line", ln.get("active", 1), uid, default=1.0)
    losses = bool(ln.get("use_line_losses")) or (
        str(ln.get("line_losses_mode") or "none") not in ("none", "")
    )
    return CaseLine(
        uid=uid,
        name=str(ln.get("name") or uid),
        bus_a=a,
        bus_b=b,
        kv=kv,
        r_pu=impedance_pu(r_raw, volt, units, base),
        x_pu=impedance_pu(x_raw, volt, units, base),
        tmax_ab=_peak(res.per_stage("Line", ln.get("tmax_ab"), uid)),
        tmax_ba=_peak(res.per_stage("Line", ln.get("tmax_ba"), uid)),
        tmax_normal_ab=_peak(res.per_stage("Line", ln.get("tmax_normal_ab"), uid)),
        tmax_normal_ba=_peak(res.per_stage("Line", ln.get("tmax_normal_ba"), uid)),
        use_losses=losses,
        active=any((v or 0) > 0 for v in act),
        description=str(ln.get("description") or ""),
        voltage=volt,
        r_raw=r_raw,
        x_raw=x_raw,
        soft_cap=ln.get("overload_penalty") is not None
        and ln.get("tmax_normal_ab") is not None,
    )


def _commitment_pmin(sys_: dict[str, Any], res: StageSchedResolver) -> dict[str, float]:
    """Technical minimum of committed units (``Commitment.pmin``), keyed
    by generator name and uid."""
    out: dict[str, float] = {}
    for c in sys_.get("commitment_array") or []:
        pmin = _peak(res.per_stage("Commitment", c.get("pmin"), c.get("uid")))
        gen = c.get("generator")
        if pmin is not None and gen is not None:
            out[str(gen)] = pmin
    return out


def kv_from_bus_name(name: str) -> float | None:
    """``Cardones220_BP1`` -> 220.0 (PLP / PLEXOS bar naming)."""
    m = re.search(r"(\d{2,3})(?=(_|aux|Aux|$|[A-Z]))", name)
    return float(m.group(1)) if m else None


def dump_case_summary(case: SystemCase) -> str:
    """One-line JSON summary (counts) for logs."""
    return json.dumps(
        {
            "name": case.name,
            "source_format": case.source_format,
            "buses": len(case.buses),
            "lines": len(case.lines),
            "generators": len(case.generators),
            "batteries": len(case.batteries),
            "turbines": len(case.turbines),
        }
    )
