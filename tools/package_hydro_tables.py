#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Build the plp2gtopt packaged hydro tables from the analysis tables.

Inputs (the internal analysis tables, written by
``tools/estimate_water_travel_times.py`` and the regulation-pond research):

* ``water_travel_times_recalibrated.csv`` + ``travel_times_recalibrated.csv``
  (the recalibrated celerity model)
                           -> ``scripts/gtopt_shared/data/hydro_network/water_travel_times.csv``
* ``regulation_ponds.csv`` (inventory) + ``regulation_ponds_final.csv``
  (owner values: win for volumes and classes) + ``real_production_factors.csv``
  (production factors: win over the other two)
                           -> ``scripts/gtopt_shared/data/hydro_network/regulation_ponds.csv``
                           -> ``scripts/gtopt_expand/templates/ror_equivalence.csv``
                              (documented ponds with E >= 0.5 MWh)
* ``topology_review.csv``  -> ``scripts/gtopt_shared/data/hydro_network/topology_override.csv``
* (constants here)         -> ``scripts/gtopt_shared/data/hydro_network/own_inflow_ratio.csv``

Usage::

    python tools/package_hydro_tables.py           # (re)write the tables
    python tools/package_hydro_tables.py --check   # exit 1 when out of sync

``tools/test_package_hydro_tables.py`` keeps the packaged copies in sync.
"""

from __future__ import annotations

import argparse
import csv
import importlib
import io
import re
import sys
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[1]
ANALYSIS = ROOT / "docs" / "analysis" / "hydro_travel_time"
PACKAGE_REL = "scripts/gtopt_shared/data/hydro_network"
PACKAGE = ROOT / PACKAGE_REL
ROR_TEMPLATE_REL = "scripts/gtopt_expand/templates/ror_equivalence.csv"
#: Pond energy [MWh] a documented pond needs for the RoR whitelist (the
#: ``--ror-as-reservoirs-min-mwh`` default).
ROR_MIN_MWH = 0.5

TRAVEL_COLUMNS = [
    "element",
    "link",
    "travel_time_h",
    "travel_mode",
    "travel_buffers",
    "initial_transit_flow_m3s",
    "basin",
    "topology",
    "relevance",
    "source",
    "confidence",
    "tau_source",
]
POND_COLUMNS = [
    "plant",
    "regulation_volume_hm3",
    "regulation_vmin_hm3",
    "regulation_cycle",
    "regulation_energy_mwh",
    "real_production_factor",
    "regulation_class",
    "usable_volume_hm3",
    "regulation_note",
    "source",
]
ROR_COLUMNS = [
    "name",
    "vmax_hm3",
    "vmin_hm3",
    "production_factor",
    "pmax_mw",
    "enabled",
    "description",
]
OVERRIDE_COLUMNS = [
    "kind",
    "plant",
    "downstream",
    "waterway",
    "canal_from",
    "canal_to",
    "subtract_inflow",
    "own_inflow",
    "apply",
    "plant_pf",
    "downstream_pf",
    "basin",
    "verdict",
    "note",
]

_NAME = r"([A-Za-z0-9_\-]+)"
#: Owner decisions for canal inserts: ``plant -> (own_inflow, note)``.
#: The others are zeroed: their PLP series is the canal water itself.
INSERT_OWN_INFLOW = {
    "LIRCAY": (
        "monthly_ratio",
        (
            "owner 2026-12-08: LIRCAY's PLP series is its generation / pf and "
            "holds the Canal Maule Norte Bajo water (the canal is an LP variable "
            "routed in): own = PLP series x the river-only monthly ratio of "
            "own_inflow_ratio.csv (DGA, validation_plan.md (e4392fa8f9) §14; "
            "about 3.3 m3/s, 104 hm3/yr, an upper bound)"
        ),
    ),
}
#: ``plant -> (ratio by month 1-12, source)``: river-only share of the PLP
#: own-inflow series (``own_inflow = monthly_ratio``).
OWN_INFLOW_RATIO: dict[str, tuple[tuple[float, ...], str]] = {
    "LIRCAY": (
        (0.0, 0.0, 0.16, 0.48, 0.49, 0.46, 0.47, 0.39, 0.3, 0.22, 0.01, 0.0),
        (
            "DGA via CR2 (07374001 Río Lircay en Puente Las Rastras, 07374002/3 "
            "Canal Maule Norte Bajo secciones 1/2): (PLP - canal MNB-1) / PLP, 0 when the canal alone "
            "explains the PLP series (Dec-Feb); PLP months are hydrological "
            "(month 1 = April); "
            "an internal design note (e4392fa8f9) §14"
        ),
    ),
}
RATIO_COLUMNS = ["plant", "month", "ratio", "source"]
#: An Infotécnica 13.1.8 reservoir name that is a real storage (not a
#: bocatoma, not "No aplica").
_OWN_RESERVOIR = re.compile(
    r"\b(embalse|lago|laguna|estanque|tranque)\b", re.IGNORECASE
)
_SERIES = re.compile(rf"override: {_NAME} turbined\+spill -> {_NAME}")
_CANAL = re.compile(
    rf"route {_NAME} turbined flow \(today -> {_NAME} drain\) into {_NAME}"
)


def _read(path: Path) -> list[dict[str, str]]:
    with open(path, newline="", encoding="utf-8") as fh:
        return list(csv.DictReader(fh))


def _num(text: str | None) -> float | None:
    try:
        return float((text or "").replace(",", "."))
    except ValueError:
        return None


def _fmt(value: float | None) -> str:
    return "" if value is None else f"{value:.6g}"


#: Reservoirs with NO spill and NO rebalse (owner rule; plp2gtopt
#: ``_DRAIN_KILLED_RESERVOIRS``): their spill rows leave the table.
NO_SPILL_RESERVOIRS = frozenset({"ELTORO"})

#: The recalibrated travel-time model (celerity, restitution -> intake
#: distances, Jarrett for steep reaches, canals 2.55 m/s; LOO MAE 0.14 h):
#: the table in loader columns, and the per-link detail (L, S, v, c, Fr, τ,
#: class).  See ``travel_times.md`` §"Recalibration".
RECALIBRATED_TABLE = "water_travel_times_recalibrated.csv"
RECALIBRATED_DETAIL = "travel_times_recalibrated.csv"
RECAL = "recalibrated celerity model (Jarrett + kinematic, alpha 0.97, canal 2.55 m/s)"
#: Links whose L exceeds the calibrated range (all points <= 25 km).
EXTRAPOLATED_LINKS = frozenset({"L064", "L135", "L142", "L152", "L049"})
_TAU_SOURCE = {
    "measured": "measured",
    "recalibrated-geometric": "recalibrated-geometric",
    "recalibrated-geometric (corrected L)": "L-corrected",
    "unresolved (recalibrated-geometric)": "unresolved",
    "zero (same site / pressurised / offtake)": "zero",
}
_HASA = (
    "HASA diagram, CEN Infotécnica u784 doc 2619 "
    "(internal Juncal–Los Quilos check note)"
)
#: ``(element, link) -> (travel_time_h, tau_source, source)``: corrections
#: on top of the recalibrated table (owner/coordinator review 2026-12-09).
RECAL_FIXES: dict[tuple[str, str], tuple[str, str, str]] = {
    ("JUNCAL", "turbined"): (
        "0",
        "zero",
        (
            "document: Juncal and Blanco are the two units of ONE powerhouse "
            "(Central Aconcagua) discharging AT Bocatoma Aconcagua, the Canal "
            f"Aconcagua (CANACO) intake; {_HASA}"
        ),
    ),
    ("BLANCO", "turbined"): (
        "0",
        "zero",
        (
            "document: same powerhouse as JUNCAL (Central Aconcagua), discharging "
            f"at Bocatoma Aconcagua; {_HASA}"
        ),
    ),
    ("CANACO_gen_57_59", "waterway"): (
        "1.5",
        "measured",
        (
            "measured (1.25-1.5 h): CEN 15-min meters (Plabacom 2505-2608), "
            "Juncal -> Los Quilos ~1.5 h end to end (xcorr 1.25-1.5 in every "
            "season; 122 events, peak 1.5 h), all of it on the Canal Aconcagua "
            f"(11 km, 14 m3/s); {_HASA}"
        ),
    ),
    ("CANCOLOR_gen_58_59", "waterway"): (
        "1.0",
        "L-corrected",
        f"Canal Colorado 7 m3/s, 7.5 km ({_HASA}); {RECAL}",
    ),
    ("CANCHAC_gen_60_61", "waterway"): (
        "1.5",
        "L-corrected",
        (
            "joins the Chacabuquito adduction (13.25 km, 2.95 km in tunnel; "
            f"{_HASA}); {RECAL}"
        ),
    ),
    ("BLANCO_ver_56_57", "waterway"): (
        "1.0",
        "L-corrected",
        (
            "L to verify: the real Blanco spill reach is ~8-9 km of river (Río "
            "Blanco to the Aconcagua), not the 0.5 h of the plant-based route; "
            f"{RECAL}"
        ),
    ),
    ("LA_CONFLUENCIA", "turbined"): (
        "0",
        "unresolved",
        (
            "unresolved: the meter lag 0 h (L120) is coordinated dispatch (same "
            "owner, the La Higuera response starts 0.25-0.5 h BEFORE the La "
            "Confluencia step); per the IFC ESRS La Confluencia discharges into "
            "the La Higuera conduction, so 0 h holds if that conduction is "
            "pressurised (the river-path model gives 1.85 h); kept at 0, flagged"
        ),
    ),
}


def _is_seepage(rec: dict[str, str]) -> bool:
    return rec["link"] == "filtration" or rec["element"].lower().startswith("filt_")


def apply_travel_rules(rows: list[dict[str, str]]) -> list[dict[str, str]]:
    """Owner rules on any travel table: seepage (filtration) rows are 0 h,
    always (seepage is a function of volume, no travel lag); the spill rows
    of ``NO_SPILL_RESERVOIRS`` are dropped (no spill exists to delay)."""
    out: list[dict[str, str]] = []
    for rec in rows:
        if rec["link"] == "spill" and rec["element"] in NO_SPILL_RESERVOIRS:
            continue
        if _is_seepage(rec) and rec["travel_time_h"]:
            rec["travel_time_h"] = "0.0"
            rec["travel_mode"] = ""
        out.append(rec)
    return out


def _tau_source(detail: dict[str, str] | None, rec: dict[str, str]) -> str:
    if detail is None:
        return "measured" if rec["confidence"] == "measured" else ""
    if detail["link_id"] in EXTRAPOLATED_LINKS:
        return "extrapolated"
    return _TAU_SOURCE.get(detail["confidence_class"], detail["confidence_class"])


def build_recalibrated_travel(
    rows: list[dict[str, str]], detail: list[dict[str, str]]
) -> list[dict[str, str]]:
    """The recalibrated table + ``tau_source`` + ``RECAL_FIXES`` + the
    owner travel rules (:func:`apply_travel_rules`)."""
    by_key: dict[tuple[str, str], dict[str, str]] = {}
    for d in detail:
        by_key.setdefault((d["element"], d["link"] or "waterway"), d)
        if d["topology"] == "proposed_fix":
            # Packaged under the upstream plant's turbined / spill link.
            kind = "turbined" if d["type"] == "turbinado" else "spill"
            by_key.setdefault((d["from_element"], kind), d)
    out: list[dict[str, str]] = []
    for row in rows:
        rec = {c: (row.get(c) or "").strip() for c in TRAVEL_COLUMNS}
        key = (rec["element"], rec["link"])
        rec["tau_source"] = _tau_source(by_key.get(key), rec)
        if fix := RECAL_FIXES.get(key):
            rec["travel_time_h"], rec["tau_source"], rec["source"] = fix
        if rec["tau_source"] == "measured":
            rec["confidence"] = "measured"
        out.append(rec)
    return apply_travel_rules(out)


# ---------------------------------------------------------------------------
# Corrections from the independent validation (CEN 15-min meters)
# ---------------------------------------------------------------------------

#: The validation plan (branch docs/hydro-validation, ed8daac7c3).
VALIDATION = "internal validation plan (ed8daac7c3)"
#: The CEN 15-minute energy meters (Plabacom) the validation measured.
METERS = "CEN 15-min meters (Plabacom)"
#: The full validation run (protocol steps 0-1 on all chains and ponds).
VALIDATION2 = "internal validation plan (e4392fa8f9)"

#: ``plant -> (volume_hm3 | None, note)``: pond corrections (None = note
#: only).  Class ``documented`` (a documented pond with a measured volume)
#: unless the plant is in ``MEASURED_CLASS``.
MEASURED_PONDS: dict[str, tuple[float | None, str]] = {
    "ABANICO": (
        0.30,
        (
            f"raised: {METERS} V_lb 0.30 hm3 (1.1 h at Qmax; low-flow shaping "
            f"0.59; Infotécnica 0.0168 hm3); {VALIDATION2} §13"
        ),
    ),
    "LA_HIGUERA": (
        0.24,
        (
            f"raised: {METERS} La Confluencia -> La Higuera swing 0.24 hm3 "
            f"(documented 0.15 hm3); {VALIDATION2} §13"
        ),
    ),
    "SAUZAL": (
        0.1,
        (
            f"raised: {METERS} V_lb 0.1-0.48 hm3 (0.48 if its inflow is "
            "natural; Chacayes upstream shapes it): lower bound 0.1 used "
            f"(documented 0.03 hm3); {VALIDATION2} §13"
        ),
    ),
    "LICAN": (
        0.13,
        f"raised: {METERS} V_lb 0.13 hm3 (documented 0.10); {VALIDATION2} §13",
    ),
    "SAN_ANDRES": (
        0.08,
        f"raised: {METERS} V_lb 0.076 hm3 (documented 0.042); {VALIDATION2} §13",
    ),
    "RUCATAYO": (
        0.8,
        (
            f"to verify: {METERS} own pond 0.8-1.2 hm3 (Rucatayo shapes more "
            "than Pilmaiquén, between-plant swing 0.78 hm3): lower end used; "
            f"{VALIDATION2} §13"
        ),
    ),
    "PULLINQUE": (
        0.98,
        (
            f"{METERS} V_lb 0.98 hm3 (2.2 h at Qmax), replaces the assumed 4 h "
            f"(outflow regulation below Lago Pullinque); {VALIDATION2} §13"
        ),
    ),
    "LAS_LAJAS": (
        0.30,
        (
            "measured: Alto Maipo EIA cámara de carga / estanque de contrapunta "
            f"0.30 hm3 (75,000 m2); {METERS} daily swing 0.12-0.15 hm3 (p90); "
            f"{VALIDATION} §3.3"
        ),
    ),
    "ALFALFAL": (
        0.25,
        (
            f"measured: {METERS} daily p90 0.22-0.25 hm3 in summer 2026 "
            f"(Infotécnica 13.1.6: 0.03 hm3); {VALIDATION} §3.3"
        ),
    ),
    "PEUCHEN": (
        0.456,
        (
            "Las Juntas pond, Infotécnica 13.1.6 0.456 hm3, counted once (on "
            f"PEUCHEN; MAMPIL no_pond): {METERS} p90 0.27-0.45 / max 0.58 hm3, "
            "Innergex '4 h at full capacity' 0.52 hm3, Sentinel-2/DEM "
            f"0.31-0.48 hm3 (IBENER 0.34 superseded); {VALIDATION} §3.4"
        ),
    ),
    "MACHICURA": (
        None,
        (
            "confirmed 13 hm3: Sentinel-2 area 5.24 km2 implies a ~2.4 m band; "
            f"PCP operating band 7.52 hm3, CNE about 15.5 hm3; {VALIDATION} §3.5"
        ),
    ),
    "ANTUCO": (
        None,
        (
            "Polcura 1.0 hm3 confirmed: PCP 0.81, CNE 1.08 hm3, "
            f"{METERS} swing p90 0.32-0.97 hm3/day; {VALIDATION} §3.6"
        ),
    ),
}

#: ``(plant, old downstream) -> (new downstream, note)``: topology fixes.
MEASURED_TOPOLOGY: dict[tuple[str, str], tuple[str, str]] = {
    ("ALFALFAL", "MAITENES"): (
        "LAS_LAJAS",
        (
            f"measured: MAITENES generated 0 MWh in 12 months ({METERS}; PCP pmax "
            "0); RCA/SMA DFZ-2022-1653: Las Lajas uses the Alfalfal I and II "
            "water; legal right UA-1302-810095; "
            f"{VALIDATION} §3.3"
        ),
    ),
}


#: ``plant -> class`` of the measured rows that are not ``documented``:
#: ``measured`` (a pond the meters show, no document) or ``candidate``
#: (evidence only: kept in the table, never applied).
MEASURED_CLASS: dict[str, str] = {
    "RUCATAYO": "measured",
    "PULLINQUE": "measured",
}

#: ``plant -> (class, note)``: validation verdicts without a pond volume.
POND_VERDICTS: dict[str, tuple[str, str]] = {
    "COSAPILLA": (
        "b1_evidence",
        (
            f"b1: {METERS} V_lb 0.007 hm3, shaping 0.19 (Infotécnica 0.024 "
            f"hm3 not used); {VALIDATION2} §13"
        ),
    ),
    "RIO_HUASCO": (
        "b1_evidence",
        f"b1: {METERS} V_lb 0.019 hm3, shaping 0.17; {VALIDATION2} §13",
    ),
    "CONVENTO_VIEJO": (
        "no_pond",
        (
            "irrigation dam (237 hm3), releases set by irrigation: not a plant "
            "pond; owner rule: no seasonal storage beyond the 10 PLP embalses, "
            f"so no pond and no promotion; {VALIDATION2} §13"
        ),
    ),
    "ISLA": (
        "no_pond",
        (
            "run-of-river, no pond (the 0.5 hm3 candidate is rejected): "
            "Infotécnica turbinas U41/U42 13.1.6 regulation pond 'No Aplica' "
            "(validated); Enel memoria descriptiva (CEN doc 1325): "
            "'esencialmente de pasada', level regulator on the surge chamber; "
            "Sentinel-2 L2A (4 scenes 2025-12..2026-02): no water surface; "
            f"{METERS}: Isla flat (0.04 hm3) whenever Cipreses + Los Cóndores "
            "are flat; the Cipreses -> Isla swing (0.605 hm3 with the PLP pf "
            "2.784 of Cipreses) is Los Cóndores missing from the balance plus "
            "spill at the intake at capacity; internal validation plan §13"
        ),
    ),
    "PULELFU": (
        "",
        (
            "pf 1.0 is a placeholder, about 20 % off: Pulelfu -> Capullo daily "
            f"ratio 1.21 ({METERS}, L129); no documented value; {VALIDATION2} §13"
        ),
    ),
}


def own_energy_mwh(volume_hm3: float | None, pf: float | None) -> float | None:
    """The plant's OWN pond energy ``V·1e6·pf/3600`` [MWh] (the definition
    gtopt and the ``--ror-as-reservoirs`` threshold use; never a cascade)."""
    if not volume_hm3 or not pf:
        return None
    return volume_hm3 * 1e6 * pf / 3600.0


def apply_pond_verdicts(ponds: list[dict[str, str]]) -> list[dict[str, str]]:
    """Validation classes without a volume (b1 / no pond) and pf flags."""
    by_plant = {r["plant"]: r for r in ponds}
    for plant, (pond_class, note) in POND_VERDICTS.items():
        rec = by_plant.get(plant)
        if rec is None:
            rec = dict.fromkeys(POND_COLUMNS, "")
            rec["plant"] = plant
            ponds.append(rec)
        if pond_class:
            rec.update(
                regulation_volume_hm3="",
                regulation_vmin_hm3="",
                regulation_cycle="",
                regulation_energy_mwh="",
                regulation_class=pond_class,
                usable_volume_hm3="",
                regulation_note=note,
            )
        else:
            rec["regulation_note"] = "; ".join(
                n for n in (rec["regulation_note"], note) if n
            )
    return ponds


def apply_own_energy(ponds: list[dict[str, str]]) -> list[dict[str, str]]:
    """``regulation_energy_mwh`` = the own energy for every row (blank
    without a volume or a pf): the research tables carried cascade values."""
    for rec in ponds:
        rec["regulation_energy_mwh"] = _fmt(
            own_energy_mwh(
                _num(rec["regulation_volume_hm3"]), _num(rec["real_production_factor"])
            )
        )
    return ponds


def apply_measured_ponds(
    ponds: list[dict[str, str]], real_pf: dict[str, float]
) -> list[dict[str, str]]:
    """Measured / confirmed pond volumes win (class documented)."""
    by_plant = {r["plant"]: r for r in ponds}
    for plant, (volume, note) in MEASURED_PONDS.items():
        rec = by_plant.get(plant)
        if rec is None:
            rec = dict.fromkeys(POND_COLUMNS, "")
            rec["plant"] = plant
            rec["real_production_factor"] = _fmt(real_pf.get(plant))
            ponds.append(rec)
            by_plant[plant] = rec
        if volume is not None:
            rec.update(
                regulation_volume_hm3=_fmt(volume),
                regulation_vmin_hm3="",
                regulation_cycle="daily",
                regulation_class=MEASURED_CLASS.get(plant, "documented"),
                usable_volume_hm3="",
                source=f"{METERS}; "
                + (VALIDATION2 if VALIDATION2 in note else VALIDATION),
            )
        # A new volume replaces the note of the superseded value; a
        # confirmation is appended to it.
        keep = rec["regulation_note"] if volume is None else ""
        rec["regulation_note"] = "; ".join(n for n in (keep, note) if n)
    return ponds


#: Coordinator / owner review (2026-12-08) of the ``check`` / ``unverified``
#: rows: ``plant -> verdict``.  These need no override and leave the table.
REVIEW_VERIFIED: dict[str, str] = {
    **dict.fromkeys(
        ("LOS_HIERROS", "MACHICURA", "ANTUCO", "JUNCAL", "PANGUE", "RUCATAYO"),
        "verified: PLP chain via an intermediate junction (the OSM walk "
        "stops at a canal / irrigation node, not a plant)",
    ),
    **dict.fromkeys(
        ("VOLCAN", "QUELTEHUES"),
        f"verified independent ({METERS}: no correlation at any lag, <= 0.05); "
        "kept as in PLP",
    ),
    "DOS_VALLES": (
        "verified: DOS_VALLES -> AMPL -> AMPL2 is PLP's way of modelling "
        "parallel units at one site; the last unit gets the EL_PASO link"
    ),
}

#: Series rows added by the review: ``(plant, downstream, subtract, note)``.
REVIEW_ADDED_SERIES: list[tuple[str, str, bool, str]] = [
    (
        "DOS_VALLES_AMPL2",
        "EL_PASO",
        True,
        (
            "owner review 2026-12-08: last unit of the DOS_VALLES site has no "
            "downstream link; geography points to EL_PASO (10.3 km), like "
            "PALACIOS at the same site"
        ),
    ),
]


#: Meter scan (2026-12-09): pairs of PLP-terminal plants whose 15-min
#: changes propagate downstream (lag > 0, corr above the negative lags) but
#: have no PLP / override link.  Listed for review only (``apply = false``):
#: geometry and pf are unchecked.  ``(plant, downstream, basin, note)``.
METER_REVIEW_CANDIDATES: list[tuple[str, str, str, str]] = [
    (
        "SAUZAL",
        "SAUZALITO",
        "Cachapoal",
        (
            f"meter scan ({METERS}): Sauzal -> Sauzalito lag 0.25 h, corr 0.25 "
            "(0.13 at 0 h, 0.04 before); both PLP-terminal with own inflow series "
            "(Afluen 19.3 / 3.9): check whether Sauzalito takes the Sauzal "
            "restitution (double count) before linking"
        ),
    ),
    (
        "MELO",
        "EL_DIUTO",
        "Laja",
        (
            f"meter scan ({METERS}): Melo -> El Diuto lag 0.25 h, corr 0.25 "
            "(0.09 at 0 h, 0.08 before); MELO is PLP-terminal, EL_DIUTO sits on "
            "the Canal Laja: check whether Melo discharges into it"
        ),
    ),
    (
        "HIDRO_BONITO_MC1",
        "HIDROMOCHO",
        "",
        (
            f"meter scan ({METERS}): HidroBonito 1 -> El Mocho lag 0.25 h, corr "
            "0.31 (0.15 at 0 h, 0.05 before; also -> HidroBonito 2, 0.26); all "
            "PLP-terminal PMGs with own inflow and no real pf: check the river"
        ),
    ),
    (
        "CALLAO",
        "NALCAS",
        "Bueno",
        (
            f"meter scan ({METERS}): weak, Callao -> Nalcas lag 2.75 h, corr "
            "0.16 (0.09 at 0 h); the plants are 0.8 km apart: check"
        ),
    ),
]


def apply_review_decisions(rows: list[dict[str, str]]) -> list[dict[str, str]]:
    """Drop the reviewed (verified) rows, add the review's series rows."""
    out = [
        r for r in rows if not (r["kind"] == "review" and r["plant"] in REVIEW_VERIFIED)
    ]
    basin: dict[str, str] = {}
    for r in rows:
        for name in (r["plant"], r["downstream"]):
            if name and r["basin"]:
                basin.setdefault(name, r["basin"])
    for plant, downstream, subtract, note in REVIEW_ADDED_SERIES:
        rec = dict.fromkeys(OVERRIDE_COLUMNS, "")
        rec.update(
            kind="series",
            plant=plant,
            downstream=downstream,
            subtract_inflow="true" if subtract else "false",
            apply="true",
            basin=basin.get(downstream) or basin.get(plant, ""),
            verdict="missing series (owner review)",
            note=note,
        )
        out.append(rec)
    for plant, downstream, basin_name, note in METER_REVIEW_CANDIDATES:
        rec = dict.fromkeys(OVERRIDE_COLUMNS, "")
        rec.update(
            kind="review",
            plant=plant,
            downstream=downstream,
            apply="false",
            basin=basin_name,
            verdict="check (meter scan: link missing in PLP)",
            note=note,
        )
        out.append(rec)
    return out


