# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Download SEI's LEAP training PDF and build the Freedonia e2e cases.

The two external validation cases of leap2gtopt (``freedonia_ex1``:
households, Exercise 1.3; ``freedonia_ex2``: + industry, transport and
commerce, Exercise 2) come from SEI's public "LEAP Training Exercises"
(September 2020)::

    https://cdn.leap.sei.org/documents/LEAPTrainingExerciseEnglish2020.pdf

The PDF states no redistribution licence, so gtopt links it instead of
embedding it: this module downloads it, checks the pinned SHA-256 and
reads every SEI number from the PDF at run time.

* Inputs come from the PDF text (``pdftotext -layout``): each value is
  located by the sentence that states it, on a given page.
* Expected results come from the answer tables, which the PDF holds as
  LEAP screenshots; :mod:`leap2gtopt.pdf_tables` reads their digits.  The
  table structure (row labels, tree depth, which rows are compared) is
  ours and is checked against the image: row count, indentation, column
  positions, and that every parent row is the sum of its children.

What lives in this file is ours: the LEAP tree (branch names, variables,
units), which sentence or table feeds which row, the worked-out formulas
of the exercises (e.g. passenger-km from vehicle-km and load factors) and
the heating values fitted to the published results (:data:`FUEL_MAP_EX1`,
:data:`FUEL_MAP_EX2`).  A value that cannot be found raises
:class:`FreedoniaError` naming the page and the table or sentence; there is
no fallback data.

Usage::

    leap2gtopt fetch-freedonia [--out DIR] [--pdf FILE] [--run]
"""

from __future__ import annotations

import csv
import datetime as dt
import hashlib
import json
import logging
import os
import re
import resource
import shutil
import subprocess
import sys
import urllib.error
import urllib.request
from collections.abc import Callable, Sequence
from dataclasses import dataclass
from fractions import Fraction
from pathlib import Path
from typing import Any

from gtopt_shared.atomic_write import atomic_path
from leap2gtopt.pdf_tables import TableReadError, extract_page_images, read_table

__all__ = [
    "FreedoniaError",
    "PDF_SHA256",
    "PDF_URL",
    "PdfText",
    "build_cases",
    "default_out_dir",
    "download_pdf",
    "fetch_main",
    "sha256_of",
]

logger = logging.getLogger("leap2gtopt.freedonia")

PDF_URL = "https://cdn.leap.sei.org/documents/LEAPTrainingExerciseEnglish2020.pdf"
PDF_SHA256 = "d0ccc685e1aa9cac3fb6e289585c074ed0922237229df28ade5ef84367cb9dec"
PDF_DIR = "sei_training_exercises_2020"
PDF_NAME = "LEAPTrainingExerciseEnglish2020.pdf"
LICENCE_NOTE = (
    "SEI material; the PDF states no redistribution licence. "
    "Downloaded from SEI by the tool, never committed to gtopt; "
    "keep these files local."
)
ENV_CASES_DIR = "LEAP2GTOPT_CASES_DIR"

CA, REF = "Current Accounts", "Baseline"
SHARE, SAT = "% Share", "% Saturation"


class FreedoniaError(ValueError):
    """The PDF is not the pinned one or a value could not be read from it."""


# --------------------------------------------------------------------------
# PDF download and text
# --------------------------------------------------------------------------


def sha256_of(path: Path) -> str:
    """Hex SHA-256 of a file."""
    digest = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _check_sha(path: Path, expected: str) -> None:
    got = sha256_of(path)
    if got != expected:
        raise FreedoniaError(
            f"{path}: SHA-256 {got} does not match the pinned {expected}; "
            "SEI may have changed the document -- review the page/table "
            "mapping in leap2gtopt/freedonia.py before pinning the new hash"
        )


def _fetch(url: str, dest: Path) -> None:
    """Download ``url`` to ``dest`` (urllib, verified TLS)."""
    # pylint: disable=import-outside-toplevel
    from gtopt_operators.tls import raise_if_tls_failure, ssl_context

    if not url.startswith("https://"):
        raise FreedoniaError(f"refusing a non-https URL: {url}")
    req = urllib.request.Request(  # noqa: S310 - https only, checked above
        url, headers={"User-Agent": "gtopt-fetch"}
    )
    try:
        with urllib.request.urlopen(  # noqa: S310 - https only
            req, context=ssl_context()
        ) as resp:
            with dest.open("wb") as fh:
                shutil.copyfileobj(resp, fh)
    except urllib.error.URLError as err:
        raise_if_tls_failure(err, url)
        raise FreedoniaError(f"download of {url} failed: {err}") from err


def download_pdf(
    dest: Path,
    *,
    url: str = PDF_URL,
    sha256: str = PDF_SHA256,
    fetch: Callable[[str, Path], None] = _fetch,
) -> Path:
    """The pinned PDF at ``dest``: reused when its hash matches, else fetched."""
    if dest.is_file():
        _check_sha(dest, sha256)
        logger.info("using %s (sha256 ok)", dest)
        return dest
    dest.parent.mkdir(parents=True, exist_ok=True)
    logger.info("downloading %s", url)
    # The file appears only once complete and verified.
    with atomic_path(dest) as part:
        fetch(url, part)
        _check_sha(part, sha256)
    return dest


def _normalise(text: str) -> str:
    for src, dst in (("’", "'"), ("‘", "'"), ("“", '"')):
        text = text.replace(src, dst)
    return " ".join(text.replace("”", '"').split())


class PdfText:
    """Whitespace-normalised text of PDF pages, looked up by sentence."""

    def __init__(self, pdf: Path | None, pages: dict[int, str] | None = None):
        self._pdf = pdf
        self._pages: dict[int, str] = {
            k: _normalise(v) for k, v in (pages or {}).items()
        }

    def page(self, page: int) -> str:
        """The text of one page (``pdftotext -layout``)."""
        if page not in self._pages:
            if self._pdf is None:
                raise FreedoniaError(f"page {page}: no text")
            exe = shutil.which("pdftotext")
            if exe is None:
                raise FreedoniaError("pdftotext (poppler-utils) is needed")
            proc = subprocess.run(  # noqa: S603 - argument list, no shell
                [exe, "-layout", "-f", str(page), "-l", str(page), str(self._pdf), "-"],
                check=True,
                capture_output=True,
            )
            self._pages[page] = _normalise(proc.stdout.decode("utf-8", "replace"))
        return self._pages[page]

    def match(self, page: int, pattern: str, what: str) -> re.Match[str]:
        """The single match of ``pattern`` on ``page``; error otherwise."""
        found = list(re.finditer(pattern, self.page(page)))
        if len(found) != 1:
            raise FreedoniaError(
                f"page {page}: {what}: expected one match of /{pattern}/, "
                f"found {len(found)}"
            )
        return found[0]

    def nums(self, page: int, pattern: str, what: str) -> tuple[Fraction, ...]:
        """Every group of the match as an exact number (``1,000`` ok)."""
        match = self.match(page, pattern, what)
        return tuple(Fraction(g.replace(",", "")) for g in match.groups())

    def num(self, page: int, pattern: str, what: str) -> Fraction:
        """The first group of the match as an exact number."""
        return self.nums(page, pattern, what)[0]


# --------------------------------------------------------------------------
# Expression formatting
# --------------------------------------------------------------------------


def fmt(value: Fraction) -> str:
    """An integer as ``42``, anything else as Python's float repr."""
    if value.denominator == 1:
        return str(value.numerator)
    return repr(float(value))


