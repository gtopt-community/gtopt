# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Case generator -> Infotécnica central matching (rules).
Order: manual aliases by name root (``data/name_aliases.csv``, only
multi-configuration thermal plants), the ``infotec2gtopt`` unit-key
match, then normalised central-name keys (technology / fuel /
configuration suffixes dropped, roman -> arabic numerals, with and
without articles and spaces).  The technology must agree; ties are
broken by the PMGD prefix or by Pmax within 20 %, else the match is
ambiguous.
"""

from __future__ import annotations

import csv
import re
import unicodedata
from collections import defaultdict
from importlib import resources
from typing import Any

from gtopt_check_system._reference import Reference, centrals_for, unit_central_index

ROMAN = {
    "I": "1",
    "II": "2",
    "III": "3",
    "IV": "4",
    "V": "5",
    "VI": "6",
    "VII": "7",
    "VIII": "8",
}
GENERIC = {
    "PARQUE", "SOLAR", "SOLARES", "FOTOVOLTAICO", "FOTOVOLTAICA", "FOTOVOLTAICOS",
    "EOLICO", "EOLICA", "PLANTA", "CENTRAL", "PSF", "FV", "PV", "PFV", "PE", "HP", "HE",
    "TER", "PMGD", "PMG", "CSP", "GEO", "BESS", "CE", "CH", "MINI", "MINICENTRAL",
    "HIDROELECTRICA", "HIDRO", "TERMOELECTRICA", "SPA", "ENERGIA", "PROYECTO", "PLANT",
    "PARK", "PSE", "PES",
}  # fmt: skip
ARTICLES = {"DE", "DEL", "LA", "LAS", "LOS", "EL", "Y"}
INFO_PREFIX = {
    "PMGD",
    "PFV",
    "PE",
    "HP",
    "HE",
    "TER",
    "CSP",
    "GEO",
    "PMG",
    "FV",
    "BESS",
}
FUEL = re.compile(
    r"^(GNL|GN|DIE|DIESEL|IFO|FO|FO6|HFO|CAR|GLP|INF|BL\d*|[A-G]|TG\d*[A-Z]?|TV\d*[A-Z]?|FA"
    r"|FSTVU|U\d+|\d*\.?\d+TV\d*[A-Z]?|RN|LOAD|DS\d|M\d|GM|CS|AMP|AMPL\d*|GEN)$"
)
TECH_SUFFIX = {"FV", "EO", "PE", "CSP", "GEO", "HP"}


def nrm(s: Any) -> str:
    """Upper-case ASCII words."""
    s = unicodedata.normalize("NFKD", str(s)).encode("ascii", "ignore").decode().upper()
    return re.sub(r"[^A-Z0-9]+", " ", s).strip()


def _variants(tokens: list[str]) -> list[str]:
    t = [ROMAN.get(x, x) for x in tokens]
    k1 = " ".join(t)
    t2 = [x for x in t if x not in GENERIC]
    k2 = " ".join(t2)
    k3 = " ".join(x for x in t2 if x not in ARTICLES)
    keys = [k1, k2, k3]
    if len(t2) > 1 and re.fullmatch(r"\d+", t2[-1]):
        keys.append(" ".join(x for x in t2[:-1] if x not in ARTICLES))
    ks = [k for k in dict.fromkeys(keys) if k]
    return ks + [k.replace(" ", "") for k in ks]


def info_keys(name: str) -> list[str]:
    """Keys of an Infotécnica central name (``PMGD PFV EL SAUCE``)."""
    t = nrm(re.sub(r"\([^)]*\)", " ", name)).split()
    while t and t[0] in INFO_PREFIX:
        t = t[1:]
    return _variants(t)


def case_keys(name: str) -> list[str]:
    """Keys of a PLP / PLEXOS generator name (``ATA-TG1A_GNL_A``)."""
    t = nrm(re.sub(r"[_\-+]", " ", name)).split()
    for pre in ("BAT", "PMGD"):
        if t and t[0] == pre:
            t = t[1:]
    while t and (FUEL.match(t[-1]) or t[-1] in TECH_SUFFIX):
        t = t[:-1]
    if t:
        t = [t[0]] + [x for x in t[1:] if not FUEL.match(x)]
    return _variants(t)


def case_tech(gen_type: str, name: str = "") -> str:
    """solar / wind / hydro / thermal / geo / battery / ? of a gtopt type."""
    t = gen_type.lower()
    for key, tech in (
        ("solar", "solar"), ("csp", "solar"), ("wind", "wind"), ("hydro", "hydro"),
        ("geotherm", "geo"), ("battery", "battery"),
    ):  # fmt: skip
        if key in t:
            return tech
    if t:
        return "thermal"
    if name.endswith("_FV"):
        return "solar"
    return "?"


def fuel_class(gen_type: str, name: str = "") -> str:
    """Technology class of the auxiliary-consumption statistics: coal /
    gas / diesel / biomass / geo / hydro / solar / wind / other."""
    t = gen_type.lower()
    for keys, cls in (
        (("coal", "carbon"), "coal"), (("gas", "gnl", "lng"), "gas"),
        (("diesel", "fuel_oil", "glp", "ifo", "oil"), "diesel"),
        (("biomas", "biogas"), "biomass"), (("geo",), "geo"), (("hydro",), "hydro"),
        (("solar", "csp"), "solar"), (("wind",), "wind"),
    ):  # fmt: skip
        if any(k in t for k in keys):
            return cls
    return (
        case_tech(gen_type, name) if case_tech(gen_type, name) != "thermal" else "other"
    )


REF_TECH = {"solar": "solar", "wind": "wind", "hydro": "hydro", "thermal": "thermal",
            "geothermal": "geo", "other": "?"}  # fmt: skip


def read_aliases() -> list[tuple[re.Pattern[str], str]]:
    text = (
        resources.files("gtopt_check_system")
        .joinpath("data/name_aliases.csv")
        .read_text(encoding="utf-8")
    )
    rows = csv.DictReader(
        line for line in text.splitlines() if not line.startswith("#")
    )
    return [(re.compile(r["pattern"]), r["central"]) for r in rows]


class CentralMatcher:
    """Match case generators to the centrals of a :class:`Reference`."""

    def __init__(self, ref: Reference) -> None:
        self.ref = ref
        self.uidx = unit_central_index(ref)
        self.kidx: dict[str, set[str]] = defaultdict(set)
        for c in ref.centrals:
            for k in info_keys(c):
                self.kidx[k].add(c)
        self.aliases = read_aliases()

    def tech_of(self, central: str) -> str:
        kinds = {REF_TECH.get(u.kind, "?") for u in self.ref.centrals[central].units}
        return kinds.pop() if len(kinds) == 1 else "?"

    def match(
        self, name: str, tech: str, pmax: float | None
    ) -> tuple[list[str], str, str]:
        """(centrals, method, confidence); empty list when unmatched,
        several when ambiguous (confidence ``ambiguous``)."""
        for rx, central in self.aliases:
            if rx.search(name) and central in self.ref.centrals:
                return [central], "manual alias (name root)", "high"
        cands: list[tuple[str | None, list[str]]] = []
        by_units = centrals_for(name, self.uidx)
        if by_units:
            cands.append((None, by_units))
        for k in case_keys(name):
            if self.kidx.get(k):
                cands.append((k, sorted(self.kidx[k])))
        amb: tuple[list[str], str, str] | None = None
        for key, cs in cands:
            same = [
                c
                for c in cs
                if tech in ("?", "battery") or self.tech_of(c) in (tech, "?")
            ]
            lab = (
                "infotec2gtopt unit-key match"
                if key is None
                else f'normalised key "{key}"'
            )
            conf = "high" if key is None else "medium"
            if len(same) == 1:
                return same, lab, conf
            if len(same) > 1:
                pick = self._tie_break(name, same, pmax)
                if pick:
                    return [pick[0]], lab + pick[1], "low"
                amb = amb or (same, "AMBIGUOUS " + lab, "ambiguous")
        return amb or ([], "", "")

    def _tie_break(
        self, name: str, same: list[str], pmax: float | None
    ) -> tuple[str, str] | None:
        pm = [c for c in same if c.startswith("PMGD")]
        if name.startswith("PMGD") and len(pm) == 1:
            return pm[0], " (PMGD prefix)"
        if not pmax:
            return None
        best = sorted(same, key=lambda c: abs(self.ref.centrals[c].pmax - pmax))
        b0, b1 = self.ref.centrals[best[0]].pmax, self.ref.centrals[best[1]].pmax
        if abs(b0 - pmax) <= 0.2 * pmax < abs(b1 - pmax):
            return best[0], f" + Pmax {b0:.1f} MW vs case {pmax:.1f} MW"
        return None