#: ``(plant, downstream) -> (column updates, note)``: validation verdicts on
#: the series rows (``validation_plan.md`` §13).
SERIES_VERDICTS: dict[tuple[str, str], tuple[dict[str, str], str]] = {
    ("CHACAYES", "COYA"): (
        {"apply": "false", "verdict": "contradicted (Coya idle)"},
        (
            f"not applied, PLP kept: COYA generated 0 MWh in 12 months ({METERS}) "
            f"and 0 MW in SIPUB Mar-Apr 2025 (L121); {VALIDATION2} §13"
        ),
    ),
    ("LAS_VERTIENTES", "EYZAGUIRRE"): (
        {"subtract_inflow": "false", "verdict": "partial offtake (route only)"},
        (
            "route only, no subtraction: EYZAGUIRRE takes about 12 % of the "
            f"LAS_VERTIENTES flow ({METERS}, L122), a partial canal offtake; the "
            "routed water beyond EYZAGUIRRE's capacity leaves at its drain "
            f"junction (a share split is not modelled); {VALIDATION2} §13"
        ),
    ),
    ("LOS_BAJOS", "LOS_MORROS"): (
        {"subtract_inflow": "false", "verdict": "partial offtake (route only)"},
        (
            "route only, no subtraction: LOS_MORROS (2.6 MW) takes about 27 % "
            f"of the LOS_BAJOS flow ({METERS}, L136), a parallel canal plant; the "
            "routed water beyond LOS_MORROS's capacity leaves at its drain "
            f"junction (a share split is not modelled); {VALIDATION2} §13"
        ),
    ),
    ("CARILAFQUEN", "TRUFUL-TRUFUL"): (
        {"apply": "false", "verdict": "to check"},
        (
            "not applied until confirmed: TRUFUL-TRUFUL (0.9 MW) cannot pass the "
            f"CARILAFQUEN flow, pf unknown ({METERS}, L146); {VALIDATION2} §13"
        ),
    ),
}