def growth(rate: Fraction) -> str:
    """``Growth(r%)``."""
    return f"Growth({fmt(rate)}%)"


def interp(*pairs: Fraction) -> str:
    """``Interp(year, value, ...)``."""
    return "Interp(" + ", ".join(fmt(v) for v in pairs) + ")"


REMAINDER = "Remainder(100)"
_INT = r"(\d+)"
_DEC = r"(\d+(?:\.\d+)?)"
_YEAR = r"(\d{4})"
_HALF_PERCENT = Fraction(1, 2)  # "half a percent", p. 17

Row = tuple[str, str, str, str, str, str]


# --------------------------------------------------------------------------
# Exercise 1.3: households (inputs pp. 13-14, 16-17)
# --------------------------------------------------------------------------


def ex1_rows(t: PdfText) -> list[Row]:
    """Current Accounts (1.3.2) and Baseline (1.3.4) of the household tree."""
    # pylint: disable=too-many-locals
    h = "Demand\\Household"
    u = h + "\\Urban\\Electrified"
    re_ = h + "\\Rural\\Electrified"
    rn = h + "\\Rural\\Non Electrified"
    fei, act = "Final Energy Intensity", "Activity Level"
    kwh_hh = "kWh/Household"

    households = t.num(13, rf"living in {_INT} million households", "households")
    hh_growth = t.num(16, rf"in the year 2010 at {_DEC}% per year", "household growth")
    urban = t.num(13, rf"Of these households, {_INT}% are in urban areas", "urban")
    urban_y, urban_end = t.nums(
        17, rf"By {_YEAR}, {_INT}% of Freedonia's households", "urban by 2040"
    )
    el_stove = t.num(13, rf"{_INT}% of urban households use electric stoves", "stoves")
    el_stove_end, el_stove_y = t.nums(
        17, rf"results in a {_INT}% market share by {_YEAR}", "electric stoves 2040"
    )
    el_stove_fei = t.num(13, rf"electric stoves is {_INT} kWh per household", "kWh")
    gas_fei = t.num(13, rf"natural gas stoves it is {_INT} cubic meters", "gas stoves")
    stove_trend = t.match(
        17,
        r"stoves is expected to decrease by (half a percent|[\d.]+%) every year",
        "stove intensity trend",
    ).group(1)
    stove_rate = (
        _HALF_PERCENT if stove_trend == "half a percent" else Fraction(stove_trend[:-1])
    )
    light = t.num(13, rf"consumes {_INT} kWh for lighting", "urban lighting")
    light_end, light_y = t.nums(
        17, rf"lighting intensity increases to {_INT} kWh per household by {_YEAR}", "l"
    )
    fridge_sat, fridge = t.nums(
        13,
        rf"{_INT}% of urban households have refrigerators, which consume {_INT} kWh",
        "urban refrigerators",
    )
    fridge_end, fridge_y = t.nums(
        17,
        rf"refrigeration intensity increases to {_INT} kWh per household by {_YEAR}",
        "urban refrigeration 2040",
    )
    other = t.num(13, rf"annually consume {_INT} kWh per urban household", "other")
    other_rate = t.num(17, rf"grows rapidly, at a rate of {_DEC}% per year", "other")

    rural_el = t.num(14, rf"Only {_INT}% of rural households have access", "rural el.")
    rel_a, rel_ya, rel_b, rel_yb = t.nums(
        17,
        rf"with electricity service to {_INT}% in {_YEAR} and {_INT}% in {_YEAR}",
        "rural electrification",
    )
    r_fridge_sat, r_fridge = t.nums(
        14,
        rf"{_INT}% of the electrified rural households own a refrigerator, "
        rf"which consumes {_INT} kWh",
        "rural refrigerators",
    )
    rfr_a, rfr_ya, rfr_b, rfr_yb = t.nums(
        17,
        rf"using a refrigerator is expected to increase to {_INT}% in {_YEAR}, "
        rf"and {_INT}% in {_YEAR}",
        "rural refrigerators 2020/2040",
    )
    r_light = t.num(14, rf"which consumes {_INT} kWh per household", "rural lighting")
    r_light_rate = t.num(
        17, rf"electric lighting is expected to increase by {_DEC}% per year", "rl"
    )
    kero_sat, kero = t.nums(
        14,
        rf"{_INT}% of these households also use kerosene lamps for additional "
        rf"lighting, using {_INT} liters per year",
        "rural kerosene lamps",
    )
    r_other = t.num(14, rf"account for {_INT} kWh per household per year", "other")
    rn_kero = t.num(14, rf"averaging {_INT} liters consumption", "kerosene lamps")
    # Cooking-device table of p. 14 (share %, annual kg per household).
    cooking = {}
    for device, fuel in (
        ("Charcoal Stove", "Charcoal"),
        ("LPG Stove", "LPG"),
        ("Wood Stove", "Wood"),
    ):
        cooking[device] = t.nums(
            14,
            rf"{device} {fuel} {_INT} % {_INT} kg",
            f"cooking table, row {device}",
        )
    if sum(share for share, _kg in cooking.values()) != 100:
        raise FreedoniaError("page 14: cooking table shares do not add up to 100 %")
    cook_y, lpg_end, char_end = t.nums(
        17,
        rf"by {_YEAR}, LPG stoves are used by {_INT}% of households, "
        rf"and charcoal stoves by {_INT}%",
        "rural cooking 2040",
    )

    stoves = u + "\\Cooking\\Electric Stoves"
    gas = u + "\\Cooking\\Natural Gas Stoves"
    rows: list[Row] = [
        (h, act, CA, "Million Household", "", fmt(households)),
        (h, act, REF, "Million Household", "", growth(hh_growth)),
        (h + "\\Urban", act, CA, SHARE, "", fmt(urban)),
        (h + "\\Urban", act, REF, SHARE, "", interp(urban_y, urban_end)),
        (h + "\\Rural", act, CA, SHARE, "", REMAINDER),
        # Every urban household is electrified (p. 13 gives no exception).
        (u, act, CA, SAT, "", "100"),
        (u + "\\Cooking", act, CA, SAT, "", "100"),
        (stoves, act, CA, SHARE, "", fmt(el_stove)),
        (stoves, act, REF, SHARE, "", interp(el_stove_y, el_stove_end)),
        (gas, act, CA, SHARE, "", REMAINDER),
        (stoves, fei, CA, kwh_hh, "Electricity", fmt(el_stove_fei)),
        (stoves, fei, REF, kwh_hh, "Electricity", growth(-stove_rate)),
        (gas, fei, CA, "Cubic Meter/Household", "Natural Gas", fmt(gas_fei)),
        (gas, fei, REF, "Cubic Meter/Household", "Natural Gas", growth(-stove_rate)),
        (u + "\\Lighting", act, CA, SAT, "", "100"),
        (u + "\\Lighting\\Existing", act, CA, SHARE, "", "100"),
        (u + "\\Lighting\\Existing", fei, CA, kwh_hh, "Electricity", fmt(light)),
        (
            u + "\\Lighting\\Existing",
            fei,
            REF,
            kwh_hh,
            "Electricity",
            interp(light_y, light_end),
        ),
        (u + "\\Refrigeration", act, CA, SAT, "", fmt(fridge_sat)),
        (u + "\\Refrigeration\\Existing", act, CA, SHARE, "", "100"),
        (u + "\\Refrigeration\\Existing", fei, CA, kwh_hh, "Electricity", fmt(fridge)),
        (
            u + "\\Refrigeration\\Existing",
            fei,
            REF,
            kwh_hh,
            "Electricity",
            interp(fridge_y, fridge_end),
        ),
        (u + "\\Other Uses", act, CA, SAT, "", "100"),
        (u + "\\Other Uses\\All", act, CA, SHARE, "", "100"),
        (u + "\\Other Uses\\All", fei, CA, kwh_hh, "Electricity", fmt(other)),
        (u + "\\Other Uses\\All", fei, REF, kwh_hh, "Electricity", growth(other_rate)),
        (re_, act, CA, SHARE, "", fmt(rural_el)),
        (re_, act, REF, SHARE, "", interp(rel_ya, rel_a, rel_yb, rel_b)),
        (rn, act, CA, SHARE, "", REMAINDER),
        (re_ + "\\Lighting", act, CA, SAT, "", "100"),
        (re_ + "\\Lighting\\Electric", act, CA, SAT, "", "100"),
        (re_ + "\\Lighting\\Electric", fei, CA, kwh_hh, "Electricity", fmt(r_light)),
        (
            re_ + "\\Lighting\\Electric",
            fei,
            REF,
            kwh_hh,
            "Electricity",
            growth(r_light_rate),
        ),
        (re_ + "\\Lighting\\Kerosene", act, CA, SAT, "", fmt(kero_sat)),
        (
            re_ + "\\Lighting\\Kerosene",
            fei,
            CA,
            "Liter/Household",
            "Kerosene",
            fmt(kero),
        ),
        (re_ + "\\Other Uses", act, CA, SAT, "", "100"),
        (re_ + "\\Other Uses\\All", act, CA, SHARE, "", "100"),
        (re_ + "\\Other Uses\\All", fei, CA, kwh_hh, "Electricity", fmt(r_other)),
        (re_ + "\\Refrigeration", act, CA, SAT, "", fmt(r_fridge_sat)),
        (
            re_ + "\\Refrigeration",
            act,
            REF,
            SAT,
            "",
            interp(rfr_ya, rfr_a, rfr_yb, rfr_b),
        ),
        (re_ + "\\Refrigeration\\Existing", act, CA, SHARE, "", "100"),
        (
            re_ + "\\Refrigeration\\Existing",
            fei,
            CA,
            kwh_hh,
            "Electricity",
            fmt(r_fridge),
        ),
        (rn + "\\Lighting", act, CA, SAT, "", "100"),
        (rn + "\\Lighting\\Kerosene", act, CA, SAT, "", "100"),
        (
            rn + "\\Lighting\\Kerosene",
            fei,
            CA,
            "Liter/Household",
            "Kerosene",
            fmt(rn_kero),
        ),
    ]
    # Rural cooking: the same devices for electrified and non-electrified homes.
    char_sh, char_kg = cooking["Charcoal Stove"]
    lpg_sh, lpg_kg = cooking["LPG Stove"]
    wood_kg = cooking["Wood Stove"][1]
    for rural in (re_, rn):
        c = rural + "\\Cooking"
        rows += [
            (c, act, CA, SAT, "", "100"),
            (c + "\\Charcoal Stove", act, CA, SHARE, "", fmt(char_sh)),
            (c + "\\Charcoal Stove", act, REF, SHARE, "", interp(cook_y, char_end)),
            (c + "\\LPG Stove", act, CA, SHARE, "", fmt(lpg_sh)),
            (c + "\\LPG Stove", act, REF, SHARE, "", interp(cook_y, lpg_end)),
            (c + "\\Wood Stove", act, CA, SHARE, "", REMAINDER),
            (
                c + "\\Charcoal Stove",
                fei,
                CA,
                "kg/Household",
                "Charcoal",
                fmt(char_kg),
            ),
            (c + "\\LPG Stove", fei, CA, "kg/Household", "LPG", fmt(lpg_kg)),
            (c + "\\Wood Stove", fei, CA, "kg/Household", "Wood", fmt(wood_kg)),
        ]
    return rows


