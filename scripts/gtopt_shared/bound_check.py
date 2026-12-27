# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Bound-consistency check of a written gtopt case.

Python mirror of the C++ ``check_bound_consistency``
(``source/validate_planning_bounds.cpp``).  It resolves every bound to
its effective per-(stage, block) value -- scalar, inline array or input
table (``<input_directory>/<Class>/<field>``, long layout
``[stage,] [block,] uid, value``; an absent cell of a listed uid is 0)
-- and reports

* **inversions** (category ``bound_inversion``): pairs that make the LP
  infeasible by construction -- Generator ``pmin > min(capacity, pmax)``,
  a forced-on commitment floor above the generator pmax, a negative or
  unreachable ``initial_power``, Demand ``lmin > lmax``, Line
  ``-tmax_ba > tmax_ab`` and inverted ``min_* / max_*`` ratings,
  Reservoir / Battery ``emin > emax`` and a hard ``efin`` above
  ``emax``, Battery ``pmin_* > pmax_*``, Waterway ``fmin > fmax``,
  ReserveProvision ``urmin > urmax`` / ``drmin > drmax``;
* **suspects** (category ``bound_suspect``): feasible but suspicious data
  -- pmax above capacity, a commitment floor above pmax where the unit may
  stay off, a forced-on unit with pmax = 0, ``initial_power`` above the
  first-block pmax, a block-1 floor out of ramp reach, ``eini`` outside
  ``[emin, emax]``,
  ``efin > emax`` with a soft ``efin_cost``.