def apply_series_verdicts(rows: list[dict[str, str]]) -> list[dict[str, str]]:
    """Validation verdicts on the series rows (note first, old note kept)."""
    for rec in rows:
        hit = SERIES_VERDICTS.get((rec["plant"], rec["downstream"]))
        if rec["kind"] != "series" or hit is None:
            continue
        updates, note = hit
        rec.update(updates)
        rec["note"] = f"{note}; was: {rec['note']}"
    return rows


def apply_measured_topology(rows: list[dict[str, str]]) -> list[dict[str, str]]:
    """Measured re-targets of ``series`` rows (note kept on the row)."""
    for rec in rows:
        hit = MEASURED_TOPOLOGY.get((rec["plant"], rec["downstream"]))
        if rec["kind"] != "series" or hit is None:
            continue
        rec["downstream"], note = hit
        rec["note"] = f"{note}; was: {rec['note']}"
    return rows


def _cycle(model: str) -> str:
    return "weekly" if "weekly" in model else "daily"


def _pond_class(row: dict[str, str], has_volume: bool) -> str:
    """``documented`` / ``assumed`` / ``b1_evidence`` / ``no_pond`` from the
    research ``class`` column (``assumed_4h[_conditional]`` -> ``assumed``)."""
    raw = (row.get("class") or row.get("regulation_class") or "").strip()
    if raw.startswith("assumed"):
        return "assumed"
    if raw in ("documented", "b1_evidence", "no_pond"):
        return raw
    return "documented" if has_volume else ""


