# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Daily operating instructions of a system operator, as an AMPL input file.

``data/instrucciones_cen.tampl`` holds the instructions of the daily report
(section 3.4) that neither PLP nor PLEXOS have.  :func:`add_instructions`
fills in the units of every plant and the blocks of the case, writes
``<name>.pampl`` in the case and adds it to ``user_constraint_files``.

The same file serves the three kinds of stage, whatever the method that
solves them:

``cronologica``
    The blocks are the real hours one after another (the PCP week).
``tipica``
    A typical day or week that repeats: the blocks follow each other inside
    the period and the last one is before the first (``Stage.periodic``).
``bloques``
    Plain load blocks: a block joins hours of the stage, in no order.

In an hourly stage a limit holds in every hour.  Where a block joins hours a
variable is the mean of its block, so each limit is written in the form that
it implies for means, never a tighter one:

* a limit by hour holds in the blocks whose hours all have it;
* a change from one hour to the next holds between the means of two
  consecutive blocks, times the hours between their centres, where the blocks
  are in order (``Stage.chronological``); plain load blocks do not have it;
* a mean of the day holds for the mean of the stage;
* a rule that depends on the level at the start holds in the first phase.

The mean of a block can follow a limit that one of its hours breaks: there a
limit is an approximation, except "no reserve", which is exact.  A window
shorter than the blocks is not applied.  The report of the build says which
one it is (``forms`` of every instruction).

A limit can also name its kinds of stage, ``horas(etapas='cronologica')`` or
``horas(etapas=('tipica', 'bloques'))``, so that one instruction has a text
for each.

An instruction can take the units of a row of the PCP (``fila_pcp``).  When it
is in force all the week it replaces that row, which becomes inactive.

An instruction can also have ``var x binary;`` (either-or rules) and
``let {{ minimo_tecnico('UNIT') }} := param;`` (a lower technical minimum,
``Commitment.pmin``).  Both need the unit commitments, so they hold in the hours
of the PCP week (``horas_uc()``) and are not written in a case without
commitments: no integer variable enters the SDDP.  A ``let`` has no hours; the
blocks where the instruction is not in force keep the old minimum with a row.

``gtopt-daily coarsen`` writes the file again for its blocks, from the copy
of the input file in the case (:func:`rewrite_instructions`).

Every instruction carries its description in plain words, its source and date,
the days it is in force and, when it is seasonal, the days of the year.

