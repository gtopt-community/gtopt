# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--base pcp``: the PCP network and fleet for every phase.

With ``--base plp`` (default) the daily case is the PLP base with the PCP
week overlaid on phase 0 (:mod:`gtopt_daily.pcp_overlay`).  With
``--base pcp`` the electrical system of every phase is the PCP one
(``plexos2gtopt`` output, the corrected network), while the PLP base keeps
supplying the calendar, the scenarios / apertures, the hydro model and the
boundary FCF.  One element set, one network, both resolutions.

Element sets (every rule is reported in ``daily_build_report.json``,
section ``pcp_base``):

=====================  ======================================================
element                source
=====================  ======================================================
bus, line              PCP.  PLP-only lines (and their buses) commissioned
                       after the PCP week (inactive / zero rating in every
                       phase-0 stage, in service later) are added; other
                       PLP-only lines are listed, not added (vintage or
                       naming differences of the two networks).
generator              PCP.  Hydro units: a PCP generator whose plant
                       (``plexos_hydro_map.csv``, else the name without a
                       ``_U<n>`` suffix) is a PLP turbine generator.
                       ``--hydro-units units`` (default): the PCP units stay
                       (commitments, reserves, inertia, contingencies and
                       constraints untouched) and the PLP turbine is split
                       into one turbine per unit on the same junctions
                       (``capacity`` x share; a turbine on a waterway gets
                       one parallel waterway per unit, ``fmin`` / ``fmax``
                       x share), share = unit / plant PCP ``pmax``; the PLP
                       generator is replaced by the units and its later-phase
                       ``pmax`` / ``gcost`` are split by the same share.
                       ``--hydro-units absorb``: the units are absorbed into
                       the PLP generator (moved to the units' PCP bus,
                       phase-0 ``pmax`` = sum of the units); their
                       commitments and the constraints that need them are
                       dropped (reported).  PLP-only generators commissioned
                       after the week are added.
demand                 PCP.  Phase 0: the PCP hourly load.  Later blocks:
                       the PLP demand of the PLP bus mapped to the demand's
                       PCP bus, split among the PCP demands of that bus by
                       their phase-0 energy; PLP demand on unmapped buses is
                       spread over every PCP demand pro rata (reported).
battery                PCP, plus PLP-only batteries commissioned later.
commitment, reserves,  PCP, phase 0 only (commitments are enforced only on
inertia, fuels,        the chronological stages; reserve requirements and
emissions, decision    every PCP user constraint get ``active_stages`` /
variables, plants,     ``for(stage in 1..N0)``).  Hydro-unit references are
user constraints       rewritten to the absorbed PLP generator; a constraint
                       or commitment that needs a hydro unit's commitment is
                       dropped (reported).
hydro (junction,       PLP base (validated network, inflow scenarios,
waterway, flow,        agreements); PLP user constraints are kept when every
reservoir, turbine,    element they name survives.
rights, seepage, ...)
=====================  ======================================================