def _usable_hm3(row: dict[str, str]) -> float | None:
    hm3 = _num(row.get("usable_volume_hm3"))
    if hm3 is not None:
        return hm3
    m3 = _num(row.get("usable_volume_m3"))
    return m3 / 1e6 if m3 is not None else None


def _dead_storage_note(vmin_m3: float | None) -> str:
    if vmin_m3 is None:
        return ""
    return (
        f"dead storage {vmin_m3 / 1e6:.6g} hm3 below the usable band "
        "not modelled (regulation_vmin 0)"
    )


def _inventory_row(
    row: dict[str, str], real_pf: dict[str, float]
) -> dict[str, str] | None:
    """One packaged row of the inventory table (``regulation_ponds.csv``)."""
    plant = (row.get("plant") or "").strip()
    if not plant or "reservoir" in (row.get("plp_type") or ""):
        return None
    volume = _num(row.get("pond_volume_m3"))
    if volume is not None and (volume <= 0.0 or (row.get("flag") or "").strip()):
        volume = None
    pf = real_pf.get(plant) or _num(row.get("real_production_factor"))
    pond_class = _pond_class(row, volume is not None)
    usable = _usable_hm3(row)
    if (
        volume is None
        and pf is None
        and pond_class not in ("b1_evidence", "no_pond")
        and usable is None
    ):
        return None
    vmin = _num(row.get("vmin_m3")) if volume is not None else None
    note = ""
    named = (row.get("infotecnica_reservoir_name") or "").strip()
    if volume is None and not pond_class and _OWN_RESERVOIR.search(named):
        # Own named reservoir / estanque, no documented volume: the
        # default-hours rule applies (owner scope).
        pond_class = "assumed"
        note = f"own reservoir '{named}' (Infotécnica 13.1.8)"
    if vmin is not None and volume is not None and vmin >= volume:
        # An absolute dead storage, not a floor inside the usable band.
        note, vmin = _dead_storage_note(vmin), None
    return {
        "plant": plant,
        "regulation_volume_hm3": _fmt(volume / 1e6 if volume else None),
        "regulation_vmin_hm3": _fmt(vmin / 1e6 if vmin is not None else None),
        "regulation_cycle": (_cycle(row.get("proposed_model") or "") if volume else ""),
        "regulation_energy_mwh": _fmt(
            _num(row.get("pond_energy_mwh")) if volume else None
        ),
        "real_production_factor": _fmt(pf),
        "regulation_class": pond_class,
        "usable_volume_hm3": _fmt(usable),
        "regulation_note": note,
        "source": (row.get("source") or "").strip(),
    }