# --------------------------------------------------------------------------
# Exercise 2: industry, transport, commerce (inputs pp. 13, 34-38, 40)
# --------------------------------------------------------------------------


def _industry_rows(t: PdfText) -> list[Row]:
    # pylint: disable=too-many-locals
    ind = "Demand\\Industry"
    steel, pulp = ind + "\\Iron and Steel", ind + "\\Pulp and Paper"
    other = ind + "\\Other Industry"
    act, fei = "Activity Level", "Final Energy Intensity"
    steel_t = t.num(34, r"Iron and Steel ([\d,]+) tonnes", "industrial output table")
    pulp_t = t.num(34, r"Pulp and paper ([\d,]+) tonnes", "industrial output table")
    other_usd = t.num(34, rf"Other Industry {_DEC} billion USD", "industrial output")
    coal_gj = t.num(34, rf"process heat requirements average {_DEC} GJ per tonne", "c")
    steel_el = t.num(34, rf"an average of {_DEC} GJ of electricity use", "steel el.")
    pulp_gj = t.num(34, rf"process heat requirements of {_DEC} GJ per tonne", "pulp")
    pulp_el = t.num(34, rf"requires {_DEC} MWh of electricity use", "pulp electricity")
    other_mgj, _other_y = t.nums(
        34, rf"consumed a total of {_DEC} Million GJ of energy in {_YEAR}", "other"
    )
    other_el = t.num(34, rf"{_INT}% of this energy was electricity", "other industry")
    gas_end, gas_y = t.nums(
        35,
        rf"Natural gas is expected to provide for {_INT}% of process heat "
        rf"requirements by {_YEAR}",
        "iron and steel gas share",
    )
    gas_better = t.num(35, rf"Natural gas boilers are {_INT}% more efficient", "gas")
    gas_factor = t.num(35, rf"Coal \* {_DEC}", "natural-gas intensity expression")
    if gas_factor != 1 - gas_better / 100:
        raise FreedoniaError(
            f"page 35: 'Coal * {fmt(gas_factor)}' disagrees with natural gas "
            f"boilers {fmt(gas_better)}% more efficient"
        )
    y1, y2, add_kt = t.nums(
        35,
        rf"one in {_YEAR} and one in {_YEAR}\. Each will add {_INT} thousand tonnes",
        "new paper plants",
    )
    other_rate = t.num(
        35, rf"Output of other industries is expected to grow at a rate of {_DEC}%", "o"
    )
    el_end, el_y = t.nums(
        35, rf"expected to rise to {_INT}% by the year {_YEAR}", "electricity share"
    )
    step = (
        f"Step({fmt(y1)}, {fmt(pulp_t + add_kt * 1000)}, "
        f"{fmt(y2)}, {fmt(pulp_t + 2 * add_kt * 1000)})"
    )
    coal_b, gas_b = steel + "\\Heat\\Coal Boiler", steel + "\\Heat\\Natural Gas Boiler"
    # Other Industry: aggregate intensity = energy / value added [GJ/USD].
    other_fei = other_mgj * 10**6 / (other_usd * 10**9)
    return [
        (steel, act, CA, "Tonne", "", fmt(steel_t)),
        (coal_b, act, CA, SHARE, "", REMAINDER),
        # Coal produces all process heat today (p. 34).
        (gas_b, act, CA, SHARE, "", "0"),
        (gas_b, act, REF, SHARE, "", interp(gas_y, gas_end)),
        (coal_b, fei, CA, "GJ/Tonne", "Coal Bituminous", fmt(coal_gj)),
        # p. 35 gives the gas intensity as "Coal * <factor>"; entered as its value.
        (gas_b, fei, CA, "GJ/Tonne", "Natural Gas", fmt(coal_gj * gas_factor)),
        (steel + "\\Electricity", fei, CA, "GJ/Tonne", "", fmt(steel_el)),
        (pulp, act, CA, "Tonne", "", fmt(pulp_t)),
        (pulp, act, REF, "Tonne", "", step),
        (pulp + "\\Heat", fei, CA, "GJ/Tonne", "Wood", fmt(pulp_gj)),
        (pulp + "\\Electricity", fei, CA, "MWh/Tonne", "", fmt(pulp_el)),
        (other, act, CA, "Billion US Dollar", "", fmt(other_usd)),
        (other, act, REF, "Billion US Dollar", "", growth(other_rate)),
        (other, fei, CA, "GJ/US Dollar", "", fmt(other_fei)),
        (other + "\\Electricity", "Fuel Share", CA, "%", "", fmt(other_el)),
        (other + "\\Electricity", "Fuel Share", REF, "%", "", interp(el_y, el_end)),
        (other + "\\Residual Fuel Oil", "Fuel Share", CA, "%", "", REMAINDER),
    ]


