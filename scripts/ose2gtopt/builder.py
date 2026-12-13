# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Build the gtopt planning of one OSE2000 case.

Mapping (one stage per month, the blocks of ``EtaBloDatMen``, one
scenario per OSE2000 simulation):

* bars -> ``Bus``; lines -> ``Line`` (R, X in Ω with ``LinVolt``, limits
  A->B / B->A, the N-1 limits when ``LinFN-1`` is on, piecewise losses
  with ``LinNTra`` segments when ``LinFPer`` is on; limits only where
  ``LinFMax`` asks for them); line maintenance changes limits and
  operation per stage (weighted by weeks);
* demand per bar = industrial energy (``DemInd``) + the bar's share of the
  vegetative energy (``DemVegBar`` x ``DemVegDat``), each shaped over the
  blocks by its block factors -> ``Demand.lmax`` [MW]; failure segments
  (``CenFalPar``: % of demand, cost) -> ``Demand.fail_segments``;
* thermal units -> ``Generator``: ``pmax = PotMax x DisEne``, variable
  cost ``CosVar x RenTer + CosOpe`` (``CosVar`` = fuel price, possibly a
  profile ``CenEtaCVar``), maintenance per week;
* hydro: every reservoir, series plant and virtual element (intakes,
  irrigation demands and balances) is a ``Junction``; plants are
  ``Turbine`` + ``Generator`` from their junction to ``CenConQGen``, spill
  ``Waterway`` to ``CenConQVer``; reservoirs (levels converted to hm³
  with the ``Cot2Vol`` curves) are ``Reservoir`` state variables, with
  filtration (``Vol2Fil``) as ``ReservoirSeepage``; irrigation minimum
  flows are soft (``fmin_fcost``); named inflows -> ``Flow`` per scenario;
* run-of-river units get their water (or monthly energy, ``DatEne``) as a
  ``Flow``; units with ``CenFReg`` can shift it inside the month (a small
  reservoir closed every stage); hydrology-independent per-block series
  (solar, wind) become a ``Generator.pmax`` profile.