def _final_row(
    row: dict[str, str],
    real_pf: dict[str, float],
    inventory: dict[str, dict[str, str]],
) -> dict[str, str] | None:
    """One packaged row of the owner's final table (wins over the inventory).

    ``documented`` with a volume -> that volume (vmin 0: an inventory
    ``vmin_m3`` is dead storage below the band, noted only); a documented
    zero volume or ``no_pond`` -> ``no_pond``; ``assumed_4h`` /
    ``assumed_4h_conditional`` -> ``assumed`` (the condition kept in the
    note); ``b1_evidence`` -> no flexibility; ``already_modelled`` -> none.
    """
    plant = (row.get("plant") or "").strip()
    raw = (row.get("class") or "").strip()
    if not plant or raw == "already_modelled":
        return None
    volume = _num(row.get("usable_volume_m3"))
    pf = real_pf.get(plant) or _num(row.get("pf_mw_per_m3s"))
    notes: list[str] = []
    pond_class = _pond_class(row, False)
    if pond_class == "documented":
        if volume is None or volume <= 0.0:
            pond_class = "no_pond"
            volume = None
            notes.append((row.get("regulation_source") or "").strip())
        else:
            notes.append((row.get("regulation_source") or "").strip())
            inv = inventory.get(plant, {})
            inv_vmin = _num(inv.get("vmin_m3"))
            if inv_vmin is not None and inv_vmin >= volume:
                notes.append(_dead_storage_note(inv_vmin))
    else:
        volume = None
    if raw.endswith("_conditional"):
        notes.append("conditional: " + (row.get("note") or "").strip())
    return {
        "plant": plant,
        "regulation_volume_hm3": _fmt(volume / 1e6 if volume else None),
        "regulation_vmin_hm3": "",
        "regulation_cycle": "daily" if volume else "",
        "regulation_energy_mwh": _fmt(_num(row.get("mwh_cascade")) if volume else None),
        "real_production_factor": _fmt(pf),
        "regulation_class": pond_class,
        "usable_volume_hm3": "",
        "regulation_note": "; ".join(n for n in notes if n),
        "source": (row.get("source_url") or "").strip(),
    }