Other operators have a file each, ``data/instrucciones_<operator>.tampl`` and
``..._historial.tampl`` for the expired orders.  The functions are the same;
those that the Chilean file does not use are in docs/user-constraints.md.
A ``var x binary;`` goes only in rows with ``horas_uc()``, the hourly week with
unit commitments: a binary never enters a stage of the SDDP.
"""

from __future__ import annotations

import fnmatch
import math
import re
import shutil
import textwrap
from collections.abc import Callable, Iterable, Sequence
from dataclasses import asdict, dataclass, field
from datetime import date, datetime, timedelta
from pathlib import Path
from typing import Any

import jinja2
import numpy as np
import pandas as pd
from jinja2.sandbox import SandboxedEnvironment

from gtopt_daily.calendar import Layout
from gtopt_daily.pcp_week import PAMPL_STMT_RX
from gtopt_shared.json_input import load_json

#: The instructions shipped with the package.
DEFAULT_FILE = Path(__file__).parent / "data" / "instrucciones_cen.tampl"
#: The expired ones, kept as a reference for similar orders.
HISTORY_FILE = DEFAULT_FILE.with_name("instrucciones_cen_historial.tampl")

#: Reserve services: Chile, Guatemala (AMM), Peru (COES), Argentina (CAMMESA),
#: Colombia (CNO).
SERVICES = (
    *("CPF", "CSF", "CTF"),
    *("RRR", "RRO", "RRa"),
    *("RPF", "RSF"),
    *("R5M", "R10", "R20"),
    "AGC",
)

#: ``duracion_etapa()`` until the stages of the row are known.
_STAGE_HOURS = "@STAGE_HOURS@"
_PICK = re.compile(r"@H(\d+)@")
_LIMIT = re.compile(
    r"(?P<head>[^:]*?(?:\"[^\"]*\")?[^:\"]*:)(?P<lhs>.*?)(?P<op><=|>=|=)(?P<rhs>.*),"
    r"\s*@H(?P<pick>\d+)@\s*;",
    re.S,
)
_STATEMENT = re.compile(r"^(inactive\s+)?constraint\s+(\w+)[^;]*;", re.M)
#: ``let TARGET := value;``; the target is a mark of ``minimo_tecnico()``.
_LET = re.compile(r"^let\s+(?P<target>[^;]*?)\s*:=\s*(?P<value>[^;]*?)\s*;", re.M)
_LET_MARK = re.compile(r"@L(\d+)@")
#: ``var NAME attributes;`` (without attributes it only names a slack).
_VAR = re.compile(r"^var\s+(?P<name>\w+)\s+(?P<kind>[^;]+);", re.M)
#: Largest reserve [MW] that the PCP writes for a unit that gives none.
TOKEN_RESERVE = 0.02
#: Mark of a statement that cannot be written: ``@@reason@@``.
_SKIP = re.compile(r"@@([^@]*)@@")
_SEASON = re.compile(r"(\d\d)-(\d\d)\.\.(\d\d)-(\d\d)")
#: Elevation-volume functions of the Coordinador.
_LEVELS = (
    Path(__file__).parents[1] / "gtopt_expand" / "templates" / "cen_cota_volumen.json"
)
_WEEKDAYS = ("lunes", "martes", "miércoles", "jueves", "viernes", "sábado", "domingo")
#: First line of the written file; the block version of the case reads it.
FILE_MARK = "# gtopt-daily: limits by hour"
#: Mark of a row of the PCP that an instruction replaces.
REPLACED_MARK = "replaced by the instruction"
_TERM = re.compile(r"(?=(?<=\S)\s+[+-]\s+)")
#: First word of ``bloques`` in the file -> the form in the report.
BLOCK_FORMS = {
    "exacta": "exact",
    "aproximada": "approximate",
    "no aplica": "not applied",
}
#: Kinds of stage: real hours in order, a typical day or week that repeats,
#: plain load blocks.
STAGE_KINDS = ("cronologica", "tipica", "bloques")
#: ``--instructions-stages``: every stage, or the PCP week alone.
STAGES = ("all", "week")


def volume_at_level(reservoir: str, level: float) -> float:
    """Volume [hm3] of *reservoir* at *level* [m a.s.l.] (Coordinador curves)."""
    curve = load_json(_LEVELS)["reservoirs"].get(reservoir)
    if curve is None:
        raise ValueError(f"no elevation-volume function for {reservoir}")
    low, high = curve["valid_cota_range_msnm"]
    if not low <= level <= high:
        raise ValueError(f"{reservoir}: level {level} m outside of {low}..{high} m")
    if curve["form"] == "polynomial":
        x = level - curve["h_ref_msnm"]
        volume = sum(c * x**k for k, c in enumerate(curve["coefficients"]))
    else:
        table = [(p["cota_msnm"], p["volumen_hm3"]) for p in curve["table"]]
        k = max(i for i, (h, _) in enumerate(table[:-1]) if h <= level)
        (h0, v0), (h1, v1) = table[k : k + 2]
        volume = v0 + (level - h0) / (h1 - h0) * (v1 - v0)
    return round(volume, 3)


def instructions_file(option: str) -> Path | None:
    """The file of ``--instructions``: a shipped name, ``none`` or a path."""
    key = option.strip()
    if key.lower() == "none":
        return None
    shipped = shipped_files()
    path = shipped.get(key.lower(), Path(key))
    if not path.is_file():
        raise ValueError(
            f"--instructions: no such file: {path} (shipped: {', '.join(shipped)})"
        )
    return path


def shipped_files() -> dict[str, Path]:
    """Name -> file: ``cen``, ``amm``, ``amm_historial``, ...

    ``historial`` alone is the one of the Coordinador.
    """
    files = {
        f.stem.removeprefix("instrucciones_"): f
        for f in sorted(DEFAULT_FILE.parent.glob("instrucciones_*.tampl"))
    }
    return {**files, "historial": HISTORY_FILE}


@dataclass(frozen=True)
class Cell:
    """One block of the case and the hours that it joins."""

    stage: int
    block: int
    phase: int
    hours: tuple[datetime, ...]
    kind: str = "bloques"
    #: ``Stage.chronological``: gtopt has the value of the block before.
    ordered: bool = False


def _kind_of(chronological: bool, periodic: bool) -> str:
    if periodic:
        return "tipica"
    return "cronologica" if chronological else "bloques"


def cells_of_layout(layout: Layout) -> list[Cell]:
    """The blocks of *layout*, numbered from 1."""
    out: list[Cell] = []
    for k, st in enumerate(layout.stages, start=1):
        kind = _kind_of(st.chronological, st.period_hours is not None)
        for b in st.blocks:
            hours = tuple(layout.origin + timedelta(hours=h) for h in sorted(b))
            out.append(Cell(k, len(out) + 1, st.phase, hours, kind, st.chronological))
    return out


def cells_of_map(sim: dict[str, Any], hour_map: pd.DataFrame) -> list[Cell]:
    """The blocks of a case, with the hours of its block-hour map."""
    phase = {
        s: k
        for k, ph in enumerate(sim["phase_array"])
        for s in range(ph["first_stage"], ph["first_stage"] + ph["count_stage"])
    }
    when = pd.to_datetime(hour_map[["year", "month", "day"]]) + pd.to_timedelta(
        hour_map["hour"] - 1, unit="h"
    )
    hours = when.sort_values().groupby(hour_map["block"]).agg(list)
    out: list[Cell] = []
    for k, st in enumerate(sim["stage_array"]):
        ordered = bool(st.get("chronological"))
        periodic = st.get("periodic", st.get("period_hours") is not None)
        kind = _kind_of(ordered, bool(periodic))
        for i in range(st["first_block"], st["first_block"] + st["count_block"]):
            uid = int(sim["block_array"][i]["uid"])
            mine = tuple(t.to_pydatetime() for t in hours.get(uid, []))
            out.append(Cell(int(st["uid"]), uid, phase[k], mine, kind, ordered))
    return out


def _runs(cell: Cell) -> list[tuple[datetime, int]]:
    """Start and length of every run of consecutive hours."""
    out: list[tuple[datetime, int]] = []
    for when in cell.hours:
        if out and out[-1][0] + timedelta(hours=out[-1][1]) == when:
            out[-1] = (out[-1][0], out[-1][1] + 1)
        else:
            out.append((when, 1))
    return out


@dataclass
class _Pick:
    """Where a limit holds: the cells of every factor of its right side."""

    groups: dict[float, list[Cell]] = field(default_factory=dict)
    #: Hours between the centres of a block and the one before it.
    climbs: dict[int, float] = field(default_factory=dict)
    #: ``dias('domingo')``: the mean of a longer stage does not have it.
    one_day: bool = False
    #: The blocks of its kinds of stage.
    blocks: dict[int, Cell] = field(default_factory=dict)
    #: No window of the day: every hour in force has the limit.
    all_day: bool = False
    #: Cells of ``groups`` that are the end of a stage of load blocks.
    stage_end: set[int] = field(default_factory=set)
    #: From ``horas_uc()``: only hours where the units have commitments.
    uc: bool = False

    def add(self, factor: float, cell: Cell) -> None:
        """One more block with this factor."""
        self.groups.setdefault(factor, []).append(cell)


def _index_set(numbers: Iterable[int]) -> str:
    """``{1, 5..10}``: the sorted numbers, runs as ranges."""
    runs: list[list[int]] = []
    for n in sorted(set(numbers)):
        if runs and n == runs[-1][1] + 1:
            runs[-1][1] = n
        else:
            runs.append([n, n])
    return "{" + ", ".join(f"{a}..{b}" if b > a else f"{a}" for a, b in runs) + "}"


def _day(text: str, what: str) -> date:
    try:
        return date.fromisoformat(text)
    except (TypeError, ValueError) as exc:
        raise ValueError(f"{what} must be a date YYYY-MM-DD, not {text!r}") from exc


@dataclass(frozen=True)
class Instruction:
    """Who asks for what, and when."""

    id: str
    descripcion: str
    fuente: str
    fecha: str
    desde: str
    hasta: str | None = None
    temporada: str | None = None
    activa: bool = True
    #: How the stages of plain load blocks, and those of a typical period when
    #: it is not the same, have it; starts with one of :data:`BLOCK_FORMS`.
    bloques: str | None = None
    tipica: str | None = None

    def __post_init__(self) -> None:
        for name in ("id", "descripcion", "fuente"):
            if not str(getattr(self, name)).strip():
                raise ValueError(f"instruccion {self.id!r}: {name} is empty")
        _day(self.fecha, f"instruccion {self.id}: fecha")
        first = _day(self.desde, f"instruccion {self.id}: desde")
        if self.hasta is not None:
            if _day(self.hasta, f"instruccion {self.id}: hasta") < first:
                raise ValueError(f"instruccion {self.id}: hasta is before desde")
        for name in ("bloques", "tipica"):
            form = getattr(self, name)
            if form is not None and not form.startswith(tuple(BLOCK_FORMS)):
                raise ValueError(
                    f"instruccion {self.id}: {name} must start with one of "
                    f"{', '.join(BLOCK_FORMS)}"
                )
        if self.temporada is not None:
            m = _SEASON.fullmatch(self.temporada)
            if m is None:
                raise ValueError(
                    f"instruccion {self.id}: temporada must be 'MM-DD..MM-DD', "
                    f"not {self.temporada!r}"
                )
            for month, day in ((m[1], m[2]), (m[3], m[4])):
                _day(f"2000-{month}-{day}", f"instruccion {self.id}: temporada")

    def in_force(self, when: datetime) -> bool:
        """Whether it holds in the hour that starts at *when*."""
        day = when.date().isoformat()
        if not self.activa or day < self.desde:
            return False
        if self.hasta is not None and day > self.hasta:
            return False
        if self.temporada is None:
            return True
        first, last = self.temporada.split("..")
        if first <= last:
            return first <= day[5:] <= last
        return day[5:] >= first or day[5:] <= last

    def header(self) -> str:
        """The comment above its constraints."""
        until = f"hasta {self.hasta}" if self.hasta else "sin término"
        season = f"; cada año del {self.temporada}" if self.temporada else ""
        lines = [
            f"{self.id}: {self.descripcion}",
            f"Fuente: {self.fuente} ({self.fecha})",
            f"Vigencia: desde {self.desde}, {until}{season}"
            + ("" if self.activa else "; DESACTIVADA"),
        ]
        if self.bloques:
            both = "" if self.tipica else " y de período típico"
            lines.append(f"En etapas por bloques{both}: {self.bloques}")
        if self.tipica:
            lines.append(f"En etapas de período típico: {self.tipica}")
        return "\n".join(
            textwrap.fill(
                " ".join(line.split()),
                78,
                initial_indent="# ",
                subsequent_indent="#   ",
            )
            for line in lines
        )


@dataclass
class _Case:
    """What the file may ask of the case."""

    system: dict[str, Any]
    cells: list[Cell]
    #: Directory of the case, with its tables.
    folder: Path
    generators: dict[str, dict[str, Any]] = field(init=False)
    #: The instruction being written.
    current: Instruction | None = field(init=False, default=None)
    entries: list[dict[str, Any]] = field(init=False, default_factory=list)
    picks: list[_Pick] = field(init=False, default_factory=list)
    #: Rows of the PCP that the current instruction takes its units from.
    taken: set[str] = field(init=False, default_factory=set)
    #: The commitments of every ``minimo_tecnico()``.
    minima: list[list[dict[str, Any]]] = field(init=False, default_factory=list)
    #: Blocks of the case that the limits leave out (``--instructions-stages``).
    others: list[Cell] = field(default_factory=list)
    #: The operation tables of ``tabla()``.
    tables: list[dict[str, Any]] = field(init=False, default_factory=list)
    _largest: dict[str, dict[int, float] | None] = field(
        init=False, default_factory=dict
    )
    _tables: dict[Path, pd.DataFrame] = field(init=False, default_factory=dict)

    def __post_init__(self) -> None:
        self.generators = {
            str(g["name"]): g for g in self.system.get("generator_array", [])
        }
        joined = {c.stage for c in self.cells if len(c.hours) != 1}
        self._hourly = {c.stage for c in self.cells} - joined
        #: Generator (name or uid) -> name and data of its commitment.  A
        #: member of a configuration commitment has a status of its own.
        self._uc: dict[Any, tuple[str, dict[str, Any], bool]] = {}
        for c in self.system.get("commitment_array", []):
            if "generator" in c:
                self._uc[c["generator"]] = (str(c["name"]), c, False)
            for m in c.get("members") or []:
                self._uc[m["generator"]] = (str(m["name"]), m, True)
        first = {c.phase for c in self.cells[:1]}
        self._week = [
            c for c in self.cells if c.phase in first and c.kind == "cronologica"
        ]
        rows: dict[int, list[int]] = {}
        for c in [*self.cells, *self.others]:
            rows.setdefault(c.stage, []).append(c.block)
        #: Block -> its place in a ``[stage][block]`` matrix of the JSON.
        self._place = {
            block: (i, j)
            for i, blocks in enumerate(rows.values())
            for j, block in enumerate(blocks)
        }

    def _turbines(self, plant: str) -> list[dict[str, Any]]:
        """The turbines that take water at the junction *plant*."""
        start = {
            w["name"]: w.get("junction_a")
            for w in self.system.get("waterway_array", [])
        }
        return [
            t
            for t in self.system.get("turbine_array", [])
            if t.get("junction_a", start.get(t.get("waterway"))) == plant
        ]

    def _units(self, plant: str) -> list[str]:
        """The generators of *plant*, or *plant* itself when it is a unit.

        Without a junction of that name: the generators called ``PLANT-H1``,
        ``PLANT_U1``, ``PLANT-C``...  A pattern (``UNIT-TG+TV_G*``) is one
        machine with a generator for every fuel: those with power in the week.
        """
        if _is_pattern(plant):
            return [
                name
                for name in self.generators
                if fnmatch.fnmatchcase(name, plant) and self._has_power(name)
            ]
        units = [str(t["generator"]) for t in self._turbines(plant)]
        if units or plant in self.generators:
            return units or [plant]
        unit = re.compile(re.escape(plant) + r"[-_][A-Z]{0,2}\d*")
        return [name for name in self.generators if unit.fullmatch(name)]

    def _power(self, plant: str, attribute: str) -> str:
        units = self._units(plant)
        if not units and _is_pattern(plant):
            return f"@@no unit {plant} with power in the week@@"
        return (
            " + ".join(f"generator('{u}').{attribute}" for u in units)
            or f"@@no plant {plant}@@"
        )

    def potencia_disponible(self, plant: str) -> str:
        """Largest power of all the units of *plant* in the hour, a parameter."""
        return self._power(plant, "pmax")

    def _lake(self, name: str) -> dict[str, Any] | None:
        lakes = self.system.get("reservoir_array", [])
        return next((r for r in lakes if r["name"] == name), None)

    def generacion(self, plant: str) -> str:
        """Power of all the units of *plant*."""
        return self._power(plant, "generation")

    def generacion_previa(self, plant: str) -> str:
        """Power of all the units of *plant*, one hour before."""
        return self._power(plant, "generation_prev")

    def _flows(self, plant: str) -> list[str]:
        terms = [f"turbine('{t['name']}').flow" for t in self._turbines(plant)]
        if not terms:  # a lake with gates alone
            terms = [
                f"waterway('{w['name']}').flow"
                for w in self.system.get("waterway_array", [])
                if w.get("junction_a") == plant
            ]
        if terms and self._lake(plant):
            terms.append(f"reservoir('{plant}').drain")
        return terms

    def caudal(self, plant: str) -> str:
        """Water below *plant*: its turbines (without them, its gates) and spill."""
        return " + ".join(self._flows(plant)) or f"@@no plant {plant}@@"

    def caudal_previo(self, plant: str) -> str:
        """The same water, one hour before; goes with horas(primera=False)."""
        return (
            " + ".join(f"{t}_prev" for t in self._flows(plant))
            or f"@@no plant {plant}@@"
        )

    def _uc_of(self, unit: str) -> tuple[str, dict[str, Any], bool] | None:
        """Name and data of the commitment of *unit*; whether it is a member."""
        uid = self.generators.get(unit, {}).get("uid")
        return self._uc.get(unit, self._uc.get(uid))

    def _commitment(self, plant: str, attribute: str) -> str:
        units = self._units(plant)
        if not units:
            return f"@@no plant {plant}@@"
        terms = []
        for unit in units:
            found = self._uc_of(unit)
            if found and found[2] and attribute != "status":
                return f"@@{unit} is a fuel of a configuration: only estado()@@"
            if found:
                terms.append(f"commitment('{found[0]}').{attribute}")
            elif self._has_power(unit):
                return f"@@{unit} has no commitment@@"
        # the PCP leaves out the commitment of a unit in maintenance: it is off
        return " + ".join(terms) or f"@@{plant} has no power in the week@@"

    def estado(self, plant: str) -> str:
        """Units of *plant* that are on; needs their ``Commitment``."""
        return self._commitment(plant, "status")

    def partida(self, plant: str) -> str:
        """Starts of the units of *plant* in the hour; needs ``Commitment``."""
        return self._commitment(plant, "startup")

    def estado_previo(self, plant: str) -> str:
        """Units that were on one hour before; with horas_uc(primera=False)."""
        return self._commitment(plant, "status_prev")

    def detencion(self, plant: str) -> str:
        """Stops of the units of *plant* in the hour; needs ``Commitment``."""
        return self._commitment(plant, "shutdown")

    def potencia_baja(self, plant: str, *services: str) -> str:
        """Lowest power of *plant* with its down reserve in use [MW]."""
        return self._with_reserve(plant, services, "bajada", "-")

    def potencia_alta(self, plant: str, *services: str) -> str:
        """Largest power of *plant* with its up reserve in use [MW]."""
        return self._with_reserve(plant, services, "subida", "+")

    def _with_reserve(
        self, plant: str, services: tuple[str, ...], way: str, sign: str
    ) -> str:
        power = self.generacion(plant)
        reserve = self.reserva(plant, *services, sentido=way)
        if power.startswith("@@") or reserve.startswith("@@"):
            return power
        return f"{power} {sign} " + reserve.replace(" + ", f" {sign} ")

    def potencia_max(self, plant: str) -> str:
        """Largest power of *plant* in the week [MW], a number."""
        units = self._units(plant)
        if not units:
            return f"@@no plant {plant}@@"
        tops = [self._top(self._power_by_block(u)) for u in units]
        if None in tops:
            return f"@@{plant} has no pmax@@"
        value = self._together(plant, [t for t in tops if t is not None])
        return _number(value) if value > 0 else f"@@{plant} has no power in the week@@"

    def reserva_max(
        self, plant: str, *services: str, sentido: str | None = None
    ) -> str:
        """Largest ``reserva()`` of *plant* in the week [MW], a number."""
        units = self._units(plant)
        ways = {"subida": ["urmax"], "bajada": ["drmax"]}.get(
            sentido or "", ["urmax", "drmax"]
        )
        totals, largest = [], 0.0
        for unit in units:
            top = self._top(self._power_by_block(unit))
            pmax = math.inf if top is None else top
            mine = self._offers(services, self._keys([unit]))
            limits = [
                min(self._top(self._by_block("ReserveProvision", p, w)) or 0.0, pmax)
                for p in mine
                for w in ways
                if w in p
            ]
            largest = max([largest, *limits])
            shared = all(p.get("shared_headroom") for p in mine)
            totals.append(min(sum(limits), pmax) if shared else sum(limits))
        if largest <= TOKEN_RESERVE or math.isinf(largest):
            return f"@@{plant} gives no such reserve in the week@@"
        return _number(self._together(plant, totals))

    @staticmethod
    def _together(plant: str, values: list[float]) -> float:
        """Units add up; the fuels of one machine do not run together."""
        return max(values) if _is_pattern(plant) else sum(values)

    def minimo_tecnico(self, unit: str) -> str:
        """``commitment(...).pmin`` of *unit*: the target of a ``let``."""
        units = self._units(unit)
        if not units:
            return f"@@no plant {unit}@@"
        if not self._week:
            return "@@the case has no hourly week@@"
        found = [(u, self._uc_of(u)) for u in units if self._has_power(u)]
        if not found:
            return f"@@{unit} has no power in the week@@"
        items = []
        for name, uc in found:
            if uc is None:
                return f"@@{name} has no commitment@@"
            if uc[2]:
                return (
                    f"@@{name} is a fuel of a configuration: `let` cannot change it@@"
                )
            items.append(uc[1])
        self.minima.append(items)
        return f"@L{len(self.minima) - 1}@"

    def caudal_diario(self, plant: str) -> str:
        """Water of a whole day below *plant* [m3/s x h]; goes with dias()."""
        terms = [f"sum{{b in day}} dur[b] * {t}" for t in self._flows(plant)]
        return " + ".join(terms) or f"@@no plant {plant}@@"

    def energia_diaria(self, plant: str) -> str:
        """Energy of a whole day of *plant* [MWh]; goes with dias()."""
        units = self._units(plant)
        return " + ".join(
            f"sum{{b in day}} dur[b] * generator('{u}').generation" for u in units
        ) or (f"@@no plant {plant}@@")

    def volumen_util(self, lake: str, percent: float) -> float | str:
        """Volume [hm3] with *percent* of the useful volume of *lake*."""
        entry = self._lake(lake)
        if entry is None:
            return f"@@no reservoir {lake}@@"
        low, high = entry.get("emin", 0.0), entry.get("emax")
        if isinstance(low, bool) or not isinstance(low, (int, float)):
            return f"@@{lake}: emin is not one number@@"
        if isinstance(high, bool) or not isinstance(high, (int, float)):
            return f"@@{lake}: emax is not one number@@"
        return round(low + percent / 100 * (high - low), 3)

    def volumen(self, lake: str) -> str:
        """Volume of *lake* at the end of the hour."""
        if self._lake(lake) is None:
            return f"@@no reservoir {lake}@@"
        return f"reservoir('{lake}').volume"

    def fila_pcp(self, name: str, *attributes: str) -> str:
        """Left side of the PCP row *name*: its units and their weights.

        *attributes* keeps only some terms, for example ``'startup'``.  Write
        it before ``horas()``: the limit holds in the PCP week alone.
        """
        body = _pcp_row(self.system, self.folder, name)
        if body is None:
            return f"@@the PCP has no row {name} in force@@"
        lhs = re.split(r"<=|>=|=", body, maxsplit=1)[0]
        terms = [t.strip() for t in _TERM.split(" ".join(lhs.split()))]
        if attributes:
            ends = tuple(f").{a}" for a in attributes)
            terms = [t for t in terms if t.endswith(ends)]
        if not terms:
            return f"@@the PCP row {name} has no {' or '.join(attributes)}@@"
        self.taken.add(name)
        return " ".join(terms).removeprefix("+ ")

    def volumen_previo(self, lake: str) -> str:
        """The same volume, one hour before; goes with horas(primera=False)."""
        name = self.volumen(lake)
        return name if name.startswith("@@") else f"{name}_prev"

    def reserva(self, plant: str, *services: str, sentido: str | None = None) -> str:
        """Reserve of all the units of *plant*: up and down, or one of them."""
        units = self._units(plant)
        if not units:
            return f"@@no plant {plant}@@"
        terms = self._provisions(services, sentido, self._keys(units))
        return " + ".join(terms) or f"@@{plant} gives no such reserve@@"

    def reserva_sistema(self, *services: str, sentido: str | None = None) -> str:
        """Reserve of every unit of the system."""
        terms = self._provisions(services, sentido, None)
        return " + ".join(terms) or "@@the case has no such reserve@@"

    def _keys(self, units: list[str]) -> set[Any]:
        """The names and the uids of some generators."""
        uids = {self.generators[u].get("uid") for u in units if u in self.generators}
        return {*units, *uids}

    def _offers(
        self, services: tuple[str, ...], units: set[Any] | None
    ) -> list[dict[str, Any]]:
        """The reserve provisions of some generators; ``None`` = all."""
        if unknown := set(services) - set(SERVICES):
            raise ValueError(f"reserva: unknown service {sorted(unknown)}")
        return [
            p
            for p in self.system.get("reserve_provision_array", [])
            if units is None or p.get("generator") in units
            if any(
                str(z).startswith(services or ("C", *SERVICES))
                for z in p["reserve_zones"]
            )
        ]

    def _provisions(
        self, services: tuple[str, ...], sentido: str | None, units: set[Any] | None
    ) -> list[str]:
        """The reserve terms of some generators; ``None`` = all."""
        if sentido not in (None, "subida", "bajada"):
            raise ValueError(f"reserva: sentido {sentido!r} is not subida or bajada")
        return [
            f"reserve_provision('{p['name']}').{way}"
            for p in self._offers(services, units)
            for way, limit, name in (
                ("up", "urmax", "subida"),
                ("dn", "drmax", "bajada"),
            )
            if limit in p and sentido in (None, name)
        ]

    def horas(
        self,
        desde: int = 0,
        hasta: int = 24,
        *,
        previa: str | None = None,
        bajo: tuple[str, float] | None = None,
        sobre: tuple[str, float] | None = None,
        etapas: str | Sequence[str] | None = None,
        disponible: str | None = None,
        fuera: str | None = None,
        dia: str | Sequence[str] | None = None,
        primera: bool = True,
        por_hora: bool = False,
    ) -> str:
        """``for(stage in ..., block in ...)`` of a window of the day."""
        for side, lake_level in (("bajo", bajo), ("sobre", sobre)):
            if lake_level and (reason := self._other_side(side, *lake_level)):
                return f"@@{reason}@@"
        days = (dia,) if isinstance(dia, str) else tuple(dia or _WEEKDAYS)
        if unknown := set(days) - set(_WEEKDAYS):
            raise ValueError(f"horas(dia=...): not a day of the week: {unknown}")

        def holds(when: datetime) -> bool:
            inside = (
                desde <= when.hour < hasta
                if desde < hasta
                else when.hour >= desde or when.hour < hasta
            )
            return inside and _WEEKDAYS[when.weekday()] in days and self._in_force(when)

        known = previa is None or any(
            "initial_generation" in self.generators.get(str(t["generator"]), {})
            for t in self._turbines(previa)
        )
        pick = _Pick(all_day=(desde, hasta) == (0, 24) and not (bajo or sobre or dia))
        before: Cell | None = None
        for cell in self._kind(etapas):
            last, before = before, cell
            if (bajo or sobre) and cell.phase != self.cells[0].phase:
                continue
            if disponible and not self._available(disponible, cell):
                continue
            if fuera and self._available(fuera, cell):
                continue
            if por_hora and any(c and len(c.hours) != 1 for c in (last, cell)):
                continue
            if cell.stage in self._hourly:
                # the first hour of a phase has no hour before it, but the
                # first of the case has the initial generation
                chained = known if last is None else last.phase == cell.phase
                if not primera and last is None:
                    continue
                if ((previa is None and primera) or chained) and holds(cell.hours[0]):
                    pick.add(1.0, cell)
                    if cell.ordered:
                        pick.climbs[cell.block] = 1.0
                continue
            if previa is None and cell.hours and all(map(holds, cell.hours)):
                pick.add(1.0, cell)
            if last is not None and last.stage == cell.stage and cell.ordered:
                if hours := self._climb(last, cell, holds):
                    pick.climbs[cell.block] = hours
        pick.blocks = {c.block: c for c in self._kind(etapas)}
        return self._token(pick)

    def horas_uc(self, desde: int = 0, hasta: int = 24, **limits: Any) -> str:
        """``horas()`` of the PCP week, where the units have commitments."""
        if not self._uc:
            return "@@the case has no unit commitments@@"
        if not self._week:
            return "@@the case has no hourly week@@"
        cells, self.cells = self.cells, self._week
        try:
            text = self.horas(desde, hasta, **limits)
        finally:
            self.cells = cells
        if m := _PICK.search(text):
            self.picks[int(m[1])].uc = True
        return text

    # ── orders of other operators ─────────────────────────────────────────

    def unidades(self, plant: str) -> list[str]:
        """The units of *plant*, for a ``{% for %}`` with one row for each."""
        return self._units(plant) or [plant]

    def unidades_con_reserva(self, *services: str) -> list[str]:
        """The units that offer some of these reserve services."""
        if unknown := set(services) - set(SERVICES):
            raise ValueError(f"reserva: unknown service {sorted(unknown)}")
        offers = {
            p.get("generator")
            for p in self.system.get("reserve_provision_array", [])
            if any(str(z).startswith(services) for z in p["reserve_zones"])
        }
        return [n for n, g in self.generators.items() if {n, g.get("uid")} & offers]

    def potencia_minima(self, unit: str) -> str:
        """Smallest power of *unit* when it is on (``Commitment.pmin``) [MW].

        The number of the case: a constraint cannot read that field.
        """
        uid = self.generators.get(unit, {}).get("uid")
        for c in self.system.get("commitment_array", []):
            if c.get("generator") in (unit, uid):
                pmin = c.get("pmin", 0.0)
                if isinstance(pmin, int | float):
                    return f"{pmin:g}"
                return f"@@the pmin of {unit} changes in time@@"
        return f"@@{unit} has no commitment@@"

    def _demand(self, name: str, attribute: str) -> str:
        if all(d["name"] != name for d in self.system.get("demand_array", [])):
            return f"@@no demand {name}@@"
        return f"demand('{name}').{attribute}"

    def consumo(self, name: str) -> str:
        """Power that the demand *name* takes [MW]."""
        return self._demand(name, "load")

    def consumo_previo(self, name: str) -> str:
        """The same power, one hour before; goes with horas(primera=False)."""
        return self._demand(name, "load_prev")

    def intercambio(self, name: str) -> str:
        """Flow of the group of lines (``Flowgate``) or of the line *name* [MW]."""
        for kind in ("flowgate", "line"):
            if any(x["name"] == name for x in self.system.get(f"{kind}_array", [])):
                return f"{kind}('{name}').flow"
        return f"@@no line or flowgate {name}@@"

    def _burn(self, fuel: str) -> list[str] | str:
        """Terms ``heat rate x power`` of the units with *fuel*, or a reason."""
        fuels = self.system.get("fuel_array", [])
        entry = next((f for f in fuels if f["name"] == fuel), None)
        if entry is None:
            return f"@@no fuel {fuel}@@"
        names = [
            name
            for name, g in self.generators.items()
            if g.get("fuel") in (fuel, entry.get("uid"))
        ]
        for name in names:
            unit = self.generators[name]
            if unit.get("heat_rate") is None or unit.get("heat_rate_segments"):
                return f"@@{name} has no single heat rate@@"
        return [
            f"generator('{n}').heat_rate * generator('{n}').generation" for n in names
        ] or f"@@no unit burns {fuel}@@"

    def combustible(self, fuel: str) -> str:
        """Fuel that all the units with *fuel* burn in one hour [fuel unit/h]."""
        terms = self._burn(fuel)
        return terms if isinstance(terms, str) else " + ".join(terms)

    def combustible_diario(self, fuel: str) -> str:
        """The same fuel, of a whole day [fuel unit]; goes with dias()."""
        terms = self._burn(fuel)
        if isinstance(terms, str):
            return terms
        return " + ".join(f"sum{{b in day}} dur[b] * {t}" for t in terms)

    def tabla(self, name: str, lake: str, formula: str) -> str:
        """A number by the state of *lake* at the start of each stage.

        *formula* is an expression of ``operation_table_array`` with ``util``
        (useful volume [%]) and ``month``.  gtopt works it out before it
        solves the stage: it is data for the LP, also in the SDDP.
        """
        low, high = self.volumen_util(lake, 0), self.volumen_util(lake, 100)
        if isinstance(low, str) or isinstance(high, str):
            return str(low if isinstance(low, str) else high)
        if high <= low:
            return f"@@{lake} has no useful volume@@"
        util = f"100 * (volume - {low:g}) / {round(high - low, 3):g}"
        self.tables.append(
            {
                "name": name,
                "inputs": [{"name": "volume", "volume": lake}],
                "outputs": [
                    {"name": "util", "expr": util},
                    {"name": "value", "expr": " ".join(formula.split())},
                ],
            }
        )
        return f"operation_table('{name}').value"

    @staticmethod
    def _climb(
        last: Cell, cell: Cell, holds: Callable[[datetime], bool]
    ) -> float | None:
        """Hours between the centres of two blocks that follow each other.

        ``None`` when some hour from the first one to the second has no
        limit: the difference of the means is not bounded then.
        """
        ends = {start + timedelta(hours=n): (start, n) for start, n in _runs(last)}
        runs = _runs(cell)
        pairs = [(ends[start], n) for start, n in runs if start in ends]
        # one day more or less at the ends of a stage cut inside a day
        if not pairs or len(pairs) < len(runs) - 1:
            return None
        for (start, n), m in pairs:
            if not all(holds(start + timedelta(hours=k)) for k in range(1, n + m)):
                return None
        sizes = {(n + m) / 2 for (_, n), m in pairs}
        return sizes.pop() if len(sizes) == 1 else None

    def _available(self, plant: str, cell: Cell) -> bool:
        """Whether some unit of *plant* has power in the block."""
        if plant not in self._largest:
            self._largest[plant] = self._largest_power(plant)
        limit = self._largest[plant]
        return limit is None or limit.get(cell.block, 0.0) > 0.0

    def _largest_power(self, plant: str) -> dict[int, float] | None:
        """Block -> largest ``pmax`` of the units; ``None`` = always available."""
        units = [u for u in self._units(plant) if u in self.generators]
        if not units:  # not in the case: nothing says that it is out
            return None
        out: dict[int, float] = {}
        for unit in units:
            powers = self._power_by_block(unit)
            if powers is None:
                return None
            for block, power in powers.items():
                out[block] = max(out.get(block, 0.0), power)
        return out

    def _power_by_block(self, unit: str) -> dict[int, float] | None:
        """Block -> ``pmax`` of a generator; ``None`` = it has no limit."""
        item = self.generators.get(unit, {})
        key = "pmax" if item.get("pmax") is not None else "capacity"
        return self._by_block("Generator", item, key)

    def _by_block(
        self, folder: str, item: dict[str, Any], key: str
    ) -> dict[int, float] | None:
        """Block -> value of a field: a number, a matrix or a table."""
        value = item.get(key)
        if value is None:
            return None
        if isinstance(value, str):
            file = self.folder / folder / f"{value}.parquet"
            if file not in self._tables:
                self._tables[file] = pd.read_parquet(file)
            table = self._tables[file]
            mine = table[table["uid"] == item["uid"]]
            top = mine.groupby("block")["value"].max()
            return {int(str(b)): float(v) for b, v in top.items()}
        if not isinstance(value, list) or not isinstance(value[0], list):
            return dict.fromkeys(self._place, float(np.max(value)))
        return {
            block: float(value[i][j])
            for block, (i, j) in self._place.items()
            if i < len(value) and j < len(value[i])
        }

    def _top(self, values: dict[int, float] | None) -> float | None:
        """Largest value in the first phase."""
        if values is None:
            return None
        first = [c.block for c in self.cells if c.phase == self.cells[0].phase]
        return max((values.get(b, 0.0) for b in first), default=0.0)

    def _has_power(self, unit: str) -> bool:
        """Whether a generator has power in some block of the first phase."""
        top = self._top(self._power_by_block(unit))
        return top is None or top > 0.0

    def _kind(self, etapas: str | Sequence[str] | None) -> list[Cell]:
        """The blocks of some kinds of stage; ``None`` = all.

        What takes its units from a row of the PCP holds in the PCP week.
        """
        cells = self.cells
        if self.taken:
            cells = [c for c in cells if c.phase == cells[0].phase]
        if etapas is None:
            return cells
        kinds = (etapas,) if isinstance(etapas, str) else tuple(etapas)
        for kind in kinds:
            if kind not in STAGE_KINDS:
                raise ValueError(f"etapas: {kind!r} is not one of {STAGE_KINDS}")
        return [c for c in cells if c.kind in kinds]

    def dias(
        self, dia: str | None = None, *, etapas: str | Sequence[str] | None = None
    ) -> str:
        """``for(...)`` with the last hour of every whole day in force.

        In a stage of load blocks: its last block, when all its days are in
        force (with *dia*: when it ends on that day).
        """
        if dia is not None and dia not in _WEEKDAYS:
            raise ValueError(f"dias({dia!r}): not a day of the week")
        pick = _Pick(one_day=dia is not None)
        stages: dict[int, list[Cell]] = {}
        for cell in self._kind(etapas):
            stages.setdefault(cell.stage, []).append(cell)
        for stage, cells in stages.items():
            if stage in self._hourly:
                for cell in cells[23::24]:
                    when = cell.hours[0]
                    if dia in (None, _WEEKDAYS[when.weekday()]) and self._in_force(
                        when
                    ):
                        pick.add(1.0, cell)
                continue
            hours = [h for c in cells for h in c.hours]
            if not hours or not all(map(self._in_force, hours)):
                continue
            end = max(hours)
            if dia is None or (end.hour == 23 and _WEEKDAYS[end.weekday()] == dia):
                pick.add(len(hours) / 24, cells[-1])
                pick.stage_end.add(cells[-1].block)
        return self._token(pick)

    def _in_force(self, when: datetime) -> bool:
        return self.current is None or self.current.in_force(when)

    def _token(self, pick: _Pick) -> str:
        if not pick.groups and not pick.climbs:
            return "@@no block of the case has it@@"
        self.picks.append(pick)
        return f"@H{len(self.picks) - 1}@"

    def _use_climbs(self, text: str) -> None:
        """A row with the hour before holds where the blocks are in order."""
        m = _PICK.search(text)
        if m is None or "_prev" not in text:
            return
        pick = self.picks[int(m[1])]
        pick.groups = {}
        for block, hours in pick.climbs.items():
            pick.add(hours, pick.blocks[block])

    def _forms(self, text: str, written: bool) -> dict[str, str]:
        """How the kinds of stage that join hours have the limit of *text*."""
        m = _PICK.search(text)
        pick = self.picks[int(m[1])] if m and written else _Pick()
        have = {c.kind for cells in pick.groups.values() for c in cells}
        exact = "reserve_provision(" in text and "<= 0" in text and pick.all_day
        return {
            kind: ("exact" if exact else "approximate")
            if kind in have
            else "not applied"
            for kind in STAGE_KINDS[1:]
            if any(c.kind == kind for c in self.cells)
        }

    def _by_length(self, pick: _Pick) -> dict[float, list[Cell]]:
        """The blocks by the hours of their stage."""
        hours: dict[int, float] = {}
        for cell in self.cells:
            hours[cell.stage] = hours.get(cell.stage, 0.0) + len(cell.hours)
        out: dict[float, list[Cell]] = {}
        for cells in pick.groups.values():
            for cell in cells:
                out.setdefault(hours[cell.stage], []).append(cell)
        return out

    def _expand(self, text: str) -> tuple[str, list[str]]:
        """The statement for every group of blocks; the names of its rows."""
        m = _LIMIT.fullmatch(text)
        if m is None:
            raise ValueError(f"not a limit with one horas() or dias(): {text[:80]!r}")
        pick = self.picks[int(m["pick"])]
        old = text.split("constraint", 1)[1].split()[0].rstrip(":")
        by_day = "in day}" in m["lhs"]
        climbs = "_prev" in text
        if _STAGE_HOURS in text:  # one row for every length of a stage
            pick = _Pick(groups=self._by_length(pick))
        out: dict[tuple[float, bool], list[Cell]] = {}
        for factor, cells in pick.groups.items():
            for cell in cells:
                ends = cell.block in pick.stage_end
                if ends and by_day and pick.one_day and factor != 1.0:
                    continue
                # a volume at the end of the days has no sum to scale
                whole = by_day or climbs or _STAGE_HOURS in text
                scale = factor if whole else 1.0
                out.setdefault((scale, ends and by_day), []).append(cell)
        rows: list[str] = []
        parts = []
        for (scale, stage_sum), cells in out.items():
            label = old
            if rows:
                label += f"_{scale:g}{'d' if by_day else 'h'}".replace(".", "p")
                if label in rows:
                    label += "_stage"
            head = m["head"].replace(f"constraint {old}", f"constraint {label}", 1)
            lhs, rhs = m["lhs"], m["rhs"].strip()
            if stage_sum:
                lhs = lhs.replace("in day}", "in stage}")
            if _STAGE_HOURS in text:
                lhs = lhs.replace(_STAGE_HOURS, f"{scale:g}")
                rhs = rhs.replace(_STAGE_HOURS, f"{scale:g}")
            elif scale != 1.0:
                rhs = f"{scale:g} * ({rhs})"
            cells = sorted(cells, key=lambda c: c.block)
            parts.append(f"{head}{lhs}{m['op']} {rhs}, {self._domain(cells)};")
            rows.append(label)
        if not rows:
            return (
                f"# {old}: not written (its kind of stage cannot have it)",
                rows,
            )
        return "\n\n".join(parts), rows

    def _other_side(self, side: str, lake: str, level: float) -> str:
        """Why the week does not start *side* (below, above) of *level*."""
        item = self._lake(lake)
        start = item.get("eini") if item else None
        if not isinstance(start, (int, float)):
            return f"no initial volume of {lake}"
        limit = volume_at_level(lake, level)
        if (start < limit) == (side == "bajo"):
            return ""
        where = "above" if side == "bajo" else "below"
        return f"{lake} starts the week {where} {level:g} m"

    def _domain(self, cells: list[Cell]) -> str:
        domain = f"stage in {_index_set(c.stage for c in cells)}"
        if len(cells) < len(self.cells):
            domain += f", block in {_index_set(c.block for c in cells)}"
        return f"for({domain})"

    def instruccion(self, *, caller: Callable[[], str], **fields: Any) -> str:
        """One instruction: its comment, its params and its constraints."""
        item = Instruction(**fields)
        if any(e["id"] == item.id for e in self.entries):
            raise ValueError(f"instruccion {item.id}: the id is used twice")
        first = {c.phase for c in self.cells[:1]}
        week = [h for c in self.cells if c.phase in first for h in c.hours]
        hours = sum(map(item.in_force, week))
        later = {
            c.stage
            for c in self.cells
            if c.phase not in first and any(map(item.in_force, c.hours))
        }
        off = "" if hours or later else "not in force in the case"
        if not item.activa:
            off = "turned off"
        entry: dict[str, Any] = {
            **{k: v for k, v in asdict(item).items() if k not in ("bloques", "tipica")},
            "notes": {"bloques": item.bloques, "tipica": item.tipica or item.bloques},
            "hours_in_force": hours,
            "later_stages_in_force": len(later),
            "rows": [],
            "replaces": [],
            "left_out": {},
            # changes of the data of an element, and variables
            "lets": [],
            "vars": [],
            # row -> kind of stage -> exact, approximate or not applied
            "forms": {},
        }
        without: dict[str, str] = {}

        def statement(m: re.Match[str]) -> str:
            skip = _SKIP.search(m[0])
            if reason := off or (skip[1] if skip else "") or without.get(m[2], ""):
                entry["left_out"][m[2]] = reason
                if not off:
                    entry["forms"][m[2]] = self._forms(m[0], False)
                return f"# {m[2]}: not written ({reason})"
            if not _PICK.search(m[0]):
                raise ValueError(
                    f"instruccion {item.id}: constraint {m[2]} has no horas() or dias()"
                )
            self._use_climbs(m[0])
            text, rows = self._expand(m[0])
            if not rows:
                entry["left_out"][m[2]] = "its kind of stage cannot have it"
            elif not m[1]:
                entry["rows"].extend(rows)
            entry["forms"][m[2]] = self._forms(m[0], bool(rows))
            return text

        self.current, self.taken = item, set()
        try:
            text = caller()
            lost = self._lost_vars(text)
            for name, reason in lost.items():
                for row in _users(text, name):
                    without[row[2]] = reason
            body = _STATEMENT.sub(statement, text)
            body = _LET.sub(lambda m: self._let(m, text, off, entry), body)

            def variable(m: re.Match[str]) -> str:
                if reason := off or lost.get(m["name"], ""):
                    return f"# {m['name']}: not written ({reason})"
                entry["vars"].append(m["name"])
                return m[0]

            body = _VAR.sub(variable, body)
        finally:
            self.current = None
        # a row of the PCP holds all the week: so must what replaces it
        if entry["rows"] and hours == len(week):
            entry["replaces"] = sorted(self.taken)
        self.entries.append(entry)
        return f"{item.header()}\n{body.strip()}\n"

    def _lost_vars(self, text: str) -> dict[str, str]:
        """Variable -> why it is left out: one of its rows cannot be written."""
        lost = {}
        for var in _VAR.finditer(text):
            rows = _users(text, var["name"])
            if not rows:
                raise ValueError(f"var {var['name']} is in no constraint")
            for row in rows:
                pick = _PICK.search(row[0])
                if skip := _SKIP.search(row[0]):
                    lost[var["name"]] = skip[1]
                elif pick is None or not self.picks[int(pick[1])].uc:
                    raise ValueError(f"constraint {row[2]} has a var: use horas_uc()")
                elif "_prev" in row[0] and not self.picks[int(pick[1])].climbs:
                    lost[var["name"]] = "its kind of stage cannot have it"
        return lost

    def _let(self, m: re.Match[str], text: str, off: str, entry: dict[str, Any]) -> str:
        """``let`` of the lower technical minimum of some units."""
        mark = _LET_MARK.fullmatch(m["target"])
        skip = _SKIP.search(m["target"])
        if mark is None and not skip:
            raise ValueError(f"let {m['target']}: the target must be minimo_tecnico()")
        if skip or mark is None or off:
            reason = off or (skip[1] if skip else "")
            entry["left_out"][f"let {m['value']}"] = reason
            return f"# let {m['value']}: not written ({reason})"
        value = _value_of(m["value"], text)
        out = []
        for item in self.minima[int(mark[1])]:
            target = f"commitment('{item['name']}').pmin"
            old = self._by_block("Commitment", item, "pmin") or {}
            changed = {
                c.block
                for c in self.cells
                if c.hours and all(map(self._in_force, c.hours))
            }
            force = [c for c in self._week if c.block in changed]
            before = [old.get(c.block, 0.0) for c in force]
            if not force:
                reason = "not in force in the week"
            elif max(before) <= value:
                reason = f"the minimum of the case is already {max(before):g} MW"
            elif min(before) < value:
                reason = "the minimum of the case is lower in some hours"
            elif (must := self._must_run(item)) > value:
                reason = f"Generator.pmin (must run) of the case is {must:g} MW"
            else:
                entry["lets"].append(target)
                out.append(f"let {target} := {m['value']};")
                out.extend(self._keep_minimum(item, value, old, changed, entry))
                continue
            entry["left_out"][f"let {target}"] = reason
            out.append(f"# let {target}: not written ({reason})")
        return "\n".join(out)

    def _name_of(self, uc: dict[str, Any]) -> str:
        """Name of the generator of a commitment."""
        unit = uc["generator"]
        return next(n for n, g in self.generators.items() if unit in (n, g.get("uid")))

    def _must_run(self, uc: dict[str, Any]) -> float:
        """``Generator.pmin`` in the week: a power it cannot go below."""
        unit = self.generators[self._name_of(uc)]
        return self._top(self._by_block("Generator", unit, "pmin")) or 0.0

    def _keep_minimum(
        self,
        item: dict[str, Any],
        value: float,
        old: dict[int, float],
        changed: set[int],
        entry: dict[str, Any],
    ) -> list[str]:
        """Rows with the old minimum where the instruction is not in force.

        A ``let`` changes the element in every block of the case.
        """
        groups: dict[float, list[Cell]] = {}
        for cell in [*self.cells, *self.others]:
            minimum = old.get(cell.block, 0.0)
            if cell.block not in changed and minimum > value:
                groups.setdefault(minimum, []).append(cell)
        name = self._name_of(item)
        rows = []
        for k, (minimum, cells) in enumerate(groups.items(), start=1):
            label = re.sub(r"\W", "_", f"{entry['id']}_{name}_antes_{k}")
            stages = _index_set(c.stage for c in cells)
            blocks = _index_set(c.block for c in cells)
            rows.append(
                f'constraint {label} "{name}: minimum of the case out of the days '
                f'of the instruction [MW]":\n'
                f"  {self.potencia_baja(name)}"
                f" - {minimum:g} * commitment('{item['name']}').status >= 0, "
                f"for(stage in {stages}, block in {blocks});"
            )
            entry["rows"].append(label)
        return rows


def _is_pattern(name: str) -> bool:
    """Whether *name* has wildcards: the fuels of one machine."""
    return any(c in name for c in "*?[")


def _number(value: float) -> str:
    """A bound with three decimals, never below *value*."""
    return f"{math.ceil(round(value * 1000, 6)) / 1000:.10g}"


def _users(text: str, name: str) -> list[re.Match[str]]:
    """The constraints of *text* that have the variable *name*."""
    word = re.compile(rf"\b{name}\b")
    out = []
    for row in _STATEMENT.finditer(text):
        # not in the name nor in the description
        body = re.sub(r'"[^"]*"', "", row[0]).partition(":")[2]
        if word.search(body):
            out.append(row)
    return out


def _value_of(value: str, text: str) -> float:
    """The number of a ``let``: a literal or the default of a param of *text*."""
    m = re.search(
        rf"^param\s+{re.escape(value)}\b[^;]*?default\s+([^\s;]+)", text, re.M
    )
    try:
        return float(m[1] if m else value)
    except ValueError as exc:
        raise ValueError(f"let: {value!r} is not a number nor a param") from exc


def _has_statements(text: str) -> bool:
    """gtopt refuses a file without any; a ``let`` alone is enough."""
    return bool(_STATEMENT.search(text) or _LET.search(text))


def _add_tables(
    system: dict[str, Any], tables: list[dict[str, Any]], text: str
) -> None:
    """Put in the case the operation tables that a written row reads."""
    used = [t for t in tables if f"operation_table('{t['name']}')" in text]
    names = {t["name"] for t in tables}
    old = [t for t in system.get("operation_table_array", []) if t["name"] not in names]
    uid = max((int(t["uid"]) for t in old), default=0)
    new = [{"uid": k, **t} for k, t in enumerate(used, start=uid + 1)]
    if old or new:
        system["operation_table_array"] = old + new
    else:
        system.pop("operation_table_array", None)


def _pcp_files(system: dict[str, Any], folder: Path) -> list[Path]:
    """The PAMPL files of the case that are not written by this module."""
    files = [folder / f for f in system.get("user_constraint_files") or []]
    return [
        f
        for f in files
        if f.is_file() and not f.read_text(encoding="utf-8").startswith(FILE_MARK)
    ]


def _line_group(system: dict[str, Any], name: str) -> tuple[dict[str, Any], str] | None:
    """The flowgate that has the PCP row *name*, and its side of the limit.

    ``plexos2gtopt --line-group-limits flowgate`` writes the two directions of
    a group of lines as one element, ``X`` for ``X_pos`` and ``X_neg``.
    """
    side = "min_flow" if name.endswith("_neg") else "max_flow"
    stem = name.removesuffix("_neg").removesuffix("_pos")
    for group in system.get("flowgate_array") or []:
        if group.get("name") in (name, stem) and group.get(side) is not None:
            return group, side
    return None


def _pcp_row(system: dict[str, Any], folder: Path, name: str) -> str | None:
    """Text of the PCP row *name*; ``None`` when it is missing or off.

    A row that an instruction already replaces counts as in force: ``coarsen``
    writes the instructions again on such a case.
    """
    for row in system.get("user_constraint_array") or []:
        if row.get("name") == name:
            off = row.get("active") in (False, 0)
            if off and REPLACED_MARK not in str(row.get("description", "")):
                return None
            return str(row["expression"])
    if found := _line_group(system, name):
        group, side = found
        off = group.get("active") in (False, 0)
        if off and REPLACED_MARK not in str(group.get("description", "")):
            return None
        sign = -1.0 if side == "min_flow" else 1.0
        weights = group.get("coefficients") or [1.0] * len(group["lines"])
        flows = " + ".join(
            f"{sign * c:g} * line('{line}').flow"
            for line, c in zip(group["lines"], weights, strict=True)
        )
        return f"{flows} <= 0".replace("+ -", "- ")
    for file in _pcp_files(system, folder):
        text = file.read_text(encoding="utf-8")
        for m in PAMPL_STMT_RX.finditer(text):
            if m["name"] == name:
                off = m["head"].startswith("inactive")
                before = text[: m.start()].rstrip().rpartition("\n")[2]
                return None if off and REPLACED_MARK not in before else m["body"]
    return None


def _replace_rows(
    system: dict[str, Any], folder: Path, entries: list[dict[str, Any]]
) -> None:
    """Turn off the PCP rows that the written instructions replace."""
    by = {name: e["id"] for e in entries for name in e["replaces"]}

    def turn_off(row: dict[str, Any], item: str) -> None:
        if row.get("active") not in (False, 0):
            row["active"] = False
            text = f"{row.get('description', '')} [{REPLACED_MARK} {item}]"
            row["description"] = text.strip()

    for row in system.get("user_constraint_array") or []:
        if item := by.get(str(row.get("name"))):
            turn_off(row, item)
    sides: dict[str, set[str]] = {}
    for name in by:
        if found := _line_group(system, name):
            group, side = found
            done = sides.setdefault(group["name"], set())
            done.add(side)
            # it goes when the instructions have every limit it had
            has = {s for s in ("min_flow", "max_flow") if group.get(s) is not None}
            if done == has:
                turn_off(group, by[name])

    def off(m: re.Match[str]) -> str:
        if m["name"] not in by or m["head"].startswith("inactive"):
            return m[0]
        return f"# {REPLACED_MARK} {by[m['name']]}\ninactive {m[0]}"

    for file in _pcp_files(system, folder) if by else []:
        text = file.read_text(encoding="utf-8")
        if (new := PAMPL_STMT_RX.sub(off, text)) != text:
            file.write_text(new, encoding="utf-8")


def _render(
    system: dict[str, Any],
    cells: list[Cell],
    source: Path,
    folder: Path,
    stages: str = "all",
) -> tuple[str, list[dict[str, Any]]]:
    """The AMPL text of *source* for these blocks, and its instructions."""
    wanted = _wanted(cells, stages)
    case = _Case(system, wanted, folder, others=cells[len(wanted) :])
    env = SandboxedEnvironment(
        undefined=jinja2.StrictUndefined,
        keep_trailing_newline=True,
        trim_blocks=True,
        autoescape=False,
    )
    env.globals.update(
        volumen_a_cota=volume_at_level,
        generacion=case.generacion,
        generacion_previa=case.generacion_previa,
        potencia_disponible=case.potencia_disponible,
        caudal=case.caudal,
        caudal_diario=case.caudal_diario,
        volumen=case.volumen,
        fila_pcp=case.fila_pcp,
        volumen_previo=case.volumen_previo,
        caudal_previo=case.caudal_previo,
        energia_diaria=case.energia_diaria,
        volumen_util=case.volumen_util,
        estado=case.estado,
        estado_previo=case.estado_previo,
        partida=case.partida,
        detencion=case.detencion,
        potencia_baja=case.potencia_baja,
        potencia_alta=case.potencia_alta,
        potencia_max=case.potencia_max,
        reserva_max=case.reserva_max,
        minimo_tecnico=case.minimo_tecnico,
        reserva=case.reserva,
        reserva_sistema=case.reserva_sistema,
        demanda=lambda: "sum(demand(all).load)",
        horas=case.horas,
        horas_uc=case.horas_uc,
        unidades=case.unidades,
        unidades_con_reserva=case.unidades_con_reserva,
        potencia_minima=case.potencia_minima,
        consumo=case.consumo,
        consumo_previo=case.consumo_previo,
        intercambio=case.intercambio,
        combustible=case.combustible,
        combustible_diario=case.combustible_diario,
        tabla=case.tabla,
        duracion_etapa=lambda: _STAGE_HOURS,
        dias=case.dias,
        instruccion=case.instruccion,
    )
    try:
        text = env.from_string(source.read_text(encoding="utf-8")).render()
    except (jinja2.TemplateError, TypeError, ValueError) as exc:
        raise ValueError(f"--instructions {source}: {exc}") from exc

    written = {row for e in case.entries for row in e["rows"]}
    for m in _STATEMENT.finditer(text):
        if not m[1] and m[2] not in written:
            raise ValueError(
                f"--instructions {source}: constraint {m[2]} is outside of an "
                "instruccion(...) block"
            )
    if reason := _SKIP.search(text):
        raise ValueError(f"--instructions {source}: {reason[1]}, not in a constraint")
    _add_tables(system, case.tables, text)
    return text, case.entries


def add_instructions(
    system: dict[str, Any],
    layout: Layout,
    case_dir: Path,
    source: Path | None,
    stages: str = "all",
) -> dict[str, Any] | None:
    """Write the instructions of *source* in the case.

    *stages*: ``all``, or ``week`` for the first phase alone.  Returns the
    report entry (file, and every instruction with the rows written and those
    left out), or ``None`` without a file.
    """
    if stages not in STAGES:
        raise ValueError(f"--instructions-stages: {stages!r} is not one of {STAGES}")
    if source is None:
        return None
    cells = cells_of_layout(layout)
    text, entries = _render(system, cells, source, case_dir, stages)
    name = f"{source.stem}.pampl"
    files = system.get("user_constraint_files") or []
    if name in files or (case_dir / name).exists():
        raise ValueError(f"--instructions: the case already has a file {name}")
    _replace_rows(system, case_dir, entries)
    (case_dir / name).write_text(f"{FILE_MARK} ({stages})\n{text}", encoding="utf-8")
    # ``coarsen`` writes the limits of its own blocks from this copy
    copy = case_dir / f"{source.stem}.tampl"
    if copy.resolve() != source.resolve():
        shutil.copyfile(source, copy)
    if _has_statements(text):
        system["user_constraint_files"] = [*files, name]
    return {
        "source": source.name,
        "file": name,
        "stages": stages,
        "instructions": entries,
    }


def _wanted(cells: list[Cell], stages: str) -> list[Cell]:
    if stages == "all":
        return cells
    return [c for c in cells if c.phase == cells[0].phase]


def rewrite_instructions(
    system: dict[str, Any], sim: dict[str, Any], hour_map: pd.DataFrame, file: Path
) -> list[dict[str, Any]]:
    """Write *file* again for the blocks of *sim*, from its ``.tampl``.

    The file joins or leaves ``user_constraint_files``: a limit can lose its
    last block, or an instruction its only hours.
    """
    mark = file.read_text(encoding="utf-8").partition("\n")[0]
    stages = "week" if mark.endswith("(week)") else "all"
    cells = cells_of_map(sim, hour_map)
    source = file.with_suffix(".tampl")
    text, entries = _render(system, cells, source, file.parent, stages)
    _replace_rows(system, file.parent, entries)
    file.write_text(f"{FILE_MARK} ({stages})\n{text}", encoding="utf-8")
    files = [f for f in system.get("user_constraint_files") or [] if f != file.name]
    if _has_statements(text):
        files.append(file.name)
    system["user_constraint_files"] = files
    return entries