:func:`check_bounds` feeds a :class:`~gtopt_shared.sanity_report.SanityReport`
(it is called by :func:`~gtopt_shared.sanity_report.build_sanity_report`).
"""

from __future__ import annotations

import logging
import math
from dataclasses import dataclass, field
from pathlib import Path
from typing import TYPE_CHECKING, Any, Callable, Mapping, Sequence

from gtopt_shared.field_sched import (
    build_table_path,
    find_table_file,
    read_table_file,
    planning_input_root,
)

if TYPE_CHECKING:
    from gtopt_shared.sanity_report import SanityReport

logger = logging.getLogger(__name__)

__all__ = [
    "BlockResolver",
    "BlockSched",
    "StageBlocks",
    "check_bounds",
    "exceeds",
    "stage_blocks",
]

INVERSION = "bound_inversion"
SUSPECT = "bound_suspect"


def exceeds(lo: float, hi: float) -> bool:
    """``lo > hi`` beyond a 1e-6 relative / absolute slack (C++ mirror)."""
    return lo > hi + 1e-6 * max(1.0, abs(hi))


@dataclass
class StageBlocks:
    """One active stage: its uid and the uids / durations of its blocks."""

    uid: int
    chronological: bool = False
    blocks: list[int] = field(default_factory=list)
    durations: list[float] = field(default_factory=list)


def _truthy(value: Any, default: bool = True) -> bool:
    if value is None:
        return default
    if isinstance(value, (bool, int, float)):
        return bool(value)
    return default


def stage_blocks(planning: Mapping[str, Any]) -> list[StageBlocks]:
    """Active stages in simulation order with their block slices."""
    sim = planning.get("simulation", {}) or {}
    blocks = sim.get("block_array", []) or []
    out: list[StageBlocks] = []
    for idx, stage in enumerate(sim.get("stage_array", []) or []):
        if not _truthy(stage.get("active")):
            continue
        first = int(stage.get("first_block", 0) or 0)
        count = stage.get("count_block")
        last = len(blocks) if count is None else min(len(blocks), first + int(count))
        info = StageBlocks(
            uid=int(stage.get("uid", idx + 1)),
            chronological=_truthy(stage.get("chronological"), False),
        )
        for pos in range(min(first, len(blocks)), last):
            blk = blocks[pos]
            info.blocks.append(int(blk.get("uid", pos + 1)))
            info.durations.append(float(blk.get("duration", 1.0)))
        out.append(info)
    return out


def _num(value: Any) -> float | None:
    if isinstance(value, bool):
        return 1.0 if value else 0.0
    if isinstance(value, (int, float)):
        val = float(value)
        return None if math.isnan(val) else val
    return None


@dataclass
class _Table:
    """One long input table: uid -> (stage, block) -> value."""

    has_stage: bool
    has_block: bool
    cells: dict[int, dict[tuple[int, int], float]]


@dataclass
class BlockSched:
    """A schedule field resolved for one element."""

    kind: str = "unset"  # unset | unknown | scalar | grid | file
    scalar: float = 0.0
    grid: list[list[float | None]] = field(default_factory=list)
    per_stage: bool = False
    cells: dict[tuple[int, int], float] | None = None
    has_stage: bool = False
    has_block: bool = False
    source: str = ""

    @property
    def given(self) -> bool:
        """True for a scalar, inline or readable file value."""
        return self.kind in ("scalar", "grid", "file")

    def at(self, st: StageBlocks, t: int, b: int) -> float | None:
        """Value at active stage position ``t`` / block position ``b``."""
        if self.kind == "scalar":
            return self.scalar
        if self.kind == "grid":
            if t >= len(self.grid):
                return None
            row = self.grid[t]
            idx = 0 if self.per_stage else b
            return row[idx] if idx < len(row) else None
        if self.kind == "file" and self.cells is not None:
            key = (
                st.uid if self.has_stage else 0,
                st.blocks[b] if self.has_block and b < len(st.blocks) else 0,
            )
            val = self.cells.get(key, 0.0)  # sparse zero
            return None if math.isnan(val) else val
        return None


class BlockResolver:
    """Resolve scalar / inline / file schedules to per-(stage, block) values."""

    def __init__(
        self,
        input_root: str | Path,
        stages: Sequence[StageBlocks],
        input_format: str = "parquet",
    ) -> None:
        self.input_root = Path(input_root)
        self.stages = list(stages)
        self.input_format = input_format
        self._tables: dict[str, _Table | None] = {}

    @classmethod
    def from_planning(
        cls, planning: Mapping[str, Any], case_dir: str | Path | None
    ) -> BlockResolver:
        """Resolver for ``planning`` with tables under ``case_dir``."""
        options = planning.get("options", {}) or {}
        root = (
            planning_input_root(planning, case_dir)
            if case_dir is not None
            else Path(str(options.get("input_directory") or "."))
        )
        return cls(
            root,
            stage_blocks(planning),
            str(options.get("input_format") or "parquet"),
        )

    def _table(self, base: str) -> _Table | None:
        if base not in self._tables:
            self._tables[base] = self._load(base)
        return self._tables[base]

    def _load(self, base: str) -> _Table | None:
        path = find_table_file(base, self.input_format)
        if path is None:
            return None

        try:
            df = read_table_file(path)
        except Exception as exc:  # pylint: disable=broad-exception-caught
            logger.debug("bound check: cannot read %s: %s", path, exc)
            return None
        if "uid" not in df.columns or "value" not in df.columns:
            return None
        has_stage = "stage" in df.columns
        has_block = "block" in df.columns
        # The LP reader ignores a scenario column, and refuses two rows for
        # the same (uid, stage, block): a table with several scenarios.
        keys = ["uid", *(k for k in ("stage", "block") if k in df.columns)]
        if df.duplicated(subset=keys).any():
            return None
        cells: dict[int, dict[tuple[int, int], float]] = {}
        stages = df["stage"].tolist() if has_stage else [0] * len(df)
        blocks = df["block"].tolist() if has_block else [0] * len(df)
        for uid, stg, blk, val in zip(
            df["uid"].tolist(), stages, blocks, df["value"].tolist()
        ):
            cells.setdefault(int(uid), {})[(int(stg), int(blk))] = float(val)
        return _Table(has_stage, has_block, cells)

    def resolve(self, class_name: str, value: Any, uid: Any) -> BlockSched:
        """Resolve one field value of element ``uid`` of ``class_name``."""
        if value is None:
            return BlockSched()
        num = _num(value)
        if num is not None:
            return BlockSched(kind="scalar", scalar=num, source="scalar")
        if isinstance(value, list):
            out = BlockSched(kind="grid", source="inline")
            for row in value:
                if isinstance(row, list):
                    out.grid.append([_num(x) for x in row])
                else:
                    out.per_stage = True
                    out.grid.append([_num(row)])
            return out
        if isinstance(value, str):
            return self._resolve_file(class_name, value, uid)
        return BlockSched(kind="unknown")

    def _resolve_file(self, class_name: str, ref: str, uid: Any) -> BlockSched:
        name, _, tail = ref.rpartition("#")
        key_uid: Any = uid
        if name and tail.isdigit():
            key_uid = int(tail)
        else:
            name = ref
        cls, field_name = name.split("@", 1) if "@" in name else (class_name, name)
        out = BlockSched(kind="unknown", source=f"file {cls}/{field_name}")
        table = self._table(build_table_path(self.input_root, cls, field_name))
        if table is None or not isinstance(key_uid, (int, float)):
            return out
        cells = table.cells.get(int(key_uid))
        if cells is None:
            return out
        out.kind = "file"
        out.cells = cells
        out.has_stage = table.has_stage
        out.has_block = table.has_block
        return out


@dataclass
class _Bound:
    value: float | None = None
    name: str = ""  # qualified field: ``Generator.pmax`` / ``Generator.capacity``
    source: str = ""  # scalar / inline / file <Class>/<field>


def _upper(
    sched: BlockSched,
    cap: BlockSched,
    st: StageBlocks,
    t: int,
    b: int,
    name: str,
) -> _Bound:
    out = _Bound()
    val = sched.at(st, t, b)
    if val is not None:
        out = _Bound(val, name, sched.source)
    cval = cap.at(st, t, b)
    if cval is not None and (out.value is None or cval < out.value):
        out = _Bound(cval, f"{name.split('.')[0]}.capacity", cap.source)
    return out


def _fixed_capacity(elem: Mapping[str, Any]) -> bool:
    return elem.get("expcap") is None and elem.get("expmod") is None


def _ref_key(ref: Any) -> int | str | None:
    if isinstance(ref, bool):
        return None
    if isinstance(ref, (int, float)):
        return int(ref)
    if isinstance(ref, str):
        return ref
    return None


class _Collector:
    """Aggregate per (element, check): first offending block + count."""

    def __init__(self, report: SanityReport) -> None:
        self.inv = report.finding(
            INVERSION, "bound inversions (the LP is infeasible by construction)"
        )
        self.sus = report.finding(SUSPECT, "suspicious but feasible bounds")
        self.items: dict[tuple[str, str], dict[str, Any]] = {}

    def add(
        self,
        inversion: bool,
        kind: str,
        elem: Mapping[str, Any],
        check: str,
        gap: float,
        text: str | Callable[[], str],
    ) -> None:
        name = str(elem.get("name", elem.get("uid")))
        key = (f"{kind}:{name}", check)
        item = self.items.get(key)
        if item is None:
            item = {
                "inversion": inversion,
                "name": name,
                "kind": kind,
                "uid": elem.get("uid"),
                "check": check,
                "detail": text if isinstance(text, str) else text(),
                "blocks": 0,
                "gap": 0.0,
            }
            self.items[key] = item
        item["blocks"] += 1
        item["gap"] = max(item["gap"], gap)

    def flush(self) -> None:
        for item in self.items.values():
            target = self.inv if item.pop("inversion") else self.sus
            target.add(float(item["gap"]), **item)


def _where(st: StageBlocks, b: int) -> str:
    blk = st.blocks[b] if b < len(st.blocks) else 0
    return f"stage {st.uid} block {blk}"


class _Checker:
    # pylint: disable=too-many-instance-attributes
    def __init__(
        self, system: Mapping[str, Any], res: BlockResolver, out: _Collector
    ) -> None:
        self.system = system
        self.res = res
        self.out = out
        self.gens: dict[Any, tuple[Mapping[str, Any], dict[str, BlockSched]]] = {}

    def blocks(self, active: BlockSched) -> Any:
        for t, st in enumerate(self.res.stages):
            flag = active.at(st, t, 0)
            if flag is not None and flag == 0.0:
                continue
            for b in range(len(st.blocks)):
                yield st, t, b

    def pair(  # pylint: disable=too-many-arguments
        self,
        kind: str,
        elem: Mapping[str, Any],
        check: str,
        st: StageBlocks,
        b: int,
        lo: tuple[str, float, str],
        hi: tuple[str, float, str],
        inversion: bool = True,
    ) -> None:
        if not exceeds(lo[1], hi[1]):
            return
        self.out.add(
            inversion,
            kind,
            elem,
            check,
            lo[1] - hi[1],
            lambda: (
                f"{lo[0]} {lo[1]:g} [{lo[2]}] > {hi[0]} {hi[1]:g} [{hi[2]}] "
                f"at {_where(st, b)}"
            ),
        )

    def sched(self, cls: str, elem: Mapping[str, Any], key: str) -> BlockSched:
        return self.res.resolve(cls, elem.get(key), elem.get("uid"))

    # -- elements ---------------------------------------------------------

    def generators(self) -> None:
        cls = "Generator"
        for g in self.system.get("generator_array", []) or []:
            sc = {
                k: self.sched(cls, g, k)
                for k in ("active", "pmin", "pmax", "pmin_fcost")
            }
            sc["capacity"] = (
                self.sched(cls, g, "capacity") if _fixed_capacity(g) else BlockSched()
            )
            for key in (g.get("uid"), g.get("name")):
                if key is not None:
                    self.gens[key] = (g, sc)
            if not (sc["pmin"].given or sc["pmax"].given):
                continue
            for st, t, b in self.blocks(sc["active"]):
                pmax_s = sc["pmax"].at(st, t, b)
                cap = sc["capacity"].at(st, t, b)
                if pmax_s is not None and cap is not None:
                    self.pair(
                        cls,
                        g,
                        "Generator.pmax above Generator.capacity",
                        st,
                        b,
                        ("Generator.pmax", pmax_s, sc["pmax"].source),
                        ("Generator.capacity", cap, sc["capacity"].source),
                        inversion=False,
                    )
                pmin = sc["pmin"].at(st, t, b)
                if pmin is None or pmin <= 0.0:
                    continue
                if (sc["pmin_fcost"].at(st, t, b) or 0.0) > 0.0:
                    continue
                hi = _upper(sc["pmax"], sc["capacity"], st, t, b, "Generator.pmax")
                if hi.value is not None:
                    self.pair(
                        cls,
                        g,
                        f"Generator.pmin > {hi.name}",
                        st,
                        b,
                        ("Generator.pmin", pmin, sc["pmin"].source),
                        (hi.name, hi.value, hi.source),
                    )

    def commitments(self) -> None:
        cls = "Commitment"
        for c in self.system.get("commitment_array", []) or []:
            if c.get("demand") is not None or c.get("battery") is not None:
                continue
            entry = self.gens.get(_ref_key(c.get("generator")))
            if entry is None:
                continue
            g, gs = entry
            cs = {
                k: self.sched(cls, c, k)
                for k in ("active", "pmin", "fixed_status", "ramp_up", "ramp_down")
            }
            must_run = bool(c.get("must_run", False))

            def forced(
                st: StageBlocks,
                t: int,
                b: int,
                cs: Mapping[str, BlockSched] = cs,
                must_run: bool = must_run,
            ) -> bool:
                pin = cs["fixed_status"].at(st, t, b)
                if pin is not None and 0.0 <= pin <= 1.0:
                    return pin >= 0.5
                return must_run

            for st, t, b in self.blocks(cs["active"]):
                flag = gs["active"].at(st, t, 0)
                if flag is not None and flag == 0.0:
                    continue
                self.hidden_must_run(c, g, gs, cs, st, t, b)
                hi = _upper(gs["pmax"], gs["capacity"], st, t, b, "Generator.pmax")
                if hi.value is None:
                    continue
                on = forced(st, t, b)
                floor = cs["pmin"].at(st, t, b)
                if floor is not None and floor > 0.0 and exceeds(floor, hi.value):
                    self.pair(
                        cls,
                        c,
                        "Commitment.pmin > effective Generator pmax (forced on)"
                        if on
                        else "Commitment.pmin > effective Generator pmax "
                        "(unit cannot start)",
                        st,
                        b,
                        ("Commitment.pmin", floor, cs["pmin"].source),
                        (
                            f"effective Generator pmax of '{g.get('name')}'",
                            hi.value,
                            f"{hi.name} {hi.source}",
                        ),
                        inversion=on,
                    )
                elif on and hi.value <= 0.0:
                    text = f"forced on at {_where(st, b)}"
                    self.out.add(
                        False,
                        cls,
                        c,
                        "forced on with Generator pmax = 0",
                        0.0,
                        text,
                    )
            self.initial_state(c, gs, cs, forced)

    def is_hydro(self, g: Mapping[str, Any]) -> bool:
        """True when a Turbine names ``g`` (by uid or name)."""
        refs = {t.get("generator") for t in self.system.get("turbine_array", []) or []}
        return g.get("uid") in refs or g.get("name") in refs

    def hidden_must_run(  # pylint: disable=too-many-arguments
        self,
        c: Mapping[str, Any],
        g: Mapping[str, Any],
        gs: Mapping[str, BlockSched],
        cs: Mapping[str, BlockSched],
        st: StageBlocks,
        t: int,
        b: int,
    ) -> None:
        """Generator.pmin > 0 on a committed thermal unit forces u = 1.

        Hydro units (the generator of a Turbine) legitimately carry
        Generator.pmin (minimum downstream flow), so they are skipped.
        """
        if self.is_hydro(g):
            return
        gpmin = gs["pmin"].at(st, t, b)
        if gpmin is None or gpmin <= 0.0:
            return
        if (gs["pmin_fcost"].at(st, t, b) or 0.0) > 0.0:
            return
        pin = cs["fixed_status"].at(st, t, b)
        fixed_off = pin is not None and 0.0 <= pin < 0.5
        detail = (
            f"Generator.pmin {gpmin:g} [{gs['pmin'].source}] of "
            f"'{g.get('name')}' > 0 at {_where(st, b)}"
        )
        if fixed_off:
            detail += (
                f" with Commitment.fixed_status {pin:g} [{cs['fixed_status'].source}]"
            )
        self.out.add(
            fixed_off,
            "Commitment",
            c,
            "Generator.pmin > 0 while the commitment is fixed off"
            if fixed_off
            else "Generator.pmin forces the unit on (hidden must-run); "
            "use Commitment.pmin for a conditional minimum",
            gpmin,
            detail,
        )

    def initial_state(
        self,
        c: Mapping[str, Any],
        gs: Mapping[str, BlockSched],
        cs: Mapping[str, BlockSched],
        forced: Callable[[StageBlocks, int, int], bool],
    ) -> None:
        cls = "Commitment"
        if not self.res.stages or not self.res.stages[0].blocks:
            return
        st = self.res.stages[0]
        flag = cs["active"].at(st, 0, 0)
        if flag is not None and flag == 0.0:
            return
        on0 = forced(st, 0, 0)
        dur0 = st.durations[0]
        hi = _upper(gs["pmax"], gs["capacity"], st, 0, 0, "Generator.pmax")
        ip = _num(c.get("initial_power"))
        if ip is not None:
            if ip < -1e-6:
                self.out.add(
                    True,
                    cls,
                    c,
                    "Commitment.initial_power < 0",
                    -ip,
                    lambda: f"Commitment.initial_power {ip:g} is negative",
                )
            elif hi.value is not None and exceeds(ip, hi.value):
                rd = cs["ramp_down"].at(st, 0, 0)
                unreachable = (
                    on0
                    and st.chronological
                    and rd is not None
                    and exceeds(ip - rd * dur0, hi.value)
                )
                self.pair(
                    cls,
                    c,
                    "Commitment.initial_power above effective Generator pmax "
                    "beyond Commitment.ramp_down"
                    if unreachable
                    else "Commitment.initial_power above effective Generator pmax",
                    st,
                    0,
                    ("Commitment.initial_power", ip, "scalar"),
                    ("effective Generator pmax", hi.value, f"{hi.name} {hi.source}"),
                    inversion=unreachable,
                )
        if (_num(c.get("initial_status")) or 0.0) < 0.5 or not st.chronological:
            return
        ru = cs["ramp_up"].at(st, 0, 0)
        if ru is None:
            return
        floor = 0.0
        if (gs["pmin_fcost"].at(st, 0, 0) or 0.0) <= 0.0:
            floor = max(0.0, gs["pmin"].at(st, 0, 0) or 0.0)
        if on0:
            floor = max(floor, cs["pmin"].at(st, 0, 0) or 0.0)
        reach = (ip or 0.0) + ru * dur0
        if floor > 0.0:
            self.pair(
                cls,
                c,
                "block-1 floor out of Commitment.ramp_up reach",
                st,
                0,
                ("block-1 floor", floor, "pmin"),
                (
                    "Commitment.initial_power + Commitment.ramp_up x duration",
                    reach,
                    cs["ramp_up"].source,
                ),
                inversion=False,
            )

    def demands(self) -> None:
        cls = "Demand"
        for d in self.system.get("demand_array", []) or []:
            lmin = self.sched(cls, d, "lmin")
            if not lmin.given:
                continue
            lmax = self.sched(cls, d, "lmax")
            cap = self.sched(cls, d, "capacity") if _fixed_capacity(d) else BlockSched()
            for st, t, b in self.blocks(self.sched(cls, d, "active")):
                lo = lmin.at(st, t, b)
                hi = _upper(lmax, cap, st, t, b, f"{cls}.lmax")
                if lo is not None and hi.value is not None and hi.value > 0.0:
                    self.pair(
                        cls,
                        d,
                        f"Demand.lmin > {hi.name}",
                        st,
                        b,
                        ("Demand.lmin", lo, lmin.source),
                        (hi.name, hi.value, hi.source),
                    )

    def lines(self) -> None:
        cls = "Line"
        keys = (
            ("flow", "min_flow", "max_flow"),
            ("rating", "min_rating", "max_rating"),
            ("overload_rating", "overload_min_rating", "overload_max_rating"),
            ("outage_rating", "outage_min_rating", "outage_max_rating"),
        )
        for ln in self.system.get("line_array", []) or []:
            tab = self.sched(cls, ln, "tmax_ab")
            tba = self.sched(cls, ln, "tmax_ba")
            pairs = [
                (nm, self.sched(cls, ln, lo_k), self.sched(cls, ln, hi_k))
                for nm, lo_k, hi_k in keys
            ]
            if not (
                tab.given or tba.given or any(p[1].given and p[2].given for p in pairs)
            ):
                continue
            in_service = self.sched(cls, ln, "in_service")
            for st, t, b in self.blocks(self.sched(cls, ln, "active")):
                if in_service.at(st, t, b) == 0.0:
                    continue
                ab = tab.at(st, t, b)
                ba = tba.at(st, t, b)
                if ab is not None and ba is not None:
                    self.pair(
                        cls,
                        ln,
                        "-Line.tmax_ba > Line.tmax_ab",
                        st,
                        b,
                        ("-Line.tmax_ba", -ba, tba.source),
                        ("Line.tmax_ab", ab, tab.source),
                    )
                for nm, lo_s, hi_s in pairs:
                    lo = lo_s.at(st, t, b)
                    hi = hi_s.at(st, t, b)
                    if lo is not None and hi is not None:
                        self.pair(
                            cls,
                            ln,
                            f"Line.min_{nm} > Line.max_{nm}",
                            st,
                            b,
                            (f"Line.min_{nm}", lo, lo_s.source),
                            (f"Line.max_{nm}", hi, hi_s.source),
                        )

    def storage(self, cls: str, s: Mapping[str, Any]) -> None:
        emin = self.sched(cls, s, "emin")
        emax = self.sched(cls, s, "emax")
        cap = (
            self.sched(cls, s, "capacity")
            if cls == "Reservoir" or _fixed_capacity(s)
            else BlockSched()
        )
        if emin.given:
            for st, t, b in self.blocks(self.sched(cls, s, "active")):
                lo = emin.at(st, t, b)
                hi = _upper(emax, cap, st, t, b, f"{cls}.emax")
                if lo is not None and hi.value is not None:
                    self.pair(
                        cls,
                        s,
                        f"{cls}.emin > {hi.name}",
                        st,
                        b,
                        (f"{cls}.emin", lo, emin.source),
                        (hi.name, hi.value, hi.source),
                    )
        stages = self.res.stages
        if not stages:
            return
        first, last = stages[0], stages[-1]
        eini = _num(s.get("eini"))
        if eini is not None and first.blocks:
            hi = _upper(emax, cap, first, 0, 0, f"{cls}.emax")
            if hi.value is not None:
                self.pair(
                    cls,
                    s,
                    f"{cls}.eini > {hi.name}",
                    first,
                    0,
                    (f"{cls}.eini", eini, "scalar"),
                    (hi.name, hi.value, hi.source),
                    inversion=False,
                )
            lo = emin.at(first, 0, 0)
            if lo is not None:
                self.pair(
                    cls,
                    s,
                    f"{cls}.eini < {cls}.emin",
                    first,
                    0,
                    (f"{cls}.emin", lo, emin.source),
                    (f"{cls}.eini", eini, "scalar"),
                    inversion=False,
                )
        efin = _num(s.get("efin"))
        if efin is not None and last.blocks:
            lb = len(last.blocks) - 1
            hi = _upper(emax, cap, last, len(stages) - 1, lb, f"{cls}.emax")
            if hi.value is not None:
                hard = (_num(s.get("efin_cost")) or 0.0) <= 0.0
                self.pair(
                    cls,
                    s,
                    f"{cls}.efin > {hi.name}" + ("" if hard else " (soft efin)"),
                    last,
                    lb,
                    (f"{cls}.efin", efin, "scalar"),
                    (hi.name, hi.value, hi.source),
                    inversion=hard,
                )

    def reservoirs(self) -> None:
        for r in self.system.get("reservoir_array", []) or []:
            self.storage("Reservoir", r)
            fmin, fmax = _num(r.get("fmin")), _num(r.get("fmax"))
            if fmin is not None and fmax is not None and self.res.stages:
                self.pair(
                    "Reservoir",
                    r,
                    "Reservoir.fmin > Reservoir.fmax",
                    self.res.stages[0],
                    0,
                    ("Reservoir.fmin", fmin, "scalar"),
                    ("Reservoir.fmax", fmax, "scalar"),
                )

    def _min_max_pairs(
        self,
        cls: str,
        elem: Mapping[str, Any],
        keys: Sequence[tuple[str, str]],
    ) -> None:
        pairs = [
            (lo, hi, self.sched(cls, elem, lo), self.sched(cls, elem, hi))
            for lo, hi in keys
        ]
        if not any(p[2].given for p in pairs):
            return
        for st, t, b in self.blocks(self.sched(cls, elem, "active")):
            for lo_k, hi_k, lo_s, hi_s in pairs:
                lo = lo_s.at(st, t, b)
                hi = hi_s.at(st, t, b)
                if lo is not None and hi is not None and lo > 0.0:
                    self.pair(
                        cls,
                        elem,
                        f"{cls}.{lo_k} > {cls}.{hi_k}",
                        st,
                        b,
                        (f"{cls}.{lo_k}", lo, lo_s.source),
                        (f"{cls}.{hi_k}", hi, hi_s.source),
                    )

    def batteries(self) -> None:
        for bat in self.system.get("battery_array", []) or []:
            self.storage("Battery", bat)
            self._min_max_pairs(
                "Battery",
                bat,
                (
                    ("pmin_charge", "pmax_charge"),
                    ("pmin_discharge", "pmax_discharge"),
                ),
            )

    def waterways(self) -> None:
        cls = "Waterway"
        for w in self.system.get("waterway_array", []) or []:
            fmin = self.sched(cls, w, "fmin")
            if not fmin.given:
                continue
            fmax = self.sched(cls, w, "fmax")
            cap = self.sched(cls, w, "capacity")
            fcost = self.sched(cls, w, "fmin_fcost")
            for st, t, b in self.blocks(self.sched(cls, w, "active")):
                lo = fmin.at(st, t, b)
                if lo is None or lo <= 0.0 or (fcost.at(st, t, b) or 0.0) > 0.0:
                    continue
                hi = _upper(fmax, cap, st, t, b, f"{cls}.fmax")
                if hi.value is not None:
                    self.pair(
                        cls,
                        w,
                        f"Waterway.fmin > {hi.name}",
                        st,
                        b,
                        ("Waterway.fmin", lo, fmin.source),
                        (hi.name, hi.value, hi.source),
                    )

    def reserve_provisions(self) -> None:
        for rp in self.system.get("reserve_provision_array", []) or []:
            self._min_max_pairs(
                "ReserveProvision",
                rp,
                (
                    ("urmin", "urmax"),
                    ("drmin", "drmax"),
                    ("output_min", "output_max"),
                ),
            )


def check_bounds(
    report: SanityReport,
    planning: Mapping[str, Any],
    case_dir: str | Path | None = None,
) -> None:
    """Add the ``bound_inversion`` / ``bound_suspect`` findings to ``report``.

    Mode ``options.sanity_options.bound_check = "off"`` skips the scan.
    Without ``case_dir`` the input tables are looked up under
    ``options.input_directory`` as is.
    """
    options = planning.get("options", {}) or {}
    mode = (options.get("sanity_options", {}) or {}).get("bound_check")
    if mode == "off":
        return
    system = planning.get("system", {}) or {}
    res = BlockResolver.from_planning(planning, case_dir)
    out = _Collector(report)
    chk = _Checker(system, res, out)
    chk.generators()
    chk.commitments()
    chk.demands()
    chk.lines()
    chk.reservoirs()
    chk.batteries()
    chk.waterways()
    chk.reserve_provisions()
    out.flush()