def build_regulation_ponds(
    rows: list[dict[str, str]],
    real_pf: dict[str, float] | None = None,
    final_rows: list[dict[str, str]] | None = None,
    canal_fed: dict[str, str] | None = None,
) -> list[dict[str, str]]:
    """Serie / pasada plants with pond data.

    ``rows`` is the research inventory: a plausible pond volume (m³ -> hm³)
    is a documented pond; flagged volumes (e.g. implausible units) are
    dropped.  Rows without a volume are kept when they carry a real
    production factor (used by ``--topology-override``), a ``b1_evidence``
    / ``no_pond`` class (no flexibility: the default-hours rule must not
    apply) or a usable volume (caps that rule).  Embalses (already a state
    Reservoir) are dropped.  ``regulation_energy_mwh`` /
    ``regulation_vmin_hm3`` come from ``pond_energy_mwh`` / ``vmin_m3``; a
    ``vmin_m3`` >= the volume is dead storage below the band (noted, not
    a vmin).

    ``final_rows`` (the owner's ``regulation_ponds_final.csv``) replace the
    inventory row of every plant they name (volumes and classes).
    Production factors: ``real_pf`` (``real_production_factors.csv``)
    first, then the row's own value.

    ``canal_fed`` (``{plant: canal}``, the ``insert`` rows of the topology
    override) are plants fed by an irrigation canal whose regulation is an
    upstream reservoir already in PLP: ``no_pond`` whatever the other
    tables say (owner rule: the default hours apply only to plants with
    their own reservoir or estanque).
    """
    real_pf = real_pf or {}
    inventory = {(r.get("plant") or "").strip(): r for r in rows}
    final: dict[str, dict[str, str] | None] = {}
    for row in final_rows or []:
        final[(row.get("plant") or "").strip()] = _final_row(row, real_pf, inventory)
    out: list[dict[str, str]] = []
    for row in rows:
        plant = (row.get("plant") or "").strip()
        rec = final.pop(plant) if plant in final else _inventory_row(row, real_pf)
        if rec is not None:
            out.append(rec)
    out.extend(rec for rec in final.values() if rec is not None)
    for plant, canal in (canal_fed or {}).items():
        note = (
            f"canal-fed ({canal}): regulated by the upstream reservoir "
            "already in PLP; no own pond, no default hours"
        )
        rec = next((r for r in out if r["plant"] == plant), None)
        if rec is None:
            rec = dict.fromkeys(POND_COLUMNS, "")
            rec["plant"] = plant
            rec["real_production_factor"] = _fmt(real_pf.get(plant))
            out.append(rec)
        rec.update(
            regulation_volume_hm3="",
            regulation_vmin_hm3="",
            regulation_cycle="",
            regulation_energy_mwh="",
            regulation_class="no_pond",
            usable_volume_hm3="",
            regulation_note=note,
        )
    return out