def _transport_rows(t: PdfText) -> list[Row]:
    # pylint: disable=too-many-locals
    tr = "Demand\\Transport"
    pas, fr = tr + "\\Passenger", tr + "\\Freight"
    act, fei = "Activity Level", "Final Energy Intensity"
    people = t.num(13, rf"Freedonia's {_INT} million people", "population")
    pop_rate = t.num(38, rf"total population is growing at {_DEC}% per year", "pop")
    elasticity = t.num(
        38, rf"with respect to income is {_DEC}\)", "travel income elasticity"
    )
    car_vkm, bus_vkm = t.nums(
        36,
        rf"cars were estimated to have traveled about {_DEC} billion km; "
        rf"buses traveled about {_DEC} billion km",
        "vehicle-km",
    )
    car_lf, bus_lf = t.nums(
        36,
        rf"\(load factor\) of {_DEC} people, while the similar average for "
        rf"buses is {_DEC} passengers",
        "load factors",
    )
    car_kml = t.num(36, rf"fuel economy of about {_DEC} km/liter of gasoline", "car")
    bus_kml = t.num(36, rf"travel about {_DEC} km/liter of diesel", "bus economy")
    rail_pkm = t.num(36, rf"reports {_DEC} billion passenger-km", "rail pkm")
    cars_end, cars_y = t.nums(
        38,
        rf"Cars are expected to account for {_INT}% of passenger road traffic "
        rf"by {_YEAR}",
        "cars 2040",
    )
    eff_rate = t.num(38, rf"expected improve by {_DEC}% per year", "efficiency")
    car_rate = t.num(
        38, rf"except for cars, which are expected to improve by {_DEC}%", "c"
    )
    rail_el = t.num(37, rf"{_INT}% of rail transit is by electric trains", "rail")
    rail_el_fei = t.num(
        37, rf"energy intensity of electric trains is {_DEC} kWh per passenger-km", "e"
    )
    diesel_more = t.num(37, rf"diesel trains is {_INT}% higher", "diesel trains")
    freight = t.num(38, rf"An average of {_INT} tonne-km of freight", "freight")
    freight_road = t.num(38, rf"{_INT}% of freight transport is by road", "freight")
    road_mj = t.num(38, rf"Road transport uses an average of {_DEC} MJ", "road")
    rail_mj = t.num(38, rf"intensity of {_DEC} MJ/tonne-km", "diesel freight trains")
    freight_rate = t.num(
        38, rf"freight transport is expected to grow at a rate of {_DEC}%", "freight"
    )
    # The student's worksheet of p. 37 (rows C, F, G, I, L, O), solved.
    car_pkm, bus_pkm = car_vkm * car_lf, bus_vkm * bus_lf
    road_pkm = car_pkm + bus_pkm
    total_pkm = road_pkm + rail_pkm
    pkm_person = total_pkm * 10**9 / (people * 10**6)
    eff = growth(-eff_rate)
    return [
        (tr, act, CA, "Million Person", "", fmt(people)),
        (tr, act, REF, "Million Person", "", growth(pop_rate)),
        (pas, act, CA, "Passenger-km/Person", "", fmt(pkm_person)),
        (
            pas,
            act,
            REF,
            "Passenger-km/Person",
            "",
            f"GrowthAs(Key\\Income, {fmt(elasticity)})",
        ),
        (pas + "\\Road", act, CA, SHARE, "", fmt(100 * road_pkm / total_pkm)),
        (pas + "\\Rail", act, CA, SHARE, "", REMAINDER),
        (pas + "\\Road\\Cars", act, CA, SHARE, "", fmt(100 * car_pkm / road_pkm)),
        (pas + "\\Road\\Cars", act, REF, SHARE, "", interp(cars_y, cars_end)),
        (pas + "\\Road\\Buses", act, CA, SHARE, "", REMAINDER),
        (
            pas + "\\Road\\Cars",
            fei,
            CA,
            "Liter/Passenger-km",
            "Gasoline",
            fmt(1 / (car_kml * car_lf)),
        ),
        (
            pas + "\\Road\\Cars",
            fei,
            REF,
            "Liter/Passenger-km",
            "Gasoline",
            growth(-car_rate),
        ),
        (
            pas + "\\Road\\Buses",
            fei,
            CA,
            "Liter/Passenger-km",
            "Diesel",
            fmt(1 / (bus_kml * bus_lf)),
        ),
        (pas + "\\Road\\Buses", fei, REF, "Liter/Passenger-km", "Diesel", eff),
        (pas + "\\Rail\\Electricity", act, CA, SHARE, "", fmt(rail_el)),
        (pas + "\\Rail\\Diesel", act, CA, SHARE, "", REMAINDER),
        (
            pas + "\\Rail\\Electricity",
            fei,
            CA,
            "kWh/Passenger-km",
            "",
            fmt(rail_el_fei),
        ),
        (pas + "\\Rail\\Electricity", fei, REF, "kWh/Passenger-km", "", eff),
        (
            pas + "\\Rail\\Diesel",
            fei,
            CA,
            "kWh/Passenger-km",
            "",
            fmt(rail_el_fei * (1 + diesel_more / 100)),
        ),
        (pas + "\\Rail\\Diesel", fei, REF, "kWh/Passenger-km", "", eff),
        (fr, act, CA, "Tonne-km/Person", "", fmt(freight)),
        (fr, act, REF, "Tonne-km/Person", "", growth(freight_rate)),
        (fr + "\\Road", act, CA, SHARE, "", fmt(freight_road)),
        (fr + "\\Rail", act, CA, SHARE, "", REMAINDER),
        (fr + "\\Road\\Diesel", fei, CA, "MJ/Tonne-km", "", fmt(road_mj)),
        (fr + "\\Road\\Diesel", fei, REF, "MJ/Tonne-km", "", eff),
        (fr + "\\Rail\\Diesel", fei, CA, "MJ/Tonne-km", "", fmt(rail_mj)),
        (fr + "\\Rail\\Diesel", fei, REF, "MJ/Tonne-km", "", eff),
    ]


