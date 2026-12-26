# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Daily operating instructions of the Coordinador, as an AMPL input file.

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

``gtopt-daily coarsen`` writes the file again for its blocks, from the copy
of the input file in the case (:func:`rewrite_instructions`).

Every instruction carries its description in plain words, its source and date,
the days it is in force and, when it is seasonal, the days of the year.
"""

from __future__ import annotations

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
from gtopt_shared.json_input import load_json

#: The instructions shipped with the package.
DEFAULT_FILE = Path(__file__).parent / "data" / "instrucciones_cen.tampl"
#: The expired ones, kept as a reference for similar orders.
HISTORY_FILE = DEFAULT_FILE.with_name("instrucciones_cen_historial.tampl")

#: ``duracion_etapa()`` until the stages of the row are known.
_STAGE_HOURS = "@STAGE_HOURS@"
_PICK = re.compile(r"@H(\d+)@")
_LIMIT = re.compile(
    r"(?P<head>[^:]*?(?:\"[^\"]*\")?[^:\"]*:)(?P<lhs>.*?)(?P<op><=|>=|=)(?P<rhs>.*),"
    r"\s*@H(?P<pick>\d+)@\s*;",
    re.S,
)
_STATEMENT = re.compile(r"^(inactive\s+)?constraint\s+(\w+)[^;]*;", re.M)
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
    """The file of ``--instructions``: ``cen``, ``historial``, ``none`` or a path."""
    key = option.strip()
    if key.lower() == "none":
        return None
    shipped = {"cen": DEFAULT_FILE, "historial": HISTORY_FILE}
    path = shipped.get(key.lower(), Path(key))
    if not path.is_file():
        raise ValueError(f"--instructions: no such file: {path}")
    return path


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
    _largest: dict[str, dict[int, float] | None] = field(
        init=False, default_factory=dict
    )

    def __post_init__(self) -> None:
        self.generators = {
            str(g["name"]): g for g in self.system.get("generator_array", [])
        }
        joined = {c.stage for c in self.cells if len(c.hours) != 1}
        self._hourly = {c.stage for c in self.cells} - joined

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
        """The generators of *plant*, or *plant* itself when it is a unit."""
        units = [str(t["generator"]) for t in self._turbines(plant)]
        return units or [plant] * (plant in self.generators)

    def _power(self, plant: str, attribute: str) -> str:
        return (
            " + ".join(f"generator('{u}').{attribute}" for u in self._units(plant))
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
        if terms and self._lake(plant):
            terms.append(f"reservoir('{plant}').drain")
        return terms

    def caudal(self, plant: str) -> str:
        """Turbined flow of all the units of *plant* and its spill."""
        return " + ".join(self._flows(plant)) or f"@@no plant {plant}@@"

    def caudal_diario(self, plant: str) -> str:
        """Water of a whole day below *plant* [m3/s x h]; goes with dias()."""
        terms = [f"sum{{b in day}} dur[b] * {t}" for t in self._flows(plant)]
        return " + ".join(terms) or f"@@no plant {plant}@@"

    def volumen(self, lake: str) -> str:
        """Volume of *lake* at the end of the hour."""
        if self._lake(lake) is None:
            return f"@@no reservoir {lake}@@"
        return f"reservoir('{lake}').volume"

    def reserva(self, plant: str, *services: str) -> str:
        """Reserve, up and down, of all the units of *plant*."""
        if unknown := set(services) - {"CPF", "CSF", "CTF"}:
            raise ValueError(f"reserva({plant!r}): unknown service {sorted(unknown)}")
        units = self._units(plant)
        if not units:
            return f"@@no plant {plant}@@"
        uids = {self.generators[u].get("uid") for u in units if u in self.generators}
        terms = [
            f"reserve_provision('{p['name']}').{way}"
            for p in self.system.get("reserve_provision_array", [])
            if p.get("generator") in {*units, *uids}
            and any(str(z).startswith(services or "C") for z in p["reserve_zones"])
            for way, limit in (("up", "urmax"), ("dn", "drmax"))
            if limit in p
        ]
        return " + ".join(terms) or f"@@{plant} gives no such reserve@@"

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
    ) -> str:
        """``for(stage in ..., block in ...)`` of a window of the day."""
        for side, lake_level in (("bajo", bajo), ("sobre", sobre)):
            if lake_level and (reason := self._other_side(side, *lake_level)):
                return f"@@{reason}@@"

        def holds(when: datetime) -> bool:
            inside = (
                desde <= when.hour < hasta
                if desde < hasta
                else when.hour >= desde or when.hour < hasta
            )
            return inside and self._in_force(when)

        known = previa is None or any(
            "initial_generation" in self.generators.get(str(t["generator"]), {})
            for t in self._turbines(previa)
        )
        pick = _Pick(all_day=(desde, hasta) == (0, 24) and not (bajo or sobre))
        before: Cell | None = None
        for cell in self._kind(etapas):
            last, before = before, cell
            if (bajo or sobre) and cell.phase != self.cells[0].phase:
                continue
            if disponible and not self._available(disponible, cell):
                continue
            if cell.stage in self._hourly:
                # the first hour of a phase has no hour before it, but the
                # first of the case has the initial generation
                chained = known if last is None else last.phase == cell.phase
                if (previa is None or chained) and holds(cell.hours[0]):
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
        units = [
            self.generators[str(t["generator"])]
            for t in self._turbines(plant)
            if str(t["generator"]) in self.generators
        ]
        if not units:  # not in the case: nothing says that it is out
            return None
        out: dict[int, float] = {}
        for unit in units:
            value = unit.get("pmax", unit.get("capacity"))
            if not isinstance(value, str):
                if value is None or np.max(value) > 0:
                    return None
                continue
            table = pd.read_parquet(self.folder / "Generator" / f"{value}.parquet")
            table = table[table["uid"] == unit["uid"]]
            for block, power in table.groupby("block")["value"].max().items():
                out[int(str(block))] = max(out.get(int(str(block)), 0.0), float(power))
        return out

    def _kind(self, etapas: str | Sequence[str] | None) -> list[Cell]:
        """The blocks of some kinds of stage; ``None`` = all."""
        if etapas is None:
            return self.cells
        kinds = (etapas,) if isinstance(etapas, str) else tuple(etapas)
        for kind in kinds:
            if kind not in STAGE_KINDS:
                raise ValueError(f"etapas: {kind!r} is not one of {STAGE_KINDS}")
        return [c for c in self.cells if c.kind in kinds]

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
            if _STAGE_HOURS in lhs:
                lhs = lhs.replace(_STAGE_HOURS, f"{scale:g}")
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
            "left_out": {},
            # row -> kind of stage -> exact, approximate or not applied
            "forms": {},
        }

        def statement(m: re.Match[str]) -> str:
            skip = _SKIP.search(m[0])
            if reason := off or (skip[1] if skip else ""):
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

        self.current = item
        try:
            body = _STATEMENT.sub(statement, caller())
        finally:
            self.current = None
        self.entries.append(entry)
        return f"{item.header()}\n{body.strip()}\n"


def _render(
    system: dict[str, Any], cells: list[Cell], source: Path, folder: Path
) -> tuple[str, list[dict[str, Any]]]:
    """The AMPL text of *source* for these blocks, and its instructions."""
    case = _Case(system, cells, folder)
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
        reserva=case.reserva,
        horas=case.horas,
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
    text, entries = _render(system, _wanted(cells, stages), source, case_dir)
    name = f"{source.stem}.pampl"
    files = system.get("user_constraint_files") or []
    if name in files or (case_dir / name).exists():
        raise ValueError(f"--instructions: the case already has a file {name}")
    (case_dir / name).write_text(f"{FILE_MARK} ({stages})\n{text}", encoding="utf-8")
    # ``coarsen`` writes the limits of its own blocks from this copy
    copy = case_dir / f"{source.stem}.tampl"
    if copy.resolve() != source.resolve():
        shutil.copyfile(source, copy)
    if _STATEMENT.search(text):  # gtopt refuses a file without constraints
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
    cells = _wanted(cells_of_map(sim, hour_map), stages)
    text, entries = _render(system, cells, file.with_suffix(".tampl"), file.parent)
    file.write_text(f"{FILE_MARK} ({stages})\n{text}", encoding="utf-8")
    files = [f for f in system.get("user_constraint_files") or [] if f != file.name]
    if _STATEMENT.search(text):
        files.append(file.name)
    system["user_constraint_files"] = files
    return entries