def canal_fed_plants(override_rows: list[dict[str, str]]) -> dict[str, str]:
    """``{plant: "<from> -> <to>"}`` of the ``insert`` (canal) rows."""
    return {
        r["plant"]: f"{r['canal_from'] or r['waterway']} -> {r['canal_to']}"
        for r in override_rows
        if r["kind"] == "insert"
    }


def _real_pf_rows(path: Path) -> dict[str, dict[str, str]]:
    if not path.is_file():
        return {}
    return {(r.get("plant") or "").strip(): r for r in _read(path)}


def _real_pf_table(rows: dict[str, dict[str, str]]) -> dict[str, float]:
    out: dict[str, float] = {}
    for plant, row in rows.items():
        pf = _num(row.get("real_production_factor"))
        if plant and pf:
            out[plant] = pf
    return out


def build_ror_equivalence(
    ponds: list[dict[str, str]],
    plants: dict[str, dict[str, str]],
    min_mwh: float = ROR_MIN_MWH,
) -> list[dict[str, str]]:
    """``--ror-as-reservoirs`` whitelist rows: every documented pond with a
    real production factor whose own energy ``V·1e6·pf/3600`` reaches
    ``min_mwh`` (the cascade only adds to it).  ``pmax_mw`` is the PLP
    pmax of ``real_production_factors.csv``."""
    out: list[dict[str, str]] = []
    for rec in ponds:
        volume = _num(rec["regulation_volume_hm3"])
        pf = _num(rec["real_production_factor"])
        if rec["regulation_class"] not in ("documented", "measured"):
            continue
        energy = own_energy_mwh(volume, pf)
        if energy is None or volume is None or pf is None:
            continue
        if energy < min_mwh:
            continue
        info = plants.get(rec["plant"], {})
        kind = (info.get("plp_type") or "").strip() or "plant"
        text = (
            f"{rec['regulation_class']} pond {volume:.6g} hm3 ({energy:.1f} MWh own at the "
            f"real pf); {kind}, real pf {pf:.6g} MW/(m3/s)"
        )
        if rec["regulation_note"]:
            text += f"; {rec['regulation_note']}"
        text += f"; pond: {rec['source']}"
        if pf_src := (info.get("source") or "").strip():
            text += f"; pf: {pf_src}"
        out.append(
            {
                "name": rec["plant"],
                "vmax_hm3": rec["regulation_volume_hm3"],
                "vmin_hm3": rec["regulation_vmin_hm3"],
                "production_factor": rec["real_production_factor"],
                "pmax_mw": _fmt(_num(info.get("plp_pmax_mw"))),
                "enabled": "true",
                "description": text,
            }
        )
    return out