def _commerce_rows(t: PdfText) -> list[Row]:
    # pylint: disable=too-many-locals
    com = "Demand\\Commercial"
    heat = com + "\\Space Heating"
    elec, oil = heat + "\\Electricity", heat + "\\Residual Fuel Oil"
    gas = heat + "\\Natural Gas"
    floor = t.num(40, rf"a total of {_INT} million square meters", "floor space")
    final = t.num(40, rf"heating purposes was {_INT} million GJ", "heating energy")
    t.match(40, r"each currently supply half of the total heating", "fuel split")
    eff_el = t.num(40, rf"efficiency of nearly {_INT}%", "electric heaters")
    eff_oil = t.num(40, rf"fuel oil boiler efficiencies average {_INT}%", "oil")
    eff_gas = t.num(40, rf"natural gas boilers have {_INT}% efficiency", "gas")
    floor_rate = t.num(40, rf"expected to grow at a rate of {_DEC}% per year", "floor")
    uei_rate = t.num(40, rf"decline by {_DEC}% per year, until", "useful intensity")
    gas_end = t.num(40, rf"share of floor space\) of {_INT}%", "gas share 2040")
    oil_end = t.num(40, rf"decline to only a {_INT}% market share", "oil share 2040")
    oil_eff_end, oil_y = t.nums(
        40,
        rf"Fuel oil systems are expected to reach an efficiency of {_INT}% "
        rf"by {_YEAR}",
        "oil efficiency 2040",
    )
    gas_eff_end, gas_y = t.nums(
        40,
        rf"natural gas systems are expected to reach an efficiency of {_INT}% "
        rf"by {_YEAR}",
        "gas efficiency 2040",
    )
    # Current Accounts gives final energy (half electric, half fuel oil); the
    # useful intensity and the device shares follow from the efficiencies.
    useful_el = final / 2 * eff_el / 100
    useful_oil = final / 2 * eff_oil / 100
    useful = useful_el + useful_oil
    act, uei = "Activity Level", "Useful Energy Intensity"
    return [
        (com, act, CA, "Million Square Meter", "", fmt(floor)),
        (com, act, REF, "Million Square Meter", "", growth(floor_rate)),
        (heat, uei, CA, "GJ/Square Meter", "", fmt(useful / floor)),
        (heat, uei, REF, "GJ/Square Meter", "", growth(-uei_rate)),
        (elec, act, CA, SHARE, "", REMAINDER),
        (oil, act, CA, SHARE, "", fmt(100 * useful_oil / useful)),
        (oil, act, REF, SHARE, "", interp(oil_y, oil_end)),
        # Natural gas is introduced later (p. 40): none in 2010.
        (gas, act, CA, SHARE, "", "0"),
        (gas, act, REF, SHARE, "", interp(gas_y, gas_end)),
        (elec, "Efficiency", CA, "%", "", fmt(eff_el)),
        (oil, "Efficiency", CA, "%", "", fmt(eff_oil)),
        (oil, "Efficiency", REF, "%", "", interp(oil_y, oil_eff_end)),
        (gas, "Efficiency", CA, "%", "", fmt(eff_gas)),
        (gas, "Efficiency", REF, "%", "", interp(gas_y, gas_eff_end)),
    ]


def ex2_rows(t: PdfText) -> list[Row]:
    """Exercise 2 (2.1 industry, 2.2 transport, 2.3 commerce)."""
    income, rate, _y = t.nums(
        38,
        rf"from its current level, \${_INT}, at a rate of {_DEC}% per year "
        rf"through {_YEAR}",
        "income",
    )
    key = [
        ("Key\\Income", "Activity Level", CA, "US Dollar", "", fmt(income)),
        ("Key\\Income", "Activity Level", REF, "US Dollar", "", growth(rate)),
    ]
    return key + _industry_rows(t) + _transport_rows(t) + _commerce_rows(t)


