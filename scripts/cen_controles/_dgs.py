# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Machines of a PowerFactory DGS export and their match to the census.

A DGS file is a set of ``$$Class;col(type);...`` tables separated by
blank lines, ``;``-separated rows.  The CEN export names its
``ElmSym`` / ``ElmGenstat`` objects after the Infotécnica units
(``TER ANGAMOS U1``), and lumps some plants into one equivalent machine
(``TER ARICA GMAR (U1-U4)``), so the match is: exact folded name, then
the equivalent's plant + unit range, then plant-level containment.
"""

from __future__ import annotations

import csv
import re
from collections.abc import Iterable, Iterator
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from cen_controles._sheets import fold

MACHINE_CLASSES = ("ElmSym", "ElmGenstat", "ElmPvsys")


def _cols(line: str) -> tuple[str, list[str]]:
    """Class and bare column names of a ``$$Class;col(type);...`` header."""
    head = next(csv.reader([line[2:]], delimiter=";"))
    return head[0], [re.sub(r"\(.*\)$", "", c) for c in head[1:]]


def read_tables(
    lines: Iterable[str], classes: Iterable[str]
) -> dict[str, list[dict[str, str]]]:
    """Rows of the wanted DGS tables, as dicts keyed by bare column name."""
    wanted = set(classes)
    out: dict[str, list[dict[str, str]]] = {c: [] for c in wanted}
    cols: list[str] | None = None
    cls = ""
    for line in lines:
        line = line.rstrip("\r\n")
        if line.startswith("$$"):
            cls, head = _cols(line)
            cols = head if cls in wanted else None
            continue
        if cols is None or not line.strip() or line.startswith("*"):
            if not line.strip():
                cols = None
            continue
        vals = next(csv.reader([line], delimiter=";"))
        out[cls].append({c: v.strip() for c, v in zip(cols, vals, strict=False)})
    return out


def _float(text: str) -> float:
    try:
        return float(text)
    except ValueError:
        return 0.0


def read_machines(path: Path) -> list[dict[str, str]]:
    """``[{cls, fid, loc_name, category, mva}]`` of the machines of a DGS
    file; ``mva`` is the rating (``TypSym.sgn`` of a synchronous machine,
    ``sgn`` x ``ngnum`` of a static generator), "" when unknown."""
    with path.open(encoding="utf-8", errors="replace") as fh:
        tables = read_tables(fh, (*MACHINE_CLASSES, "TypSym"))
    sgn = {r.get("FID", ""): _float(r.get("sgn", "")) for r in tables["TypSym"]}
    out = []
    for cls in MACHINE_CLASSES:
        for r in tables.get(cls, []):
            mva = sgn.get(r.get("typ_id", ""), 0.0) or _float(r.get("sgn", ""))
            mva *= max(_float(r.get("ngnum", "1")), 1.0)
            out.append(
                {
                    "cls": cls,
                    "fid": r.get("FID", ""),
                    "loc_name": r.get("loc_name", ""),
                    "category": r.get("cCategory", ""),
                    "mva": f"{mva:g}" if mva else "",
                }
            )
    return out


def norm(name: str) -> str:
    """Folded alphanumeric key of a unit / machine name."""
    return re.sub(r"[^a-z0-9]", "", fold(name))


_RANGE = re.compile(
    r"^(?P<plant>.*?)\s*\(\s*u?(?P<a>\d+)\s*-\s*u?(?P<b>\d+)\s*\)\s*$", re.I
)
#: ``_N1`` suffix of a machine split in parts (``TER YUNGAY U4_N1``).
_SPLIT = re.compile(r"_n\d+$", re.I)
#: Technology prefixes of the CEN names (``TER``, ``HP``, ``PFV`` ...)
#: and filler words, dropped by the loose match.
_PREFIX = frozenset(
    "ter he hp hb pfv pe pmgd geo csp bess cc tv tg central planta".split()
)


def _tokens(name: str) -> list[str]:
    return [t for t in re.split(r"[^a-z0-9]+", fold(name)) if t]


def _loose(name: str) -> str:
    toks = _tokens(name)
    while toks and toks[0] in _PREFIX:
        toks = toks[1:]
    return "".join(t for t in toks if t not in ("central", "planta"))


def _expand(machine: str) -> Iterator[str]:
    """Unit-name keys an equivalent machine stands for."""
    base = _SPLIT.sub("", machine)
    yield norm(base)
    m = _RANGE.match(base)
    if m:
        a, b = int(m.group("a")), int(m.group("b"))
        for k in range(a, b + 1):
            yield norm(f"{m.group('plant')} U{k}")


@dataclass
class DgsMatch:
    """The DGS machine(s) of one census unit and how they were found."""

    machines: list[str] = field(default_factory=list)
    method: str = ""
    confidence: str = ""
    mva: float = 0.0

    @property
    def name(self) -> str:
        return ";".join(self.machines)


#: Suffix words of the parts a plant is split into in the DGS
#: (``_A``, ``_1``, ``01 A``, ``U2``, ``(B1)``, ``27_turbinas``).
_PART_TOKEN = re.compile(r"^(?:\d{1,2}|[a-d]|u\d{1,2}|b\d|turbinas)$")
_UNIT_RANGE = re.compile(r"\(\s*u?\d+\s*-\s*u?\d+\s*\)", re.I)


def _is_part(unit: str, machine: str) -> bool:
    """``machine`` is one part of ``unit`` (``PFV DOMEYKO_A`` of
    ``PFV DOMEYKO``, ``PE KALLPA (U1-U9)`` of ``PE KALLPA (U1-U19)``):
    same technology, the unit's words then only part suffixes."""
    ut = _tokens(_UNIT_RANGE.sub(" ", unit))
    mt = _tokens(_UNIT_RANGE.sub(" ", machine))
    utech = {t for t in ut[:1] if t in _PREFIX}
    mtech = set()
    while mt and (mt[0] in _PREFIX or mt[0] == "bess"):
        mtech.add(mt.pop(0))
    while ut and ut[0] in _PREFIX:
        ut.pop(0)
    if not ut or (mtech and utech and not mtech & utech):
        return False
    return mt[: len(ut)] == ut and all(_PART_TOKEN.match(t) for t in mt[len(ut) :])