def build_topology_override(rows: list[dict[str, str]]) -> list[dict[str, str]]:
    """``series`` / ``insert`` rows from the proposed fixes; ``review`` rows
    (apply = false) for the check / unverified verdicts."""
    out: list[dict[str, str]] = []
    for row in rows:
        plant = (row.get("plant") or "").strip()
        verdict = (row.get("verdict") or "").strip()
        fix = (row.get("proposed_fix") or "").strip()
        rec = dict.fromkeys(OVERRIDE_COLUMNS, "")
        rec.update({"plant": plant, "basin": row.get("basin", ""), "verdict": verdict})
        if m := _SERIES.search(fix):
            rec.update(
                kind="series",
                plant=m.group(1),
                downstream=m.group(2),
                subtract_inflow="true" if "subtract" in fix else "false",
                apply="true",
                note=fix,
            )
        elif m := _CANAL.search(fix):
            rec.update(
                kind="insert",
                plant=m.group(3),
                canal_from=m.group(1),
                canal_to=m.group(2),
                own_inflow=INSERT_OWN_INFLOW.get(m.group(3), ("zero", ""))[0],
                apply="true",
                note=(
                    f"{fix}; {INSERT_OWN_INFLOW[m.group(3)][1]}"
                    if m.group(3) in INSERT_OWN_INFLOW
                    else fix
                ),
            )
        elif verdict.startswith(("check", "unverified")):
            rec.update(
                kind="review",
                downstream=(row.get("plp_turbined_to") or "").strip(),
                apply="false",
                note=fix or (row.get("geo_downstream") or "").strip(),
            )
        else:
            continue
        out.append(rec)
    return out


def build_own_inflow_ratio() -> list[dict[str, str]]:
    """Long table ``plant, month, ratio, source`` of ``OWN_INFLOW_RATIO``."""
    return [
        {"plant": plant, "month": str(m), "ratio": _fmt(r), "source": src}
        for plant, (ratios, src) in OWN_INFLOW_RATIO.items()
        for m, r in enumerate(ratios, start=1)
    ]


def _render(rows: list[dict[str, str]], columns: list[str]) -> str:
    buf = io.StringIO()
    writer = csv.DictWriter(buf, fieldnames=columns, lineterminator="\n")
    writer.writeheader()
    for row in rows:
        writer.writerow({c: row.get(c, "") for c in columns})
    return buf.getvalue()


def build_all(analysis: Path = ANALYSIS) -> dict[str, str]:
    """``{path relative to the checkout root: CSV text}`` of the packaged
    tables, from the analysis tables."""
    plants = _real_pf_rows(analysis / "real_production_factors.csv")
    final = analysis / "regulation_ponds_final.csv"
    override = apply_series_verdicts(
        apply_review_decisions(
            apply_measured_topology(
                build_topology_override(_read(analysis / "topology_review.csv"))
            )
        )
    )
    real_pf = _real_pf_table(plants)
    ponds = apply_own_energy(
        apply_pond_verdicts(
            apply_measured_ponds(
                build_regulation_ponds(
                    _read(analysis / "regulation_ponds.csv"),
                    real_pf,
                    _read(final) if final.is_file() else None,
                    canal_fed_plants(override),
                ),
                real_pf,
            )
        )
    )
    return {
        f"{PACKAGE_REL}/water_travel_times.csv": _render(
            build_recalibrated_travel(
                _read(analysis / RECALIBRATED_TABLE),
                _read(analysis / RECALIBRATED_DETAIL),
            ),
            TRAVEL_COLUMNS,
        ),
        f"{PACKAGE_REL}/regulation_ponds.csv": _render(ponds, POND_COLUMNS),
        f"{PACKAGE_REL}/topology_override.csv": _render(override, OVERRIDE_COLUMNS),
        f"{PACKAGE_REL}/own_inflow_ratio.csv": _render(
            build_own_inflow_ratio(), RATIO_COLUMNS
        ),
        ROR_TEMPLATE_REL: _render(build_ror_equivalence(ponds, plants), ROR_COLUMNS),
    }


def _committed_csv() -> Any:
    """:mod:`gtopt_shared.committed_csv` of this checkout."""
    scripts = str(ROOT / "scripts")
    if scripts not in sys.path:
        sys.path.insert(0, scripts)
    return importlib.import_module("gtopt_shared.committed_csv")


def packaged_text(target: Path) -> str | None:
    """Text of the packaged table *target* (``x.csv`` names the logical
    table: the committed file is ``x.csv`` or ``x.csv.zst`` by the
    committed-CSV size rule), or ``None`` when absent."""
    cc = _committed_csv()
    resolved = cc.resolve_csv_path(target)
    if not resolved.is_file():
        return None
    return str(cc.read_csv_text(resolved))


def stored_by_rule(target: Path, text: str) -> bool:
    """The table *text* of *target* is stored as exactly the variant the
    committed-CSV size rule asks for (``.csv.zst`` >= 4 KiB, else plain)."""
    cc = _committed_csv()
    stem = cc.csv_stem(target)
    want = ".csv.zst" if len(text.encode("utf-8")) >= cc.MIN_ZST_BYTES else ".csv"
    return bool(cc.csv_variants(stem) == [stem.with_name(stem.name + want)])


def main(argv: list[str] | None = None) -> int:
    """Write (or ``--check``) the packaged tables."""
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--check", action="store_true", help="only compare")
    parser.add_argument("--analysis", type=Path, default=ANALYSIS)
    parser.add_argument(
        "--root", type=Path, default=ROOT, help="tree the tables are written to"
    )
    args = parser.parse_args(argv)
    stale = []
    for name, text in build_all(args.analysis).items():
        target = args.root / name
        # the packaged hydro tables follow the committed-CSV size rule; the
        # RoR template stays plain (a user-edited whitelist, allow-listed
        # in tools/csv_uncompressed_allow.txt)
        ruled = name.startswith(f"{PACKAGE_REL}/")
        if packaged_text(target) == text and (
            not ruled or stored_by_rule(target, text)
        ):
            continue
        stale.append(name)
        if not args.check:
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(text, encoding="utf-8")
            if ruled:
                _committed_csv().store_for_commit(target)
    if stale:
        verb = "out of sync" if args.check else "written"
        print(f"{verb}: {', '.join(stale)}")
    return 1 if (stale and args.check) else 0


if __name__ == "__main__":
    sys.exit(main())