Schedules of PCP elements: phase-0 blocks take the PCP hourly value.  A
later block takes, in order: the mapped PLP element's resampled value
(generator ``pmax`` / ``gcost`` / ``pmin``, battery ``pmax_*`` from the
PLP's own service date on, see :func:`later_battery_power`), else the
PCP hour-of-day mean profile averaged over the block's hours.  PCP scalars
stay scalars unless a PLP schedule exists.
"""

from __future__ import annotations

import copy
import csv
import re
import shutil
from collections.abc import Callable, Iterable, Mapping, Sequence
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd
import pyarrow as pa
import pyarrow.parquet as pq

from gtopt_shared.committed_csv import open_csv_text, resolve_csv_path
from gtopt_shared.dataframe import int32_table

from gtopt_daily.calendar import Layout
from gtopt_daily.fuels import (
    add_gas_tanks,
    find_gas_tanks,
    later_fuel_costs,
    stage_offtake,
    tank_elements,
)
from gtopt_daily.names import NameMap, match_names, norm_key
from gtopt_daily.pcp_overlay import (
    COMMITMENT_LATER_VALUE,
    _first_value,
    map_reservoir_eini,
)
from gtopt_daily.pcp_week import PAMPL_STMT_RX, RHS_CLAUSE_RX

BASE_MODES = ("plp", "pcp")
#: integer (status) schedule fields
INT_FIELDS = {"in_service", "active"}
#: ``--hydro-units``: keep the PCP hydro units (split the PLP turbines) or
#: absorb them into the PLP turbine generator.
HYDRO_UNIT_MODES = ("units", "absorb")

#: PCP system arrays that the PLP hydro model replaces.
HYDRO_ARRAYS = (
    "junction_array",
    "waterway_array",
    "flow_array",
    "reservoir_array",
    "turbine_array",
    "flow_right_array",
    "volume_right_array",
    "reservoir_seepage_array",
    "reservoir_discharge_limit_array",
    "reservoir_production_factor_array",
    "pump_array",
)

#: PCP electrical arrays taken as they are (after renumbering / rewiring).
PCP_ARRAYS = (
    "bus_array",
    "line_array",
    "generator_array",
    "demand_array",
    "battery_array",
    "commitment_array",
    "reserve_zone_array",
    "reserve_provision_array",
    "inertia_zone_array",
    "inertia_provision_array",
    "fuel_array",
    "fuel_group_array",
    "emission_array",
    "emission_zone_array",
    "emission_source_array",
    "decision_variable_array",
    "plant_array",
    "user_constraint_array",
    "contingency_array",
    "flowgate_array",
    "line_commitment_array",
)

#: gtopt class (= schedule directory) of each array.
CLASS_OF = {
    "bus_array": "Bus",
    "line_array": "Line",
    "generator_array": "Generator",
    "demand_array": "Demand",
    "battery_array": "Battery",
    "commitment_array": "Commitment",
    "reserve_zone_array": "ReserveZone",
    "reserve_provision_array": "ReserveProvision",
    "inertia_zone_array": "InertiaZone",
    "inertia_provision_array": "InertiaProvision",
    "fuel_array": "Fuel",
    "fuel_group_array": "FuelGroup",
    "emission_array": "Emission",
    "emission_zone_array": "EmissionZone",
    "emission_source_array": "EmissionSource",
    "decision_variable_array": "DecisionVariable",
    "plant_array": "Plant",
    "user_constraint_array": "UserConstraint",
    "contingency_array": "Contingency",
    "flowgate_array": "Flowgate",
    "line_commitment_array": "LineCommitment",
}

#: model_options keys of the electrical model taken from the PCP case.
PCP_MODEL_KEYS = (
    "use_single_bus",
    "use_kirchhoff",
    "demand_fail_cost",
    "reserve_fail_cost",
    "loss_thermal_cost",
    "line_losses_mode",
    "line_losses_pwl",
    "line_losses_secant_nodes",
    "kirchhoff_mode",
    "contingency_mode",
    "contingency_rating",
)

_UNIT_RX = re.compile(r"^(?P<plant>.+?)_U\d+$")
_GEN_REF_RX = re.compile(r"""generator\((["'])(?P<name>[^"']+)\1\)""")
_UC_REF_RX = re.compile(r"""commitment\((["'])(?P<name>[^"']+)\1\)""")


@dataclass
class PcpBaseReport:
    """What ``--base pcp`` did."""

    notes: list[str] = field(default_factory=list)
    counts: dict[str, int] = field(default_factory=dict)
    lists: dict[str, Any] = field(default_factory=dict)
    maps: dict[str, NameMap] = field(default_factory=dict)

    def to_json(self) -> dict[str, Any]:
        """JSON-able form."""
        return {
            "notes": self.notes,
            "counts": self.counts,
            "name_maps": {k: v.summary() for k, v in self.maps.items()},
            **self.lists,
        }


# ── hydro unit -> plant map ──────────────────────────────────────────────


def load_hydro_map(path: Path | None) -> dict[str, str]:
    """``{PCP generator: plant}`` from a ``plexos_hydro_map.csv`` (or empty)."""
    if path is None or not resolve_csv_path(path).exists():
        return {}
    out: dict[str, str] = {}
    with open_csv_text(path) as fh:
        for row in csv.DictReader(fh):
            if (row.get("plexos_class") or "generator") != "generator":
                continue
            obj, plant = row.get("plexos_object"), row.get("plant")
            if obj and plant:
                out[obj] = plant
    return out


def default_hydro_map_path() -> Path | None:
    """The packaged ``plexos_hydro_map.csv`` when this checkout has one."""
    try:
        import gtopt_shared  # pylint: disable=import-outside-toplevel
    except ImportError:  # pragma: no branch - gtopt_shared is a dependency
        return None
    p = (
        Path(gtopt_shared.__file__).parent
        / "data"
        / "hydro_network"
        / "plexos_hydro_map.csv"
    )
    return p if resolve_csv_path(p).exists() else None


def plant_of(name: str, hydro_map: Mapping[str, str]) -> str:
    """Plant of a PCP generator: the map, else the name without ``_U<n>``."""
    if name in hydro_map:
        return hydro_map[name]
    m = _UNIT_RX.match(name)
    return m.group("plant") if m else name


# ── schedules ────────────────────────────────────────────────────────────


def hourly(value: Any, n_hours: int) -> np.ndarray | None:
    """A PCP inline value as *n_hours* hourly values; ``None`` if not inline."""
    if value is None or isinstance(value, (bool, str)):
        return None
    if isinstance(value, (int, float)):
        return np.full(n_hours, float(value))
    if isinstance(value, list):
        flat: list[Any] = []
        for item in value:
            if isinstance(item, list):
                flat.extend(item)
            else:
                flat.append(item)
        if len(flat) != n_hours:
            return None
        try:
            return np.array(flat, dtype=float)
        except (TypeError, ValueError):
            return None
    return None


def is_schedule(value: Any, n_hours: int) -> bool:
    """True for an inline hourly PCP schedule (a list of *n_hours* numbers)."""
    return isinstance(value, list) and hourly(value, n_hours) is not None


def _is_short_schedule(value: Any, n_hours: int) -> bool:
    """A numeric ``[stage][block]`` list that is not *n_hours* long."""
    if not (isinstance(value, list) and value and isinstance(value[0], list)):
        return False
    flat = [x for row in value if isinstance(row, list) for x in row]
    if not flat or not all(
        isinstance(x, (int, float)) and not isinstance(x, bool) for x in flat
    ):
        return False
    return len(flat) != n_hours


@dataclass
class Grid:
    """The new (stage, block) keys and their hours relative to day D."""

    stage: np.ndarray  # 1-based stage uid per new block
    block: np.ndarray  # 1-based block uid per new block
    #: per new block: hour offsets from D 00:00 (phase 0 = 0..n0-1)
    hours: list[np.ndarray]
    n0: int
    n_stages: int
    #: stages of phase 0 (``n0 // 24`` with one stage per day, 1 with
    #: ``--phase0-stages week``)
    n0_stages: int = -1

    def __post_init__(self) -> None:
        if self.n0_stages < 0:
            self.n0_stages = self.n0 // 24

    @property
    def n_blocks(self) -> int:
        """Number of new blocks."""
        return len(self.block)

    @property
    def phase0(self) -> np.ndarray:
        """Mask of the phase-0 blocks."""
        return self.stage <= self.n0_stages


def make_grid(layout: Layout, n0: int) -> Grid:
    """The new block grid of *layout* (phase 0 = the first *n0* hours)."""
    h0 = int(layout.stages[0].blocks[0][0])
    st, bl, hrs = [], [], []
    b = 0
    for s_idx, s in enumerate(layout.stages):
        for blk in s.blocks:
            b += 1
            st.append(s_idx + 1)
            bl.append(b)
            hrs.append(np.asarray(blk, dtype=np.int64) - h0)
    return Grid(
        stage=np.asarray(st, dtype=np.int64),
        block=np.asarray(bl, dtype=np.int64),
        hours=hrs,
        n0=n0,
        n_stages=len(layout.stages),
        n0_stages=layout.phases[0][1] if layout.stages else 0,
    )


def extend(v0: np.ndarray, grid: Grid, later: np.ndarray | None = None) -> np.ndarray:
    """Values on every new block from the PCP week *v0* (+ a later source).

    Phase-0 blocks are hourly: the PCP value of that hour.  Later blocks
    take *later* where it is finite, else the PCP hour-of-day mean profile
    averaged over the block's hours.
    """
    n0 = len(v0)
    days = max(1, n0 // 24)
    profile = v0[: days * 24].reshape(days, 24).mean(axis=0)
    out = np.empty(grid.n_blocks)
    for j, hrs in enumerate(grid.hours):
        if hrs.size and hrs.max() < n0 and hrs.min() >= 0:
            out[j] = float(v0[hrs].mean())
        else:
            out[j] = float(profile[hrs % 24].mean()) if hrs.size else np.nan
    if later is not None:
        late = ~grid.phase0 & np.isfinite(later)
        out[late] = later[late]
    return out


def _write_long(path: Path, frames: Sequence[pd.DataFrame]) -> None:
    df = pd.concat(frames, ignore_index=True)
    idx = [c for c in ("scenario", "stage", "block", "uid") if c in df.columns]
    df = df.sort_values(idx, kind="stable").reset_index(drop=True)
    path.parent.mkdir(parents=True, exist_ok=True)
    pq.write_table(
        int32_table(pa.Table.from_pandas(df, preserve_index=False)),
        path,
        compression="zstd",
    )


def _rows(uid: int, grid: Grid, vals: np.ndarray) -> pd.DataFrame:
    return pd.DataFrame(
        {"stage": grid.stage, "block": grid.block, "uid": uid, "value": vals}
    )


def read_block_values(path: Path, grid: Grid) -> dict[int, np.ndarray]:
    """``{uid: values per new block}`` of a resampled base file.

    Stage-indexed files are broadcast to the stage's blocks; scenario
    columns are averaged with equal weight (PCP elements are deterministic
    schedules; scenario-dependent PLP data stays on the PLP hydro elements).
    """
    if not path.exists():
        return {}
    df = pq.read_table(path).to_pandas()
    if "scenario" in df.columns:
        keys = [c for c in df.columns if c not in ("scenario", "value")]
        df = df.groupby(keys, as_index=False)["value"].mean()
    out: dict[int, np.ndarray] = {}
    if "block" in df.columns:
        pos = {int(b): i for i, b in enumerate(grid.block)}
        for uid, sub in df.groupby("uid"):
            arr = np.full(grid.n_blocks, np.nan)
            idx = sub["block"].map(pos)
            ok = idx.notna()
            arr[idx[ok].astype(int).to_numpy()] = sub.loc[ok, "value"].to_numpy(float)
            out[int(uid)] = arr
    elif "stage" in df.columns:
        for uid, sub in df.groupby("uid"):
            by_stage = dict(zip(sub["stage"].astype(int), sub["value"], strict=True))
            out[int(uid)] = np.array(
                [by_stage.get(int(s), np.nan) for s in grid.stage], dtype=float
            )
    return out


# ── reference helpers ────────────────────────────────────────────────────


def _by_uid(arr: Sequence[Mapping[str, Any]]) -> dict[int, Mapping[str, Any]]:
    return {int(e["uid"]): e for e in arr}


def _ref_name(value: Any, by_uid: Mapping[int, Mapping[str, Any]]) -> str | None:
    """Name of a uid-or-name reference."""
    if isinstance(value, bool) or value is None:
        return None
    if isinstance(value, (int, np.integer)):
        e = by_uid.get(int(value))
        return str(e["name"]) if e is not None else None
    if isinstance(value, str) and value.startswith("uid:"):
        e = by_uid.get(int(value[4:]))
        return str(e["name"]) if e is not None else None
    return str(value)


def _uc_names(expr: str) -> set[tuple[str, str]]:
    """``(class, name)`` pairs an expression names (quoted element refs)."""
    rx = re.compile(r"""(?P<cls>[a-z_]+)\((["'])(?P<name>[^"']+)\2\)""")
    return {(m.group("cls"), m.group("name")) for m in rx.finditer(expr)}


HydroResolver = Callable[[str, str, str], str | None]

_HYDRO_REF_RX = re.compile(
    r"""(?P<cls>waterway|reservoir|junction|turbine|flow)\((["'])(?P<name>[^"']+)\2\)"""
    r"""\.(?P<attr>\w+)"""
)


def load_hydro_elements(path: Path | None) -> dict[tuple[str, str], dict[str, str]]:
    """``{(class, PCP object): row}`` of the non-generator rows of the map."""
    if path is None or not resolve_csv_path(path).exists():
        return {}
    out: dict[tuple[str, str], dict[str, str]] = {}
    with open_csv_text(path) as fh:
        for row in csv.DictReader(fh):
            cls = row.get("plexos_class") or ""
            if cls and cls != "generator" and row.get("plexos_object"):
                out[(cls, row["plexos_object"])] = dict(row)
    return out


def make_hydro_resolver(
    elements: Mapping[tuple[str, str], Mapping[str, str]],
    plp_system: Mapping[str, Any],
) -> HydroResolver:
    """Resolve a PCP hydro reference ``cls("name").attr`` on the PLP model.

    Rules (``plexos_hydro_map.csv``): an element the PLP model has under
    the same name stays; a PCP waterway with ``travel_key`` ``waterway:X``
    becomes ``waterway("X").flow``; a spill (``role = spill``) with no PLP
    waterway becomes the drain of the plant's PLP junction
    (``junction("P").drain``) when that junction drains; a PCP storage /
    junction becomes the PLP reservoir / junction of its plant.  Returns
    None when no PLP element carries the quantity.
    """
    have = {
        cls: {str(e["name"]) for e in plp_system.get(f"{cls}_array", [])}
        for cls in ("waterway", "reservoir", "junction", "turbine", "flow")
    }
    drains = {
        str(j["name"]) for j in plp_system.get("junction_array", []) if j.get("drain")
    }

    def _resolve(cls: str, name: str, attr: str) -> str | None:
        if name in have.get(cls, set()):
            return f'{cls}("{name}").{attr}'
        pcls = "storage" if cls == "reservoir" else cls
        row = elements.get((pcls, name))
        if row is None:
            return None
        plant = row.get("plant") or ""
        kcls, _, kname = (row.get("travel_key") or "").partition(":")
        if cls == "waterway" and attr == "flow":
            if kcls == "waterway" and kname in have["waterway"]:
                return f'waterway("{kname}").flow'
            if row.get("role") == "spill":
                target = kname if kcls == "spill" else plant
                if target in drains:
                    return f'junction("{target}").drain'
            return None
        if cls == "reservoir" and plant in have["reservoir"]:
            return f'reservoir("{plant}").{attr}'
        if cls == "junction" and plant in have["junction"]:
            return f'junction("{plant}").{attr}'
        return None

    return _resolve


def rewrite_hydro_refs(
    expr: str, resolve: HydroResolver | None, unresolved: list[str] | None = None
) -> str | None:
    """Re-express the PCP hydro references on the PLP model (None: cannot)."""
    if resolve is None:
        return expr
    bad: list[str] = []

    def _one(m: re.Match[str]) -> str:
        new = resolve(m.group("cls"), m.group("name"), m.group("attr"))
        if new is None:
            bad.append(m.group(0))
            return m.group(0)
        return new

    out = _HYDRO_REF_RX.sub(_one, expr)
    if bad:
        if unresolved is not None:
            unresolved += bad
        return None
    return out


def rewrite_hydro_units(
    expr: str,
    absorbed: Mapping[str, str],
    dropped_ucs: set[str],
    resolve: HydroResolver | None = None,
    unresolved: list[str] | None = None,
) -> str | None:
    """Unit generator refs -> plant, PCP hydro refs -> PLP ones.

    ``None`` when it needs a dropped UC or a hydro quantity the PLP model
    does not carry.
    """
    for m in _UC_REF_RX.finditer(expr):
        if m.group("name") in dropped_ucs:
            return None
    hexpr = rewrite_hydro_refs(expr, resolve, unresolved)
    if hexpr is None:
        return None
    return _GEN_REF_RX.sub(
        lambda m: (
            f'generator("{absorbed[m.group("name")]}")'
            if m.group("name") in absorbed
            else m.group(0)
        ),
        hexpr,
    )


# ── PAMPL files ──────────────────────────────────────────────────────────

_STATUS_TERM = (
    r"\+?\s*(?:(?P<c>\d[0-9.eE+-]*)\s*\*\s*)?"
    r"commitment\(([\"'])(?P<uc>[^\"']+)\2\)\.status"
)
_STATUS_TERM_RX = re.compile(_STATUS_TERM)
_STATUS_ROW_RX = re.compile(
    r"\s*(?P<lhs>(?:\+?\s*(?:\d[0-9.eE+-]*\s*\*\s*)?"
    r"commitment\([\"'][^\"']+[\"']\)\.status\s*)+)"
    r"(?P<tail><=\s*\d[0-9.eE+-]*\s*(?:,\s*for\s*\(.*\)\s*)?)",
    re.S,
)


def project_status_row(
    body: str, peak_of: Mapping[str, tuple[str, float]]
) -> str | None:
    """LP image of a pure status row ``sum c_i * u_i <= n`` (no commitment).

    ``P_i <= Pmax_i * u_i`` gives ``sum c_i * P_i / Pmax_i <= n``: the
    tightest row on the dispatch alone, so the alternative configurations of
    one combined cycle still share the plant in a case without commitments.
    ``peak_of`` maps a commitment to its generator and week peak ``Pmax``;
    units with no capacity in the week drop out.  ``None`` when *body* is
    another kind of row.
    """
    m = _STATUS_ROW_RX.fullmatch(body)
    if m is None:
        return None
    terms: list[str] = []
    for t in _STATUS_TERM_RX.finditer(m.group("lhs")):
        if t.group("uc") not in peak_of:
            return None
        gen, peak = peak_of[t.group("uc")]
        if peak <= 0.0:
            continue
        coef = float(t.group("c") or 1.0) / peak
        terms.append(f'{coef:.12g} * generator("{gen}").generation')
    if not terms:
        return None
    return "\n  " + " + ".join(terms) + " " + m.group("tail").strip()


_PENALTY_CLAUSE_RX = re.compile(r"\bpenalty\s+([0-9.eE+\-]+)")

_NUM = r"\d+(?:\.\d*)?(?:[eE][-+]?\d+)?"
_VOLUME_TERM_RX = re.compile(
    r"(?P<sign>[-+]?)\s*(?:(?P<coef>" + _NUM + r")\s*\*\s*)?"
    r"(?P<ref>reservoir\((?P<q>[\"'])(?P<name>[^\"']+)(?P=q)\)\."
    r"(?P<attr>volume|energy))\b"
)
_SCALAR_RHS_RX = re.compile(r"(?P<op>>=|<=|=)\s*(?P<val>[-+]?" + _NUM + r")")

#: ``{PCP reservoir: (a, b)}`` with ``V_pcp = a * V_plp + b`` (PCP volume
#: frame and unit in terms of the PLP reservoir that carries it).
VolumeMap = Mapping[str, tuple[float, float]]


def rescale_volume_terms(body: str, vmap: VolumeMap | None) -> tuple[str, float]:
    """Put PCP reservoir volume terms in the PLP reservoir's unit and frame.

    ``c * reservoir("X").volume`` (PCP m3/s-day, PLEXOS total volume)
    becomes ``c*a * reservoir("X").volume`` and the constant ``c*b`` moves
    to the right-hand side: the returned shift is subtracted from the rhs.
    """
    if not vmap:
        return body, 0.0
    shift = 0.0

    def _one(m: re.Match[str]) -> str:
        nonlocal shift
        t = vmap.get(m.group("name"))
        if t is None:
            return m.group(0)
        a, b = t
        c = float(m.group("coef")) if m.group("coef") else 1.0
        sign = -1.0 if m.group("sign") == "-" else 1.0
        shift += sign * c * b
        lead = f"{m.group('sign')} " if m.group("sign") else ""
        return f"{lead}{c * a:.12g} * {m.group('ref')}"

    return _VOLUME_TERM_RX.sub(_one, body), shift


def _shift_rhs(head: str, body: str, shift: float) -> tuple[str, str]:
    """Subtract *shift* from the rhs (hourly clause or scalar after the op)."""
    if shift == 0.0:
        return head, body
    rhs_m = RHS_CLAUSE_RX.search(head)
    if rhs_m is not None:
        vals = [float(x) for x in re.split(r"[,\s]+", rhs_m.group(1).strip()) if x]
        new = ", ".join(f"{v - shift:.12g}" for v in vals)
        return head[: rhs_m.start(1)] + new + head[rhs_m.end(1) :], body
    hits = list(_SCALAR_RHS_RX.finditer(body))
    if not hits:
        return head, body
    m = hits[-1]
    new = f"{m.group('op')} {float(m.group('val')) - shift:.12g}"
    return head, body[: m.start()] + new + body[m.end() :]


def volume_map(
    pcp_system: Mapping[str, Any],
    plp_system: Mapping[str, Any],
    resolve: HydroResolver | None,
) -> dict[str, dict[str, Any]]:
    """``V_pcp = a * V_plp + b`` for every PCP reservoir the PLP model carries.

    ``a`` is the unit ratio (PCP m3/s-day -> PLP hm3 through each side's
    ``flow_conversion_rate``); ``b`` is the PCP total volume at the floor
    of its operating band when the PLP reservoir holds only the useful band
    (frame detection of :func:`map_reservoir_eini`), else 0.  A constraint
    written relative to the PCP band floor (the CFRS rows) is then exact;
    an absolute total-volume row on a useful-band reservoir carries the
    PLEXOS band floor as its offset (reported in ``frame``).
    """
    plp_res = {str(r["name"]): r for r in plp_system.get("reservoir_array", [])}
    out: dict[str, dict[str, Any]] = {}
    for r in pcp_system.get("reservoir_array", []):
        name = str(r["name"])
        tgt = resolve("reservoir", name, "volume") if resolve else None
        if tgt is None and name in plp_res:
            tgt = f'reservoir("{name}").volume'
        m = re.match(r'reservoir\("([^"]+)"\)', tgt or "")
        base = plp_res.get(m.group(1)) if m else None
        if base is None:
            continue
        # A cyclic pond has no initial volume; the frame does not need it.
        floor = _first_value(r.get("emin")) or 0.0
        entry = map_reservoir_eini({"eini": floor, **r}, base, frame="plexos-band")
        p_fcr = float(r.get("flow_conversion_rate") or 0.0036)
        b_fcr = float(base.get("flow_conversion_rate") or 0.0036)
        conv = b_fcr / p_fcr
        b = 0.0
        if entry.get("frame") == "useful":
            b = float(entry.get("offset_total", 0.0)) / conv
        out[name] = {
            "plp_reservoir": str(base["name"]),
            "a": 1.0 / conv,
            "b": b,
            "frame": entry.get("frame"),
        }
    return out


def rewrite_pampl(
    text: str,
    absorbed: Mapping[str, str],
    dropped_ucs: set[str],
    n_phase0_stages: int,
    resolve: HydroResolver | None = None,
    unresolved: list[str] | None = None,
    moved: list[dict[str, Any]] | None = None,
    vmap: VolumeMap | None = None,
    n_hours: int | None = None,
) -> tuple[str, list[str]]:
    """Scope every constraint to phase 0 and rewire hydro units.

    Returns the new text and the names of the constraints made inactive
    because they need a dropped (hydro-unit) commitment or an unresolved
    hydro reference.  With *moved*, an active constraint with an hourly
    ``rhs [...]`` clause (one value per PCP-week hour) is taken out of the
    file and appended to *moved* as a JSON user constraint (the PAMPL
    ``rhs`` clause is a single-stage schedule, the daily case has one
    stage per day; the JSON ``rhs`` becomes a per-block schedule file).
    *n_hours* = hours of phase 0 (default ``24 * n_phase0_stages``, one
    stage per day).
    """
    disabled: list[str] = []
    if n_hours is None:
        n_hours = 24 * n_phase0_stages

    def _one(m: re.Match[str]) -> str:
        head, body = m.group("head"), m.group("body")
        body, shift = rescale_volume_terms(body, vmap)
        head, body = _shift_rhs(head, body, shift)
        new = rewrite_hydro_units(body, absorbed, dropped_ucs, resolve, unresolved)
        if new is None:
            if not head.startswith("inactive"):
                disabled.append(m.group("name"))
                head = "inactive " + head
            new = body
        rhs_m = RHS_CLAUSE_RX.search(head)
        if (
            moved is not None
            and rhs_m is not None
            and not head.startswith("inactive")
            and "for(" not in new
        ):
            vals = [float(x) for x in re.split(r"[,\s]+", rhs_m.group(1).strip()) if x]
            pen = _PENALTY_CLAUSE_RX.search(head)
            if len(vals) == n_hours and "scope" not in head:
                uc: dict[str, Any] = {
                    "name": m.group("name"),
                    "expression": " ".join(new.split()),
                    "rhs": [vals],
                    "description": "PCP PAMPL constraint with an hourly rhs "
                    "(moved to JSON: per-block rhs schedule)",
                }
                if pen is not None:
                    uc["penalty"] = float(pen.group(1))
                moved.append(uc)
                return f"# constraint {m.group('name')}: moved to user_constraint_array"
        if "for(" not in new:
            new = f"{new.rstrip()}, for(stage in 1..{n_phase0_stages})"
        return f"{head}{new};"

    return PAMPL_STMT_RX.sub(_one, text), disabled


# ── the swap ─────────────────────────────────────────────────────────────


def _active_in(values: np.ndarray | None, scalar: Any, mask: np.ndarray) -> bool:
    if values is not None:
        sel = values[mask]
        sel = sel[np.isfinite(sel)]
        return bool(sel.size and (np.abs(sel) > 0).any())
    if isinstance(scalar, (int, float)) and not isinstance(scalar, bool):
        return abs(float(scalar)) > 0
    return True


def _commissioned_later(
    uid: int,
    elem: Mapping[str, Any],
    fields: Sequence[tuple[str, dict[int, np.ndarray]]],
    grid: Grid,
) -> bool:
    """Out of service in every phase-0 block, in service in a later one."""
    p0 = grid.phase0
    late = ~p0
    in0 = all(_active_in(src.get(uid), elem.get(f), p0) for f, src in fields)
    in_late = all(_active_in(src.get(uid), elem.get(f), late) for f, src in fields)
    return (not in0) and in_late


def _renumber(arr: list[dict[str, Any]], start: int) -> int:
    nxt = start
    for e in arr:
        e["uid"] = nxt
        nxt += 1
    return nxt


@dataclass
class PcpBaseInputs:
    """Everything :func:`apply_pcp_base` needs."""

    pcp: dict[str, Any]
    pcp_dir: Path
    system: dict[str, Any]
    out_dir: Path
    grid: Grid
    aliases: Mapping[str, Mapping[str, str]]
    hydro_map: Mapping[str, str]
    #: non-generator rows of ``plexos_hydro_map.csv`` (hydro references)
    hydro_elements: Mapping[tuple[str, str], Mapping[str, str]] = field(
        default_factory=dict
    )
    #: ``units`` (keep the PCP hydro units, split the PLP turbines) or
    #: ``absorb`` (merge the units into the PLP turbine generator)
    hydro_units: str = "units"
    #: scenarios of the daily case (gas tank inflows are written per scenario)
    n_scenarios: int = 1
    #: False (``--no-commitments``): pure LP, no unit commitment at all
    commitments: bool = True
    #: ``(class, field)`` whose phase-0 blocks take the PLP value where the
    #: PLP has one (``--phase0-demand plp``, ``--phase0-pmax plp``)
    phase0_plp: frozenset[tuple[str, str]] = frozenset()


def later_battery_power(
    sysp: Mapping[str, Any],
    base: Mapping[str, Any],
    bat_map: NameMap,
    plp: Mapping[str, Mapping[int, np.ndarray]],
    report: PcpBaseReport,
) -> dict[tuple[str, str, str], np.ndarray]:
    """Power of the PCP batteries after the week, from the PLP.

    The PCP week says nothing about later months: a battery under tests is
    at 0 MW or at part of its power there.  Once the PLP has the battery in
    service its power is used, charge and discharge.  Before that date the
    week's own power stays (NaN here, see :func:`extend`): the PLP dates of
    batteries that already run in the week are late, and its 0 would switch
    them off.  A PLP row with MW and MWh swapped (its MW are the PCP MWh and
    its MWh are the PCP MW) is not used.
    """
    plp_by_name = {b["name"]: b for b in base.get("battery_array", [])}
    out: dict[tuple[str, str, str], np.ndarray] = {}
    raised: dict[str, dict[str, float]] = {}
    swapped: list[str] = []
    no_later: list[str] = []
    for b in sysp.get("battery_array", []):
        name = str(b["name"])
        week = _peak(b.get("pmax_discharge"))
        tgt = bat_map.get(name)
        src = plp_by_name[tgt] if tgt is not None else {}
        uid = int(src.get("uid", -1))
        dis = plp["dis"].get(uid)
        if dis is None:
            dis = np.array([_peak(src.get("pmax_discharge"))])
        power = float(np.nanmax(dis)) if np.isfinite(dis).any() else 0.0
        if power <= 0:
            if week <= 0:
                no_later.append(name)
            continue
        mw_is_mwh = _same(power, _peak(b.get("emax")))
        if mw_is_mwh and _same(_peak(src.get("emax")), week) and not _same(power, week):
            swapped.append(name)
            continue
        on = dis > 0
        chg = plp["chg"].get(uid)
        if chg is None:
            chg = np.array([_peak(src.get("pmax_charge"))])
        n = max(dis.size, chg.size, *(v.size for v in plp["dis"].values()), 1)
        out["Battery", name, "pmax_discharge"] = np.broadcast_to(
            np.where(on, dis, np.nan), (n,)
        )
        out["Battery", name, "pmax_charge"] = np.broadcast_to(
            np.where(on & (chg > 0), chg, np.nan), (n,)
        )
        if power > week * 1.01:
            raised[name] = {"week_mw": week, "later_mw": power}
    report.lists["battery_power_raised_after_week"] = dict(sorted(raised.items()))
    report.lists["plp_battery_mw_mwh_swapped"] = sorted(swapped)
    report.lists["batteries_without_power_in_any_stage"] = sorted(no_later)
    if no_later:
        report.notes.append(
            f"WARNING: {len(no_later)} batteries have no power in any stage "
            f"(0 MW in the PCP week, no PLP date): {', '.join(sorted(no_later))}"
        )
    return out


def _peak(value: Any) -> float:
    """Largest number of a scalar or nested schedule (0 when there is none)."""
    if isinstance(value, (list, tuple)):
        return max((_peak(v) for v in value), default=0.0)
    return float(value) if _is_number(value) else 0.0


def _same(a: float, b: float) -> bool:
    return a > 0 and b > 0 and abs(a - b) <= 0.01 * max(a, b)


def _is_number(value: Any) -> bool:
    return isinstance(value, (int, float)) and not isinstance(value, bool)


def _scale(value: Any, factor: float) -> tuple[Any, bool]:
    """*value* x *factor* for numbers and nested numeric lists."""
    if isinstance(value, bool):
        return value, False
    if isinstance(value, (int, float)):
        return float(value) * factor, True
    if isinstance(value, list):
        out = []
        for v in value:
            sv, ok = _scale(v, factor)
            if not ok:
                return value, False
            out.append(sv)
        return out, True
    return value, False


def _mean_pmax(gen: Mapping[str, Any], n_hours: int) -> float:
    v = hourly(gen.get("pmax"), n_hours)
    return float(np.nanmean(v)) if v is not None and v.size else 0.0


_FLOW_REF_RX = re.compile(
    r"""(?P<cls>turbine|waterway)\((["'])(?P<name>[^"']+)\2\)\.flow\b"""
)


def expand_split_refs(text: str, record: Mapping[str, Mapping[str, Any]]) -> str:
    """The flow of a split plant as the sum of its units.

    *record* is what :func:`split_plant_turbines` returns.  The first unit
    keeps the name of the plant's turbine (and waterway), so a row of the PLP
    base that names it - an anchor of an irrigation agreement, a minimum river
    flow - would otherwise count that unit only.
    """
    names: dict[tuple[str, str], list[str]] = {}
    for rec in record.values():
        for cls in ("turbine", "waterway"):
            parts = [str(u[cls]) for u in rec["units"].values() if cls in u]
            if len(parts) > 1:
                names[(cls, parts[0])] = parts

    def one(m: re.Match[str]) -> str:
        parts = names.get((m["cls"], m["name"]))
        if parts is None:
            return m[0]
        return "(" + " + ".join(f"{m['cls']}('{n}').flow" for n in parts) + ")"

    return _FLOW_REF_RX.sub(one, text)


_RIVER_RULE_RX = re.compile(r"^(?P<plant>[A-Z0-9_]+?)_caudal_(?:min|ecologico)")


def count_river_spill(name: str, expr: str, base: Mapping[str, Any]) -> str:
    """The smallest river flow *name* with the spill of the river network.

    plexos2gtopt writes ``<PLANT>_caudal_*`` with the spill routes of the PCP
    (``--plexos-hydro-ucs``).  The network of this case can have others: they
    are the same river and count too.
    """
    rule = _RIVER_RULE_RX.match(name)
    if rule is None or ">=" not in expr:
        return expr
    plant = rule["plant"]
    routes = [
        ("reservoir", r["name"], "drain")
        for r in base.get("reservoir_array", [])
        if r["name"] == plant
        and r.get("spillway_cost") is not None
        and r.get("spillway_capacity") != 0.0
    ] + [
        ("waterway", w["name"], "flow")
        for w in base.get("waterway_array", [])
        if w.get("junction_a") == plant
        and str(w["name"]).startswith((f"{plant}_ver_", f"Vert_{plant}"))
    ]
    lhs, sep, rhs = expr.partition(">=")
    for cls, element, attr in routes:
        there = re.compile(
            rf"""{cls}\((["']){re.escape(element)}\1\)\.(?:{attr}|spill)\b"""
        )
        if not there.search(lhs):
            lhs = f'{lhs.rstrip()} + 1 * {cls}("{element}").{attr} '
    return f"{lhs}{sep}{rhs}"


def _expand_split_rows(
    base: dict[str, Any], out_dir: Path, record: Mapping[str, Mapping[str, Any]]
) -> list[str]:
    """Apply :func:`expand_split_refs` to the rows and PAMPL files of the base.

    Returns the names of the rows and files that changed.
    """
    changed: list[str] = []
    for row in base.get("user_constraint_array", []):
        new = expand_split_refs(str(row.get("expression", "")), record)
        if new != row.get("expression", ""):
            row["expression"] = new
            changed.append(str(row["name"]))
    for name in base.get("user_constraint_files", []) or []:
        path = out_dir / name
        text = path.read_text(encoding="utf-8")
        new = expand_split_refs(text, record)
        if new != text:
            path.write_text(new, encoding="utf-8")
            changed.append(str(name))
    return changed


def split_plant_turbines(
    base: dict[str, Any],
    units_of: Mapping[str, Sequence[str]],
    share: Mapping[str, float],
    bgen_uid: Mapping[int, Mapping[str, Any]],
) -> dict[str, Any]:
    """One PLP turbine per PCP hydro unit (``--hydro-units units``).

    The turbine of plant *P* with units ``U1..Un`` becomes ``n`` turbines on
    the same junctions, generator ``Ui``, ``capacity`` x ``share[Ui]``; the
    first keeps the turbine's name and uid, the others are
    ``<turbine>_<unit>``.  A turbine on a waterway gets one parallel
    waterway per unit (``fmin`` / ``fmax`` / ``capacity`` x share).  The
    volume-dependent production factors of the turbine are copied to every
    unit turbine.  Modifies *base* in place; returns the per-plant record.
    """
    turbs = base.get("turbine_array", [])
    wws = base.get("waterway_array", [])
    ww_uid = _by_uid(wws)
    pfacs = base.get("reservoir_production_factor_array", [])
    next_t = max((int(t["uid"]) for t in turbs), default=0) + 1
    next_w = max((int(w["uid"]) for w in wws), default=0) + 1
    next_f = max((int(f["uid"]) for f in pfacs), default=0) + 1
    out_t: list[dict[str, Any]] = []
    new_w: list[dict[str, Any]] = []
    new_f: list[dict[str, Any]] = []
    record: dict[str, Any] = {}
    for t in turbs:
        plant = _ref_name(t.get("generator"), bgen_uid)
        units = list(units_of.get(plant or "", []))
        if not units:
            out_t.append(t)
            continue
        ww = None
        if "waterway" in t:
            wname = _ref_name(t["waterway"], ww_uid)
            ww = next((w for w in wws if w["name"] == wname), None)
        rec: dict[str, Any] = {"turbine": t["name"], "units": {}, "warnings": []}
        t_pf = [f for f in pfacs if str(f.get("turbine")) in (t["name"], str(t["uid"]))]
        tname = t["name"]
        t0 = copy.deepcopy(t)  # unscaled originals for the unit copies
        ww0 = copy.deepcopy(ww) if ww is not None else None
        for k, u in enumerate(units):
            sh = float(share[u])
            q = t if k == 0 else copy.deepcopy(t0)
            q["generator"] = u
            if k:
                q["uid"] = next_t
                q["name"] = f"{tname}_{u}"
                next_t += 1
            if "capacity" in q:
                q["capacity"], ok = _scale(q["capacity"], sh)
                if not ok:
                    rec["warnings"].append("turbine capacity not numeric: kept")
            if ww is not None and ww0 is not None:
                w = ww if k == 0 else copy.deepcopy(ww0)
                if k:
                    w["uid"] = next_w
                    w["name"] = f"{ww0['name']}_{u}"
                    next_w += 1
                    new_w.append(w)
                q["waterway"] = w["name"]
                for fld in ("fmin", "fmax", "capacity"):
                    if fld in w:
                        w[fld], ok = _scale(w[fld], sh)
                        if not ok:
                            rec["warnings"].append(f"waterway {fld} not numeric")
            if k:
                for f in t_pf:
                    g = copy.deepcopy(f)
                    g["uid"] = next_f
                    g["name"] = f"{f['name']}_{u}"
                    g["turbine"] = q["name"]
                    next_f += 1
                    new_f.append(g)
            out_t.append(q)
            rec["units"][u] = {"turbine": q["name"], "share": round(sh, 6)}
            if ww is not None:
                rec["units"][u]["waterway"] = q["waterway"]
        if not rec["warnings"]:
            del rec["warnings"]
        record[str(plant)] = rec
    base["turbine_array"] = out_t
    if new_w:
        base["waterway_array"] = wws + new_w
    if new_f:
        base["reservoir_production_factor_array"] = pfacs + new_f
    return record


def _adjacency(
    edges: Iterable[tuple[str | None, str | None]],
) -> dict[str, set[str]]:
    adj: dict[str, set[str]] = {}
    for a, b in edges:
        if a is None or b is None or a == b:
            continue
        adj.setdefault(a, set()).add(b)
        adj.setdefault(b, set()).add(a)
    return adj


def nearest_bus(
    start: str, adj: Mapping[str, set[str]], ok: Callable[[str], bool]
) -> tuple[str, int] | None:
    """Nearest bus (fewest lines) from *start* satisfying *ok*, with hops."""
    if ok(start):
        return start, 0
    seen = {start}
    frontier = [start]
    hops = 0
    while frontier:
        hops += 1
        nxt: list[str] = []
        for b in sorted(frontier):
            for c in sorted(adj.get(b, ())):
                if c in seen:
                    continue
                if ok(c):
                    return c, hops
                seen.add(c)
                nxt.append(c)
        frontier = nxt
    return None


@dataclass
class IsolationNetworks:
    """The two networks the isolated-bus relocation walks over."""

    pcp_buses: set[str]
    pcp_adj: Mapping[str, set[str]]
    plp_adj: Mapping[str, set[str]]
    bus_map: Mapping[str, str] | NameMap


def relocate_isolated_plp_elements(
    elems: Sequence[dict[str, Any]],
    future_lines: list[dict[str, Any]],
    extra_buses: dict[str, dict[str, Any]],
    net: IsolationNetworks,
    rep: PcpBaseReport,
) -> list[dict[str, Any]]:
    """Move kept PLP elements off PLP-only buses the PCP network never reaches.

    A PLP-only bus is kept for a future element; it is useful only when a
    kept future PLP line joins it to the PCP network.  Otherwise the
    element is an island (its energy reaches no load).  Such an element
    moves to the nearest PCP bus, breadth-first over the PLP lines (the
    same rule as the PLP demand); the emptied PLP-only buses and the
    future lines among them are dropped.  Returns the kept future lines.
    """
    adj: dict[str, set[str]] = {b: set(v) for b, v in net.pcp_adj.items()}
    for ln in future_lines:
        a, b = str(ln.get("bus_a")), str(ln.get("bus_b"))
        if a != b:
            adj.setdefault(a, set()).add(b)
            adj.setdefault(b, set()).add(a)
    reached = set(net.pcp_buses)
    frontier = list(reached)
    while frontier:
        nxt = [c for b in frontier for c in adj.get(b, ()) if c not in reached]
        reached.update(nxt)
        frontier = nxt
    isolated = set(extra_buses) - reached
    if not isolated:
        return future_lines

    def _ok(b: str) -> bool:
        return net.bus_map.get(b) in net.pcp_buses

    moved: dict[str, dict[str, Any]] = {}
    stuck: list[str] = []
    for e in elems:
        bus = e.get("bus")
        if bus not in isolated:
            continue
        hit = nearest_bus(str(bus), net.plp_adj, _ok)
        if hit is None:
            stuck.append(str(e.get("name")))
            continue
        tgt = net.bus_map.get(hit[0])
        moved[str(e["name"])] = {"plp_bus": bus, "pcp_bus": tgt, "hops": hit[1]}
        e["bus"] = tgt
    used = {str(e.get("bus")) for e in elems}
    gone = {b for b in isolated if b not in used}
    for b in gone:
        del extra_buses[b]
    kept = [
        ln
        for ln in future_lines
        if str(ln.get("bus_a")) not in gone and str(ln.get("bus_b")) not in gone
    ]
    rep.lists["plp_elements_relocated_from_isolated_bus"] = moved
    rep.lists["plp_isolated_buses_dropped"] = sorted(gone)
    rep.lists["plp_future_lines_dropped_isolated"] = sorted(
        str(ln["name"]) for ln in future_lines if ln not in kept
    )
    if moved:
        rep.notes.append(
            f"{len(moved)} PLP-only elements on {len(gone)} PLP buses the PCP "
            "network never reaches moved to the nearest PCP bus (see "
            "plp_elements_relocated_from_isolated_bus)"
        )
    if stuck:
        rep.notes.append(
            f"WARNING: {len(stuck)} PLP elements stay on an isolated PLP bus "
            "(no PCP bus reachable over the PLP lines): " + ", ".join(stuck[:20])
        )
        rep.lists["plp_elements_on_isolated_bus"] = stuck
    return kept


def _pcp_schedules(
    sysp: dict[str, Any],
    grid: Grid,
    out_dir: Path,
    later: Mapping[tuple[str, str, str], np.ndarray],
    phase0_only: set[str],
    report: PcpBaseReport,
    phase0_plp: frozenset[tuple[str, str]] = frozenset(),
) -> None:
    """Write every PCP inline hourly schedule as a long file on the grid."""
    # pylint: disable=too-many-arguments,too-many-positional-arguments
    n0 = grid.n0
    for arr_name, cls in CLASS_OF.items():
        frames: dict[str, list[pd.DataFrame]] = {}
        for e in sysp.get(arr_name, []):
            for k, v in list(e.items()):
                if _is_short_schedule(v, n0):
                    # a [stage][block] schedule that does not span the week
                    # cannot be placed on the new grid (same rule as the
                    # PLP-base overlay: dropped and reported)
                    del e[k]
                    report.lists.setdefault("short_schedules_dropped", []).append(
                        f"{cls}:{e['name']}.{k}"
                    )
                    continue
                vals = hourly(v, n0) if is_schedule(v, n0) else None
                src = later.get((cls, str(e["name"]), k))
                if vals is None and src is None:
                    continue
                if vals is None:
                    base_v = hourly(v, n0)
                    if base_v is None:
                        continue
                    vals = base_v
                if arr_name in phase0_only:
                    full = extend(vals, grid)
                    full[~grid.phase0] = 0.0
                else:
                    full = extend(vals, grid, src)
                    if src is not None and (cls, k) in phase0_plp:
                        week = grid.phase0 & np.isfinite(src)
                        full[week] = src[week]
                if k in INT_FIELDS:
                    # status schedules stay 0/1: later blocks take the PLP
                    # value, else in service (a PCP-week outage is weekly)
                    if src is None:
                        full[~grid.phase0] = 1.0
                    full = np.rint(full)
                if cls == "Commitment" and k in COMMITMENT_LATER_VALUE:
                    # a pinned status / conditional minimum of the PCP week
                    # says nothing about later weeks: write them free (an
                    # absent long row would read as 0 = pinned OFF)
                    full[~grid.phase0] = COMMITMENT_LATER_VALUE[k]
                rows = _rows(int(e["uid"]), grid, full)
                frames.setdefault(k, []).append(rows)
                e[k] = k
        for k, fr in frames.items():
            _write_long(out_dir / cls / f"{k}.parquet", fr)
            report.counts[f"schedule_{cls}_{k}"] = len(fr)
        for e in sysp.get(arr_name, []):
            _member_schedules(cls, e, grid, report)


def _member_schedules(
    cls: str, e: dict[str, Any], grid: Grid, report: PcpBaseReport
) -> None:
    """Put the inline hourly schedules of ``e['members']`` on the new grid.

    A configuration commitment's members (``Commitment.members``) carry
    their own inline ``[stage][block]`` schedules (``pmin``) of the PCP week.
    They are not elements with a uid, so they cannot go to a long file: they
    stay inline, resampled to one row per new stage.  Fields of
    ``COMMITMENT_LATER_VALUE`` (a conditional minimum of the PCP week) take
    that value after phase 0 (``pmin`` 0: no minimum), as at element level.
    """
    n0 = grid.n0
    for m in e.get("members") or []:
        if not isinstance(m, dict):
            continue
        for k, v in list(m.items()):
            where = f"{cls}:{e['name']}.members[{m.get('name', '?')}].{k}"
            if _is_short_schedule(v, n0):
                del m[k]
                report.lists.setdefault("short_schedules_dropped", []).append(where)
                continue
            vals = hourly(v, n0) if is_schedule(v, n0) else None
            if vals is None:
                continue
            full = extend(vals, grid)
            if cls == "Commitment" and k in COMMITMENT_LATER_VALUE:
                full[~grid.phase0] = COMMITMENT_LATER_VALUE[k]
            if k in INT_FIELDS:
                full = np.rint(full)
            m[k] = [
                [float(x) for x in full[grid.stage == s]]
                for s in range(1, grid.n_stages + 1)
            ]
            report.lists.setdefault("member_schedules_resampled", []).append(where)


def apply_pcp_base(  # noqa: PLR0912, PLR0915
    inp: PcpBaseInputs,
) -> PcpBaseReport:
    """Replace the electrical system of *inp.system* by the PCP one."""
    # pylint: disable=too-many-locals,too-many-branches,too-many-statements
    rep = PcpBaseReport()
    base = inp.system
    sysp = copy.deepcopy(inp.pcp["system"])
    grid = inp.grid
    out_dir = inp.out_dir
    n_p0 = grid.n0_stages

    # -- PLP indexes ----------------------------------------------------
    bgen = base.get("generator_array", [])
    bgen_uid = _by_uid(bgen)
    bbus_uid = _by_uid(base.get("bus_array", []))
    turb_gens = {
        _ref_name(t.get("generator"), bgen_uid) for t in base.get("turbine_array", [])
    }
    turb_gens.discard(None)
    pmax_b = read_block_values(out_dir / "Generator" / "pmax.plp.parquet", grid)
    gcost_b = read_block_values(out_dir / "Generator" / "gcost.plp.parquet", grid)
    pmin_b = read_block_values(out_dir / "Generator" / "pmin.plp.parquet", grid)
    lmax_b = read_block_values(out_dir / "Demand" / "lmax.plp.parquet", grid)
    lact_b = read_block_values(out_dir / "Line" / "active.plp.parquet", grid)
    ltab_b = read_block_values(out_dir / "Line" / "tmax_ab.plp.parquet", grid)
    bdis_b = read_block_values(out_dir / "Battery" / "pmax_discharge.plp.parquet", grid)
    bchg_b = read_block_values(out_dir / "Battery" / "pmax_charge.plp.parquet", grid)

    # -- bus map PLP -> PCP --------------------------------------------
    bus_map = match_names(
        "bus",
        [b["name"] for b in base.get("bus_array", [])],
        [b["name"] for b in sysp.get("bus_array", [])],
        inp.aliases.get("bus"),
    )
    rep.maps["bus"] = bus_map

    # -- hydro units absorbed into PLP turbine generators ---------------
    absorbed: dict[str, str] = {}
    unit_bus: dict[str, str] = {}
    tanks = find_gas_tanks(sysp)
    tank_parts = tank_elements(sysp, tanks)
    tank_units = {t.get("generator") for t in tank_parts["turbine_array"]}
    pcp_hydro_turb_gens = {
        t.get("generator") for t in sysp.get("turbine_array", [])
    } - tank_units
    turb_by_norm = {norm_key(str(n)): str(n) for n in turb_gens}
    for g in sysp.get("generator_array", []):
        plant = plant_of(str(g["name"]), inp.hydro_map)
        hit = plant if plant in turb_gens else turb_by_norm.get(norm_key(plant))
        if hit is not None:
            absorbed[str(g["name"])] = hit
            unit_bus.setdefault(hit, str(g["bus"]))
    orphan_units = sorted(
        str(n) for n in pcp_hydro_turb_gens if n and str(n) not in absorbed
    )
    if orphan_units:
        rep.lists["pcp_hydro_units_without_plp_turbine"] = orphan_units
        rep.notes.append(
            f"{len(orphan_units)} PCP turbine generators have no PLP turbine "
            "plant: kept as plain generators with their PCP pmax profile"
        )
    units_mode = inp.hydro_units == "units"
    if inp.hydro_units not in HYDRO_UNIT_MODES:
        raise ValueError(f"hydro units {inp.hydro_units!r} not in {HYDRO_UNIT_MODES}")
    units_of: dict[str, list[str]] = {}
    unit_mean: dict[str, float] = {}
    for g in sysp.get("generator_array", []):
        uplant = absorbed.get(str(g["name"]))
        if uplant is not None:
            units_of.setdefault(uplant, []).append(str(g["name"]))
            unit_mean[str(g["name"])] = _mean_pmax(g, grid.n0)
    unit_share: dict[str, float] = {}
    for units in units_of.values():
        tot = sum(unit_mean[u] for u in units)
        for u in units:
            unit_share[u] = unit_mean[u] / tot if tot > 0 else 1.0 / len(units)
    rep_key = "hydro_units_of_plp_turbine" if units_mode else "absorbed_hydro_units"
    rep.lists[rep_key] = dict(sorted(absorbed.items()))
    rep.counts[rep_key] = len(absorbed)

    # phase-0 pmax of each PLP hydro generator = sum of its units
    unit_pmax: dict[str, np.ndarray] = {}
    for g in sysp.get("generator_array", []):
        uplant = absorbed.get(str(g["name"]))
        if uplant is None:
            continue
        v = hourly(g.get("pmax"), grid.n0)
        if v is None:
            continue
        unit_pmax[uplant] = unit_pmax.get(uplant, np.zeros(grid.n0)) + v

    # -- generator map PCP -> PLP (non-absorbed) ------------------------
    pcp_gens = [g for g in sysp["generator_array"] if g["name"] not in absorbed]
    gen_map = match_names(
        "generator",
        [g["name"] for g in pcp_gens],
        [g["name"] for g in bgen if g["name"] not in turb_gens],
        inp.aliases.get("generator"),
    )
    rep.maps["generator"] = gen_map
    plp_gen_by_name = {g["name"]: g for g in bgen}

    # later-phase sources for PCP generators (PLP availability / cost)
    later: dict[tuple[str, str, str], np.ndarray] = {}
    for g in pcp_gens:
        tgt = gen_map.get(g["name"])
        if tgt is None:
            continue
        plp_gen = plp_gen_by_name[tgt]
        uid = int(plp_gen["uid"])
        for f, src in (("pmax", pmax_b), ("gcost", gcost_b), ("pmin", pmin_b)):
            if uid in src:
                later[("Generator", g["name"], f)] = src[uid]
            elif f != "pmin" and _is_number(plp_gen.get(f)):
                later[("Generator", g["name"], f)] = np.full(
                    grid.n_blocks, float(plp_gen[f])
                )

    # later-phase sources of the kept PCP hydro units: the PLP plant's
    # availability / cost split by the unit's share of the plant
    if units_mode:
        for u, uplant in absorbed.items():
            uid = int(plp_gen_by_name[uplant]["uid"])
            if uid in pmax_b:
                later[("Generator", u, "pmax")] = pmax_b[uid] * unit_share[u]
            if uid in gcost_b:
                later[("Generator", u, "gcost")] = gcost_b[uid]

    # -- kept PLP elements ----------------------------------------------
    keep_gens: list[dict[str, Any]] = []
    replaced_by_units: list[str] = []
    future_gens: list[str] = []
    dropped_plp_gens: list[dict[str, Any]] = []
    matched_plp = set(gen_map.mapping.values())
    for g in bgen:
        name = g["name"]
        if name in turb_gens:
            if units_mode and name in units_of:
                replaced_by_units.append(name)
                continue
            keep_gens.append(copy.deepcopy(g))
            continue
        if name in matched_plp:
            continue
        if _commissioned_later(int(g["uid"]), g, [("pmax", pmax_b)], grid):
            keep_gens.append(copy.deepcopy(g))
            future_gens.append(name)
        else:
            dropped_plp_gens.append({"name": name, "type": g.get("type")})
    rep.lists["plp_only_generators_added_future"] = sorted(future_gens)
    rep.lists["plp_only_generators_dropped"] = dropped_plp_gens
    rep.counts["plp_only_generators_dropped"] = len(dropped_plp_gens)

    # PLP lines / buses commissioned after the week
    pcp_lines = {ln["name"] for ln in sysp.get("line_array", [])}
    future_lines: list[dict[str, Any]] = []
    dropped_plp_lines: list[str] = []
    for ln in base.get("line_array", []):
        if ln["name"] in pcp_lines:
            continue
        if _commissioned_later(
            int(ln["uid"]), ln, [("active", lact_b), ("tmax_ab", ltab_b)], grid
        ):
            future_lines.append(copy.deepcopy(ln))
        else:
            dropped_plp_lines.append(ln["name"])
    rep.lists["plp_only_lines_added_future"] = sorted(x["name"] for x in future_lines)
    rep.lists["plp_only_lines_dropped"] = sorted(dropped_plp_lines)

    bat_map = match_names(
        "battery",
        [b["name"] for b in sysp.get("battery_array", [])],
        [b["name"] for b in base.get("battery_array", [])],
        inp.aliases.get("battery"),
    )
    rep.maps["battery"] = bat_map
    later.update(
        later_battery_power(sysp, base, bat_map, {"dis": bdis_b, "chg": bchg_b}, rep)
    )
    future_bats: list[dict[str, Any]] = []
    dropped_plp_bats: list[str] = []
    matched_bats = set(bat_map.mapping.values())
    for b in base.get("battery_array", []):
        if b["name"] in matched_bats:
            continue
        if _commissioned_later(int(b["uid"]), b, [("pmax_discharge", bdis_b)], grid):
            future_bats.append(copy.deepcopy(b))
        else:
            dropped_plp_bats.append(b["name"])
    rep.lists["plp_only_batteries_added_future"] = sorted(
        b["name"] for b in future_bats
    )
    rep.lists["plp_only_batteries_dropped"] = sorted(dropped_plp_bats)

    # -- bus of the kept PLP elements -------------------------------------
    pcp_bus_names = {b["name"] for b in sysp.get("bus_array", [])}
    extra_buses: dict[str, dict[str, Any]] = {}
    unresolved: list[str] = []

    def _bus(elem: dict[str, Any], key: str, plant: str | None = None) -> None:
        plp_bus = _ref_name(elem.get(key), bbus_uid)
        if plant is not None and plant in unit_bus:
            elem[key] = unit_bus[plant]
            return
        tgt = bus_map.get(plp_bus) if plp_bus else None
        if tgt is not None:
            elem[key] = tgt
            return
        if plp_bus is None:
            unresolved.append(f"{elem.get('name')}.{key}")
            return
        # a PLP-only bus: added (it carries a future element)
        if plp_bus not in pcp_bus_names and plp_bus not in extra_buses:
            src = next(b for b in base.get("bus_array", []) if b["name"] == plp_bus)
            extra_buses[plp_bus] = copy.deepcopy(src)
        elem[key] = plp_bus

    for g in keep_gens:
        _bus(g, "bus", g["name"] if g["name"] in turb_gens else None)
    for ln in future_lines:
        _bus(ln, "bus_a")
        _bus(ln, "bus_b")
    for b in future_bats:
        _bus(b, "bus")
    if unresolved:
        rep.lists["unresolved_bus_refs"] = unresolved
    future_lines = relocate_isolated_plp_elements(
        keep_gens + future_bats,
        future_lines,
        extra_buses,
        IsolationNetworks(
            pcp_buses=pcp_bus_names,
            pcp_adj=_adjacency(
                (str(ln.get("bus_a")), str(ln.get("bus_b")))
                for ln in sysp.get("line_array", [])
            ),
            plp_adj=_adjacency(
                (
                    _ref_name(ln.get("bus_a"), bbus_uid),
                    _ref_name(ln.get("bus_b"), bbus_uid),
                )
                for ln in base.get("line_array", [])
            ),
            bus_map=bus_map,
        ),
        rep,
    )
    hydro_on_plp_bus = sorted(
        g["name"]
        for g in keep_gens
        if g["name"] in turb_gens and g["bus"] in extra_buses
    )
    if hydro_on_plp_bus:
        rep.notes.append(
            f"WARNING: {len(hydro_on_plp_bus)} PLP hydro generators sit on "
            "PLP-only buses with no PCP counterpart (isolated unless a future "
            "line reaches them): " + ", ".join(hydro_on_plp_bus[:20])
        )
        rep.lists["hydro_generators_on_plp_only_bus"] = hydro_on_plp_bus
    rep.lists["plp_only_buses_added"] = sorted(extra_buses)

    split_record: dict[str, Any] = {}
    if units_mode:
        split = split_plant_turbines(base, units_of, unit_share, bgen_uid)
        split_record.update(split)
        rep.lists["plp_turbines_split_by_unit"] = split
        rep.lists["plp_rows_with_all_units"] = _expand_split_rows(
            base, inp.out_dir, split
        )
        rep.counts["plp_hydro_generators_replaced_by_units"] = len(replaced_by_units)
    # Gas / LNG tanks: reservoirs of the PCP that are not hydro.  Added after
    # the PLP turbines were split and before the constraints are rewired, so
    # that ``reservoir("gastank_X").efin`` resolves to itself.
    blocks_per_stage = np.bincount(grid.stage, minlength=grid.n_stages + 1)[1:]
    stage_hours = np.zeros(grid.n_stages)
    for st_uid, hrs in zip(grid.stage, grid.hours, strict=True):
        stage_hours[int(st_uid) - 1] += len(hrs)
    if tanks:
        n_added = add_gas_tanks(
            base,
            tank_parts,
            [int(n) for n in blocks_per_stage],
            n_p0,
            inp.n_scenarios,
        )
        rep.lists["gas_tanks"] = tanks
        rep.counts["gas_tank_turbines"] = n_added["turbine_array"]
        rep.notes.append(
            f"{len(tanks)} gas / LNG tanks of the PCP week kept "
            f"({n_added['turbine_array']} units); later stages use the PLP cost"
        )
    # in units mode nothing below touches the units: no absorption
    absorb_map: dict[str, str] = {} if units_mode else absorbed
    # PCP hydro references (waterways, storages, junctions of the PLEXOS
    # hydro network) re-expressed on the PLP hydro model
    on_plp = make_hydro_resolver(inp.hydro_elements, base)

    def resolve(cls: str, name: str, attr: str) -> str | None:
        new = on_plp(cls, name, attr)
        return None if new is None else expand_split_refs(new, split_record)

    vol = volume_map(sysp, base, resolve)
    vmap: dict[str, tuple[float, float]] = {k: (v["a"], v["b"]) for k, v in vol.items()}
    rep.lists["pcp_volume_terms_frame"] = vol
    unresolved_hydro: list[str] = []
    moved_ucs: list[dict[str, Any]] = []

    # -- decision variable costs -------------------------------------------
    # The PCP is one certain scenario, where a ``raw`` cost (face value) is
    # right.  Here every hydrology has its own copy and the dispatch costs
    # carry the probability, so a raw cost would count once per hydrology.
    for dv in sysp.get("decision_variable_array", []):
        if dv.get("cost") and not dv.get("cost_type"):
            dv["cost_type"] = "energy"
            rep.lists.setdefault("decision_variable_costs_weighted", []).append(
                str(dv["name"])
            )

    # -- PCP commitments / provisions / constraints of hydro units --------
    all_commitments = list(sysp.get("commitment_array", []))
    peak_of: dict[str, tuple[str, float]] = {}
    projected: list[str] = []
    dropped_ucs = {
        c["name"]
        for c in sysp.get("commitment_array", [])
        if not inp.commitments or str(c.get("generator")) in absorb_map
    }
    # A configuration commitment's members (``Commitment.members``) have a
    # status of their own that a constraint can name.
    members = [
        (str(c["name"]), m)
        for c in all_commitments
        for m in c.get("members") or []
        if isinstance(m, dict) and m.get("name")
    ]
    dropped_ucs |= {str(m["name"]) for cfg, m in members if cfg in dropped_ucs}
    sysp["commitment_array"] = [
        c for c in sysp.get("commitment_array", []) if c["name"] not in dropped_ucs
    ]
    if inp.commitments:
        rep.lists["hydro_unit_commitments_dropped"] = sorted(dropped_ucs)
    else:
        gen_peak: dict[str, float] = {}
        for g in sysp["generator_array"]:
            v = hourly(g.get("pmax"), grid.n0)
            gen_peak[str(g["name"])] = (
                float(np.nanmax(v)) if v is not None and v.size else 0.0
            )
        peak_of = {
            str(c["name"]): (str(c["generator"]), gen_peak[str(c["generator"])])
            for c in [*all_commitments, *(m for _, m in members)]
            if c.get("name") and str(c.get("generator")) in gen_peak
        }
        # An offline (cold) provision needs the unit's status; on the dispatch
        # alone its LP image is the headroom row P + r <= Pmax.
        cold = [p for p in sysp.get("reserve_provision_array", []) if p.get("offline")]
        for p in cold:
            p.pop("offline")
        rep.counts["offline_provisions_as_headroom"] = len(cold)
        # Synchronous inertia is the status of the units: no image on the
        # dispatch alone.  The CPF planes take it as data instead.
        by_status = [
            str(z["name"])
            for z in sysp.get("reserve_zone_array", [])
            if z.get("inertia_zone") and z.get("inertia_term") != "exogenous"
        ]
        if by_status:
            raise ValueError(
                f"reserve zones {by_status} take the inertia from the commitment "
                "status: with --no-commitments convert the PCP with "
                "plexos2gtopt --reserve-inertia-term exogenous"
            )
        rep.lists["inertia_zones_dropped"] = [
            str(z["name"]) for z in sysp.pop("inertia_zone_array", [])
        ]
        sysp.pop("inertia_provision_array", None)
        rep.counts["commitments_dropped"] = len(dropped_ucs)
        rep.notes.append(
            f"--no-commitments: {len(dropped_ucs)} PCP commitments dropped; the "
            "constraints that name one are inactive (see "
            "constraints_disabled_hydro_unit_uc)"
        )
    for arr_name in ("reserve_provision_array", "inertia_provision_array"):
        prov_merged: dict[tuple[str, str], dict[str, Any]] = {}
        out: list[dict[str, Any]] = []
        for p in sysp.get(arr_name, []):
            g = str(p.get("generator"))
            if g not in absorb_map:
                out.append(p)
                continue
            plant = absorb_map[g]
            zones = str(p.get("reserve_zones", p.get("inertia_zones")))
            key = (plant, zones)
            if key not in prov_merged:
                q = copy.deepcopy(p)
                q["generator"] = plant
                q["name"] = f"{p['name'].split('_')[0]}_{plant}"
                prov_merged[key] = q
                out.append(q)
                continue
            q = prov_merged[key]
            for k in ("urmax", "drmax", "provision_max"):
                a = hourly(q.get(k), grid.n0)
                b = hourly(p.get(k), grid.n0)
                if a is not None and b is not None:
                    q[k] = [(a + b).tolist()]
        sysp[arr_name] = out
    ucs_out = []
    disabled: list[str] = []
    for u in sysp.get("user_constraint_array", []):
        expr, shift = rescale_volume_terms(str(u.get("expression", "")), vmap)
        if shift:
            rhs = u.get("rhs")
            if isinstance(rhs, list):
                u["rhs"] = (np.asarray(rhs, dtype=float) - shift).tolist()
            elif isinstance(rhs, (int, float)) and not isinstance(rhs, bool):
                u["rhs"] = float(rhs) - shift
            else:
                expr = _shift_rhs("", expr, shift)[1]
        image = project_status_row(expr, peak_of) if peak_of else None
        if image is not None:
            projected.append(str(u["name"]))
            expr = " ".join(image.split())
        new = rewrite_hydro_units(
            expr,
            absorb_map,
            dropped_ucs,
            resolve,
            unresolved_hydro,
        )
        if new is None:
            disabled.append(u["name"])
            continue
        u["expression"] = count_river_spill(str(u["name"]), new, base)
        ucs_out.append(u)
    sysp["user_constraint_array"] = ucs_out

    # PAMPL constraint files: copy, rewire, scope to phase 0
    files = []
    for f in inp.pcp["system"].get("user_constraint_files", []) or []:
        src = inp.pcp_dir / f
        if not src.exists():
            rep.notes.append(f"PCP constraint file {f} not found, skipped")
            continue
        source = src.read_text(encoding="utf-8")
        if peak_of:

            def _project(m: re.Match[str]) -> str:
                image = project_status_row(m.group("body"), peak_of)
                if image is None or m.group("head").startswith("inactive"):
                    return m.group(0)
                projected.append(m.group("name"))
                return f"{m.group('head')}{image};"

            source = PAMPL_STMT_RX.sub(_project, source)
        text, dis = rewrite_pampl(
            source,
            absorb_map,
            dropped_ucs,
            n_p0,
            resolve,
            unresolved_hydro,
            moved_ucs,
            vmap,
            grid.n0,
        )
        disabled += dis
        text = PAMPL_STMT_RX.sub(
            lambda m: (
                m[0]
                if m["head"].startswith("inactive")
                else m["head"] + count_river_spill(m["name"], m["body"], base) + ";"
            ),
            text,
        )
        (out_dir / f).write_text(text, encoding="utf-8")
        files.append(f)
    rep.lists["constraints_disabled_hydro_unit_uc"] = sorted(disabled)
    if projected:
        rep.lists["status_rows_projected_on_dispatch"] = sorted(projected)
    sysp.setdefault("user_constraint_array", []).extend(moved_ucs)
    rep.lists["pampl_hourly_rhs_moved_to_json"] = [u["name"] for u in moved_ucs]
    rep.lists["pcp_hydro_refs_unresolved"] = sorted(set(unresolved_hydro))

    # -- demands: later phases from the PLP demand by bus ----------------
    # PLP demand goes to the PCP bus of its PLP bus; when that bus has no
    # PCP counterpart (or no PCP demand), to the nearest one that does:
    # breadth-first over the PLP lines, then over the PCP lines.  Only
    # demand with no such bus is spread pro rata.  Energy is conserved.
    bdem = base.get("demand_array", [])
    pdem = sysp.get("demand_array", [])
    pcp_dem_buses = {str(d["bus"]) for d in pdem}
    plp_adj = _adjacency(
        (_ref_name(ln.get("bus_a"), bbus_uid), _ref_name(ln.get("bus_b"), bbus_uid))
        for ln in base.get("line_array", [])
    )
    pcp_adj = _adjacency(
        (str(ln.get("bus_a")), str(ln.get("bus_b")))
        for ln in sysp.get("line_array", [])
    )

    def _pcp_target(plp_bus: str) -> tuple[str | None, int]:
        tgt = bus_map.get(plp_bus)
        if tgt in pcp_dem_buses:
            return tgt, 0
        if tgt is not None:
            hit = nearest_bus(tgt, pcp_adj, pcp_dem_buses.__contains__)
            if hit is not None:
                return hit
        hit = nearest_bus(plp_bus, plp_adj, lambda b: bus_map.get(b) in pcp_dem_buses)
        if hit is not None:
            return bus_map.get(hit[0]), hit[1]
        return None, -1

    plp_load_by_pcp_bus: dict[str, np.ndarray] = {}
    lost = np.zeros(grid.n_blocks)
    unmapped_by_bus: dict[str, float] = {}
    relocated: dict[str, dict[str, Any]] = {}
    later_mask = ~grid.phase0
    hours_n = np.array([len(h) for h in grid.hours], dtype=float)
    for d in bdem:
        uid = int(d["uid"])
        vals = lmax_b.get(uid)
        if vals is None:
            sc = d.get("lmax")
            if isinstance(sc, (int, float)) and not isinstance(sc, bool):
                vals = np.full(grid.n_blocks, float(sc))
            else:
                continue
        vals = np.nan_to_num(vals)
        plp_bus = _ref_name(d.get("bus"), bbus_uid) or ""
        tgt, hops = _pcp_target(plp_bus)
        mwh = float((vals * hours_n)[later_mask].sum())
        if tgt is None:
            lost += vals
            unmapped_by_bus[plp_bus] = unmapped_by_bus.get(plp_bus, 0.0) + mwh
            continue
        if hops > 0 or bus_map.get(plp_bus) != tgt:
            r = relocated.setdefault(
                plp_bus,
                {"pcp_bus": tgt, "hops": hops, "via": bus_map.get(plp_bus), "mwh": 0.0},
            )
            r["mwh"] += mwh
        plp_load_by_pcp_bus[tgt] = plp_load_by_pcp_bus.get(tgt, 0.0) + vals
    rep.lists["plp_demand_relocated_to_nearest_pcp_bus"] = {
        k: {**v, "mwh": round(v["mwh"])}
        for k, v in sorted(relocated.items(), key=lambda x: -x[1]["mwh"])
    }
    e0 = {}
    for d in pdem:
        v = hourly(d.get("lmax"), grid.n0)
        e0[d["name"]] = float(v.sum()) if v is not None else 0.0
    by_bus: dict[str, list[dict[str, Any]]] = {}
    for d in pdem:
        by_bus.setdefault(str(d["bus"]), []).append(d)
    tot_e0 = sum(e0.values()) or 1.0
    no_plp: list[str] = []
    for bus, ds in by_bus.items():
        bus_load = plp_load_by_pcp_bus.get(bus)
        etot = sum(e0[d["name"]] for d in ds) or float(len(ds))
        for d in ds:
            share = (e0[d["name"]] or 1.0) / etot
            spread = lost * (e0[d["name"]] / tot_e0)
            if bus_load is None:
                # no PLP demand on this bus: later blocks get only the share
                # of the unmapped PLP demand (the PLP total is conserved; the
                # PCP profile would count that energy twice)
                no_plp.append(d["name"])
                later[("Demand", d["name"], "lmax")] = spread
                continue
            later[("Demand", d["name"], "lmax")] = bus_load * share + spread
    rep.lists["pcp_demands_without_plp_demand"] = sorted(no_plp)
    unmapped_mwh = float(
        sum(lost[j] * len(h) for j, h in enumerate(grid.hours) if not grid.phase0[j])
    )
    rep.counts["plp_demand_unmapped_mwh_later"] = round(unmapped_mwh)
    rep.lists["plp_demand_unmapped_mwh_by_bus"] = {
        k: round(v) for k, v in sorted(unmapped_by_bus.items(), key=lambda x: -x[1])
    }
    if unmapped_mwh > 0:
        rep.notes.append(
            f"PLP demand on buses without a PCP counterpart ({unmapped_mwh:.0f} MWh "
            "over the later phases) spread over every PCP demand pro rata"
        )
    if not plp_load_by_pcp_bus:
        rep.notes.append("WARNING: no PLP demand maps onto a PCP bus")

    # -- schedules of the PCP elements ------------------------------------
    sysp["generator_array"] = [
        g for g in sysp["generator_array"] if g["name"] not in absorb_map
    ]
    phase0_only = {"reserve_zone_array", "inertia_zone_array"}
    # PCP elements get fresh uids after the kept PLP ones (references are by
    # name in the PCP case, so renumbering is safe).
    for arr_name in PCP_ARRAYS:
        arr = sysp.get(arr_name, [])
        if not arr:
            continue
        cls = CLASS_OF[arr_name]
        kept: list[dict[str, Any]] = []
        if arr_name == "generator_array":
            kept = keep_gens
        elif arr_name == "line_array":
            kept = future_lines
        elif arr_name == "battery_array":
            kept = future_bats
        elif arr_name == "bus_array":
            kept = list(extra_buses.values())
        elif arr_name == "user_constraint_array":
            kept = []
        start = max((int(e["uid"]) for e in kept), default=0) + 1
        _renumber(arr, start)
        rep.counts[f"pcp_{cls}"] = len(arr)
    rep.lists["later_fuel_cost_from_pcp"] = later_fuel_costs(
        sysp, later, grid.n_blocks, grid.n0, hourly
    )
    no_cost = sorted(
        str(g)
        for g in tank_units
        if g not in absorbed and ("Generator", str(g), "gcost") not in later
    )
    if no_cost:
        # their week price is 0 (paid at the tank): no tank later = free gas
        raise ValueError(
            "gas tank units without a PLP cost for the later stages: "
            + ", ".join(no_cost[:20])
        )
    rep.lists["fuel_offtake_per_stage"] = stage_offtake(
        sysp, later, stage_hours.tolist(), n_p0, hourly, grid.n_blocks
    )
    _pcp_schedules(sysp, grid, out_dir, later, phase0_only, rep, inp.phase0_plp)

    # PCP user constraints: phase 0 only
    for u in sysp.get("user_constraint_array", []):
        u["active_stages"] = [1] * n_p0 + [0] * (grid.n_stages - n_p0)

    # phase-0 pmax of the kept PLP hydro generators from their PCP units
    pending: list[pd.DataFrame] = []
    keep_plp_pmax = units_mode or ("Generator", "pmax") in inp.phase0_plp
    for g in [] if keep_plp_pmax else keep_gens:
        v = unit_pmax.get(g["name"])
        if v is None:
            continue
        full = extend(v, grid, pmax_b.get(int(g["uid"])))
        pending.append(_rows(int(g["uid"]), grid, full))
        g["pmax"] = "pmax"
    if pending:
        rep.counts["hydro_pmax_from_pcp_units"] = len(pending)

    # PCP batteries carry no state out of the week: the daily-cycle path,
    # closed by Battery.cycle_close (week: ``le`` at the end of day 7).
    for b in sysp.get("battery_array", []):
        for k in ("daily_cycle", "use_state_variable", "efin"):
            b.pop(k, None)
    rep.counts["pcp_batteries_cyclic"] = len(sysp.get("battery_array", []))

    # -- merge: kept PLP + PCP ------------------------------------------
    merged: dict[str, list[dict[str, Any]]] = {
        "generator_array": keep_gens + sysp.get("generator_array", []),
        "line_array": future_lines + sysp.get("line_array", []),
        "battery_array": future_bats + sysp.get("battery_array", []),
        "bus_array": list(extra_buses.values()) + sysp.get("bus_array", []),
        "demand_array": sysp.get("demand_array", []),
    }
    # PLP-kept generator / line / battery schedules must coexist with the PCP
    # ones in the same per-class files: rewrite each class file from both.
    _merge_class_files(out_dir, "Generator", keep_gens, pending, grid)
    _merge_class_files(out_dir, "Line", future_lines, [], grid)
    _merge_class_files(out_dir, "Battery", future_bats, [], grid)
    _merge_class_files(out_dir, "Demand", [], [], grid)
    for k, arr in merged.items():
        base[k] = arr
    for arr_name in PCP_ARRAYS:
        if arr_name in merged:
            continue
        if arr_name == "user_constraint_array":
            plp_ucs, plp_drop = _surviving_plp_ucs(base, sysp)
            plp_ucs, native_dups = _drop_native_charge_source_dups(
                plp_ucs, merged["battery_array"]
            )
            rep.lists["plp_user_constraints_dropped"] = plp_drop
            rep.lists["plp_charge_source_native_duplicates"] = native_dups
            # the PCP week runs on the operator's rules: a PLP co-located
            # charge-source constraint would forbid the grid charging the
            # PCP schedules (2026-05-25: LOAD_BAT_ELENA_FV 170 MW at 11:00
            # with ELENA_FV at 45 MW); PLP constraints hold from week 2 on
            for plp_uc in plp_ucs:
                plp_uc["active_stages"] = [0] * n_p0 + [1] * (grid.n_stages - n_p0)
            rep.counts["plp_user_constraints_later_phases_only"] = len(plp_ucs)
            start = max((int(u["uid"]) for u in plp_ucs), default=0) + 1
            pcp_ucs = sysp.get("user_constraint_array", [])
            old_uids = [int(u["uid"]) for u in pcp_ucs]
            _renumber(pcp_ucs, start)
            _remap_uids(
                out_dir / "UserConstraint",
                dict(zip(old_uids, (int(u["uid"]) for u in pcp_ucs), strict=True)),
            )
            base[arr_name] = plp_ucs + pcp_ucs
            continue
        if sysp.get(arr_name):
            base[arr_name] = sysp[arr_name]
        else:
            base.pop(arr_name, None)
    if files:
        base["user_constraint_files"] = list(
            dict.fromkeys(list(base.get("user_constraint_files", [])) + files)
        )
    return rep


def _drop_native_charge_source_dups(
    ucs: list[dict[str, Any]], batteries: list[dict[str, Any]]
) -> tuple[list[dict[str, Any]], list[str]]:
    """PLP ``<bat>_charge_source`` rows a native ``charge_source`` already holds.

    A PCP battery carrying ``Battery.charge_source = G`` (the PLEXOS CRCA row)
    bounds its charge by ``G`` in every phase; the PLP row on the same plant
    (later phases only) is a duplicate.  Rows on another plant stay.
    """
    native = {
        str(b["name"]): b["charge_source"]
        for b in batteries
        if isinstance(b.get("charge_source"), str)
    }
    keep: list[dict[str, Any]] = []
    dropped: list[str] = []
    for u in ucs:
        name = str(u.get("name", ""))
        bat = name.removesuffix("_charge_source")
        m = re.search(r"generator\('([^']+)'\)", str(u.get("expression", "")))
        if bat != name and m is not None and native.get(bat) == m.group(1):
            dropped.append(name)
        else:
            keep.append(u)
    return keep, dropped


def _surviving_plp_ucs(
    base: Mapping[str, Any], sysp: Mapping[str, Any]
) -> tuple[list[dict[str, Any]], list[str]]:
    """PLP user constraints whose every named element survives."""
    names: dict[str, set[str]] = {}
    for arr, cls in (
        ("generator_array", "generator"),
        ("demand_array", "demand"),
        ("battery_array", "battery"),
        ("line_array", "line"),
        ("bus_array", "bus"),
    ):
        names[cls] = {str(e["name"]) for e in base.get(arr, [])}
    # synthetic elements of an expanded battery (``<bat>_dem`` charge,
    # ``<bat>_gen`` discharge): the PLP co-located charge-source constraints
    # (``demand('<bat>_dem').load - generator('<src>').generation <= 0``)
    # name them
    for bat in names["battery"]:
        names["demand"].add(f"{bat}_dem")
        names["generator"].add(f"{bat}_gen")
    keep, drop = [], []
    for u in base.get("user_constraint_array", []):
        refs = _uc_names(str(u.get("expression", "")))
        bad = [f"{c}:{n}" for c, n in refs if c in names and n not in names[c]]
        if bad:
            drop.append(f"{u['name']} ({', '.join(bad[:3])})")
        else:
            keep.append(u)
    del sysp
    return keep, drop


def _remap_uids(cls_dir: Path, uid_map: Mapping[int, int]) -> None:
    """Rewrite the ``uid`` column of every schedule file of a class."""
    if not cls_dir.exists() or all(k == v for k, v in uid_map.items()):
        return
    for f in sorted(cls_dir.glob("*.parquet")):
        df = pq.read_table(f).to_pandas()
        if "uid" not in df.columns:
            continue
        df["uid"] = df["uid"].map(lambda u: uid_map.get(int(u), int(u)))
        _write_long(f, [df])


def _merge_class_files(
    out_dir: Path,
    cls: str,
    plp_kept: Sequence[Mapping[str, Any]],
    extra: Sequence[pd.DataFrame],
    grid: Grid,
) -> None:
    """Combine the resampled PLP rows of the kept elements with the PCP rows.

    The resampled base file of each field holds every PLP element; the PCP
    schedules were written to the same file name by :func:`_pcp_schedules`
    (overwriting it).  Rebuild it as: PCP rows + the kept PLP elements' rows
    from the base copy (``<field>.plp.parquet``) + *extra* (replacing those).
    """
    d = out_dir / cls
    if not d.exists():
        return
    keep_uids = {int(e["uid"]) for e in plp_kept}
    extra_uids = {int(x["uid"].iloc[0]) for x in extra if len(x)}
    for plp_file in sorted(d.glob("*.plp.parquet")):
        fld = plp_file.name[: -len(".plp.parquet")]
        cur = d / f"{fld}.parquet"
        plp = pq.read_table(plp_file).to_pandas()
        plp = plp[plp["uid"].isin(keep_uids) & ~plp["uid"].isin(extra_uids)]
        frames = [plp]
        if fld == "pmax" and cls == "Generator":
            frames += list(extra)
        if cur.exists():
            pcp = pq.read_table(cur).to_pandas()
            frames.append(pcp)
        frames = [f for f in frames if len(f)]
        if not frames:
            plp_file.unlink()
            continue
        if any("scenario" in f.columns for f in frames):
            scen = sorted(
                {
                    int(s)
                    for f in frames
                    if "scenario" in f.columns
                    for s in f["scenario"]
                }
            )
            sc = pd.DataFrame({"scenario": scen})
            frames = [
                f if "scenario" in f.columns else sc.merge(f, how="cross")
                for f in frames
            ]
        if any("block" in f.columns for f in frames):
            frames = [_to_blocks(f, grid) for f in frames]
        _write_long(cur, frames)
        plp_file.unlink()
    del grid


def _to_blocks(df: pd.DataFrame, grid: Grid) -> pd.DataFrame:
    """Broadcast a stage-indexed frame onto the blocks of each stage."""
    if "block" in df.columns:
        return df
    keys = pd.DataFrame({"stage": grid.stage, "block": grid.block})
    return df.merge(keys, on="stage", how="inner")


def stash_base_files(out_dir: Path, classes: Sequence[str]) -> None:
    """Rename the resampled PLP files of *classes* to ``<field>.plp.parquet``."""
    for cls in classes:
        d = out_dir / cls
        if not d.exists():
            continue
        for f in d.glob("*.parquet"):
            if f.name.endswith(".plp.parquet"):
                continue
            shutil.move(f, d / f"{f.stem}.plp.parquet")


def merge_model_options(
    base_mo: Mapping[str, Any], pcp_mo: Mapping[str, Any]
) -> dict[str, Any]:
    """PLP model options with the PCP electrical-model keys on top."""
    out = dict(base_mo)
    for k in PCP_MODEL_KEYS:
        if k in pcp_mo:
            out[k] = pcp_mo[k]
    return out