def _mw_ok(mw: float, mva: float) -> bool | None:
    """Unit MW plausible for a rating (None = no data)."""
    if mw <= 0 or mva <= 0:
        return None
    return 0.3 * mva <= mw <= 1.15 * mva


def match(
    units: Iterable[dict[str, Any]], machines: Iterable[dict[str, str]]
) -> tuple[dict[int, DgsMatch], list[str]]:
    """``({unit id: DgsMatch}, [unmatched machine names])``.

    ``units`` carry ``infotecnica_id``, ``unit_name``, ``plant`` and
    optionally ``mw``.  Methods, strongest first: ``exact`` name;
    ``split`` (one unit = several ``_N<k>`` machines); ``equivalent``
    (one ``(U1-Un)`` machine = n units); ``loose`` (same name without the
    technology prefix / ``CENTRAL``, e.g. ``HP CENTRAL ALFALFAL U1`` =
    ``HP ALFALFAL U1``, ``HE ANCOA U1`` = ``HP ANCOA U1``); ``tokens``
    (the machine's words are a subset of the unit's, same unit token:
    ``TER MAPA TG7`` = ``TER ARAUCO MAPA TG7``); ``plant`` (machine named
    like the plant); ``parts`` (the unit is split in several machines
    ``<unit>_A``, ``<unit> 01 B``, ``<plant> (U1-U9)``).  The MW of the
    unit against the machine rating lifts a name-only match to high or
    drops it to low."""
    units = list(units)
    machines = list(machines)
    out: dict[int, DgsMatch] = {}
    used: set[str] = set()

    def give(uid: int, mach: dict[str, str], method: str) -> None:
        m = out.setdefault(uid, DgsMatch(method=method))
        if m.method != method:
            return
        m.machines.append(mach["loc_name"])
        m.mva += _float(mach.get("mva", ""))
        used.add(mach["loc_name"])

    by_key = {norm(str(u["unit_name"])): int(u["infotecnica_id"]) for u in units}
    for mach in machines:
        name = mach["loc_name"]
        if norm(name) in by_key:
            give(by_key[norm(name)], mach, "exact")
            continue
        keys = list(_expand(name))
        if keys[0] in by_key:
            give(by_key[keys[0]], mach, "split")
            continue
        for k in keys[1:]:
            if k in by_key:
                give(by_key[k], mach, "equivalent")
    loose: dict[str, list[int]] = {}
    for u in units:
        loose.setdefault(_loose(str(u["unit_name"])), []).append(
            int(u["infotecnica_id"])
        )
    tok_units = [
        (int(u["infotecnica_id"]), set(_tokens(str(u["unit_name"])))) for u in units
    ]
    for mach in machines:
        name = mach["loc_name"]
        if name in used:
            continue
        hits = [h for h in loose.get(_loose(_SPLIT.sub("", name)), []) if h not in out]
        method = "loose"
        if len(hits) != 1:
            mt = set(_tokens(_SPLIT.sub("", name))) - _PREFIX
            last = _tokens(name)[-1] if _tokens(name) else ""
            hits = [
                uid
                for uid, ut in tok_units
                if uid not in out and len(mt) >= 2 and mt <= ut and last in ut
            ]
            method = "tokens"
        if len(hits) != 1:
            key = norm(name)
            hits = [
                int(u["infotecnica_id"])
                for u in units
                if len(key) >= 6
                and norm(str(u.get("plant", ""))) == key
                and int(u["infotecnica_id"]) not in out
            ]
            method = "plant"
        for uid in hits:
            give(uid, mach, method)
    for u in units:
        uid = int(u["infotecnica_id"])
        if uid in out:
            continue
        for mach in machines:
            if mach["loc_name"] not in used and _is_part(
                str(u["unit_name"]), mach["loc_name"]
            ):
                give(uid, mach, "parts")
    mw = {int(u["infotecnica_id"]): _float(str(u.get("mw", "") or "")) for u in units}
    base = {"exact": "high", "split": "high", "equivalent": "high"}
    for uid, m in out.items():
        ok = _mw_ok(mw[uid], m.mva) if m.method != "equivalent" else None
        conf = base.get(m.method, "low" if m.method == "plant" else "medium")
        if ok is True and conf == "medium":
            conf = "high"
        elif ok is False:
            conf = "low" if conf != "high" else "medium"
        m.confidence = conf
    unmatched = [m["loc_name"] for m in machines if m["loc_name"] not in used]
    return out, unmatched


def miss_reason(unit: dict[str, Any], machines: Iterable[dict[str, str]]) -> str:
    """Why a unit has no DGS machine: its plant is absent (new, retired or
    renamed plant) or present without this unit."""
    plant = _loose(str(unit.get("plant", "")))
    names = [
        m["loc_name"] for m in machines if plant and plant in _loose(m["loc_name"])
    ]
    if names:
        return f"plant in DGS without this unit ({'; '.join(names[:4])})"
    return "plant not in DGS (new, retired or renamed)"