# --------------------------------------------------------------------------
# Expected results: the answer tables (screenshots)
# --------------------------------------------------------------------------


@dataclass(frozen=True)
class ResultTable:
    """One answer table: where it is and how its rows map to expected.csv.

    ``rows``: ``(depth, label, key)`` in the image's order (header and the
    final "Total" row included, header excluded).  ``key`` is the
    ``expected.csv`` item (``"@"`` = the row's branch path below
    ``prefix``) or ``None`` for rows not compared (duplicates of their
    parent, such as a single "Existing" device).  ``depth`` is checked
    against the label indentation, values against the parent/child sums.
    """

    page: int
    title: str
    size: tuple[int, int]  # image width x height in pixels
    years: tuple[int, ...]
    rows: tuple[tuple[int, str, str | None], ...]
    kind: str  # "fuel" | "branch"
    prefix: str = ""

    @property
    def where(self) -> str:
        """Page and title, for messages."""
        return f"page {self.page}, table {self.title!r}"


_Y4 = (2010, 2020, 2030, 2040)
_Y2 = (2010, 2040)
_TOTAL = (0, "Total", None)


def _branches(*rows: tuple[int, str] | tuple[int, str, None]) -> tuple[Any, ...]:
    """Branch rows: emitted (``"@"``) unless given a third element ``None``."""
    return tuple((r[0], r[1], "@" if len(r) == 2 else None) for r in rows)


EX1_TABLES = (
    ResultTable(
        19,
        "Energy Demand in the Baseline Scenario, By Fuel",
        (261, 181),
        _Y4,
        (
            (0, "Electricity", "electricity"),
            (0, "Natural Gas", "natural_gas"),
            (0, "Kerosene", "kerosene"),
            (0, "LPG", "lpg"),
            (0, "Wood", "biomass"),
            (0, "Charcoal", "charcoal"),
            (0, "Total", "TOTAL"),
        ),
        "fuel",
    ),
    ResultTable(
        19,
        "Energy Demand in the Baseline Scenario, By Branch",
        (338, 756),
        _Y4,
        _branches(
            (0, "Urban"),
            (1, "Electrified", None),
            (2, "Refrigeration"),
            (3, "Existing", None),
            (2, "Lighting"),
            (3, "Existing", None),
            (2, "Other Uses"),
            (3, "All", None),
            (2, "Cooking"),
            (3, "Electric Stoves"),
            (3, "Natural Gas Stoves"),
            (0, "Rural"),
            (1, "Electrified"),
            (2, "Lighting"),
            (3, "Electric"),
            (3, "Kerosene"),
            (2, "Other Uses"),
            (3, "All", None),
            (2, "Cooking"),
            (3, "Charcoal Stove"),
            (3, "LPG Stove"),
            (3, "Wood Stove"),
            (2, "Refrigeration"),
            (3, "Existing", None),
            (1, "Non Electrified"),
            (2, "Lighting"),
            (3, "Kerosene", None),
            (2, "Cooking"),
            (3, "Charcoal Stove"),
            (3, "LPG Stove"),
            (3, "Wood Stove"),
            (0, "Total", None),
        ),
        "branch",
    ),
)

EX2_TABLES = (
    ResultTable(
        36,
        "Industrial Energy Demand in Freedonia: Baseline, By Fuel",
        (198, 160),
        _Y2,
        (
            (0, "Electricity", "electricity"),
            (0, "Natural Gas", "natural_gas"),
            (0, "Residual Fuel Oil", "fuel_oil"),
            (0, "Coal Bituminous", "coal"),
            (0, "Wood", "biomass"),
            (0, "Total", "TOTAL"),
        ),
        "fuel",
        "Industry",
    ),
    ResultTable(
        36,
        "Industrial Energy Demand in Freedonia: Baseline, By Branch",
        (210, 253),
        _Y2,
        _branches(
            (0, "Iron and Steel"),
            (1, "Heat"),
            (1, "Electricity"),
            (0, "Pulp and Paper"),
            (1, "Heat"),
            (1, "Electricity"),
            (0, "Other Industry"),
            (1, "Electricity"),
            (1, "Residual Fuel Oil"),
            (0, "Total", None),
        ),
        "branch",
        "Industry",
    ),
    ResultTable(
        39,
        "Transport Energy Demand in Freedonia: Baseline, By Branch",
        (181, 318),
        _Y2,
        _branches(
            (0, "Passenger"),
            (1, "Road"),
            (2, "Cars"),
            (2, "Buses"),
            (1, "Rail"),
            (2, "Diesel"),
            (2, "Electricity"),
            (0, "Freight"),
            (1, "Road"),
            (2, "Diesel", None),
            (1, "Rail"),
            (2, "Diesel", None),
            (0, "Total", None),
        ),
        "branch",
        "Transport",
    ),
    ResultTable(
        39,
        "Transport Energy Demand in Freedonia: Baseline, By Fuel",
        (159, 112),
        _Y2,
        (
            (0, "Electricity", "electricity"),
            (0, "Gasoline", "gasoline"),
            (0, "Diesel", "diesel"),
            (0, "Total", "TOTAL"),
        ),
        "fuel",
        "Transport",
    ),
    ResultTable(
        41,
        "Commercial Space Heating Energy Demand: Baseline",
        (283, 115),
        _Y4,
        (
            (0, "Electricity", "electricity"),
            (0, "Natural Gas", "natural_gas"),
            (0, "Residual Fuel Oil", "fuel_oil"),
            (0, "Total", "TOTAL"),
        ),
        "fuel",
        "Commercial",
    ),
)

_CELL = re.compile(r"\d+\.\d|-")
_EDGE_TOLERANCE = 3  # px between a number's and its year header's right edge
_INDENT_TOLERANCE = 3  # px between labels of one tree depth


def _depths(xs: Sequence[int]) -> list[int]:
    """Indentation -> tree depth (distinct x positions, clustered)."""
    levels: list[int] = []
    for x in sorted(set(xs)):
        if not levels or x - levels[-1] > _INDENT_TOLERANCE:
            levels.append(x)
    return [
        next(i for i, lv in enumerate(levels) if abs(x - lv) <= _INDENT_TOLERANCE)
        for x in xs
    ]


def _check_sums(table: ResultTable, values: list[list[float]]) -> None:
    """Each parent equals the sum of its children, Total the sum of depth 0."""
    rows = table.rows
    last = len(rows) - 1
    for i, (depth, label, _key) in enumerate(rows):
        if i == last:
            children = [j for j in range(last) if rows[j][0] == 0]
        else:
            children = []
            for j in range(i + 1, last):
                if rows[j][0] <= depth:
                    break
                if rows[j][0] == depth + 1:
                    children.append(j)
        if not children:
            continue
        tol = 0.05 * (len(children) + 1) + 1e-9
        for col, year in enumerate(table.years):
            total = sum(values[j][col] for j in children)
            if abs(values[i][col] - total) > tol:
                raise FreedoniaError(
                    f"{table.where}: row {label!r} {year} = {values[i][col]} but "
                    f"its {len(children)} sub-rows add up to {total:.1f}; "
                    "the table was misread"
                )