Not converted (reported in the issues list): evaporation, the Laja and
Maule agreement rules beyond the virtual minimum flows, BESS tables, the
network reduction of the ``Reduccion`` cases, the investment fields.
"""

from __future__ import annotations

import logging
import re
from collections import defaultdict
from collections.abc import Callable, Iterable, Mapping
from dataclasses import dataclass, field
from typing import Any

from gtopt_shared.cli_flags import (
    DEFAULT_CONVERTER_SPILL_OM_COST,
    apply_spill_om_cost,
)
from gtopt_shared.demand_tiers import (
    DEFAULT_TIER_SEGMENTS,
    FIRST_ALL_SEGMENT_CHOICES,
    first_fail_segment,
)
from gtopt_shared.loss_overflow import LOSS_OVERFLOW_EPS
from gtopt_shared.system_builder import element
from ose2gtopt.calendar import Stage, in_year_range, parse_date, week_inside
from ose2gtopt.database import OseDatabase
from ose2gtopt.reader import MONTHS, OseTable, flag, fold, get, num

__all__ = ["N1_LIMITS", "BuildOptions", "CaseBuild", "build_case"]

logger = logging.getLogger(__name__)

SINK = "ose_sink"
_NOCON = ("", "*", "nocon")
_BIG_FLOW = 1.0e5


N1_LIMITS = ("ose", "normal")


@dataclass
class BuildOptions:
    """Choices of the conversion."""

    name: str = "ose_case"
    method: str = "sddp"
    use_kirchhoff: bool = True
    line_losses: bool = True
    irrigation_fail_cost: float = 5000.0
    #: > 0: the minimum levels (``EmbCotMin``, constant or per stage) become
    #: a soft minimum volume at this cost [$/hm3] above a hard minimum of
    #: zero, so forced outflows (filtration) can draw a dry reservoir below
    #: its operating minimum at a cost.  0: the minimum levels are hard.
    min_volume_cost: float = 0.0
    #: Convert the ``Vol2Fil`` filtration curves (False: no filtration).
    filtration: bool = True
    #: Clean filtration curves (default): a downward jump drops the later
    #: segments, and a curve positive at an empty reservoir goes through the
    #: origin below the minimum volume (see :func:`clean_seepage`).  False
    #: (``--legacy-profile ose2000``): the OSE2000 curves as they are.
    clean_filtration: bool = True
    #: Lines without an enforced limit (``LinFMax`` = F) are built as gtopt's
    #: unlimited line: no ``tmax``, ``line_losses_mode = none`` (lossless, ONE
    #: signed flow column per block, no loss rows); their reactance stays, so
    #: KVL holds (owner decision 2026-12-10: "a line without a limit is a
    #: line without a limit, without losses, with one flow variable").
    #: True (``--unlimited-line-loss-envelope``, ``--legacy-profile
    #: ose2000``): they keep OSE2000's losses with ``loss_envelope`` = their
    #: rating (``LinPotMax``) and the loss above it priced at
    #: :data:`~gtopt_shared.loss_overflow.LOSS_OVERFLOW_EPS` (physical loss
    #: of an unlimited flow, never the VOLL).
    unlimited_line_loss_envelope: bool = False
    #: Lines without an enforced limit (``LinFMax`` = F) are unlimited, as
    #: OSE2000 models them (lossless, see ``unlimited_line_loss_envelope``).
    #: True (``--cap-unlimited-lines``): their rating (``LinPotMax``) is a
    #: hard flow limit, one WARNING per line.
    cap_unlimited_lines: bool = False
    #: Flow limit of the lines that OSE2000 limits by N-1 (``LinFN-1`` = T in
    #: the parameters and on the line): ``ose`` (default) uses
    #: ``LinPotN-1``, as OSE2000; ``normal`` uses the normal rating
    #: ``LinPotMax`` (maintenance values of ``LinPotMax`` included).
    n1_limits: str = "ose"
    #: Flow limit [MW] for a line with no enforced limit and no rating; None:
    #: such a line is a conversion error (no line may be unlimited).
    default_line_rating: float | None = None
    #: Leave out planned elements (``FOpe`` = F with an entry date) instead
    #: of converting them with commissioning schedules.
    drop_planned: bool = False
    #: Keep OSE2000's fixed BESS dispatch profiles (``CenPasParAcu`` run-of-
    #: river twins, ``AflAcu`` series) instead of gtopt Battery elements.
    bess_profiles: bool = False
    #: Round-trip efficiency of the converted batteries (OSE2000 gives none).
    bess_round_trip_efficiency: float = 1.0
    #: Irrigation agreements (``laja``, ``maule``, ...) whose OSE virtual
    #: units lose their delivery minimums; the waterways (physical water
    #: accounting) stay.  ``("all",)`` = every agreement; empty = none.
    no_irrigation_agreements: tuple[str, ...] = ()
    scale_objective: float = 1000.0
    #: ``model_options.spill_om_cost`` [USD/hm3] (``--spill-om-cost``; 0 = off)
    spill_om_cost: float = DEFAULT_CONVERTER_SPILL_OM_COST
    #: ``--falla-segments``: ``first`` (default) = one segment, 100 % of the
    #: demand at the first failure unit's cost; ``all`` = the full
    #: ``CenFalPar`` curve.  See :meth:`CaseBuild._failure_segments`.
    falla_segments: str = DEFAULT_TIER_SEGMENTS
    max_iterations: int = 30
    output_format: str = "parquet"


@dataclass
class Schedules:
    """Long-format Parquet schedules, one table per (class, field)."""

    cols: dict[tuple[str, str], dict[str, list[Any]]] = field(
        default_factory=lambda: defaultdict(lambda: defaultdict(list))
    )

    def add(
        self,
        cls: str,
        fld: str,
        uid: int,
        value: float,
        *,
        stage: int,
        block: int | None = None,
        scenario: int | None = None,
    ) -> None:
        """Append one value."""
        table = self.cols[(cls, fld)]
        if scenario is not None:
            table["scenario"].append(scenario)
        table["stage"].append(stage)
        if block is not None:
            table["block"].append(block)
        table["uid"].append(uid)
        table["value"].append(float(value))

    def drop(self, cls: str, fld: str, uid: int) -> None:
        """Remove every value of ``uid`` from one schedule."""
        table = self.cols.get((cls, fld))
        if table is None:
            return
        keep = [i for i, u in enumerate(table["uid"]) if u != uid]
        for col, vals in table.items():
            table[col] = [vals[i] for i in keep]
        if not keep:
            del self.cols[(cls, fld)]


@dataclass
class CaseBuild:
    """The planning dict, its schedules and the conversion report."""

    planning: dict[str, Any]
    schedules: Schedules
    issues: list[str]
    summary: dict[str, int]


def is_planned(row: Mapping[str, str], stem: str) -> bool:
    """``<stem>FOpe`` = F with a dated ``<stem>FecOpeIni``: a planned element."""
    if flag(row.get(fold(f"{stem}FOpe")), default=True):
        return False
    return parse_date(row.get(fold(f"{stem}FecOpeIni"))) is not None


def active_weeks(
    row: Mapping[str, str], stem: str, stage: Stage, *, planned: bool = True
) -> list[float]:
    """Operation (0/1) per week of the stage from ``<stem>FOpe`` and the dates.

    A planned element (``FOpe`` = F with an entry date) follows its dates
    unless ``planned`` is false (``--drop-planned``).
    """
    if not flag(row.get(fold(f"{stem}FOpe")), default=True) and not (
        planned and is_planned(row, stem)
    ):
        return [0.0] * 4
    ini = parse_date(row.get(fold(f"{stem}FecOpeIni")))
    fin = parse_date(row.get(fold(f"{stem}FecOpeFin")))
    return [1.0 if week_inside(ini, fin, stage, w) else 0.0 for w in range(1, 5)]


def _maint_index(
    rows: Iterable[dict[str, str]], stem: str
) -> dict[str, list[dict[str, str]]]:
    out: dict[str, list[dict[str, str]]] = defaultdict(list)
    for row in rows:
        if not flag(
            row.get(fold(f"{stem}FMan")) or row.get(fold(f"{stem}ManFOpe")), True
        ):
            continue
        name = get(row, f"{stem}ManNom", f"{stem}Nom")
        out[fold(name)].append(row)
    return out


def _maint_value(
    rows: list[dict[str, str]],
    stem: str,
    column: str,
    stage: Stage,
    week: int,
    block: int | None,
) -> float | None:
    """Last maintenance value of ``column`` covering the week (and block)."""
    return _maint_values(rows, stem, (column,), stage, week, block).get(column)


def _maint_values(
    rows: list[dict[str, str]],
    stem: str,
    columns: tuple[str, ...],
    stage: Stage,
    week: int,
    block: int | None,
) -> dict[str, float]:
    """Last maintenance value of each column covering the week (and block)."""
    out: dict[str, float] = {}
    folded = [(c, fold(c)) for c in columns]
    for row in rows:
        ini = parse_date(get(row, f"{stem}ManFecIni", f"{stem}FecIni", default="*"))
        fin = parse_date(get(row, f"{stem}ManFecFin", f"{stem}FecFin", default="*"))
        if not week_inside(ini, fin, stage, week):
            continue
        blo = num(get(row, f"{stem}ManIBlo", f"{stem}IBlo", default="*"))
        if blo is not None and block is not None and int(blo) != block:
            continue
        for col, key in folded:
            val = num(row.get(key))
            if val is not None:
                out[col] = val
    return out


#: Thermal parameter -> maintenance column that overrides it.
_THERMAL_MAINT: dict[str, str] = {
    "pmax": "CenPotMax",
    "pmin": "CenPotMin",
    "fuel": "CenCosVar",
    "rate": "CenRenTer",
    "vom": "CenCosOpe",
    "avail": "CenDisEne",
}


class _Profiles:
    """Year/month (or week) profiles keyed by name and data type."""

    def __init__(self, tables: list[OseTable], name_col: str, type_col: str, stem: str):
        self.stem = stem
        self.rows: dict[tuple[str, str], list[tuple[OseTable, dict[str, str]]]] = (
            defaultdict(list)
        )
        for table in tables:
            for row in table.rows:
                key = (fold(get(row, name_col)), fold(get(row, type_col)))
                self.rows[key].append((table, row))
        self._cache: dict[tuple[str, str, int, int, int | None], float | None] = {}

    def value(
        self, name: str, kind: str, stage: Stage, week: int, block: int | None = None
    ) -> float | None:
        """Profile value for the week (``None`` when absent)."""
        rows = self.rows.get((fold(name), fold(kind)))
        if not rows:
            return None
        ckey = (fold(name), fold(kind), stage.index, week, block)
        if ckey not in self._cache:
            self._cache[ckey] = self._value(rows, stage, week, block)
        return self._cache[ckey]

    def _value(
        self,
        rows: list[tuple[OseTable, dict[str, str]]],
        stage: Stage,
        week: int,
        block: int | None,
    ) -> float | None:
        out: float | None = None
        for table, row in rows:
            if not in_year_range(row, (self.stem,), stage):
                continue
            blo = num(row.get(f"{fold(self.stem)}iblo"))
            if blo is not None and block is not None and int(blo) != block:
                continue
            weeks = table.week_columns()
            if weeks is not None:
                val = num(row.get(weeks[4 * stage.hm + week - 1]))
            elif fold(get(row, f"{self.stem}EtaTip")) == "etaano":
                first = next(
                    (c for c in ("1", "abr", "mesabr") if c in table.columns), ""
                )
                val = num(row.get(first))
            else:
                months = table.month_columns()
                val = num(row.get(months[stage.hm])) if months else None
            if val is not None:
                out = val
        return out


def _agreements(virtual: list[dict[str, str]]) -> dict[str, str]:
    """Folded virtual-unit name -> irrigation agreement (``laja``, ...).

    A unit owned by ``Riego <X>`` (``CenEmp``) belongs to agreement ``x``;
    an irrigation demand or balance owned by someone else belongs to the
    agreement of the balance it feeds (``CenConQGen``).
    """
    out: dict[str, str] = {}
    for row in virtual:
        owner = fold(get(row, "CenEmp"))
        if owner.startswith("riego "):
            out[fold(get(row, "CenNom"))] = owner.removeprefix("riego ").strip()
    for row in virtual:
        name = fold(get(row, "CenNom"))
        if name in out or fold(get(row, "CenTip")) not in ("riedem", "riebal"):
            continue
        agr = out.get(fold(get(row, "CenConQGen")))
        if agr is not None:
            out[name] = agr
    return out


def _voltage(row: Mapping[str, str], name: str) -> float | None:
    volt = num(get(row, "BarVtjOpe", "BarVtjBas", default="*"))
    if volt is not None and volt > 0:
        return volt
    match = re.search(r"(\d+(?:\.\d+)?)\s*(?:kv)?\s*$", name.strip(), re.IGNORECASE)
    return float(match.group(1)) if match else None


class _Builder:  # pylint: disable=too-many-instance-attributes
    def __init__(self, db: OseDatabase, opts: BuildOptions) -> None:
        self.db = db
        self.cat = db.catalog
        self.opts = opts
        self.stages = db.stages
        self.issues: list[str] = []
        self.seepage_at_start: list[str] = []
        self.line_caps: dict[str, int] = defaultdict(int)
        self.n1_normal: list[str] = []
        self.unrated_lines: list[str] = []
        self.sched = Schedules()
        self.arrays: dict[str, list[dict[str, Any]]] = defaultdict(list)
        self.uids: dict[str, int] = defaultdict(int)
        self.names: dict[str, set[str]] = defaultdict(set)
        self.blocks: list[list[tuple[int, float]]] = []
        uid = 0
        for stage, shares in zip(self.stages, db.block_shares):
            row = []
            for share in shares:
                uid += 1
                row.append((uid, share * stage.hours))
            self.blocks.append(row)
        self.bus_sys: dict[str, str] = {}
        self.bus_names: dict[str, str] = {}
        self.junctions: dict[str, str] = {}
        self.sims = list(range(1, db.n_sim + 1))
        self._ror_names: set[str] = set()
        self.planned: dict[str, int] = defaultdict(int)
        self._bess_twins: set[str] = set()

    # -- helpers ---------------------------------------------------------
    def warn(self, msg: str) -> None:
        if msg not in self.issues:
            self.issues.append(msg)
            logger.warning("%s", msg)

    def add(self, array: str, name: str, **fields: Any) -> str:
        """Append an element; returns its (made unique) name."""
        self.uids[array] += 1
        taken = self.names[array]
        unique, n = name, 1
        while fold(unique) in taken:
            n += 1
            unique = f"{name} #{n}"
        if unique != name:
            self.warn(f"{array}: duplicate name {name!r} renamed {unique!r}")
        taken.add(fold(unique))
        self.arrays[array].append(element(array, self.uids[array], unique, **fields))
        return unique

    def stage_block_values(
        self,
        cls: str,
        fld: str,
        uid: int,
        fn: Callable[[Stage, int, int], float],
    ) -> list[float]:
        """Write ``fn(stage, block_pos, block_uid)`` for every stage x block."""
        out = []
        for stage, blocks in zip(self.stages, self.blocks):
            for pos, (buid, _hours) in enumerate(blocks, start=1):
                value = fn(stage, pos, buid)
                self.sched.add(cls, fld, uid, value, stage=stage.uid, block=buid)
                out.append(value)
        return out

    def bus(self, name: str) -> str | None:
        return self.bus_names.get(fold(name))

    # -- network ---------------------------------------------------------
    def build_buses(self) -> None:
        ref_name = ""
        for row in self.cat.rows("systems"):
            ref_name = get(row, "SisBarRefPNdEne") or ref_name
            if ref_name:
                break
        for row in self.cat.rows("bars"):
            name = get(row, "BarNom")
            if not name or fold(name) in self.bus_names:
                continue
            if not self.keep(row, "Bar", "buses"):
                continue
            planned = not self.opts.drop_planned
            act = [
                1.0 if sum(active_weeks(row, "Bar", st, planned=planned)) > 0 else 0.0
                for st in self.stages
            ]
            if not any(act):
                self.warn(f"bar {name!r}: not in operation in the horizon, skipped")
                continue
            self.bus_names[fold(name)] = name
            self.bus_sys[fold(name)] = get(row, "BarSis", default="*")
            extra: dict[str, Any] = {}
            if not all(act):
                uid = self.uids["bus_array"] + 1
                for st, on in zip(self.stages, act):
                    self.sched.add("Bus", "active", uid, on, stage=st.uid)
                extra["active"] = "active"
            self.add("bus_array", name, voltage=_voltage(row, name), **extra)
        if not self.arrays["bus_array"]:
            raise ValueError("no bars in the case")
        ref = self.bus(ref_name) if ref_name else None
        target = ref or self.arrays["bus_array"][0]["name"]
        for item in self.arrays["bus_array"]:
            if item["name"] == target:
                item["reference_theta"] = 0.0

    def build_lines(self) -> None:
        if self.opts.n1_limits not in N1_LIMITS:
            raise ValueError(
                f"n1_limits {self.opts.n1_limits!r}: expected one of {N1_LIMITS}"
            )
        params = self.db.params
        lim_sys = params.flag("LinFMax", 0, True)
        lim_tro = params.flag("LinFMax", 1, True)
        use_n1 = params.flag("LinFN-1", 0, False)
        use_loss = params.flag("LinFPer", 0, True) and self.opts.line_losses
        maint = _maint_index(self.cat.rows("line_maint"), "Lin")
        for row in self.cat.rows("lines"):
            name = get(row, "LinNom")
            if not self.keep(row, "Lin", "lines"):
                continue
            bus_a, bus_b = self.bus(get(row, "LinBarA")), self.bus(get(row, "LinBarB"))
            if bus_a is None or bus_b is None:
                self.warn(f"line {name!r}: bar not found, skipped")
                continue
            self._line(
                row,
                name,
                bus_a,
                bus_b,
                maint.get(fold(name), []),
                (lim_sys, lim_tro, use_n1, use_loss),
            )
        if self.n1_normal:
            self.warn(
                f"--n1-limits normal: {len(self.n1_normal)} lines that OSE2000 "
                "limits by N-1 (LinPotN-1) get their normal rating LinPotMax"
            )

    def _line(
        self,
        row: dict[str, str],
        name: str,
        bus_a: str,
        bus_b: str,
        mrows: list[dict[str, str]],
        flags: tuple[bool, bool, bool, bool],
    ) -> None:
        lim_sys, lim_tro, use_n1, use_loss = flags
        troncal = flag(row.get("linftro") or row.get("linfpri"), False)
        limited = flag(row.get("linfmax"), True) and (lim_sys or (lim_tro and troncal))
        n1 = use_n1 and flag(row.get("linfn-1"), False)
        if n1 and self.opts.n1_limits == "normal":
            n1 = False
            self.n1_normal.append(name)
        capped = False
        base = {
            "ab": num(row.get("linpotmaxa->b")),
            "ba": num(row.get("linpotmaxb->a")),
            "n1ab": num(row.get("linpotn-1a->b")),
            "n1ba": num(row.get("linpotn-1b->a")),
        }
        cols = {
            "ab": "LinPotMaxA->B",
            "ba": "LinPotMaxB->A",
            "n1ab": "LinPotN-1A->B",
            "n1ba": "LinPotN-1B->A",
        }
        rating = max(base["ab"] or 0.0, base["ba"] or 0.0)
        if not limited and rating <= 0 and self.opts.default_line_rating is not None:
            rating = self.opts.default_line_rating
            base["ab"] = base["ba"] = rating
            self.warn(
                f"line {name!r}: no enforced limit and no rating (LinPotMax): "
                f"--default-line-rating {rating} MW is its rating"
            )
        if not limited and rating <= 0:
            # No rating: unlimited and lossless (no envelope for the PWL).
            self.unrated_lines.append(name)
        elif not limited and self.opts.cap_unlimited_lines:
            limited, capped, n1 = True, True, False
            self.warn(
                f"line {name!r}: no enforced limit in OSE2000 (LinFMax); "
                f"--cap-unlimited-lines: its rating LinPotMax "
                f"({base['ab']} / {base['ba']} MW) is the flow limit"
            )
        self.line_caps[
            "capped" if capped else ("limited" if limited else "unlimited")
        ] += 1
        resistance = num(row.get("linr")) or 0.0
        reactance = num(row.get("linx"))
        keep_unlimited_losses = (
            not limited and self.opts.unlimited_line_loss_envelope and rating > 0
        )
        losses = (
            use_loss
            and flag(row.get("linfper"), False)
            and resistance > 0
            and (limited or keep_unlimited_losses)
        )
        fields: dict[str, Any] = {
            "bus_a": bus_a,
            "bus_b": bus_b,
            "voltage": num(row.get("linvolt")),
            "resistance": resistance if resistance > 0 else None,
            "reactance": reactance,
        }
        if losses:
            fields["use_line_losses"] = True
            fields["loss_segments"] = max(1, int(num(row.get("linntra")) or 1))
            if keep_unlimited_losses:
                fields["loss_envelope"] = rating
                fields["loss_overflow_cost"] = LOSS_OVERFLOW_EPS
        elif not limited:
            # gtopt's unlimited line: no tmax, lossless, one signed flow
            # column; explicit so no global loss mode brings losses back.
            fields["line_losses_mode"] = "none"
        uid = self.uids["line_array"] + 1
        varies = bool(mrows) or any(
            w < 1.0
            for st in self.stages
            for w in active_weeks(row, "Lin", st, planned=not self.opts.drop_planned)
        )
        if limited:

            def limit(direction: str) -> Callable[[Stage, int, int], float]:
                key = f"n1{direction}" if n1 else direction

                def fn(stage: Stage, pos: int, _buid: int) -> float:
                    act = active_weeks(
                        row, "Lin", stage, planned=not self.opts.drop_planned
                    )
                    total = 0.0
                    for w in range(1, 5):
                        val = _maint_value(mrows, "Lin", cols[key], stage, w, pos)
                        val = base[key] if val is None else val
                        if val is None:
                            val = base[direction] or 0.0
                        total += act[w - 1] * val
                    return total / 4.0

                return fn

            if varies:
                self.stage_block_values("Line", "tmax_ab", uid, limit("ab"))
                self.stage_block_values("Line", "tmax_ba", uid, limit("ba"))
                fields["tmax_ab"] = "tmax_ab"
                fields["tmax_ba"] = "tmax_ba"
            else:
                key = "n1" if n1 else ""
                fields["tmax_ab"] = (
                    base[f"{key}ab"] if base[f"{key}ab"] is not None else base["ab"]
                )
                fields["tmax_ba"] = (
                    base[f"{key}ba"] if base[f"{key}ba"] is not None else base["ba"]
                )
        if varies:
            for stage in self.stages:
                act = active_weeks(
                    row, "Lin", stage, planned=not self.opts.drop_planned
                )
                on = sum(act) > 0
                for w in range(1, 5):
                    fope = _maint_value(mrows, "Lin", "LinFOpe", stage, w, None)
                    if fope is not None:
                        on = on and fope > 0
                self.sched.add(
                    "Line", "active", uid, 1.0 if on else 0.0, stage=stage.uid
                )
            fields["active"] = "active"
        self.add("line_array", name, **fields)

    # -- demand ----------------------------------------------------------
    def _energy_by_bar(
        self, rows: Iterable[dict[str, str]], stem: str, bar_col: str
    ) -> dict[str, dict[int, float]]:
        out: dict[str, dict[int, float]] = defaultdict(lambda: defaultdict(float))
        tables = list(rows)
        for stage in self.stages:
            for row in tables:
                if not in_year_range(row, (stem,), stage):
                    continue
                val = _month_value(row, stage)
                if val:
                    out[fold(get(row, bar_col))][stage.index] += val
        return out

    def _block_factors(
        self, key: str, stem: str
    ) -> dict[tuple[str, int], list[tuple[dict[str, str], OseTable]]]:
        out: dict[tuple[str, int], list[tuple[dict[str, str], OseTable]]] = defaultdict(
            list
        )
        for table in self.cat.tables(key):
            for row in table.rows:
                blo = num(get(row, f"{stem}IBlo"))
                if blo is None:
                    continue
                out[(fold(get(row, f"{stem}Bar")), int(blo))].append((row, table))
        return out

    @staticmethod
    def _factor(
        factors: dict[tuple[str, int], list[tuple[dict[str, str], OseTable]]],
        stem: str,
        bar_name: str,
        stage: Stage,
        pos: int,
    ) -> float:
        value = 1.0
        for row, _table in factors.get((bar_name, pos), []):
            if in_year_range(row, (stem,), stage):
                val = _month_value(row, stage)
                if val is not None:
                    value = val
        return value

    def build_demand(self) -> None:
        ind = self._energy_by_bar(self.cat.rows("dem_ind"), "DemInd", "DemIndBar")
        veg: dict[str, dict[int, float]] = defaultdict(lambda: defaultdict(float))
        totals_tables = self.cat.tables("dem_veg")
        share_tables = self.cat.tables("dem_veg_bars")
        if len(totals_tables) != len(share_tables):
            self.warn("vegetative demand: totals and bar-share files do not pair up")
        for tot_t, share_t in zip(totals_tables, share_tables):
            totals = [0.0] * len(self.stages)
            for stage in self.stages:
                for row in tot_t.rows:
                    if in_year_range(row, ("DemVeg",), stage):
                        totals[stage.index] += _month_value(row, stage) or 0.0
            shares = self._energy_by_bar(share_t.rows, "DemVeg", "DemVegBar")
            for bar_name, by_stage in shares.items():
                for idx, share in by_stage.items():
                    veg[bar_name][idx] += share * totals[idx]
        f_ind = self._block_factors("dem_ind_blocks", "DemInd")
        f_veg = self._block_factors("dem_veg_blocks", "DemVeg")
        fail = self._demand_fail_segments()
        for bar_name in sorted(set(ind) | set(veg)):
            bus = self.bus(bar_name)
            if bus is None:
                total = sum(ind.get(bar_name, {}).values()) + sum(
                    veg.get(bar_name, {}).values()
                )
                if total > 0:
                    self.warn(
                        f"demand at unknown bar {bar_name!r} ({total:.1f} GWh) dropped"
                    )
                continue
            uid = self.uids["demand_array"] + 1

            def lmax(
                stage: Stage, pos: int, _buid: int, bar_name: str = bar_name
            ) -> float:
                hours = stage.hours
                e_ind = ind.get(bar_name, {}).get(stage.index, 0.0)
                e_veg = veg.get(bar_name, {}).get(stage.index, 0.0)
                mw = (
                    e_ind
                    * 1000.0
                    / hours
                    * self._factor(f_ind, "DemInd", bar_name, stage, pos)
                )
                mw += (
                    e_veg
                    * 1000.0
                    / hours
                    * self._factor(f_veg, "DemVeg", bar_name, stage, pos)
                )
                return mw

            self.stage_block_values("Demand", "lmax", uid, lmax)
            segs = fail.get(fold(self.bus_sys.get(bar_name, "*"))) or fail.get("*")
            self.add(
                "demand_array",
                bus,
                bus=bus,
                lmax="lmax",
                fail_segments=segs,
            )

    def _demand_fail_segments(self) -> dict[str, list[dict[str, float]]]:
        """Per-system ``Demand.fail_segments`` under ``--falla-segments``.

        ``all``: the full :meth:`_failure_segments` curve.  ``first``: one
        segment covering 100 % of the demand at the cost of the system's
        FIRST failure unit -- the lowest ``CenITra``, i.e. the first tier
        in source order, as plp2gtopt's tier 1.  In the CNE databases the
        units are listed by increasing cost, so the first is also the
        cheapest; a database where it is not gets a warning (the first
        unit is still used, ``demand_fail_cost`` stays the cheapest).
        """
        mode = self.opts.falla_segments
        if mode not in FIRST_ALL_SEGMENT_CHOICES:
            raise ValueError(
                f"falla_segments {mode!r}: expected one of {FIRST_ALL_SEGMENT_CHOICES}"
            )
        curves = self._failure_segments()
        if mode == "all":
            return curves
        out: dict[str, list[dict[str, float]]] = {}
        for sys_name, segs in curves.items():
            first = segs[0]["cost"]
            cheapest = min(s["cost"] for s in segs)
            if first > cheapest:
                self.warn(
                    f"failure units of system {sys_name!r}: the first unit "
                    f"({first:g} $/MWh) is not the cheapest ({cheapest:g} "
                    "$/MWh); --falla-segments first prices all the unserved "
                    "energy at the first one"
                )
            out[sys_name] = first_fail_segment(first)
        return out

    def _failure_segments(self) -> dict[str, list[dict[str, float]]]:
        """The full ``CenFalPar`` curve per system, in ``CenITra`` order."""
        by_sys: dict[str, list[tuple[int, float, float]]] = defaultdict(list)
        for row in self.cat.rows("failure"):
            if not flag(row.get("cenfope"), True):
                continue
            if get(row, "CenBar", default="*") not in ("*",):
                self.warn("bar-specific failure units: system segments used instead")
            pct = num(get(row, "Cen%Dem"))
            cost = num(get(row, "CenCVar"))
            idx = int(num(get(row, "CenITra")) or 0)
            if pct is None or cost is None:
                continue
            by_sys[fold(get(row, "CenSis", default="*"))].append((idx, pct, cost))
        out: dict[str, list[dict[str, float]]] = {}
        for sys_name, segs in by_sys.items():
            segs.sort()
            items: list[dict[str, float]] = [
                {"fraction": pct / 100.0, "cost": cost} for _i, pct, cost in segs
            ]
            if abs(sum(s["fraction"] for s in items) - 1.0) < 1e-6:
                items[-1] = {"cost": items[-1]["cost"]}
            out[sys_name] = items
        return out

    # -- thermal ---------------------------------------------------------
    def build_thermal(self) -> None:
        profiles = _Profiles(
            self.cat.tables("thermal_profiles"), "CenNom", "CenDatTip", "Cen"
        )
        maint = _maint_index(self.cat.rows("thermal_maint"), "Cen")
        for row in self.cat.rows("thermal"):
            name = get(row, "CenNom")
            bus = self.bus(get(row, "CenBar"))
            if bus is None:
                self.warn(
                    f"thermal {name!r}: bar {get(row, 'CenBar')!r} not found, skipped"
                )
                continue
            if not self.keep(row, "Cen", "thermal"):
                continue
            self._thermal(row, name, bus, profiles, maint.get(fold(name), []))

    def _thermal(
        self,
        row: dict[str, str],
        name: str,
        bus: str,
        profiles: _Profiles,
        mrows: list[dict[str, str]],
    ) -> None:
        base = {
            k: num(row.get(fold(c)))
            for k, c in (
                ("pmax", "CenPotMax"),
                ("pmin", "CenPotMin"),
                ("fuel", "CenCosVar"),
                ("trp", "CenCosTrp"),
                ("rate", "CenRenTer"),
                ("vom", "CenCosOpe"),
                ("avail", "CenDisEne"),
            )
        }
        cv_profile = get(row, "CenEtaCVar", default="*")
        uid = self.uids["generator_array"] + 1

        memo: dict[tuple[int, int, int | None], dict[str, float]] = {}

        def week_params(stage: Stage, week: int, pos: int | None) -> dict[str, float]:
            ckey = (stage.index, week, pos)
            if ckey in memo:
                return memo[ckey]
            vals = {k: (v if v is not None else 0.0) for k, v in base.items()}
            if base["avail"] is None:
                vals["avail"] = 1.0
            if base["rate"] is None:
                vals["rate"] = 1.0
            if cv_profile != "*":
                prof = profiles.value(cv_profile, "CenCosVar", stage, week, pos)
                if prof is not None:
                    vals["fuel"] = prof
            for key, kind in (("pmax", "CenPotMax"), ("pmin", "CenPotMin")):
                prof = profiles.value(name, kind, stage, week, pos)
                if prof is not None:
                    vals[key] = prof
            found = _maint_values(
                mrows, "Cen", tuple(_THERMAL_MAINT.values()), stage, week, pos
            )
            for key, col in _THERMAL_MAINT.items():
                if col in found:
                    vals[key] = found[col]
            memo[ckey] = vals
            return vals

        def pmax(stage: Stage, pos: int, _buid: int) -> float:
            act = active_weeks(row, "Cen", stage, planned=not self.opts.drop_planned)
            return (
                sum(
                    act[w - 1] * p["pmax"] * p["avail"]
                    for w in range(1, 5)
                    for p in (week_params(stage, w, pos),)
                )
                / 4.0
            )

        def pmin(stage: Stage, pos: int, _buid: int) -> float:
            act = active_weeks(row, "Cen", stage, planned=not self.opts.drop_planned)
            return (
                sum(
                    act[w - 1] * min(p["pmin"], p["pmax"] * p["avail"])
                    for w in range(1, 5)
                    for p in (week_params(stage, w, pos),)
                )
                / 4.0
            )

        caps = self.stage_block_values("Generator", "pmax", uid, pmax)
        if max(caps, default=0.0) <= 0.0:
            self.warn(f"thermal {name!r}: never available in the horizon")
        has_pmin = (base["pmin"] or 0) > 0 or bool(
            profiles.rows.get((fold(name), "cenpotmin"))
        )
        if has_pmin:
            self.stage_block_values("Generator", "pmin", uid, pmin)
        for stage in self.stages:
            costs = []
            for w in range(1, 5):
                p = week_params(stage, w, None)
                costs.append((p["fuel"] + p["trp"]) * p["rate"] + p["vom"])
            self.sched.add("Generator", "gcost", uid, sum(costs) / 4.0, stage=stage.uid)
        self.add(
            "generator_array",
            name,
            bus=bus,
            capacity=max(caps, default=0.0),
            pmax="pmax",
            pmin="pmin" if has_pmin else None,
            gcost="gcost",
        )

    # -- hydro -----------------------------------------------------------
    def junction(self, name: str) -> str:
        """Junction of a named hydro element (sink when unconnected)."""
        key = fold(name)
        if key in _NOCON:
            return SINK
        if key not in self.junctions:
            self.warn(
                f"hydro element {name!r} not defined: its water leaves the system"
            )
            return SINK
        return self.junctions[key]

    def build_hydro(self) -> None:
        reservoirs = list(self.cat.rows("reservoirs"))
        res_plants = list(self.cat.rows("res_plants"))
        series = list(self.cat.rows("series"))
        virtual = list(self.cat.rows("virtual"))
        plant_res: dict[str, str] = {}
        for row in reservoirs:
            name = get(row, "EmbNom")
            self.junctions[fold(name)] = name
            plant_res[fold(get(row, "EmbConQGen"))] = name
        for row in res_plants:
            name = get(row, "CenNom")
            res = plant_res.get(fold(name))
            if res is None:
                self.warn(f"reservoir plant {name!r}: no reservoir turbines through it")
                res = name
            self.junctions.setdefault(fold(name), res)
        for row in series + virtual:
            name = get(row, "CenNom")
            self.junctions.setdefault(fold(name), name)
        if not self.junctions:
            return
        names = sorted(set(self.junctions.values()))
        for name in names:
            self.add("junction_array", name)
        self.add("junction_array", SINK, drain=True)
        for row in reservoirs:
            self._reservoir(row)
        maint_res = _maint_index(self.cat.rows("res_plant_maint"), "Cen")
        maint_ser = _maint_index(self.cat.rows("series_maint"), "Cen")
        for row in res_plants:
            self._plant(row, None, maint_res.get(fold(get(row, "CenNom")), []))
        for row in series:
            self._plant(
                row, get(row, "CenConQVer"), maint_ser.get(fold(get(row, "CenNom")), [])
            )
        vprof = _Profiles(
            self.cat.tables("virtual_profiles"), "CenNom", "CenFunEta", "Cen"
        )
        agreements = _agreements(virtual)
        dropped = self._dropped_agreements(set(agreements.values()))
        for row in virtual:
            agr = agreements.get(fold(get(row, "CenNom")))
            self._virtual(row, vprof, drop_minimum=agr in dropped)
        self._inflows()

    def keep(self, row: Mapping[str, str], stem: str, kind: str) -> bool:
        """Whether an element is converted; counts the planned ones."""
        if flag(row.get(fold(f"{stem}FOpe")), default=True):
            return True
        if not is_planned(row, stem):
            return False
        self.planned[f"{kind}_dropped" if self.opts.drop_planned else kind] += 1
        return not self.opts.drop_planned

    def _dropped_agreements(self, present: set[str]) -> set[str]:
        """Agreements whose minimums are dropped; one WARNING either way."""
        want = {fold(a) for a in self.opts.no_irrigation_agreements}
        dropped = present if want & {"all", ""} else present & want
        for name in sorted(want - present - {"all", ""}):
            self.warn(f"--no-irrigation-agreements: no agreement {name!r} in the case")
        if dropped:
            self.warn(
                "irrigation agreements dropped (delivery minimums of their "
                "virtual units removed; water routing kept): "
                + ", ".join(sorted(dropped))
            )
        kept = present - dropped
        if kept:
            self.warn(
                "irrigation agreements "
                + ", ".join(sorted(kept))
                + ": the OSE2000 virtual units are used as given; the "
                "agreement state (accounts, initial volumes) cannot be "
                "initialised from OSE2000 data"
            )
        return dropped

    def _volume_curve(self, name: str, fun: str) -> Callable[[float], float] | None:
        scale = (0.0, 1.0, 1.0)
        poly: list[tuple[int, float]] = []
        pieces: list[tuple[float, float, float]] = []
        for row in self.cat.rows("reservoir_curves"):
            if fold(get(row, "EmbNom")) != fold(name) or fold(
                get(row, "EmbFun")
            ) != fold(fun):
                continue
            kind = fold(get(row, "EmbFTip"))
            c = [num(row.get(f"embcnv0{i}")) for i in range(1, 5)]
            if kind in ("escpol", "esctra"):
                scale = (
                    c[0] or 0.0,
                    c[1] if c[1] is not None else 1.0,
                    c[2] if c[2] is not None else 1.0,
                )
            elif kind == "datpol" and c[0] is not None and c[1] is not None:
                poly.append((int(c[0]), c[1]))
            elif kind == "dattra" and None not in c[1:4]:
                pieces.append((c[1], c[2], c[3]))  # type: ignore[arg-type]
        off, mul, ymul = scale
        if poly:
            return lambda x: ymul * sum(a * (x * mul - off) ** k for k, a in poly)
        if pieces:
            pieces.sort()

            def tramo(x: float) -> float:
                xs = x * mul - off
                seg = pieces[0]
                for piece in pieces:
                    if xs >= piece[0]:
                        seg = piece
                return ymul * (seg[2] + seg[1] * (xs - seg[0]))

            return tramo
        return None

    def _seepage_segments(self, name: str) -> list[dict[str, float]] | None:
        off, mul, ymul = 0.0, 1.0, 1.0
        pieces: list[tuple[float, float, float]] = []
        for row in self.cat.rows("reservoir_curves"):
            if (
                fold(get(row, "EmbNom")) != fold(name)
                or fold(get(row, "EmbFun")) != "vol2fil"
            ):
                continue
            kind = fold(get(row, "EmbFTip"))
            c = [num(row.get(f"embcnv0{i}")) for i in range(1, 5)]
            if kind == "esctra":
                off, mul, ymul = c[0] or 0.0, c[1] or 1.0, c[2] or 1.0
            elif kind == "dattra" and None not in c[1:4]:
                pieces.append((c[1], c[2], c[3]))  # type: ignore[arg-type]
            elif kind == "datpol":
                self.warn(f"reservoir {name!r}: polynomial filtration not converted")
        if not pieces:
            return None
        out = []
        for x_k, slope, value in sorted(pieces):
            vol = (x_k + off) / mul
            out.append(
                {
                    "volume": vol,
                    "slope": ymul * slope * mul,
                    "constant": ymul * (value - slope * (x_k + off)),
                }
            )
        return out

    def _reservoir(self, row: dict[str, str]) -> None:
        name = get(row, "EmbNom")
        cot2vol = self._volume_curve(name, "Cot2Vol")
        if cot2vol is None:
            self.warn(f"reservoir {name!r}: no Cot2Vol curve, levels used as hm3")
            cot2vol = float
        cot = {k: num(row.get(f"embcot{k}")) for k in ("ini", "fin", "max", "min")}
        prof = _Profiles(
            self.cat.tables("reservoir_profiles"), "EmbNom", "EmbDatTip", "Emb"
        )
        uid = self.uids["reservoir_array"] + 1
        emax_v = []
        soft_cost = self.opts.min_volume_cost
        soft_used = False
        floors: list[float] = []
        for stage in self.stages:
            hi = prof.value(name, "EmbCotMax", stage, 4) or cot["max"]
            lo = prof.value(name, "EmbCotMin", stage, 4) or cot["min"]
            vmax = cot2vol(hi) if hi is not None else None
            vmin = cot2vol(lo) if lo is not None else 0.0
            if vmax is None:
                self.warn(f"reservoir {name!r}: no maximum level")
                vmax = _BIG_FLOW
            emax_v.append(vmax)
            self.sched.add("Reservoir", "emax", uid, vmax, stage=stage.uid)
            hard = max(0.0, min(vmin, vmax))
            floors.append(hard)
            if soft_cost > 0:
                hard = 0.0
                soft = max(hard, min(vmin, vmax))
                soft_used = soft_used or soft > hard
                self.sched.add("Reservoir", "soft_emin", uid, soft, stage=stage.uid)
            self.sched.add("Reservoir", "emin", uid, hard, stage=stage.uid)
        if soft_cost > 0 and not soft_used:
            self.sched.drop("Reservoir", "soft_emin", uid)
        eini = cot2vol(cot["ini"]) if cot["ini"] is not None else None
        self.add(
            "reservoir_array",
            name,
            junction=name,
            capacity=max(emax_v),
            emin="emin",
            emax="emax",
            eini=eini,
            spillway_cost=0.0,
            spill_junction=self.junction(get(row, "EmbConQVer")),
            soft_emin="soft_emin" if soft_used else None,
            soft_emin_cost=soft_cost if soft_used else None,
            use_state_variable=True,
            daily_cycle=False,
        )
        fil_to = get(row, "EmbConQFil")
        segs = self._seepage_segments(name)
        if segs and self.opts.clean_filtration:
            positive = [f for f in floors if f > 0]
            segs, notes, at_start = clean_seepage(segs, min(positive, default=0.0))
            for note in notes:
                self.warn(f"reservoir {name!r}: filtration {note}")
            if at_start:
                self.seepage_at_start.append(name)
        if segs and self.opts.filtration and self.db.params.flag("EmbFFil", 0, True):
            ww = f"{name}_fil"
            self.add(
                "waterway_array",
                ww,
                junction_a=name,
                junction_b=self.junction(fil_to),
                fmin=0.0,
                fmax=_BIG_FLOW,
            )
            self.add(
                "reservoir_seepage_array",
                f"{name}_seepage",
                waterway=ww,
                reservoir=name,
                segments=segs,
            )

    def _plant(
        self, row: dict[str, str], spill_to: str | None, mrows: list[dict[str, str]]
    ) -> None:
        name = get(row, "CenNom")
        bus = self.bus(get(row, "CenBar"))
        here = self.junction(name)
        pf = num(row.get("centurren")) or 0.0
        if bus is None or pf <= 0:
            self.warn(f"hydro plant {name!r}: no bar or TurRen, modelled as a spill")
            self.add(
                "waterway_array",
                f"{name}_gen",
                junction_a=here,
                junction_b=self.junction(get(row, "CenConQGen")),
                fmin=0.0,
                fmax=_BIG_FLOW,
            )
            return
        cap = (num(row.get("cenpotmax")) or 0.0) * (num(row.get("cendisene")) or 1.0)
        uid = self.uids["generator_array"] + 1

        def pmax(stage: Stage, pos: int, _buid: int) -> float:
            act = active_weeks(row, "Cen", stage, planned=not self.opts.drop_planned)
            total = 0.0
            for w in range(1, 5):
                val = _maint_value(mrows, "Cen", "CenPotMax", stage, w, pos)
                pot = val if val is not None else num(row.get("cenpotmax")) or 0.0
                total += act[w - 1] * pot * (num(row.get("cendisene")) or 1.0)
            return total / 4.0

        caps = self.stage_block_values("Generator", "pmax", uid, pmax)
        gen = self.add(
            "generator_array",
            name,
            bus=bus,
            capacity=max(caps + [cap]),
            pmax="pmax",
            gcost=0.0,
        )
        self.add(
            "turbine_array",
            name,
            generator=gen,
            junction_a=here,
            junction_b=self.junction(get(row, "CenConQGen")),
            production_factor=pf,
            capacity=max(caps + [cap]) / pf if max(caps + [cap]) > 0 else 0.0,
        )
        if spill_to is not None:
            self.add(
                "waterway_array",
                f"{name}_ver",
                junction_a=here,
                junction_b=self.junction(spill_to),
                fmin=0.0,
                fmax=_BIG_FLOW,
            )

    def _virtual(
        self, row: dict[str, str], vprof: _Profiles, *, drop_minimum: bool = False
    ) -> None:
        name = get(row, "CenNom")
        if not flag(row.get("cenfope"), True):
            return
        qmax0 = num(row.get("cenpotmax"))
        qmin0 = num(row.get("cenpotmin")) or 0.0
        uid = self.uids["waterway_array"] + 1

        def q(kind: str, default: float | None) -> Callable[[Stage, int, int], float]:
            def fn(stage: Stage, _pos: int, _buid: int) -> float:
                val = vprof.value(name, kind, stage, 1)
                val = default if val is None else val
                return _BIG_FLOW if val is None else val

            return fn

        self.stage_block_values("Waterway", "fmax", uid, q("CenQMax", qmax0))
        fmin = self.stage_block_values(
            "Waterway",
            "fmin",
            uid,
            (lambda _s, _p, _b: 0.0) if drop_minimum else q("CenQMin", qmin0),
        )
        soft = max(fmin, default=0.0) > 0
        self.add(
            "waterway_array",
            f"{name}_gen",
            junction_a=self.junction(name),
            junction_b=self.junction(get(row, "CenConQGen")),
            fmin="fmin",
            fmax="fmax",
            fmin_fcost=self.opts.irrigation_fail_cost if soft else None,
        )
        self.add(
            "waterway_array",
            f"{name}_ver",
            junction_a=self.junction(name),
            junction_b=self.junction(get(row, "CenConQVer")),
            fmin=0.0,
            fmax=_BIG_FLOW,
        )

    def _inflows(self) -> None:
        inflows = self.db.inflows
        for key in inflows.names():
            if key in self._ror_names or key in self._bess_twins:
                continue
            if key not in self.junctions:
                label = inflows.display.get(key, key)
                self.warn(
                    f"inflow series {label!r}: no hydro element of that name, dropped"
                )
                continue
            uid = self.uids["flow_array"] + 1
            self.write_inflow(uid, key, lambda val, _stage: val)
            self.add(
                "flow_array",
                f"{inflows.display.get(key, key)}_afl",
                direction=1,
                junction=self.junctions[key],
                discharge="discharge",
            )

    def write_inflow(
        self, uid: int, name: str, convert: Callable[[float, Stage], float]
    ) -> list[tuple[Stage, float]]:
        """Write ``Flow.discharge`` of a named series for every scenario."""
        inflows = self.db.inflows
        per_block = inflows.has_blocks(name)
        out: list[tuple[Stage, float]] = []
        for stage, blocks in zip(self.stages, self.blocks):
            for sim in self.sims:
                hyd = self.db.hydrology(stage, sim)
                cached: float | None = None
                for pos, (buid, _h) in enumerate(blocks, start=1):
                    if per_block or cached is None:
                        cached = convert(
                            inflows.value(name, stage, hyd, pos) or 0.0, stage
                        )
                    self.sched.add(
                        "Flow",
                        "discharge",
                        uid,
                        cached,
                        stage=stage.uid,
                        block=buid,
                        scenario=sim,
                    )
                    out.append((stage, cached))
        return out

    # -- batteries -------------------------------------------------------
    def build_bess(self) -> None:
        """OSE2000 BESS (``CenEmbParAcu`` + ``EmbDatAcu``) as gtopt batteries.

        A plant (``CenPotMax`` discharge, ``-CenPotMin`` charge [MW]) with
        the storage whose ``EmbGenCnx`` names it (``EmbEne*`` [GWh]).
        Commissioning follows the plant dates: one contiguous active run.
        """
        if self.opts.bess_profiles:
            if self.cat.files.get("bess_plants"):
                self.warn(
                    "BESS: OSE2000 fixed dispatch profiles kept "
                    "(--bess-profiles); no battery is optimised"
                )
            return
        storage = {
            fold(get(r, "EmbGenCnx")): r
            for r in self.cat.rows("bess_storage")
            if flag(r.get("embfacu"), True)
        }
        eff = self.opts.bess_round_trip_efficiency**0.5
        for row in self.cat.rows("bess_plants"):
            name = get(row, "CenNom")
            store = storage.get(fold(name))
            if store is None:
                self.warn(f"BESS {name!r}: no storage (EmbDatAcu) connects to it")
                continue
            if not self.keep(row, "Cen", "batteries"):
                continue
            bus = self.bus(get(row, "CenBar"))
            if bus is None:
                self.warn(f"BESS {name!r}: bar not found, skipped")
                continue
            planned = not self.opts.drop_planned
            act = [
                1.0
                if sum(active_weeks(row, "Cen", st, planned=planned)) > 0
                and sum(active_weeks(store, "Emb", st, planned=True)) > 0
                else 0.0
                for st in self.stages
            ]
            if not any(act):
                self.warn(f"BESS {name!r}: not in operation in the horizon, skipped")
                continue
            runs = sum(
                1 for i, on in enumerate(act) if on and (i == 0 or not act[i - 1])
            )
            if runs > 1:
                raise ValueError(
                    f"BESS {name!r}: active in {runs} separate periods; storage "
                    "must commission once and retire once"
                )
            pdis = num(get(row, "CenPotMax")) or 0.0
            pchg = max(-(num(get(row, "CenPotMin")) or 0.0), 0.0)
            if pchg <= 0.0:
                self.warn(f"BESS {name!r}: CenPotMin >= 0, it cannot charge")
            emax = (num(get(store, "EmbEneMax")) or 0.0) * 1000.0
            fields: dict[str, Any] = {
                "bus": bus,
                "type": "bess",
                "input_efficiency": eff,
                "output_efficiency": eff,
                "emin": (num(get(store, "EmbEneMin")) or 0.0) * 1000.0,
                "emax": emax,
                "eini": (num(get(store, "EmbEneIni")) or 0.0) * 1000.0,
                "capacity": emax,
                "pmax_charge": pchg,
                "pmax_discharge": pdis,
            }
            if not all(act):
                uid = self.uids["battery_array"] + 1
                for st, on in zip(self.stages, act):
                    self.sched.add("Battery", "active", uid, on, stage=st.uid)
                fields["active"] = "active"
            self.add("battery_array", name, **fields)
        if self._bess_twins:
            self.warn(
                f"BESS: {len(self._bess_twins)} OSE2000 fixed dispatch profiles "
                "(CenPasParAcu run-of-river twins) replaced by optimised "
                "batteries; --bess-profiles keeps them"
            )

    # -- run of river ----------------------------------------------------
    def build_ror(self) -> None:
        inflows = self.db.inflows
        maint = _maint_index(self.cat.rows("ror_maint"), "Cen")
        for row in self.cat.rows("ror"):
            name = get(row, "CenNom")
            if flag(row.get("cenfacu"), False) and not self.opts.bess_profiles:
                self._bess_twins.add(fold(name))
                continue
            if not self.keep(row, "Cen", "ror"):
                continue
            bus = self.bus(get(row, "CenBar"))
            if bus is None:
                self.warn(f"run-of-river {name!r}: bar not found, skipped")
                continue
            self._ror_names.add(fold(name))
            rows = inflows.data.get(fold(name))
            if not rows:
                self.warn(f"run-of-river {name!r}: no inflow series, skipped")
                continue
            self._ror(row, name, bus, maint.get(fold(name), []))

    def _ror(
        self, row: dict[str, str], name: str, bus: str, mrows: list[dict[str, str]]
    ) -> None:
        inflows = self.db.inflows
        kind = inflows.kind(name)
        pf = 1.0 if kind == "datene" else (num(row.get("centurren")) or 1.0)
        avail = num(row.get("cendisene")) or 1.0
        pot0 = num(get(row, "CenPMax", "CenPotMax")) or 0.0
        uid_g = self.uids["generator_array"] + 1

        def pmax(stage: Stage, pos: int, _buid: int) -> float:
            act = active_weeks(row, "Cen", stage, planned=not self.opts.drop_planned)
            total = 0.0
            for w in range(1, 5):
                val = _maint_value(mrows, "Cen", "CenPotMax", stage, w, pos)
                total += act[w - 1] * (val if val is not None else pot0) * avail
            return total / 4.0

        deterministic = all(
            num(r.get("aflhid")) is None for _t, r in inflows.data[fold(name)]
        )
        if deterministic:
            # A profile (solar, wind): pmax = min(cap, value x TurRen) per block.
            def prof(stage: Stage, pos: int, buid: int) -> float:
                val = inflows.value(name, stage, 1, pos) or 0.0
                return min(pmax(stage, pos, buid), _to_mw(val, kind, pf, stage))

            caps = self.stage_block_values("Generator", "pmax", uid_g, prof)
            self.add(
                "generator_array",
                name,
                bus=bus,
                capacity=max(caps, default=0.0),
                pmax="pmax",
                gcost=num(row.get("cencosope")) or 0.0,
            )
            return
        caps = self.stage_block_values("Generator", "pmax", uid_g, pmax)
        cap = max(caps, default=0.0)
        junc = self.add("junction_array", f"ror_{name}")
        gen = self.add(
            "generator_array", name, bus=bus, capacity=cap, pmax="pmax", gcost=0.0
        )
        self.add(
            "turbine_array",
            name,
            generator=gen,
            junction_a=junc,
            production_factor=pf,
            capacity=cap / pf if cap > 0 else 0.0,
        )
        self.add(
            "waterway_array",
            f"{name}_ver",
            junction_a=junc,
            junction_b=SINK,
            fmin=0.0,
            fmax=_BIG_FLOW,
        )
        uid = self.uids["flow_array"] + 1
        flows = self.write_inflow(
            uid,
            name,
            lambda val, stage: (
                _to_mw(val, kind, 1.0, stage) if kind == "datene" else val
            ),
        )
        # Monthly-regulation reservoir (CenFReg): sized from the plant's
        # own monthly energy.  ``f`` [MW] x stage hours is MWh; the
        # 0.0036 hm3/MWh factor (energy -> equivalent volume at the
        # plant's head) turns the largest month into a capacity the
        # reservoir cycles within the month.
        peak = max((f * st.hours * 0.0036 for st, f in flows), default=0.0)
        self.add(
            "flow_array",
            f"{name}_afl",
            direction=1,
            junction=junc,
            discharge="discharge",
        )
        if flag(row.get("cenfreg"), False) and self.db.params.flag("CenFReg", 0, True):
            self.add(
                "reservoir_array",
                f"{name}_reg",
                junction=junc,
                capacity=max(peak, 1e-3),
                emin=0.0,
                emax=max(peak, 1e-3),
                eini=0.0,
                use_state_variable=False,
                daily_cycle=False,
            )

    # -- simulation ------------------------------------------------------
    def simulation(self) -> dict[str, Any]:
        block_array = []
        stage_array = []
        first = 0
        for stage, blocks in zip(self.stages, self.blocks):
            for buid, hours in blocks:
                block_array.append({"uid": buid, "duration": hours})
            stage_array.append(
                {
                    "uid": stage.uid,
                    "first_block": first,
                    "count_block": len(blocks),
                    "discount_factor": self.db.discount_factor(stage),
                    "month": _MONTH_NAMES[stage.month - 1],
                }
            )
            first += len(blocks)
        n = len(self.sims)
        scenarios = [{"uid": s, "probability_factor": 1.0 / n} for s in self.sims]
        sim: dict[str, Any] = {
            "annual_discount_rate": 0.0,
            "block_array": block_array,
            "stage_array": stage_array,
            "scenario_array": scenarios,
        }
        if self.opts.method in ("sddp", "cascade"):
            sim["phase_array"] = [
                {"uid": st["uid"], "first_stage": i, "count_stage": 1}
                for i, st in enumerate(stage_array)
            ]
            sim["scene_array"] = [
                {"uid": s, "first_scenario": i, "count_scenario": 1}
                for i, s in enumerate(self.sims)
            ]
        else:
            sim["scene_array"] = [{"uid": 1, "first_scenario": 0, "count_scenario": n}]
        return sim

    def options(self) -> dict[str, Any]:
        fail = [s for segs in self._failure_segments().values() for s in segs]
        options: dict[str, Any] = {
            "method": self.opts.method,
            "input_directory": ".",
            "input_format": "parquet",
            "output_directory": "results",
            "output_format": self.opts.output_format,
            "model_options": {
                "use_single_bus": False,
                "use_kirchhoff": self.opts.use_kirchhoff,
                "use_line_losses": self.opts.line_losses,
                "scale_objective": self.opts.scale_objective,
                # VOLL = the cheapest failure segment (owner decision
                # 2026-12-09); every demand carries its own fail_segments
                # curve, the global prices the elastic slacks.
                "demand_fail_cost": min((s["cost"] for s in fail), default=1000.0),
            },
        }
        apply_spill_om_cost(options["model_options"], self.opts.spill_om_cost)
        if self.seepage_at_start and self.opts.filtration:
            names = ", ".join(self.seepage_at_start)
            self.warn(
                f"filtration curve through the origin below the minimum volume "
                f"(not convex): seepage_mode = segment_at_start for {names} "
                "(segment chosen at the start-of-stage volume, as PLP); the "
                "other reservoirs keep the default (convex_hull)"
            )
            options["model_options"]["seepage_mode"] = "segment_at_start"
            options["model_options"]["seepage_mode_reservoirs"] = list(
                self.seepage_at_start
            )
        if self.opts.method in ("sddp", "cascade"):
            options["sddp_options"] = {"max_iterations": self.opts.max_iterations}
        return options


_MONTH_NAMES = (
    "january",
    "february",
    "march",
    "april",
    "may",
    "june",
    "july",
    "august",
    "september",
    "october",
    "november",
    "december",
)


#: Downward jump [m3/s] at a breakpoint that counts as a discontinuity.
_JUMP_TOL = 1e-3


def _seepage_at(segments: list[dict[str, float]], vol: float) -> float:
    """q(V) of the segment active at *vol* (largest breakpoint <= vol)."""
    seg = segments[0]
    for cand in segments:
        if cand["volume"] <= vol:
            seg = cand
    return seg["constant"] + seg["slope"] * vol


def clean_seepage(
    segments: list[dict[str, float]], vmin: float
) -> tuple[list[dict[str, float]], list[str], bool]:
    """Clean an OSE2000 ``Vol2Fil`` curve.

    Returns ``(segments, notes, needs_segment_at_start)``:

    * a segment whose value at its breakpoint is below the previous
      segment's line (a downward jump) is dropped with every later one, so
      the previous segment is extended;
    * a curve that is positive at an empty reservoir gets, below the
      operating minimum volume ``vmin`` [hm3], the secant through the
      origin ``q = q(vmin) / vmin * V``; the curve above ``vmin`` is kept.
      The result is not convex, so the case needs ``seepage_mode =
      segment_at_start`` (third item ``True``).
    """
    segs = sorted((dict(seg) for seg in segments), key=lambda g: g["volume"])
    notes: list[str] = []
    keep = [segs[0]]
    for seg in segs[1:]:
        prev, vol = keep[-1], seg["volume"]
        jump = (seg["constant"] + seg["slope"] * vol) - (
            prev["constant"] + prev["slope"] * vol
        )
        if jump < -_JUMP_TOL:
            notes.append(
                f"drops by {-jump:.4g} m3/s at {vol:.6g} hm3: that segment and "
                "the later ones are dropped, the previous one is extended"
            )
            break
        keep.append(seg)
    first = keep[0]
    if first["volume"] > 0 or first["constant"] <= _JUMP_TOL or vmin <= 0:
        return keep, notes, False
    q_min = _seepage_at(keep, vmin)
    active = max((g for g in keep if g["volume"] <= vmin), key=lambda g: g["volume"])
    head = {"volume": 0.0, "slope": q_min / vmin, "constant": 0.0}
    rest = [g for g in keep if g["volume"] > vmin]
    notes.append(
        f"is {first['constant']:.4g} m3/s at zero volume: below the minimum "
        f"volume {vmin:.6g} hm3 it is the secant through the origin "
        f"(q({vmin:.6g}) = {q_min:.4g} m3/s)"
    )
    return [head, {**active, "volume": vmin}, *rest], notes, True


def _to_mw(value: float, kind: str, pf: float, stage: Stage) -> float:
    """Power of a run-of-river value: GWh/month -> MW, else value x TurRen."""
    if kind == "datene":
        return value * 1000.0 / stage.hours
    return value * pf


def _month_value(row: Mapping[str, str], stage: Stage) -> float | None:
    for pattern in ("{m}", "mes{m}"):
        col = pattern.format(m=MONTHS[stage.hm])
        if col in row:
            return num(row.get(col))
    col = str(stage.hm + 1)
    return num(row.get(col)) if col in row else None


def build_case(db: OseDatabase, opts: BuildOptions | None = None) -> CaseBuild:
    """Convert the loaded case."""
    opts = opts or BuildOptions()
    bld = _Builder(db, opts)
    bld.build_buses()
    bld.build_lines()
    if bld.unrated_lines:
        bld.warn(
            f"{len(bld.unrated_lines)} line(s) without an enforced limit have "
            "no rating (LinPotMax): unlimited and without losses "
            "(--default-line-rating MW gives them one): " + ", ".join(bld.unrated_lines)
        )
    bld.build_demand()
    bld.build_thermal()
    bld.build_ror()
    bld.build_bess()
    bld.build_hydro()
    for missing in db.catalog.missing:
        bld.warn(f"case file not in the database: {missing}")
    for key in db.catalog.assembled:
        bld.warn(
            f"table {key!r}: assembled from the full Ope network "
            "(Dat/{SIC,SING,SIX}); OSE2000 optimised on its reduced network"
        )
    for key, name in db.catalog.duplicates:
        bld.warn(f"{key}: {name!r} is in more than one subsystem; the first is kept")
    system: dict[str, Any] = {"name": opts.name, "version": "ose2gtopt"}
    for array, items in bld.arrays.items():
        if items:
            system[array] = items
    planning = {
        "options": bld.options(),
        "simulation": bld.simulation(),
        "system": system,
    }
    summary = {k: len(v) for k, v in bld.arrays.items()}
    summary["stages"] = len(db.stages)
    summary["scenarios"] = len(bld.sims)
    for kind, count in bld.line_caps.items():
        summary[f"lines_{kind}"] = count
    for kind, count in sorted(bld.planned.items()):
        summary[f"planned_{kind}"] = count
    if bld.planned:
        kept = {k: v for k, v in bld.planned.items() if not k.endswith("_dropped")}
        gone = {k: v for k, v in bld.planned.items() if k.endswith("_dropped")}
        if kept:
            bld.warn(
                "planned elements (FOpe = F with an entry date) converted with "
                "commissioning schedules: "
                + ", ".join(f"{v} {k}" for k, v in sorted(kept.items()))
            )
        if gone:
            bld.warn(
                "planned elements left out (--drop-planned): "
                + ", ".join(
                    f"{v} {k.removesuffix('_dropped')}" for k, v in sorted(gone.items())
                )
            )
    if db.catalog.assembled:
        summary["tables_assembled"] = len(db.catalog.assembled)
        summary["duplicate_elements"] = len(db.catalog.duplicates)
    return CaseBuild(
        planning=planning, schedules=bld.sched, issues=bld.issues, summary=summary
    )
