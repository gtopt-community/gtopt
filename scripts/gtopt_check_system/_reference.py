# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Infotécnica reference: the SEN network built by ``infotec2gtopt``.

Inputs (never downloaded here):

* ``network_dir``: an ``infotec2gtopt build`` output directory
  (``network.json``, ``ac_extras.json``, ``mapping.csv``).  Buses,
  branches with R/X/ratings, units with their central and bus.
* ``cache_dir`` (optional): the ``infotec2gtopt`` Infotécnica cache,
  for the unit sheets (net capacity 11.1.6, technical minimum 11.1.7)
  and the BESS sheets (``compensadores-activos``: 16.3 kW, 16.5 kWh,
  16.9 efficiencies).  Read through the ``infotec2gtopt`` fetcher in
  offline mode.

Case bars are anchored to reference buses with the ``infotec2gtopt``
name matcher (:func:`infotec2gtopt._writer.match_names`) plus a manual
anchor table (``data/bar_anchors.csv``, keyed by case bar name and
reference bus name).
"""

from __future__ import annotations

import csv
import json
import logging
import re
from collections import defaultdict
from dataclasses import dataclass, field
from importlib import resources
from pathlib import Path
from typing import Any

from infotec2gtopt._parse import Ficha, Spec, norm
from infotec2gtopt._writer import canon, match_names, unit_index, units_for

from gtopt_check_system._electrical import Branch

logger = logging.getLogger(__name__)

INFOTECNICA_URL = "https://infotecnica.coordinador.cl"
API_URL = "https://api-infotecnica.coordinador.cl/v1"

GEN_SPECS = {
    "pmax": Spec((311,), (r"potencia maxima bruta",)),
    "pnet": Spec((), (r"capacidad maxima potencia neta efectiva",)),
    "pmin": Spec((314,), (r"potencia minima tecnica",)),
}
BESS_SPECS = {
    "p_kw": Spec((), (r"capacidad nominal potencia del banco",)),
    "e_kwh": Spec((), (r"capacidad de almacenamiento energia",)),
    "eff_ch": Spec((), (r"eficiencia de carga",)),
    "eff_dis": Spec((), (r"eficiencia de descarga",)),
}


@dataclass(frozen=True)
class RefBus:
    uid: int
    name: str
    site: str
    kv: float
    kind: str


@dataclass
class RefUnit:
    uid: int
    name: str
    central: str
    bus: int
    kind: str
    pmax: float
    pmin: float
    source_id: int | None = None
    pnet: float | None = None

    @property
    def count(self) -> int:
        """Machines of a grouped record (``TER TRAPEN (U1-U50)`` -> 50)."""
        m = GROUPED_RX.search(self.name)
        return int(m.group(2)) - int(m.group(1)) + 1 if m else 1


#: A grouped unit record: ``(U1-U50)``.
GROUPED_RX = re.compile(r"\(U(\d+)\s*-\s*U?(\d+)\)")


@dataclass
class RefCentral:
    """Units of one Infotécnica central, aggregated."""

    name: str
    units: list[RefUnit] = field(default_factory=list)

    @property
    def pmax(self) -> float:
        return sum(u.pmax for u in self.units)

    @property
    def pmax_per_machine(self) -> float | None:
        """Gross maximum if the grouped records carry the value of one
        machine (``None`` when the central has no grouped record)."""
        if all(u.count == 1 for u in self.units):
            return None
        return sum(u.pmax * u.count for u in self.units)

    @property
    def pnet(self) -> float | None:
        vals = [u.pnet for u in self.units]
        return sum(v for v in vals if v) if all(v for v in vals) else None

    @property
    def pmin_unit(self) -> float:
        vals = [u.pmin for u in self.units if u.pmin > 0]
        return min(vals) if vals else 0.0

    @property
    def pmin_sum(self) -> float:
        return sum(u.pmin for u in self.units)

    @property
    def buses(self) -> set[int]:
        return {u.bus for u in self.units}


@dataclass
class RefBess:
    """A battery bank (Infotécnica compensador activo)."""

    name: str
    substation: str
    bus: int | None
    p_mw: float | None
    e_mwh: float | None
    eff_charge: float | None
    eff_discharge: float | None
    ident: int | None = None


@dataclass
class Reference:
    """The loaded Infotécnica reference."""

    network_dir: Path
    buses: dict[int, RefBus]
    branches: list[Branch]
    units: list[RefUnit]
    mapping: list[dict[str, Any]]
    bess: list[RefBess] = field(default_factory=list)
    centrals: dict[str, RefCentral] = field(default_factory=dict)
    anchors: dict[str, set[int]] = field(default_factory=dict)
    anchor_note: dict[str, str] = field(default_factory=dict)
    sites: dict[str, list[int]] = field(default_factory=dict)
    turbines: dict[str, tuple[float, float]] = field(
        default_factory=dict
    )  # central -> (P, Q)
    #: Series capacitors (not modelled by the infotec2gtopt build):
    #: (normalised site, kV, X [Ω/phase], name).
    series_caps: list[tuple[str, float | None, float | None, str]] = field(
        default_factory=list
    )
    #: Manual bar anchors (``None``: the packaged table).
    manual_anchors: list[dict[str, str]] | None = None

    def bus_site(self, uid: int) -> str:
        b = self.buses.get(uid)
        return b.site if b else ""

    def describe(self) -> str:
        return (
            f"infotec2gtopt build {self.network_dir} ({len(self.buses)} buses, "
            f"{len(self.branches)} branches, {len(self.units)} units)"
        )


def _f(value: Any, default: float = 0.0) -> float:
    try:
        return float(value)
    except (TypeError, ValueError):
        return default


def load_reference(
    network_dir: str | Path, cache_dir: str | Path | None = None
) -> Reference:
    """Read an ``infotec2gtopt build`` directory (and the optional cache)."""
    d = Path(network_dir)
    sys_ = json.loads((d / "network.json").read_text(encoding="utf-8"))["system"]
    ext = json.loads((d / "ac_extras.json").read_text(encoding="utf-8"))
    bx = ext.get("buses", {})
    brx = ext.get("branches", {})
    ux = ext.get("units", {})
    buses: dict[int, RefBus] = {}
    for b in sys_.get("bus_array", []):
        x = bx.get(str(b["uid"]), {})
        site = x.get("site") or str(b["name"]).rsplit(" ", 1)[0]
        buses[int(b["uid"])] = RefBus(
            int(b["uid"]),
            str(b["name"]),
            site,
            _f(b.get("voltage")),
            str(x.get("kind", "")),
        )
    branches = []
    for ln in sys_.get("line_array", []):
        x = brx.get(str(ln["uid"]), {})
        if str(ln.get("active", 1)) == "0" or x.get("in_service") is False:
            continue
        kv = _f(ln.get("voltage")) or 100.0
        base = kv * kv / 100.0
        rate = _f(ln.get("tmax_ab")) or None
        sn = x.get("sn_mva")
        branches.append(
            Branch(
                key=int(ln["uid"]),
                name=str(ln["name"]),
                a=int(ln["bus_a"]),
                b=int(ln["bus_b"]),
                r=_f(ln.get("resistance")) / base,
                x=_f(ln.get("reactance")) / base,
                rate=rate,
                alt_rate=_f(sn) if sn else None,
                length_km=x.get("length_km"),
                kind=str(x.get("kind") or ln.get("type") or "line"),
            )
        )
    units = []
    for g in sys_.get("generator_array", []):
        x = ux.get(str(g["uid"]), {})
        units.append(
            RefUnit(
                uid=int(g["uid"]),
                name=str(g["name"]),
                central=str(x.get("central") or ""),
                bus=int(g["bus"]),
                kind=str(g.get("type") or x.get("kind") or ""),
                pmax=_f(g.get("pmax")),
                pmin=_f(x.get("pmin_technical", g.get("pmin"))),
                source_id=x.get("source_id"),
            )
        )
    with (d / "mapping.csv").open(newline="", encoding="utf-8") as fh:
        mapping = list(csv.DictReader(fh))
    ref = Reference(d, buses, branches, units, mapping)
    for u in units:
        if u.kind != "statcom" and u.central:
            ref.centrals.setdefault(u.central, RefCentral(u.central)).units.append(u)
    for uid, b in buses.items():
        for part in b.site.split(";"):
            ref.sites.setdefault(norm(part), []).append(uid)
    if cache_dir is not None:
        _read_cache(ref, Path(cache_dir))
    return ref


def _offline(url: str) -> bytes:
    raise OSError(f"offline: {url} is not in the cache")


def _read_cache(ref: Reference, cache_dir: Path) -> None:
    """Unit net capacity and BESS sheets from the infotec2gtopt cache."""
    # pylint: disable-next=import-outside-toplevel
    from gtopt_shared.infotecnica import InfotecnicaClient, PoliteCache

    # pylint: disable-next=import-outside-toplevel
    from infotec2gtopt._fetch import fetch

    client = InfotecnicaClient(
        PoliteCache(cache_dir, get=_offline, pause=0.0, retries=0), API_URL
    )
    flog = logging.getLogger("infotec2gtopt._fetch")
    level = flog.level
    flog.setLevel(logging.ERROR)  # missing sheets are expected in a partial cache
    try:
        raw = fetch(
            client, lists=("unidades", "compensadores_activos", "condensadores_series")
        )
    except OSError as exc:
        logger.warning("Infotécnica cache %s unusable: %s", cache_dir, exc)
        return
    finally:
        flog.setLevel(level)
    by_src = {u.source_id: u for u in ref.units if u.source_id is not None}
    for rec in raw.items("unidades"):
        rid = rec.get("id")
        u = by_src.get(int(rid)) if rid is not None else None
        if u is None:
            continue
        sheet = Ficha(raw.ficha("unidades-generadoras", rec["id"]))
        u.pnet = sheet.value(GEN_SPECS["pnet"]).value
    xspec = Spec((), (r"^8 3 4 reactancia",))
    for rec in raw.items("condensadores_series"):
        sheet = Ficha(raw.ficha("condensadores-series", rec["id"]))
        site = re.sub(r"^S/E\s+", "", str(rec.get("subestacion_nombre") or ""))
        m = re.search(r"(\d{3})\s*KV", str(rec.get("nombre") or ""), re.I)
        ref.series_caps.append(
            (
                norm(site),
                float(m.group(1)) if m else None,
                sheet.value(xspec).value,
                str(rec.get("nombre") or ""),
            )
        )
    statcom_bus = {u.name: u.bus for u in ref.units if u.kind == "statcom"}
    for rec in raw.items("compensadores_activos"):
        sheet = Ficha(raw.ficha("compensadores-activos", rec["id"]))
        vals = {k: sheet.value(s).value for k, s in BESS_SPECS.items()}
        ref.bess.append(
            RefBess(
                name=str(rec.get("nombre") or ""),
                substation=str(rec.get("subestacion_nombre") or ""),
                bus=statcom_bus.get(str(rec.get("nombre") or "")),
                p_mw=vals["p_kw"] / 1000.0 if vals["p_kw"] else None,
                e_mwh=vals["e_kwh"] / 1000.0 if vals["e_kwh"] else None,
                eff_charge=_pct(vals["eff_ch"]),
                eff_discharge=_pct(vals["eff_dis"]),
                ident=rec.get("id"),
            )
        )


def _pct(v: float | None) -> float | None:
    if v is None or v <= 0:
        return None
    return v / 100.0 if v > 1.0 else v


def read_turbines(ref: Reference, turbines_dir: str | Path) -> int:
    """Hydro turbine sheets ``u<id>.json`` (11.1.36 turbine Pnom [MW],
    13.1.8 Qmax [m3/s]) -> per central (sum P, sum Q) of the units with
    both values.  Returns the number of units read."""
    pspec = Spec((), (r"potencia nominal de la turbina",))
    qspec = Spec((), (r"caudal maximo de turbinacion",))
    by_src = {u.source_id: u for u in ref.units if u.source_id is not None}
    acc: dict[str, list[float]] = defaultdict(lambda: [0.0, 0.0])
    n = 0
    for f in sorted(Path(turbines_dir).glob("u*.json")):
        m = re.fullmatch(r"u(\d+)\.json", f.name)
        u = by_src.get(int(m.group(1))) if m else None
        if u is None:
            continue
        sheet = Ficha(json.loads(f.read_text(encoding="utf-8")))
        p, q = sheet.value(pspec).value, sheet.value(qspec).value
        if p and q and p > 0 and q > 0:
            acc[u.central][0] += p
            acc[u.central][1] += q
            n += 1
    ref.turbines = {k: (v[0], v[1]) for k, v in acc.items()}
    return n


def read_anchor_table(path: Path | None = None) -> list[dict[str, str]]:
    """Manual bar anchors: ``bar,bus_names,note`` (``;``-separated bus
    names of the reference build).  Default: the packaged table."""
    if path is None:
        text = (
            resources.files("gtopt_check_system")
            .joinpath("data/bar_anchors.csv")
            .read_text(encoding="utf-8")
        )
    else:
        text = Path(path).read_text(encoding="utf-8")
    return list(
        csv.DictReader(line for line in text.splitlines() if not line.startswith("#"))
    )


#: Suffixes of alias bars (bypass, aux, phase-shifter side, expansion).
ALIAS_RX = re.compile(r"(_BP\d|_aux|Aux\w*|_CRCA|_Desf|_exp)$")


def anchor_bars(
    ref: Reference, bar_names: list[str], manual: list[dict[str, str]] | None = None
) -> None:
    """Fill ``ref.anchors`` (case bar -> reference bus uids)."""
    rows = [dict(r, match_name="") for r in ref.mapping if r.get("kind") == "bus"]
    match_names(rows, bar_names, [])
    ref.anchors = {}
    ref.anchor_note = {}
    for r in rows:
        if r.get("match_name"):
            ref.anchors.setdefault(r["match_name"], set()).add(int(r["uid"]))
            ref.anchor_note[r["match_name"]] = "infotec2gtopt name match"
    by_name = {b.name: uid for uid, b in ref.buses.items()}
    wanted = set(bar_names)
    if manual is None:
        manual = (
            ref.manual_anchors
            if ref.manual_anchors is not None
            else read_anchor_table()
        )
    for r in manual:
        cbar = r["bar"]
        if cbar not in wanted:
            continue
        if not r.get("bus_names"):
            ref.anchors.pop(cbar, None)
            ref.anchor_note[cbar] = "no Infotécnica counterpart: " + r.get("note", "")
            continue
        uids = {by_name[n] for n in r["bus_names"].split(";") if n in by_name}
        if uids:
            ref.anchors[cbar] = uids
            ref.anchor_note[cbar] = "manual: " + r.get("note", "")
    # alias bars (X220_BP2, X220_aux) share the anchor of their base bar
    for cbar in bar_names:
        if cbar in ref.anchors:
            continue
        base = ALIAS_RX.sub("", cbar)
        for cand in (base, base + "_BP1"):
            if cand != cbar and cand in ref.anchors:
                ref.anchors[cbar] = set(ref.anchors[cand])
                ref.anchor_note[cbar] = f"alias of {cand}"
                break


def unit_central_index(ref: Reference) -> dict[str, list[dict[str, Any]]]:
    """``infotec2gtopt`` unit-key index over the mapping rows."""
    return unit_index(r for r in ref.mapping if r.get("kind") == "unit")


def centrals_for(name: str, idx: dict[str, list[dict[str, Any]]]) -> list[str]:
    """Infotécnica centrals of a case generator by the infotec2gtopt keys."""
    return sorted({str(r.get("central") or "") for r in units_for(name, idx)} - {""})


__all__ = [
    "Reference",
    "RefBess",
    "RefBus",
    "RefCentral",
    "RefUnit",
    "anchor_bars",
    "canon",
    "centrals_for",
    "load_reference",
    "read_anchor_table",
    "read_turbines",
    "unit_central_index",
]