def read_result_table(table: ResultTable, images: Sequence[Any]) -> list[list[float]]:
    """The numbers of one answer table, validated against its structure."""
    width, height = table.size
    found = [im for im in images if im.shape[1] == width and im.shape[0] == height]
    if len(found) != 1:
        raise FreedoniaError(
            f"{table.where}: expected one {width}x{height} image, found {len(found)}"
        )
    try:
        rows = read_table(found[0], len(table.years), table.where)
    except TableReadError as err:
        raise FreedoniaError(str(err)) from err
    header, body = rows[0], rows[1:]
    if header.cells != tuple(str(y) for y in table.years):
        raise FreedoniaError(
            f"{table.where}: header years {header.cells}, expected {table.years}"
        )
    if len(body) != len(table.rows):
        raise FreedoniaError(
            f"{table.where}: {len(body)} rows in the image, expected {len(table.rows)}"
        )
    depths = _depths([r.label_x for r in body])
    values: list[list[float]] = []
    for row, depth, (want, label, _key) in zip(body, depths, table.rows):
        if depth != want:
            raise FreedoniaError(
                f"{table.where}: row {label!r} is indented at depth {depth}, "
                f"expected {want}"
            )
        for col, (cell, edge) in enumerate(zip(row.cells, row.right_edges)):
            if not _CELL.fullmatch(cell):
                raise FreedoniaError(
                    f"{table.where}: row {label!r} column {col + 1}: {cell!r} "
                    "is not a one-decimal number"
                )
            if abs(edge - header.right_edges[col]) > _EDGE_TOLERANCE:
                raise FreedoniaError(
                    f"{table.where}: row {label!r}: a number is out of the "
                    f"{table.years[col]} column"
                )
        values.append([0.0 if c == "-" else float(c) for c in row.cells])
    _check_sums(table, values)
    return values


def expected_items(
    table: ResultTable, values: list[list[float]]
) -> list[tuple[str, int, float]]:
    """``(item, year, value)`` of the compared rows, in the image's order."""
    out: list[tuple[str, int, float]] = []
    path: list[str] = [table.prefix] if table.prefix and table.kind == "branch" else []
    base = len(path)
    for (depth, label, key), vals in zip(table.rows, values):
        del path[base + depth :]
        path.append(label)
        if key is None:
            continue
        item = "\\".join(path) if key == "@" else key
        out.extend((item, year, v) for year, v in zip(table.years, vals))
    return out


def _pdf_images(pdf: Path, pages: set[int]) -> dict[int, list[Any]]:
    try:
        return {p: extract_page_images(pdf, p) for p in sorted(pages)}
    except TableReadError as err:
        raise FreedoniaError(str(err)) from err


# --------------------------------------------------------------------------
# Our calibration and case specs
# --------------------------------------------------------------------------

# Heating values [GJ per unit] of the household fuels.  LEAP's default fuel
# table is not printed in the PDF, so one scalar per fuel was fitted to the
# published by-fuel column of 2040 (p. 19; the largest values, so the least
# rounding), then rounded: gas 34.0 MJ/m3, LPG 47.3 GJ/t (= IPCC 2006),
# charcoal 28.9 GJ/t, wood 15.52 GJ/t, kerosene 36.1 GJ/m3.  Every other
# published number (2010-2030 by fuel, all branch rows, and the electricity
# column, which needs no heating value) is an independent check.  The values
# are also consistent with the Current Accounts table (p. 15).
FUEL_MAP_EX1: dict[str, Any] = {
    "Natural Gas": {"fuel": "natural_gas", "physical": {"m3": 0.034}},
    "Kerosene": {"fuel": "kerosene", "physical": {"m3": 36.1}},
    "LPG": {"fuel": "lpg", "physical": {"tonne": 47.3}},
    "Wood": {"fuel": "biomass", "physical": {"tonne": 15.52}},
    "Charcoal": {"fuel": "charcoal", "physical": {"tonne": 28.9}},
}
# Liquid-fuel heating values [GJ/m3] fitted to the 2040 cars and buses rows
# of p. 39 (values below); with them 2010 reproduces the published values.
# The household fuels keep the Exercise 1 values.
FUEL_MAP_EX2: dict[str, Any] = {
    **FUEL_MAP_EX1,
    "Coal Bituminous": "coal",
    "Residual Fuel Oil": "fuel_oil",
    "Gasoline": {"fuel": "gasoline", "physical": {"m3": 33.2}},
    "Diesel": {"fuel": "diesel", "physical": {"m3": 37.8}},
}

CASE_EX1: dict[str, Any] = {
    "name": "freedonia_ex1",
    "size": "small",
    "source": "SEI LEAP Training Exercises 2020, Exercise 1.3 (pp. 13-19)",
    "inputs": ["inputs.csv", "scenarios.csv"],
    "fuel_map": "fuel_map.json",
    "scenario": REF,
    "base_year": 2010,
    "years": "2010-2040",
    "branch_prefix": "Household",
    "expected": "expected.csv",
    "unit": "Million GJ",
    "abs_tol": 0.06,
    "rel_tol": 0.01,
}
CASE_EX2: dict[str, Any] = {
    "name": "freedonia_ex2",
    "size": "medium",
    "source": "SEI LEAP Training Exercises 2020, Exercises 1.3 + 2 (pp. 13-41)",
    "inputs": [
        "../freedonia_ex1/inputs.csv",
        "inputs.csv",
        "../freedonia_ex1/scenarios.csv",
    ],
    "fuel_map": "fuel_map.json",
    "scenario": REF,
    "base_year": 2010,
    "years": "2010-2040",
    "expected": "expected.csv",
    "unit": "Million GJ",
    "abs_tol": 0.06,
    "rel_tol": 0.01,
}
_INPUT_HEADER = ["Branch", "Variable", "Scenario", "Units", "Fuel", "Expression"]


def _write_csv(path: Path, header: list[str], rows: Sequence[Sequence[Any]]) -> None:
    with path.open("w", newline="", encoding="utf-8") as fh:
        writer = csv.writer(fh)
        writer.writerow(header)
        writer.writerows(rows)


def _write_json(path: Path, data: Any) -> None:
    path.write_text(json.dumps(data, indent=1) + "\n", encoding="utf-8")


def _sources(name: str, what: str, pdf_sha: str, day: str) -> str:
    return (
        f'{name}: leap2gtopt e2e case built from SEI "LEAP Training '
        f'Exercises" (September 2020), {what}\n'
        f"  URL: {PDF_URL}\n"
        f"  sha256: {pdf_sha}\n"
        f"  Built: {day} by `leap2gtopt fetch-freedonia` "
        "(scripts/leap2gtopt/freedonia.py: page/table mapping, formulas, "
        "fitted heating values)\n"
        "  Regenerate + run: leap2gtopt fetch-freedonia --out <parent dir> --run\n"
        f"  Licence: {LICENCE_NOTE}\n"
    )


def build_cases(
    text: PdfText,
    images: dict[int, list[Any]],
    out: Path,
    *,
    pdf_sha: str = PDF_SHA256,
    day: str | None = None,
) -> list[Path]:
    """Write ``freedonia_ex1`` and ``freedonia_ex2`` under ``out``."""
    day = day or dt.date.today().isoformat()
    ex1, ex2 = out / "freedonia_ex1", out / "freedonia_ex2"
    rows1, rows2 = ex1_rows(text), ex2_rows(text)
    exp1: list[tuple[Any, ...]] = []
    for table in EX1_TABLES:
        values = read_result_table(table, images.get(table.page, []))
        exp1 += [(table.kind, *it) for it in expected_items(table, values)]
    exp2: list[tuple[Any, ...]] = []
    for table in EX2_TABLES:
        values = read_result_table(table, images.get(table.page, []))
        sector = table.prefix if table.kind == "fuel" else ""
        for item, year, value in expected_items(table, values):
            exp2.append((table.kind, sector, item, year, value))
    for case in (ex1, ex2):
        case.mkdir(parents=True, exist_ok=True)
    _write_csv(ex1 / "inputs.csv", _INPUT_HEADER, rows1)
    _write_csv(ex1 / "scenarios.csv", ["Scenario", "Parent"], [(REF, CA)])
    _write_csv(ex1 / "expected.csv", ["kind", "item", "year", "value"], exp1)
    _write_json(ex1 / "fuel_map.json", FUEL_MAP_EX1)
    _write_json(ex1 / "case.json", CASE_EX1)
    _write_csv(ex2 / "inputs.csv", _INPUT_HEADER, rows2)
    _write_csv(ex2 / "expected.csv", ["kind", "sector", "item", "year", "value"], exp2)
    _write_json(ex2 / "fuel_map.json", FUEL_MAP_EX2)
    _write_json(ex2 / "case.json", CASE_EX2)
    (ex1 / "SOURCES.txt").write_text(
        _sources("freedonia_ex1", "Exercise 1.3 (households)", pdf_sha, day),
        encoding="utf-8",
    )
    (ex2 / "SOURCES.txt").write_text(
        _sources(
            "freedonia_ex2",
            "Exercises 1.3 + 2 (industry, transport, commerce)",
            pdf_sha,
            day,
        ),
        encoding="utf-8",
    )
    return [ex1, ex2]


def _pdf_sources(day: str) -> str:
    return (
        'SEI "LEAP Training Exercises" (September 2020)\n'
        f"  URL: {PDF_URL}\n"
        f"  sha256: {PDF_SHA256}\n"
        f"  Checked: {day} by `leap2gtopt fetch-freedonia`\n"
        f"  Licence: {LICENCE_NOTE}\n"
    )


# --------------------------------------------------------------------------
# Command line
# --------------------------------------------------------------------------


def default_out_dir(environ: dict[str, str] | None = None) -> Path:
    """First ``$LEAP2GTOPT_CASES_DIR`` entry, else ~/data/fuentes/leap_models."""
    env = os.environ if environ is None else environ
    first = next(iter(filter(None, env.get(ENV_CASES_DIR, "").split(os.pathsep))), "")
    if first:
        return Path(first).expanduser()
    return Path.home() / "data" / "fuentes" / "leap_models"


def add_arguments(parser: Any) -> None:
    """Options of ``leap2gtopt fetch-freedonia``."""
    parser.add_argument(
        "--out",
        type=Path,
        default=None,
        help=f"parent dir of the cases (default: ${ENV_CASES_DIR} or "
        "~/data/fuentes/leap_models)",
    )
    parser.add_argument(
        "--pdf",
        type=Path,
        default=None,
        help=f"the PDF (default: <out>/{PDF_DIR}/{PDF_NAME}, downloaded when absent)",
    )
    parser.add_argument(
        "--run",
        action="store_true",
        help="then run the e2e test (pytest test_external_cases.py)",
    )
    parser.add_argument(
        "--gtopt-bin",
        default=None,
        help="gtopt binary for --run (default: $GTOPT_BIN)",
    )


def run_e2e(
    cases: Sequence[Path],
    gtopt_bin: str | None,
    runner: Callable[..., subprocess.CompletedProcess[bytes]] = subprocess.run,
) -> int:
    """pytest ``test_external_cases.py`` on ``cases``; its exit code."""
    test = Path(__file__).resolve().parent / "tests" / "test_external_cases.py"
    env = dict(os.environ)
    env[ENV_CASES_DIR] = os.pathsep.join(str(c) for c in cases)
    if gtopt_bin:
        env["GTOPT_BIN"] = gtopt_bin
    _soft, hard = resource.getrlimit(resource.RLIMIT_CORE)
    resource.setrlimit(resource.RLIMIT_CORE, (hard, hard))  # core dumps on
    cmd = [sys.executable, "-m", "pytest", "-q", "-m", "", str(test)]
    logger.info("running %s", " ".join(cmd))
    proc = runner(cmd, cwd=test.parents[2], env=env, check=False)
    return int(proc.returncode)


def fetch_main(args: Any) -> int:
    """``leap2gtopt fetch-freedonia``."""
    out = args.out or default_out_dir()
    pdf = args.pdf or out / PDF_DIR / PDF_NAME
    day = dt.date.today().isoformat()
    try:
        if args.pdf is not None:
            if not pdf.is_file():
                raise FreedoniaError(f"{pdf}: no such file")
            _check_sha(pdf, PDF_SHA256)
        else:
            download_pdf(pdf)
            (pdf.parent / "SOURCES.txt").write_text(_pdf_sources(day), encoding="utf-8")
        pages = {t.page for t in (*EX1_TABLES, *EX2_TABLES)}
        cases = build_cases(PdfText(pdf), _pdf_images(pdf, pages), out, day=day)
    except FreedoniaError as err:
        logger.error("%s", err)
        return 2
    for case in cases:
        logger.info("wrote %s", case)
    if args.run:
        return run_e2e(cases, args.gtopt_bin or os.environ.get("GTOPT_BIN"))
    return 0
