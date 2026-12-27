# -*- coding: utf-8 -*-

"""Writer for converting central data to hydro system JSON format.

Converts central plant data into:
- Junctions (nodes in the hydro system)
- Waterways (connections between nodes)
- Flows (water discharges)
- Reservoirs (storage nodes)
- Turbines (energy conversion points)
- ReservoirSeepages (waterway → reservoir seepage links)
- ReservoirEfficiencies (volume-dependent turbine efficiency curves)
"""

import logging
import math
from pathlib import Path
from typing import Any, Dict, List, Optional, Set, cast, TypedDict

import pandas as pd

from gtopt_expand.ror_expand import RorSpec
from gtopt_shared.cyclic_reservoirs import (
    AUTO_BOUNDS,
    daily_cycle_names,
    day_volume_is_small,
    drop_volume_state,
    reservoir_key as _spillway_key,
)
from gtopt_shared.element_options import split_names
from gtopt_shared.hydro_network import load_no_spill_by_design
from gtopt_shared.water_values import WaterValueResolver

from .base_writer import BaseWriter
from .central_parser import CentralParser
from .cenfi_parser import CenfiParser
from .cenpmax_check import (
    eval_pf_envelope as _eval_pf_envelope,
    stage_pmax,
    three_way_rows,
)
from .cenpmax_parser import CenpmaxParser
from .cenre_parser import CenreParser
from .extrac_parser import ExtracParser
from .aflce_parser import AflceParser
from .filemb_parser import FilembParser
from .seepage_fix import (
    DEFAULT_SEEPAGE_ANCHOR,
    DEFAULT_SEEPAGE_FIX,
    adjust_seepage_segments,
    seepage_anchor_volume,
)
from .manem_parser import ManemParser
from .ralco_parser import RalcoParser
from .manem_writer import ManemWriter
from .minembh_parser import MinembhParser
from .plpmat_parser import PLP_DAM3_PER_FLOW_HOUR
from .vrebemb_parser import VrebembParser
from .stage_parser import StageParser
from .mance_parser import ManceParser
from .block_parser import BlockParser
from .snowmelt import keeps_plp_snowmelt
from .mance_writer import ManceWriter
from .pmin_flowright_writer import (
    _FLOW_RIGHT_DIRECTION,
    resolve_flow_right_fail_cost,
)

_logger = logging.getLogger(__name__)

#: ``--cenpmax-mode`` values.  ``off`` (owner decision 2026-12-08) is the
#: default: in PLP, plpcenpmax.dat recovers both the pmax and the
#: efficiency so that the pmax each plant sees is the one plpmance.dat
#: defines; in gtopt the plant takes the plpmance / base pmax directly, so
#: plpcenpmax.dat is not needed (no pmax, no constraint written).
#: ``discharge_limit`` (a flow cap from the curve, explicit only) and
#: ``production_factor`` stay reachable.
CENPMAX_MODES = ("off", "discharge_limit", "production_factor")
DEFAULT_CENPMAX_MODE = "off"

#: dam³ per hm³: PLP prices volume slacks per dam³, gtopt per hm³.
_DAM3_PER_HM3: float = 1000.0
#: hm³ per (m³/s · h): converts PLP \$/(m³/s·h) flow prices to \$/hm³.
_HM3_PER_M3S_H: float = 0.0036

# UIDs for synthetic "ocean" drain junctions start above this offset so they
# cannot collide with central UIDs (which are typically in the range 1–999).
_OCEAN_UID_OFFSET = 10000

# UID offset for consumptive irrigation-diversion FlowRights (see
# ``_process_central`` / ``is_irrigation_diversion``).  Each right's UID is
# ``_IRRIGATION_DIVERSION_UID_OFFSET + central_id``, keeping them unique,
# stable, and well clear of both central UIDs (1–999) and the waterway-fmin
# FlowRight range emitted by ``pmin_flowright_writer`` (5500+).
_IRRIGATION_DIVERSION_UID_OFFSET = 6000

# ``purpose`` metadata stamped on the irrigation-diversion FlowRight.
_IRRIGATION_DIVERSION_PURPOSE = "irrigation"

# PLP convention: ``PotMax`` (max generation power) and ``VertMax`` (max
# spillway flow) in plpcnfce.dat are sometimes set to a numeric sentinel
# meaning "essentially unbounded" — observed values are in the 9000-10042
# band (looks like 9000 + central_index) and 99999.  A real Chilean
# generator/spillway flow cap is at most a few thousand m³/s, so any value
# at or above this threshold is treated as "unspecified" and dropped from
# the emitted waterway, leaving the flow unbounded.  Keeping the sentinel
# as a literal LP upper bound inflates matrix kappa (max coef ÷ min coef)
# and yields false binding-bound duals during SDDP cuts.
#
# This is the same threshold introduced as `_is_vert_sentinel` in 8d1fff9b
# (subsequently removed by 86616b80, then re-added on both branches).
# The merged form here renames to `_is_plp_no_limit` and extends coverage
# to the ``gen`` waterway side (``fmax = PotMax / Rendi``) which never
# had the check in the first place.
_PLP_NO_LIMIT_SENTINEL = 9000.0


def _is_plp_no_limit(value: float) -> bool:
    """Return True if ``value`` looks like a PLP "no bound" sentinel."""
    return value >= _PLP_NO_LIMIT_SENTINEL


#: Filler spill-drain capacity [m3/s] when neither PLP ``VertMax`` nor the
#: cited table gives one (``--spillway-capacity source|default``).  Not a
#: legal or physical limit: no law or regulation sets such a cap (Ley 20.304
#: only works through per-reservoir flood-alert rules).
SPILLWAY_CAPACITY_FALLBACK = 6000.0

_SPILLWAY_TABLE = Path(__file__).parent / "data" / "cl_spillway_capacity.csv"

#: ``{RESERVOIR: reason}``: CEN reservoirs modelled WITHOUT a spill route
#: on purpose (``gtopt_shared/data/hydro_network/no_spill_by_design.csv``,
#: ELTORO = Lago Laja).  They are the never-drain sentinels of
#: :pyattr:`JunctionWriter._DRAIN_KILLED_RESERVOIRS` and carry the reason
#: as ``Reservoir.no_spill_reason`` (metadata: no LP effect), so the hydro
#: check reports them as an intentional design, not a modelling gap.
_NO_SPILL_BY_DESIGN: Dict[str, str] = load_no_spill_by_design("cen")


_OUTLET_TABLE = Path(__file__).parent / "data" / "cl_outlet_capacity.csv"


def _outlet_capacity_table(path: Optional[Path] = None) -> Dict[str, float]:
    """Read the cited bottom-outlet capacity table (name -> m3/s)."""
    return _spillway_capacity_table(path or _OUTLET_TABLE)


def _spillway_capacity_table(path: Path = _SPILLWAY_TABLE) -> Dict[str, float]:
    """Read the cited spillway-capacity table (name -> m3/s)."""
    if not path.is_file():
        return {}
    table = pd.read_csv(path, comment="#")
    return {
        _spillway_key(str(name)): float(cap)
        for name, cap in zip(table["name"], table["capacity_m3s"])
        if float(cap) > 0.0
    }


def _eval_pf_segments(segments: List[Dict[str, float]], volume: float) -> float:
    """Evaluate a piecewise-linear PF curve at ``volume``.

    Picks the segment whose breakpoint is the largest ≤ ``volume`` and
    returns ``slope*volume + constant``.  Matches PLP's convention for
    volume-indexed piecewise tables.
    """
    if not segments:
        return 0.0
    active = segments[0]
    for seg in segments:
        if float(seg.get("volume", 0.0)) <= volume:
            active = seg
        else:
            break
    slope = float(active.get("slope", 0.0))
    constant = float(active.get("constant", 0.0))
    return (slope * volume) + constant


def _intercept_to_point_slope(
    segments: List[Dict[str, float]],
) -> List[Dict[str, float]]:
    """Convert intercept-form segments to gtopt's point-slope form.

    PLP's ``plpcenpmax.dat`` (``FPmaxvol`` in ``plp-fpmaxvol.f``) stores
    ``Pmax(V) = constant + slope * V`` on the segment that starts at
    ``volume``; gtopt's ``ProductionFactorSegment`` expects the value at
    the breakpoint, ``constant + slope * volume``.
    """
    return [
        {
            "volume": float(seg.get("volume", 0.0)),
            "slope": float(seg.get("slope", 0.0)),
            "constant": float(seg.get("constant", 0.0))
            + float(seg.get("slope", 0.0)) * float(seg.get("volume", 0.0)),
        }
        for seg in segments
    ]


def _merge_pf_curves_min(
    primary: List[Dict[str, float]],
    other: List[Dict[str, float]],
) -> List[Dict[str, float]]:
    """Combine two production-factor curves by taking the min at each breakpoint.

    ``primary`` carries the volume breakpoint structure (typically the
    plpcenpmax-derived curve, which has multiple segments). ``other``
    usually has a single linear segment (plpcenre's Rendi curve). For
    each breakpoint in ``primary``, evaluate both curves; if ``other``
    is lower, adopt ``other``'s slope/constant on that segment.
    Otherwise keep ``primary``'s.  Matches the user-requested
    "MIN envelope" combination of the two physical constraints.
    """
    if not primary:
        return list(other)
    if not other:
        return list(primary)
    merged: List[Dict[str, float]] = []
    for seg in primary:
        vol = float(seg.get("volume", 0.0))
        pf_prim = _eval_pf_segments(primary, vol)
        pf_other = _eval_pf_segments(other, vol)
        if pf_other < pf_prim:
            # Find the active `other` segment at this volume and adopt
            # its slope/constant on the merged segment so the line at
            # `vol` equals `pf_other` and stays monotone with `other`.
            active = other[0]
            for oseg in other:
                if float(oseg.get("volume", 0.0)) <= vol:
                    active = oseg
                else:
                    break
            merged.append(
                {
                    "volume": vol,
                    "slope": float(active.get("slope", 0.0)),
                    "constant": float(active.get("constant", 0.0)),
                }
            )
        else:
            merged.append(dict(seg))
    return merged


def _cenpmax_range_to_point_slope(
    segments: List[Dict[str, float]], flow_ref: float, name: str
) -> List[Dict[str, float]]:
    """Convert a plpcenpmax.dat curve to gtopt production-factor segments.

    PLP's ``FPmaxvol`` reads the curve as range-based intercept form: on
    ``[volume_i, volume_i+1)``, ``Pmax = constant_i + slope_i * V``.
    gtopt's segments are point-slope (``constant`` = value at
    ``volume``) under a MIN envelope, so each constant becomes
    ``constant_i + slope_i * volume_i`` and everything is divided by
    ``flow_ref`` (MW -> MW/(m3/s)).

    A MIN envelope can only represent a concave, continuous curve.  A
    segment whose value at its breakpoint lies above the envelope of the
    earlier segments (an upward jump, e.g. CIPRESES 30 -> 89 MW) cannot
    be represented: the envelope keeps the lower value there, and a
    warning says so.
    """
    out: List[Dict[str, float]] = []
    worst: tuple[float, float, float] | None = None  # (gap, V, Pmax)
    worst_gap = 0.0
    convex_kink: tuple[float, float, float] | None = None  # (V, slope-, slope+)
    prev_slope: float | None = None
    for seg in sorted(segments, key=lambda s: float(s["volume"])):
        vol = float(seg["volume"])
        slope = float(seg["slope"])
        value = float(seg["constant"]) + slope * vol
        # A slope that increases is a convex kink: the curve stays
        # continuous, but the MIN envelope then follows the flatter line
        # above the breakpoint and the steeper one below it.
        if (
            convex_kink is None
            and prev_slope is not None
            and slope > prev_slope + 1e-9 * max(1.0, abs(prev_slope))
        ):
            convex_kink = (vol, prev_slope, slope)
        prev_slope = slope
        if out:
            # Tolerance: plpcenpmax breakpoints are continuous only to the
            # file's rounding (COLBUN / RALCO: <= 0.2 MW).
            gap = value - _eval_pf_envelope(out, vol) * flow_ref
            if gap > max(0.5, 1e-3 * abs(value)) and gap > worst_gap:
                worst_gap = gap
                worst = (gap, vol, value)
        out.append(
            {
                "volume": vol,
                "slope": slope / flow_ref,
                "constant": value / flow_ref,
            }
        )
    if worst is not None:
        _logger.warning(
            "plpcenpmax curve of '%s' is not concave (largest upward jump "
            "%.3f MW at V=%g hm3, PLP Pmax %.3f MW): the production-factor "
            "MIN envelope keeps the lower values there.",
            name,
            worst[0],
            worst[1],
            worst[2],
        )
    if convex_kink is not None:
        _logger.warning(
            "plpcenpmax curve of '%s' is not concave (slope rises from %g to "
            "%g MW/hm3 at V=%g hm3): the production-factor MIN envelope "
            "understates Pmax on both sides of that breakpoint.",
            name,
            convex_kink[1],
            convex_kink[2],
            convex_kink[0],
        )
    return out


def _merge_pf_envelopes(
    first: List[Dict[str, float]],
    second: List[Dict[str, float]],
) -> List[Dict[str, float]]:
    """Exact MIN of two point-slope MIN-envelope curves.

    ``min(min_i a_i(V), min_j b_j(V))`` is the MIN over the union of the
    segments, so the merged curve is the two lists together, sorted by
    volume.
    """
    return sorted(
        [dict(s) for s in first] + [dict(s) for s in second],
        key=lambda s: float(s.get("volume", 0.0)),
    )


class Waterway(TypedDict, total=False):
    """Represents a waterway connection between junctions in the hydro system.

    ``fmin`` / ``fmax`` accept either a numeric default (constant bound) or
    a string parquet column reference (``"fmin"`` / ``"fmax"``) when the
    bound is wired through a per-stage parquet schedule — see
    ``write_transit_pmin_parquet`` for the upgrade path.
    """

    uid: int
    name: str
    junction_a: str
    junction_b: str
    fmin: float | str
    fmax: float | str
    capacity: float
    fcost: float


class _JunctionRequired(TypedDict):
    """Required fields for Junction (always present)."""

    uid: int
    name: str
    drain: bool


class Junction(_JunctionRequired, total=False):
    """Represents a node in the hydro system.

    ``drain_capacity`` and ``drain_cost`` are optional (default +∞ / 0
    on the C++ side) and carry PLP's ``VertMax`` / ``CVert`` onto the
    junction-level drain column when the central's spillway target is
    the ocean — see ``JunctionLP::add_to_lp``.
    """

    drain_capacity: float
    drain_cost: float


class _FlowRequired(TypedDict):
    """Required fields for Flow (always present)."""

    uid: int
    name: str
    junction: str
    discharge: float | str


class Flow(_FlowRequired, total=False):
    """Represents a water discharge in the hydro system."""

    inflow_model: Dict[str, Any]
    independent_hydrology: bool


class _ReservoirRequired(TypedDict):
    """Required fields for Reservoir (always present)."""

    uid: int
    name: str
    junction: str
    eini: float
    efin: float
    emin: float | str
    emax: float | str
    capacity: float
    flow_conversion_rate: float


class _ReservoirOptional(TypedDict, total=False):
    """Optional fields for Reservoir.

    Split out of :class:`Reservoir` so ``_spillway_fields`` can return it:
    a ``**``-expanded item in a ``Reservoir`` literal must declare every
    non-required key the literal leaves unset (mypy ``extra_checks``),
    otherwise mypy cannot type-check keys the item might carry.
    """

    use_state_variable: bool
    fmin: float
    fmax: float
    spill_junction: str
    spillway_cost: float
    spillway_capacity: float
    spill_mode: str
    periodic_bounds: str | list[str]
    spill_crest: float
    annual_standing_loss: float
    soft_emin: list[float]
    soft_emin_cost: list[float]
    seepage: List[Dict[str, Any]]
    discharge_limit: List[Dict[str, Any]]
    production_factor: List[Dict[str, Any]]
    daily_cycle: bool
    efin_cost: float
    emin_ramp: str
    no_spill_reason: str


class Reservoir(_ReservoirRequired, _ReservoirOptional):
    """Represents a storage node in the hydro system.

    ``use_state_variable`` is optional: when set to ``False`` the reservoir
    state (energy level) is not linked across blocks, which models small /
    independent hydro reservoirs (PLP ``Hid_Indep='T'``).

    Energy scaling is now handled exclusively via the ``variable_scales``
    option in the planning options section (not per-element fields).

    ``fmin`` / ``fmax`` (extraction / storage-flow bounds) are *optional*:
    the reservoir construction site intentionally omits them so the C++
    ``ReservoirLP`` applies its own finite defaults (see the ``qe`` bounds
    note at the reservoir literal).  They are only ever emitted by
    downstream estimators that fill concrete topology-derived bounds.
    """


class Turbine(TypedDict, total=False):
    """Represents an energy conversion point in the hydro system.

    Connection mode is one of (mutually exclusive):

    * ``waterway`` — legacy: a pre-existing Waterway carries the flow.
    * ``junction_a`` (+ optional ``junction_b``) — built-in waterway
      mode: the Turbine owns its own flow arc, no Waterway needed.
      ``junction_b`` unset = terminal drain (no synthetic ocean Junction
      required).  When this mode is used, ``capacity`` (m³/s) caps the
      per-block water throughput on the built-in arc.
    """

    uid: int
    name: str
    generator: str
    waterway: str
    junction_a: str
    junction_b: str
    production_factor: float
    capacity: float


class ProductionFactorSegment(TypedDict):
    """One segment of a piecewise-linear efficiency curve."""

    volume: float
    slope: float
    constant: float


class ReservoirProductionFactor(TypedDict):
    """Volume-dependent turbine efficiency (PLP rendimiento).

    Maps reservoir volume to turbine conversion rate [MW·s/m³] via a
    piecewise-linear concave envelope.
    """

    uid: int
    name: str
    turbine: str
    reservoir: str
    mean_production_factor: float
    segments: List[ProductionFactorSegment]


class ReservoirSeepageSegment(TypedDict):
    """One segment of a piecewise-linear seepage curve."""

    volume: float
    slope: float
    constant: float


class _ReservoirSeepageRequired(TypedDict):
    """Required fields for ReservoirSeepage (always present)."""

    uid: int
    name: str
    waterway: str
    reservoir: str
    slope: float
    constant: float


class ReservoirSeepage(_ReservoirSeepageRequired, total=False):
    """Represents water seepage from a waterway into a reservoir.

    When ``segments`` is non-empty the piecewise-linear concave envelope
    is used: ``seepage(V) = slope_i × V + constant_i`` where the active
    segment is selected based on the current reservoir volume.  The LP
    constraint coefficients (slope on eini/efin columns and the constant RHS)
    are updated dynamically by ReservoirSeepageLP.

    ``slope`` and ``constant`` may be a scalar, an inline array (per-stage
    schedule), or a filename string referencing a Parquet schedule file.
    When ``segments`` is present these fields hold the mean/fallback values
    used before the first volume-dependent update.
    """

    segments: List[ReservoirSeepageSegment]


class ReservoirDischargeLimitSegment(TypedDict):
    """One segment of a piecewise-linear drawdown limit curve."""

    volume: float
    slope: float
    intercept: float


class _ReservoirDischargeLimitRequired(TypedDict):
    """Required fields for ReservoirDischargeLimit."""

    uid: int
    name: str
    waterway: str
    reservoir: str


class ReservoirDischargeLimit(_ReservoirDischargeLimitRequired, total=False):
    """Volume-dependent discharge limit for a reservoir.

    The LP constraint per stage is:
      qeh ≤ slope × V_avg + intercept
    where the active segment is selected by reservoir volume.
    """

    segments: List[ReservoirDischargeLimitSegment]


class HydroSystemOutput(TypedDict):
    """Output structure for hydro system JSON format."""

    junction_array: List[Junction]
    waterway_array: List[Waterway]
    flow_array: List[Flow]
    reservoir_array: List[Reservoir]
    turbine_array: List[Turbine]
    reservoir_seepage_array: List[Dict[str, Any]]
    reservoir_discharge_limit_array: List[Dict[str, Any]]
    reservoir_production_factor_array: List[Dict[str, Any]]
    flow_right_array: List[Dict[str, Any]]


def water_receiving_pasadas(
    central_parser: Optional[CentralParser],
    filemb_parser: Optional[FilembParser] = None,
    extrac_parser: Optional[ExtracParser] = None,
    eligible_names: Optional[Set[str]] = None,
) -> Set[str]:
    """Names of PLP pure run-of-river (``pasada``) centrals fed by other water.

    A PLP ``pasada`` central has no water balance row: its flow column is
    bounded by its own stochastic inflow (``Afluen`` / plpaflce.dat) only
    (``genmatpd.f``: ``EstocColInd`` = the pasada columns, the inflow rows
    ``EstocFilaInd`` exist only for embalse + serie centrals).  Water that
    another element sends to a pasada therefore never reaches its balance
    in PLP: ``GenPDFilAi`` (``genpdfil.f``) adds the filtration of
    ``plpfilemb.dat`` only to the embalse and serie balance rows, and
    ``GenPDCenA`` (``genpdcen.f``) wires ``SerHid`` / ``SerVer`` the same
    way.  The water is lost and the pasada keeps only its own inflow.

    gtopt models such a central physically: it gets its own junction and
    a turbine drawing from it (``JunctionWriter``), so the filtration /
    upstream discharge it receives is what it can turbine, and its
    generation is tied to that water.  Without the junction the central
    was emitted as a plain generator (free ``PotMax`` when its own inflow
    is 0, e.g. PRADO4 below PRADO's filtration) and the received water had
    to be sent to a synthetic drain.

    A pasada receives water when it is

    * the receiving central of a ``plpfilemb.dat`` filtration,
    * the downstream central of a ``plpextrac.dat`` extraction, or
    * the ``SerHid`` / ``SerVer`` target of another central.

    Only centrals with a bus (``bus > 0``, i.e. a generator to tie the
    water to) are returned, and only those in ``eligible_names`` when it
    is given (the pasadas routed to the hydro path, not solar / wind
    profile plants).
    """
    if central_parser is None:
        return set()
    pasadas = {
        str(c["name"]): c
        for c in central_parser.centrals_of_type.get("pasada", []) or []
        if int(c.get("bus", 0) or 0) > 0
        and (eligible_names is None or str(c["name"]) in eligible_names)
    }
    if not pasadas:
        return set()
    by_number = {int(c["number"]): name for name, c in pasadas.items()}
    out: Set[str] = set()
    for c in central_parser.centrals:
        for key in ("ser_hid", "ser_ver"):
            target = by_number.get(int(c.get(key, 0) or 0))
            if target is not None and target != c["name"]:
                out.add(target)
    if filemb_parser is not None:
        for entry in filemb_parser.seepages:
            if str(entry.get("central")) in pasadas:
                out.add(str(entry["central"]))
    if extrac_parser is not None:
        for entry in extrac_parser.extracs:
            if str(entry.get("downstream")) in pasadas:
                out.add(str(entry["downstream"]))
    return out


class JunctionWriter(BaseWriter):
    """Converts central plant data to hydro system JSON format for GTOPT."""

    # Reservoirs whose storage-drain (spillway) column must NEVER be
    # activated.  ELTORO (Laguna del Laja) has NO spill and NO rebalse (owner
    # rule): no storage drain, no ``_ver`` arc, no source self-drain and no
    # spill_junction; its water leaves only through the turbine and the
    # seepage (``filt_ELTORO``) arcs.  Every OTHER reservoir gets the drain ENABLED
    # (``spillway_cost = 0`` emitted, ``spillway_capacity`` omitted → C++
    # +6000 m³/s default).  Mirrors plexos2gtopt's ``build_reservoir_array``.
    # Data-driven: the CEN rows of ``no_spill_by_design.csv`` (the same
    # table stamps ``Reservoir.no_spill_reason``).
    _DRAIN_KILLED_RESERVOIRS = frozenset(_NO_SPILL_BY_DESIGN)

    def __init__(  # pylint: disable=too-many-arguments
        self,
        central_parser: Optional[CentralParser] = None,
        stage_parser: Optional[StageParser] = None,
        aflce_parser: Optional[AflceParser] = None,
        extrac_parser: Optional[ExtracParser] = None,
        manem_parser: Optional[ManemParser] = None,
        cenre_parser: Optional[CenreParser] = None,
        cenfi_parser: Optional[CenfiParser] = None,
        filemb_parser: Optional[FilembParser] = None,
        ralco_parser: Optional[RalcoParser] = None,
        minembh_parser: Optional[MinembhParser] = None,
        vrebemb_parser: Optional[VrebembParser] = None,
        plpmat_parser: Optional[Any] = None,
        cenpmax_parser: Optional[CenpmaxParser] = None,
        mance_parser: Optional[ManceParser] = None,
        block_parser: Optional[BlockParser] = None,
        options: Optional[Dict[str, Any]] = None,
        water_value_resolver: Optional[WaterValueResolver] = None,
    ) -> None:
        """Initialize hydro system writer.

        Args:
            central_parser: Parser for central plant data
            stage_parser: Parser for stage data
            aflce_parser: Parser for inflow data
            extrac_parser: Parser for extraction data
            manem_parser: Parser for reservoir maintenance schedules
            cenre_parser: Parser for reservoir efficiency (plpcenre.dat)
            cenfi_parser: Parser for seepage data (plpcenfi.dat)
            filemb_parser: Parser for primary PLP seepage model
                (plpfilemb.dat); takes precedence over cenfi_parser when
                both are present.
            ralco_parser: Parser for drawdown limit data (plpralco.dat).
            minembh_parser: Parser for soft minimum volume constraints
                (plpminembh.dat).
            cenpmax_parser: Parser for volume-dependent turbine Pmax curves
                (plpcenpmax.dat).  Ignored by default
                (``cenpmax_mode = off``); ``discharge_limit`` pins the
                turbine flow cap to ``PotMax / Rendi`` and emits a turbine
                ReservoirDischargeLimit, ``production_factor`` a scaled
                ReservoirProductionFactor.
            options: Configuration options for the writer
        """
        super().__init__(central_parser, options)
        self.stage_parser = stage_parser
        self.aflce_parser = aflce_parser
        self.extrac_parser = extrac_parser
        self.manem_parser = manem_parser
        self.cenre_parser = cenre_parser
        self.cenfi_parser = cenfi_parser
        self.filemb_parser = filemb_parser
        self.ralco_parser = ralco_parser
        self.minembh_parser = minembh_parser
        self.vrebemb_parser = vrebemb_parser
        self.plpmat_parser = plpmat_parser
        self.cenpmax_parser = cenpmax_parser
        self.mance_parser = mance_parser
        self.block_parser = block_parser
        # Optional auto water-shortfall pricing helper.  When the
        # resolver's ``is_active`` is True, ``_apply_soft_storage_bounds``
        # consults it instead of ``_resolve_storage_bound_cost``.  The
        # canonical caller (``_writer_hydro``) always passes an
        # instance, but for direct callers we self-construct one when
        # the unified-pricing pipeline is gated on (auto flag set or an
        # explicit ``--water-fail-cost`` override is present).
        opts = self.options or {}
        _wvr_gate = bool(opts.get("auto_water_fail_cost")) or (
            opts.get("water_fail_cost") is not None
        )
        self._water_value_resolver: Optional[WaterValueResolver] = (
            water_value_resolver
            if water_value_resolver is not None or not _wvr_gate
            else WaterValueResolver(
                central_parser=central_parser,
                cenre_parser=cenre_parser,
                options=self.options,
            )
        )
        self._embed_reservoir_constraints = bool(
            self.options.get("embed_reservoir_constraints", False)
        )
        # ``--drop-spillway-waterway`` (default False, opt-in): when on,
        # suppress every ``_ver`` (spillway / vert) waterway emission and
        # mark the central's own junction as ``drain = True`` so excess
        # water leaves the system as a junction-level loss to the ocean.
        # The tradeoff is physical accuracy: PLP routes spill to a
        # downstream central when ``ser_ver > 0`` (the water can be
        # re-used), and charges per-flow ``fcost`` (CVert / Costo de
        # Rebalse) on the spill.  Dropping the arc loses the routing AND
        # the cost — all spillover becomes a free leak — but in exchange
        # every ``_ver`` arc and its associated ``fcost`` disappears from
        # the LP, which improves scaling and removes a class of spurious
        # binding-bound duals.
        #
        # Default flipped to False after the a large hydrothermal case investigation
        # (2026-04-28) showed the suppress-mode topology was implicated
        # in the SDDP elastic-cut degeneracy chain at LMAULE / ELTORO.
        # PLP-faithful spillway topology (``_ver`` waterway + per-flow
        # cost) is the safer default; opt into suppress mode only when
        # LP scaling outweighs routing fidelity for the case at hand.
        self._drop_spillway_waterway = bool(
            self.options.get("drop_spillway_waterway", False)
        )
        # ``--vrebemb-as-sink`` (default False, opt-in): for centrals in
        # plpvrebemb.dat, route ``_ver`` to a synthetic ``<name>_ocean``
        # drain and drop ``fmax``/``fcost``.  Restores PLP's qrb
        # (sink-bound, costed) rebalse semantics — PLP subtracts qrb from
        # end-of-stage storage WITHOUT adding it back at any downstream
        # junction, so the parallel-pipe ``_ver → ser_ver`` model gtopt
        # used previously can generate "fictitious water" feeding
        # downstream demand via cap arbitrage.  Non-vrebemb centrals are
        # untouched.  ``--drop-spillway-waterway`` still wins (early
        # return), see ``_process_central``.
        self._vrebemb_as_sink = bool(self.options.get("vrebemb_as_sink", False))
        # ``--plp-spill-costs`` (default False, opt-in): price the reservoir
        # storage-drain column at the RAW plpvrebemb ``Costo de Rebalse``
        # (fallback plpmat ``CVert``) instead of 0.  PLP-parity only: PLP's
        # ``FO(qrb) = CostoReb·edur/(ScaleObj·FactTasa)`` (genpdreb.f) is
        # unit-identical to gtopt's ``spillway_cost·duration·discount /
        # scale_objective`` — both $/(m³/s·h) — so the price passes through
        # unscaled and WITHOUT the ``--spillway-cost-cap`` clamp.  Default
        # OFF because a priced drain inflates the reservoir energy-balance
        # duals (marginal water values) wherever spill is active.  See
        # ``_spillway_fields`` / ``_plp_spill_cost``.
        self._plp_spill_costs = bool(self.options.get("plp_spill_costs", False))
        # ``--spill-destination`` (default ``sink``): where reservoir spill
        # goes.  ``sink``: the drain is NOT routed to PLP's ``ser_ver``
        # junction — spilled water leaves the system at zero cost, so spill
        # can never feed a downstream plant past a capped outlet (the
        # "Ralco bypass").  ``downstream`` restores the PLP ``qv`` chain
        # (``spill_junction`` = ser_ver) and the CVert-priced ``_ver`` arc of
        # ``VertMax > 0`` reservoirs.  ``--spill-downstream NAMES`` routes
        # listed reservoirs downstream under ``sink`` (documented reasons).
        self._spill_destination = str(
            self.options.get("spill_destination", "sink") or "sink"
        )
        spill_down = self.options.get("spill_downstream")
        if isinstance(spill_down, (list, tuple)):
            spill_down = ",".join(spill_down)
        self._spill_downstream: set[str] = {
            _spillway_key(name) for name in split_names(spill_down)
        }
        # ``--spill-mode`` (default ``free``): ``Reservoir.spill_mode`` of
        # every reservoir with a drain; ``overflow`` / ``overflow_mip`` also
        # map plpvrebemb ``VolReb`` to ``spill_crest``.
        self._spill_mode = str(self.options.get("spill_mode", "free") or "free")
        # ``--spillway-capacity`` (default ``source``): explicit
        # ``spillway_capacity`` on every drain (VertMax, cited table, then the
        # 6000 m3/s fallback); ``none`` keeps the legacy implicit C++ default.
        self._spillway_capacity_mode = str(
            self.options.get("spillway_capacity", "source") or "source"
        )
        self._spillway_fallback: list[str] = []
        # ``--pehuenche-spill-route`` (default ``direct``): PEHUENCHE's spill
        # goes straight to the COLBUN junction (Melado -> Maule -> Colbun)
        # instead of PLP's SerVer CMNTronco node, which could feed the Maule
        # Norte canal plants (BPasoNevado) that real Melado spill never
        # reaches.  ``plp`` keeps the SerVer routing.
        self._pehuenche_spill_route = str(
            self.options.get("pehuenche_spill_route", "direct") or "direct"
        )
        # ``--cipreses-outlet`` (default ``river``): ``river`` models the
        # reservoir's non-turbine release as an uncapped bottom-outlet
        # waterway to the river (PLP SerVer, B_C_Isla) and makes the drain
        # an overflow spillway (owner decision 2026-12-23); ``capped`` caps
        # that outlet at a cited capacity (data/cl_outlet_capacity.csv);
        # ``plp`` keeps the drain as the release.
        self._cipreses_outlet = str(
            self.options.get("cipreses_outlet", "river") or "river"
        )
        # ``--daily-cycle-reservoirs``: embalses without a volume state.
        self._daily_cycle_reservoirs = daily_cycle_names(
            self.options.get("daily_cycle_reservoirs")
        )
        # Centrals whose gen Waterway is needed downstream by
        # ``pmin_flowright_writer`` (FlowRight attached to waterway uid)
        # or by ``_ror_reservoir_spec`` (reservoir at gen_waterway's
        # junction_a).  These cannot be migrated to the built-in
        # Turbine waterway because the downstream consumers grep the
        # waterway by name.  Resolved lazily — empty when neither
        # ``--pmin-as-flowright`` nor a whitelist is set.
        self._pmin_flowright_centrals: frozenset[str] = (
            self._resolve_pmin_flowright_centrals()
        )
        # Centrals that are the SOURCE of a plpcenfi seepage reference
        # their own ``_gen`` Waterway by name (see ``_process_seepages``),
        # and ``ReservoirSeepage`` has no built-in-turbine variant (only a
        # ``waterway`` field — see ``reservoir_seepage.hpp``).  Such
        # centrals must keep their legacy ``_gen`` Waterway, so they are
        # excluded from the built-in Turbine migration.  Only relevant
        # when plpcenfi is the ACTIVE seepage source (plpfilemb, when
        # present, takes precedence and synthesises independent ``filt_``
        # waterways that never touch the gen arc).
        self._cenfi_seepage_source_centrals: frozenset[str] = frozenset()
        if self.filemb_parser is None and self.cenfi_parser is not None:
            self._cenfi_seepage_source_centrals = frozenset(
                str(entry["name"]) for entry in self.cenfi_parser.seepages
            )
        self._waterway_counter = 0
        self._ocean_junction_counter = 0
        # Counter for terminal turbine centrals (bus > 0, ser_hid = 0,
        # not an RoR-promotion candidate) that use the gtopt
        # ``Turbine.junction_a`` built-in waterway, eliding one
        # synthetic ``<central>_ocean`` Junction + one ``<central>_gen``
        # Waterway each.  Reported via ``_logger.info`` at the end of
        # ``to_json_array``.
        self._builtin_turbine_waterway_count: int = 0
        self._junction_names: dict[int, str] = {}
        # Pasada centrals given a junction + turbine because they receive
        # water (filled by ``to_json_array``; ``process_flow_turbines``
        # skips them).
        self.pasada_junction_names: Set[str] = set()
        self._skipped_isolated: list[str] = []
        self._referenced_junctions: set[int] = set()
        # Counter for PLP "no limit" sentinels normalised on gen and ver
        # waterways (see ``_is_plp_no_limit``).  Logged once at end of
        # ``to_json_array`` so the user can see how many spurious bounds
        # were dropped — improves LP scaling.
        self._plp_no_limit_count: int = 0
        # plpcenpmax three-way check rows (``_check_cenpmax``).
        self.cenpmax_check_rows: List[Dict[str, Any]] = []
        # Counter for waterway emissions skipped because PLP shipped
        # ``VertMax = 0`` (or otherwise ended up with fmin = fmax = 0).
        # The corresponding LP column would be hard-pinned to zero and
        # collapsed by solver presolve; dropping it at emission time
        # keeps the Waterway parquet honest and removes false-positive
        # validator noise.  Logged once at end of ``to_json_array``.
        self._dead_zero_waterway_count: int = 0
        # Counter + name list for ``_ver`` spillway arcs dropped in the
        # post-pass that collapses the parallel-arc duplicate when a
        # ``filt_*`` seepage waterway shares the same (junction_a,
        # junction_b) pair (e.g. ELTORO_ver_37_38 ⇄ filt_ELTORO_37_38
        # both routing to ABANICO).  Reported via ``_logger.info`` at
        # the end of ``to_json_array``.
        self._seepage_redundant_spillway_count: int = 0
        self._seepage_redundant_spillway_names: list[str] = []
        # Seepage receiving junctions given a free drain (see
        # ``_ensure_seepage_outlets``).
        self._seepage_drain_names: list[str] = []
        # Gen waterways of transit centrals (``bus = 0``) that have
        # plpmance.dat per-stage flow envelopes.  These centrals have
        # no generator entry to consume Generator/pmin.parquet, so we
        # mirror the per-stage bound onto Waterway/fmin.parquet +
        # Waterway/fmax.parquet keyed by gen-waterway uid.  See
        # ``_write_transit_waterway_bounds``.  Each entry is
        # ``(central_id, gen_waterway_uid, central_name, gen_waterway_dict)``;
        # the dict reference lets us upgrade ``fmin``/``fmax`` to
        # column refs only AFTER the parquet write decides which
        # columns survive (ManceWriter drops cols matching the static
        # fill).
        self._transit_gen_waterways: list[tuple[int, int, str, "Waterway"]] = []
        # Resolved at the start of to_json_array() from --ror-as-reservoirs*
        # options.  Maps promoted central name -> RorSpec (vmax_hm3 +
        # production_factor override).
        self._ror_reservoir_spec: dict[str, RorSpec] = {}
        # Populated at the start of to_json_array() from filemb + central
        # parsers; used to suppress the parallel spillway arc when a
        # seepage already wires the same (source, target) reservoir pair.
        self._seepage_target_pairs: set[tuple[int, int]] = set()

    @property
    def central_parser(self) -> CentralParser:
        """Get the central parser instance."""
        return cast(CentralParser, self.parser)

    def _resolve_pmin_flowright_centrals(self) -> frozenset[str]:
        """Return the set of centrals destined for FlowRight attachment.

        Mirrors :func:`pmin_flowright_writer.resolve_whitelist` but
        returns a frozenset for O(1) membership tests.  These centrals
        must keep their gen Waterway (used as the FlowRight's
        ``waterway`` reference) — the built-in Turbine waterway
        optimization skips them.
        """
        spec = self.options.get("pmin_as_flowright") if self.options else None
        if spec is None:
            return frozenset()
        # Defer to the canonical resolver in pmin_flowright_writer.
        from ._parsers import DEFAULT_PMIN_FLOWRIGHT_FILE  # noqa: PLC0415
        from .pmin_flowright_writer import resolve_whitelist  # noqa: PLC0415

        try:
            names = resolve_whitelist(
                str(spec), default_csv=DEFAULT_PMIN_FLOWRIGHT_FILE
            )
        except (FileNotFoundError, ValueError):
            # Caller will surface the error when pmin_flowright_writer
            # actually runs — here we just stay conservative and skip
            # the optimization (empty set means every terminal turbine
            # keeps its legacy gen-Waterway, same as pre-change).
            return frozenset()
        return frozenset(names)

    def _create_waterway(
        self,
        source_name: str,
        source_id: int,
        target_id: int,
        fmin: float = 0.0,
        fmax: Optional[float] = None,
        capacity: Optional[float] = None,
        fcost: Optional[float] = None,
    ) -> Optional[Waterway]:
        """Create a waterway connection between two junctions.

        Uses the junction name map (built during to_json_array) to
        resolve numeric IDs to names. Falls back to the numeric ID
        for ocean junctions that aren't in the map yet.

        ``fcost`` (optional) sets a per-flow cost on the waterway; LP
        objective gets ``fcost · waterway_flow · block_duration`` per
        block.  Used to model PLP's ``qrb`` (rebalse) penalty on `_ver`
        arcs from ``plpvrebemb.dat``.

        Dead-zero suppression: when both ``fmin`` and ``fmax`` are
        explicitly ``0.0`` the waterway column is hard-pinned to 0
        (the solver's presolve would collapse it anyway).  PLP
        encodes this for centrals with ``VertMax = 0`` ("no spill
        allowed") — e.g. ``FILT_CIPRESES_ver_7_8`` on the CEN65
        2-year case.  Skip the emission entirely so the JSON doesn't
        ship LP no-ops that confuse the validator and bloat the
        Waterway parquet count without contributing a single row to
        the LP.
        """
        if target_id == 0:
            return None

        if fmax == 0.0 and (fmin or 0.0) == 0.0:
            self._dead_zero_waterway_count += 1
            _logger.debug(
                "skipping dead-zero waterway '%s_%d_%d' "
                "(fmin = fmax = 0; PLP VertMax = 0)",
                source_name,
                source_id,
                target_id,
            )
            return None

        self._waterway_counter += 1
        ja_name = self._junction_names.get(source_id, str(source_id))
        jb_name = self._junction_names.get(target_id, str(target_id))
        waterway: Waterway = {
            "uid": self._waterway_counter,
            "name": f"{source_name}_{source_id}_{target_id}",
            "junction_a": ja_name,
            "junction_b": jb_name,
            "fmin": fmin,
        }

        if fmax is not None:
            waterway["fmax"] = fmax
        if capacity is not None:
            waterway["capacity"] = capacity
        if fcost is not None:
            waterway["fcost"] = fcost

        return waterway

    def to_json_array(
        self, items: Optional[List[Dict[str, Any]]] = None
    ) -> List[Dict[str, Any]]:
        """Convert central plant data to hydro system JSON format.

        Args:
            items: Optional list of central plants to process. If None,
                   uses embalse and serie type plants from central_parser.

        Returns:
            List containing single hydro system dictionary with all elements
        """
        parquet_cols = self._write_parquet_files()

        central_parser = self.central_parser

        # Get default items if none provided
        if items is None and central_parser:
            items = (
                central_parser.centrals_of_type.get("embalse", [])
                + central_parser.centrals_of_type.get("serie", [])
            ) or []
            # In full-hydro mode, pasada centrals get junctions+waterways.
            # In flow-turbine mode, they're handled separately (no
            # junctions) -- except the pasadas that RECEIVE water from
            # another element (plpfilemb filtration, plpextrac extraction,
            # SerHid / SerVer): those get a junction + turbine here so the
            # received water is what they can turbine (see
            # ``water_receiving_pasadas``).
            pasada_mode = self.options.get("pasada_mode", "flow-turbine")
            pasadas = central_parser.centrals_of_type.get("pasada", []) or []
            if pasada_mode == "hydro":
                items = items + [c for c in pasadas if c.get("bus", 0) > 0]
            else:
                hydro_names = self.options.get("_pasada_hydro_names")
                self.pasada_junction_names = water_receiving_pasadas(
                    central_parser,
                    self.filemb_parser,
                    self.extrac_parser,
                    eligible_names=(None if hydro_names is None else set(hydro_names)),
                )
                if self.pasada_junction_names:
                    _logger.info(
                        "pasada: %d run-of-river central(s) receive "
                        "filtration / upstream water and get a junction + "
                        "turbine: %s",
                        len(self.pasada_junction_names),
                        ", ".join(sorted(self.pasada_junction_names)),
                    )
                    items = items + [
                        c for c in pasadas if c["name"] in self.pasada_junction_names
                    ]

        if not items:
            return []

        # Build number→name map for junction name references.
        # This lets _create_waterway resolve numeric IDs to names.
        self._junction_names = {}
        for c in items:
            self._junction_names[c["number"]] = c["name"]

        # Resolve --ror-as-reservoirs selection against the CSV whitelist
        # and the subset of eligible centrals currently in ``items``.
        self._ror_reservoir_spec = self._load_ror_reservoir_spec(items)

        system: HydroSystemOutput = {
            "junction_array": [],
            "waterway_array": [],
            "flow_array": [],
            "reservoir_array": [],
            "turbine_array": [],
            "reservoir_seepage_array": [],
            "reservoir_discharge_limit_array": [],
            "reservoir_production_factor_array": [],
            "flow_right_array": [],
        }

        # Track isolated centrals that were skipped
        self._skipped_isolated = []
        # Reset PLP no-limit sentinel counter for this conversion run.
        self._plp_no_limit_count = 0
        self.cenpmax_check_rows = []
        self._spillway_fallback = []
        # Reset built-in Turbine waterway counter for this run.
        self._builtin_turbine_waterway_count = 0
        # Reset dead-zero waterway suppression counter for this run.
        self._dead_zero_waterway_count = 0
        # Reset seepage-redundant-spillway suppression state for this run.
        self._seepage_redundant_spillway_count = 0
        self._seepage_drain_names = []
        self._seepage_redundant_spillway_names = []
        # Log precedence interaction once: ``--drop-spillway-waterway``
        # suppresses every ``_ver`` arc, so ``--vrebemb-as-sink`` is a
        # no-op when both flags are on.
        if self._drop_spillway_waterway and self._vrebemb_as_sink:
            _logger.info(
                "--vrebemb-as-sink is a no-op when "
                "--drop-spillway-waterway is on; the spillway-suppress "
                "mode takes precedence (no ``_ver`` arcs are emitted)."
            )

        # Build set of junction numbers referenced as downstream targets by
        # other centrals.  A central with ser_hid=0/ser_ver=0 that IS referenced
        # by others acts as a drain/sink junction and must NOT be skipped.
        self._referenced_junctions = set()
        for c in items:
            hid = c.get("ser_hid", 0)
            ver = c.get("ser_ver", 0)
            if hid > 0:
                self._referenced_junctions.add(hid)
            if ver > 0:
                self._referenced_junctions.add(ver)

        # Build the set of (source_central_id, target_central_id) pairs that
        # WILL be covered by a seepage waterway emitted later by
        # ``_process_seepages_filemb`` / ``_process_seepages``.  Used by
        # ``_process_central`` to short-circuit emission of an operationally
        # redundant ``_ver`` spillway arc whose endpoints coincide with the
        # upcoming seepage arc (e.g. ELTORO on the CEN65 2-year case: PLP's
        # ``ser_ver = ABANICO`` matches the plpfilemb seepage target
        # ``ABANICO`` exactly, so without this guard the LP gets two
        # parallel free arcs ELTORO → ABANICO).  The seepage arc is the
        # PLP-faithful one (its piecewise volume function carries the
        # forced flow); the spillway arc has nothing left to contribute
        # under ``--auto-water-fail-cost`` defaults.
        self._seepage_target_pairs = set()
        if self.filemb_parser and central_parser:
            for entry in self.filemb_parser.seepages:
                src = central_parser.get_central_by_name(entry["embalse"])
                dst = central_parser.get_central_by_name(entry["central"])
                if src is not None and dst is not None:
                    self._seepage_target_pairs.add(
                        (int(src["number"]), int(dst["number"]))
                    )
        elif self.cenfi_parser and central_parser:
            for entry in self.cenfi_parser.seepages:
                src = central_parser.get_central_by_name(entry["name"])
                dst = central_parser.get_central_by_name(entry["reservoir"])
                if src is not None and dst is not None:
                    self._seepage_target_pairs.add(
                        (int(src["number"]), int(dst["number"]))
                    )

        # Process central plants
        for central in items:
            self._process_central(central, system, central_parser)

        # Process reservoirs
        if central_parser:
            self._process_reservoirs(system, central_parser, parquet_cols)
            # `_apply_soft_emin` / `_apply_soft_storage_bounds` populate
            # `reservoir["soft_emin"]` / `reservoir["soft_emin_cost"]` as
            # per-stage Python lists.  gtopt's `OptTBRealFieldSched`
            # variant accepts only scalar / 2-D / FileSched, so a 1-D
            # inline list trips a strict-parse error
            # ("Expected array type to begin with '['").  Promote each
            # populated list into a `Reservoir/soft_emin*.parquet`
            # file-schedule reference, matching the existing
            # `Reservoir/emin.parquet` / `emax.parquet` pattern.
            self._promote_reservoir_soft_emin_to_parquet(system)

        # Process extraction plants
        if self.extrac_parser and central_parser:
            self._process_extractions(system, central_parser)

        # Process seepage data (plpfilemb.dat takes precedence over plpcenfi.dat)
        if self.filemb_parser and central_parser:
            self._process_seepages_filemb(system, central_parser)
        elif self.cenfi_parser and central_parser:
            self._process_seepages(system, central_parser)

        # Process drawdown limit data (plpralco.dat)
        if self.ralco_parser and central_parser:
            self._process_reservoir_discharge_limits(system, central_parser)

        # Process reservoir efficiency data (plpcenre.dat)
        if self.cenre_parser and central_parser:
            self._process_reservoir_efficiencies(system)

        # Volume-dependent turbine Pmax curves (plpcenpmax.dat): ignored by
        # default (--cenpmax-mode off); see ``_process_cenpmax``.
        if self.cenpmax_parser and central_parser:
            self._process_cenpmax(system)

        # Per-stage flow envelope (fmin/fmax) on gen waterways of
        # transit-only centrals (``bus = 0`` AND has plpmance.dat).
        self._write_transit_waterway_bounds()

        # Forced seepage must always have somewhere to go: a seepage
        # receiving junction whose outlets cannot carry q(V) turns the
        # outlet capacity into a cap on the source reservoir volume.
        self._ensure_seepage_outlets(system)

        if self._spillway_fallback:
            _logger.info(
                "spillway_capacity: %d reservoir(s) without PLP VertMax or a "
                "cited spillway capacity use the %g m3/s fallback: %s",
                len(self._spillway_fallback),
                SPILLWAY_CAPACITY_FALLBACK,
                ", ".join(self._spillway_fallback),
            )

        if self._plp_no_limit_count > 0:
            _logger.info(
                "Normalised %d PLP 'no limit' sentinel(s) (>= %g) on gen+ver "
                "waterway bounds — improves LP scaling.",
                self._plp_no_limit_count,
                _PLP_NO_LIMIT_SENTINEL,
            )

        if self._builtin_turbine_waterway_count > 0:
            _logger.info(
                "Built-in Turbine waterway: emitted %d terminal turbine "
                "central(s) with Turbine.junction_a (no synthetic "
                "<central>_ocean Junction + <central>_gen Waterway pair)",
                self._builtin_turbine_waterway_count,
            )

        if self._dead_zero_waterway_count > 0:
            _logger.info(
                "Suppressed %d dead-zero waterway(s) (PLP VertMax = 0 — "
                "the LP column would be pinned to 0 and collapsed by "
                "solver presolve anyway).",
                self._dead_zero_waterway_count,
            )

        if self._seepage_redundant_spillway_count > 0:
            _logger.info(
                "Suppressed %d _ver spillway arc(s) whose endpoints "
                "coincide with a filt_* seepage waterway and carry no "
                "extra constraint (operationally-redundant parallel "
                "free arc): %s",
                self._seepage_redundant_spillway_count,
                ", ".join(self._seepage_redundant_spillway_names),
            )

        return [cast(Dict[str, Any], system)]

    def _process_central(
        self,
        central: Dict[str, Any],
        system: HydroSystemOutput,
        _central_parser: CentralParser,
    ) -> None:
        """Process a single central into hydro system elements.

        For ``embalse`` centrals whose PLP ``ser_hid`` field is 0 (generation
        waterway has no modelled downstream junction — the water discharges
        directly to the sea / river mouth), a synthetic drain junction is
        created regardless of ``bus``:

            <central_name>_ocean   uid = _OCEAN_UID_OFFSET + N   drain = True

        This ensures the hydro topology (junction, waterway, reservoir, flow)
        is always complete for every embalse.  An embalse with ``bus <= 0``
        operates as a hydro dam only — no turbine or generator is created.

        When ``ser_ver`` is 0 (no spillway downstream junction) the central's
        own junction is flagged ``drain = True`` so excess water can leave the
        system without an explicit spillway waterway.
        """
        central_id = central["number"]
        central_name = central["name"]
        central_type = central.get("type", "serie")

        # **Irrigation-diversion centrals** — ``serie`` transit centrals that
        # divert water OUT of the river for irrigation while ALSO returning a
        # remainder downstream via their ``ser_ver`` arc.  Signature (matches
        # RieSur123SCDZ / RIEGZACO / RieSaltos on the CEN65 2-year case):
        # ``bus == 0`` (no electrical outlet), ``ser_hid == 0`` (the gen arc
        # has no PLP downstream junction, so it would otherwise collapse into
        # a *free* source self-drain), and ``ser_ver > 0`` (a real ``_ver``
        # return arc exists).  The diverted water is a consumptive offtake,
        # not a costless spill, so for these we (1) gate the gen-path source
        # self-drain OFF and (2) emit a consumptive FlowRight on the central's
        # own junction (see the emission block below).
        is_irrigation_diversion = (
            central_type in ("serie",)
            and int(central.get("bus", 0) or 0) == 0
            and int(central.get("ser_hid", 0) or 0) == 0
            and int(central.get("ser_ver", 0) or 0) > 0
        )

        # Skip truly isolated serie/pasada centrals: bus<=0, no outgoing
        # waterways (ser_hid=0 AND ser_ver=0), AND not referenced as a
        # downstream target by any other central.  Centrals that ARE
        # referenced act as drain/sink junctions receiving water from
        # upstream and must be kept.
        if central_type in ("serie", "pasada"):
            if (
                central.get("bus", 0) <= 0
                and central.get("ser_hid", 0) == 0
                and central.get("ser_ver", 0) == 0
                and central_id not in self._referenced_junctions
            ):
                self._skipped_isolated.append(central_name)
                _logger.debug(
                    "Skipping isolated %s central '%s' (bus<=0, no waterways,"
                    " not referenced by others)",
                    central_type,
                    central_name,
                )
                return

        # Create waterways from the PLP ser_hid / ser_ver connections.
        #
        # **Generation waterway flow cap** (``fmax = PotMax / Rendi``).
        # PLP enforces the central's max water throughput indirectly
        # via the generator's ``PotMax`` (MW) and ``Rendi`` (MW per
        # m³/s).  The same physical cap must apply to the equivalent
        # gtopt waterway, otherwise the LP can drain the upstream
        # reservoir at any rate.  Symptom on the full CEN PLP case: LMAULE
        # (``PotMax=100``, ``Rendi=1.0``, ``Genera=2`` → no electrical
        # turbine on the gtopt side, so the cap previously fell out
        # of the cenpmax-based emission path) drained from 657 Hm³
        # to 0 in a single stage, vs PLP keeping it 115-758 Hm³ all
        # year.  Emitting ``fmax = PotMax / Rendi`` here makes the
        # cap independent of whether a turbine entry will be created
        # downstream (``bus > 0`` path), so transit-only centrals
        # (``Genera=2``, ``bus=0``) still get the right physical
        # bound.  ``cenpmax`` consumers later override this with the
        # volume-dependent flow cap when applicable.
        gen_pot_max = float(central.get("pmax", 0.0) or 0.0)
        gen_rendi = float(central.get("efficiency", 0.0) or 0.0)
        gen_fmax: Optional[float] = None
        if gen_pot_max > 0.0 and gen_rendi > 0.0:
            # PLP encodes "no PotMax cap" as a sentinel ≥ 9000 MW.  Treat
            # it as unspecified so the gen waterway stays unbounded —
            # otherwise a 9999 MW PotMax with Rendi=1.0 would emit a
            # literal fmax=9999 m³/s upper bound, inflating LP kappa.
            if _is_plp_no_limit(gen_pot_max):
                self._plp_no_limit_count += 1
            else:
                gen_fmax = gen_pot_max / gen_rendi
        # **Built-in Turbine waterway eligibility** — computed BEFORE the
        # gen Waterway so the synthetic ``<central>_gen`` arc is never
        # created for eligible centrals.  A reservoir/serie/pasada central
        # connected to a bus carries its generation flow on the Turbine
        # itself: ``junction_a`` = its own junction, ``junction_b`` = the
        # downstream ``ser_hid`` junction when one exists (terminal plants
        # leave ``junction_b`` unset).  This mirrors the plexos2gtopt
        # built-in turbines exactly — one flow column per unit, no penstock
        # Waterway clone, no ``<central>_ocean`` Junction.
        #
        # The excluded cases keep the legacy ``_gen`` Waterway because a
        # downstream consumer greps it by name:
        #   * ``--ror-as-reservoirs`` promotion (reservoir anchored on the
        #     gen Waterway's junction_a);
        #   * ``bus == 0`` transit-only centrals (no Turbine entry; their
        #     per-stage plpmance bounds bind onto the Waterway uid);
        #   * plpcenfi seepage source centrals (``ReservoirSeepage`` has a
        #     ``waterway`` ref only — no built-in-turbine variant);
        #   * TERMINAL ``--pmin-as-flowright`` centrals (``ser_hid = 0``):
        #     the FlowRight attaches to the discharge ``junction_b``, which
        #     a terminal built-in turbine does not carry — so they keep the
        #     gen→ocean Waterway whose junction_b the FlowRight needs.
        #     Non-terminal pmin-flowright centrals migrate freely: their
        #     discharge ``junction_b`` is carried directly on the Turbine.
        is_terminal = int(central.get("ser_hid", 0) or 0) == 0
        use_builtin_turbine_waterway = (
            central_type in ("embalse", "serie", "pasada")
            and central.get("bus", 0) > 0
            and central_name not in self._ror_reservoir_spec
            and central_name not in self._cenfi_seepage_source_centrals
            and not (is_terminal and central_name in self._pmin_flowright_centrals)
        )
        gen_waterway: Optional[Waterway] = None
        if not use_builtin_turbine_waterway:
            gen_waterway = self._create_waterway(
                central_name + "_gen",
                central_id,
                central["ser_hid"],
                fmax=gen_fmax,
            )
        # Spill arc (`_ver`) configuration.
        #
        # Three regimes:
        #
        # 0. ``--drop-spillway-waterway`` (default False — opt-in;
        #    flipped from True after the 2026-04-28 a large hydrothermal case
        #    investigation pinned the SDDP elastic-cut degeneracy at
        #    LMAULE/ELTORO on this regime).  When enabled, the entire
        #    ``_ver`` topology is suppressed — no waterway is created
        #    in either the in-network or synthetic-ocean path, no
        #    ``rebalse_cost``/``CVert`` fcost is attached, and the
        #    central's own junction is marked ``drain = True`` further
        #    down so the LP can shed any excess water through the
        #    junction instead of an explicit arc.  All spillover
        #    becomes a free loss to the ocean.  The default (False)
        #    falls through to one of the two PLP-faithful regimes
        #    below; flip with ``--drop-spillway-waterway`` only when
        #    LP scaling outweighs routing fidelity for the case at
        #    hand and the LMAULE-class degeneracy is not in play.
        #
        # 1. Reservoir IS in plpvrebemb.dat (``Costo de Rebalse`` defined).
        #    PLP exposes a stage-level ``qrb`` rebalse var (uncapped,
        #    costed at Costo de Rebalse) — its per-block ``qv_k`` is
        #    pinned to VertMax=0.  We model this *physically* in gtopt
        #    by leaving the per-block ``_ver`` arc open (fmax = None,
        #    so the default 300_000 m³/s sentinel applies) and putting
        #    the rebalse penalty directly on the waterway as ``fcost``.
        #    The reservoir's ``spillway_capacity`` is set to 0 in
        #    ``_spillway_fields`` to disable the redundant
        #    ``reservoir_drain`` teleport — water now follows the
        #    physical chain  storage → extraction → junction → _ver.
        #
        # 2. Reservoir is NOT in plpvrebemb.dat.  No stage-rebalse
        #    mechanism exists in PLP — per-block ``qv_k`` is bounded
        #    by VertMax from plpcnfce.dat (an explicit 0 is honoured;
        #    PLP "no limit" sentinels >= 9000 are dropped to unbounded
        #    via ``_is_plp_no_limit``).  The ``_ver`` arc carries no
        #    ``fcost``; cost (if any) lives on ``reservoir_drain`` via
        #    plpmat.dat's ``CVert`` fallback.
        # ``--auto-water-fail-cost`` (default on since 2026-05-11) installs
        # the unified water-shortfall pricing on Reservoir.efin_cost /
        # soft_emin_cost / FlowRight.fail_cost via WaterValueResolver.
        # Under that pipeline the vrebemb per-central ``Costo de Rebalse``
        # is redundant for the same reason ``cvert_default`` is: it's a
        # legacy symmetry-breaker priced in $0.01–$5000 units that sit
        # next to the much larger soft-storage anchors, widening the LP
        # coefficient range without changing the optimum.  Drop both the
        # vrebemb ``Costo de Rebalse`` (no longer read here — the drain is
        # priced at 0, see ``_spillway_fields``) and ``cvert_default``
        # (global path) so the ``_ver`` arc is free under auto pricing,
        # mirroring the new plexos2gtopt convention that Vert_* spillages
        # flow to an ocean drain at zero cost.  Membership in plpvrebemb.dat
        # NO LONGER drives the drain: every reservoir gets the storage-drain
        # enabled except the never-drain sentinels.
        #
        # ``drain_enabled``: True when this central carries its spill on the
        # reservoir storage-drain column (``Reservoir.spillway_cost = 0``,
        # see ``_spillway_fields``) rather than on a draining ``_ver`` arc.
        # That column only exists on ``embalse`` reservoirs, and ELTORO (a
        # ``_DRAIN_KILLED_RESERVOIRS`` sentinel) is excluded: it has no spill
        # path at all (``drain_killed`` below).  A drained reservoir must NOT also
        # keep a draining ``_ver`` arc — that would be a double escape path
        # (free arbitrage) — so this flag re-keys the spill-arc suppression
        # below off the drain, not off vrebemb membership.
        # ``spills_via_waterway``: a reservoir with PLP ``VertMax > 0`` routes
        # its spill (vertimiento) through a PHYSICAL ``_ver`` waterway costed
        # at CVert — the same as PLP's ``qv`` arc — and its redundant storage-
        # drain is DISABLED (see ``_spillway_fields``) so water has exactly one
        # escape path (no double-escape arbitrage).  ``VertMax == 0`` (or
        # missing) keeps the legacy storage-drain model.  ELTORO is
        # drain-less (``_DRAIN_KILLED_RESERVOIRS``) with no spill path at all,
        # so it never enters this branch.
        spills_via_waterway = self._reservoir_spills_via_waterway(central)
        drain_enabled = (
            central_type == "embalse"
            and central_name.upper() not in self._DRAIN_KILLED_RESERVOIRS
            and not spills_via_waterway
        )
        # Global vert cost from plpmat.dat (``CVert`` in PLP) — the per-flow
        # spill penalty.  Two uses:
        #
        #  * ``cvert_default``: legacy symmetry-breaker on `_ver` arcs of
        #    non-drained reservoirs.  Under ``--auto-water-fail-cost`` (default
        #    on since 2026-05-11) the legitimate water-shortfall pricing lives
        #    on Reservoir.efin_cost / soft_emin_cost / FlowRight.fail_cost
        #    (anchored on the case's own falla.gcost); the $0.01 CVert
        #    coefficient sitting next to $500–$10 000 anchors is pure LP-kappa
        #    noise, so it is dropped in that mode.
        #  * ``cvert_spill``: when ``spills_via_waterway`` the spill rides a
        #    physical ``_ver`` waterway and PLP charges CVert per m³/s.  This
        #    cost is attached unconditionally (it is the only price on that
        #    arc, the drain being disabled), so it is NOT subject to the
        #    auto-water-fail-cost kappa-reduction above.
        #
        # Unit: plpmat.dat ``CVert`` is $/dam³; PLP scales it by
        # FactTiempoH = 3.6 (leemat.f:119) and charges ``qv`` [m³/s] at
        # ``CVertimiento·BloDur/FPhi`` (genpdver.f:159).  Waterway.fcost and
        # Junction.drain_cost are $/(m³/s·h), so the price is CVert × 3.6.
        cvert_global = 0.0
        if self.plpmat_parser is not None:
            cvert_global = (
                getattr(self.plpmat_parser, "vert_cost", 0.0) or 0.0
            ) * PLP_DAM3_PER_FLOW_HOUR
        cvert_default: Optional[float] = None
        if cvert_global > 0.0 and not bool(self.options.get("auto_water_fail_cost")):
            cvert_default = cvert_global

        vert_max_raw = central.get("vert_max")
        vert_fmax: Optional[float]
        vert_fcost: Optional[float]
        if drain_enabled:
            # Drained reservoirs carry their spill on the reservoir
            # storage-drain column (``Reservoir.spillway_cost = 0``, see
            # ``_spillway_fields``) and emit no ``_ver`` waterway at all
            # (see the spill-arc selection below).  These bound values are
            # therefore unused for drained reservoirs — they are set only
            # so the variables are defined for the shared code path; the
            # actual spill cost / capacity live on the reservoir element.
            vert_fmax = None
            vert_fcost = None
        else:
            # PLP "no limit" sentinel — VertMax values ≥ 9000 m³/s mean
            # "unbounded" (often 9000 + central index, or 99999);
            # emitting them as literal upper bounds bloats LP matrix
            # kappa and can yield false binding-bound duals.  Drop them
            # to None so the field is omitted.
            if vert_max_raw is None:
                vert_fmax = None
            else:
                v = float(vert_max_raw)
                if _is_plp_no_limit(v):
                    self._plp_no_limit_count += 1
                    vert_fmax = None
                else:
                    vert_fmax = v
            vert_fcost = cvert_default
            if spills_via_waterway and cvert_global > 0.0:
                # VertMax>0 reservoir: the spill rides this physical ``_ver``
                # waterway (drain disabled) and PLP prices it at CVert.
                vert_fcost = cvert_global

        # PLP "no limit" sentinel applies to vert_min too — sentinel-encoded
        # minimum-spillage caps are nonsense and would over-constrain the
        # ``_ver`` arc.  Drop them to 0 (no forced minimum spill).
        vert_min_raw = float(central.get("vert_min", 0.0) or 0.0)
        if _is_plp_no_limit(vert_min_raw):
            self._plp_no_limit_count += 1
            vert_fmin = 0.0
        else:
            vert_fmin = vert_min_raw

        # **Synthetic ocean drain** — shared between the spill (`_ver`)
        # and gen (`_gen`) ocean-fallback paths below.  When BOTH
        # ``ser_hid == 0`` AND ``ser_ver == 0``, the two arcs would
        # historically each get their own drain junction (`_spill`
        # + `_ocean`), wasting one synthetic junction per terminal
        # central.  We track the first-created drain uid and reuse it
        # for the second path so the topology emits exactly one
        # ``<central>_ocean`` drain.  When only one path is terminal,
        # this still creates exactly one drain — same as before.
        synthetic_drain_uid: Optional[int] = None

        # **Source self-drain** — collapse the synthetic ``<central>_ocean``
        # node + spill arc into a drain stamped on the SOURCE junction.
        # When a central's spill/consumptive remainder exits to the ocean
        # (PLP ``ser_ver = 0`` / ``ser_hid = 0`` with a non-zero
        # spill / gen capacity to dispose of), the productive water already
        # leaves via the turbine / ``_ver → real downstream`` / pmin
        # flowrights; the ``_ver``/``_gen`` → ocean arc only ever absorbed
        # the surplus.  Rather than synthesise a ``<central>_ocean``
        # Junction (drain) and a connecting spill Waterway, we mark the
        # source junction itself ``drain = True`` and port the spill arc's
        # ``fmax`` / ``fcost`` onto its ``drain_capacity`` / ``drain_cost``
        # columns (see ``JunctionLP::add_to_lp``: ``uppb = drain_capacity``,
        # ``cost = drain_cost``; both default to +∞ / 0 on the C++ side, so
        # an unbounded spill arc omits ``drain_capacity`` entirely — no 1e30
        # sentinel).  This restores the pre-``5131f15f0`` junction self-drain
        # model, but only at these genuine spill-exit points.  ``None``
        # capacity/cost leave the field unset so the C++ default applies.
        force_source_drain = False
        source_drain_capacity: Optional[float] = None
        source_drain_cost: Optional[float] = None

        # ``--drop-spillway-waterway`` (default False — opt-in):
        # when enabled, do not emit any ``_ver`` waterway — neither
        # the in-network arc to ``ser_ver`` nor the synthetic-ocean
        # fallback.  The ``drain = True`` flag set on the central's
        # own junction below absorbs surplus water in place of the
        # missing arc.
        # ``seepage_covers_spillway``: set True only when the
        # default-branch (in-network ``_ver``) emission is suppressed
        # because a parallel ``filt_*`` seepage waterway covers the
        # same endpoints AND the ``_ver`` carries no extra constraint.
        # The ocean-fallback further down consults this flag to avoid
        # synthesising a new ``<central>_ocean`` arc as a substitute.
        seepage_covers_spillway = False
        # ``reservoir_spillway_covers_spill``: set True for every drained
        # reservoir (every ``embalse`` except the ``_DRAIN_KILLED_RESERVOIRS``
        # sentinels — see ``drain_enabled`` above).  For these the spill is
        # represented solely by the reservoir's own storage-drain column
        # (``Reservoir.spillway_cost = 0``, see ``_spillway_fields``) —
        # never by a draining ``_ver`` waterway.  Keeping BOTH would be a
        # double escape path (free arbitrage), so the redundant draining
        # ``_ver``→ocean/sink arc is dropped here.  When ``ser_ver > 0`` the
        # reservoir's ``spill_junction`` wires that drain column into the
        # downstream junction balance (PLP's ``qv`` chain), so no parallel
        # arc is needed.  This mirrors plexos2gtopt, which collapses
        # ``Vert_*`` spill waterways onto the reservoir/junction rather than
        # keeping draining arcs.  ELTORO (drain disabled) is excluded and has
        # no spill path at all (``drain_killed``).  The ocean-fallback below
        # also consults this flag so it does not synthesise a substitute
        # ``<central>_ocean`` ``_ver`` arc.
        reservoir_spillway_covers_spill = drain_enabled
        # ``drain_killed``: a never-drain sentinel (ELTORO, Laguna del Laja).
        # Owner rule: NO spill and NO rebalse at all -- no ``_ver`` arc, no
        # source self-drain, no storage drain, no spill_junction.  Its water
        # leaves only through the turbine and the seepage (``filt_*``) arcs.
        drain_killed = (
            central_type == "embalse"
            and central_name.upper() in self._DRAIN_KILLED_RESERVOIRS
        )
        ver_waterway: Optional[Waterway]
        if drain_killed:
            ver_waterway = None
        elif self._drop_spillway_waterway and not is_irrigation_diversion:
            # Irrigation diversions are excluded: their ``_ver`` arc carries
            # the river REMAINDER downstream (not a spill-to-sea), so it must
            # be preserved even under ``--drop-spillway-waterway``.  The
            # consumptive offtake is modelled by the FlowRight emitted below.
            ver_waterway = None
        elif reservoir_spillway_covers_spill:
            # Reservoir spillway/drain carries the spill — no ``_ver``
            # waterway (neither in-network nor synthetic-ocean).  The
            # legacy ``--vrebemb-as-sink`` redirect (route the vrebemb
            # ``_ver`` to a synthetic ocean drain) is subsumed by this:
            # vrebemb reservoirs no longer emit any ``_ver`` arc, so the
            # flag is now a no-op for its target population.
            ver_waterway = None
        else:
            # Suppress the ``_ver`` spillway arc when:
            #  - PLP's ``ser_ver`` target coincides with the seepage
            #    target for this central (pre-computed
            #    ``self._seepage_target_pairs`` from plpfilemb / plpcenfi
            #    BEFORE central processing), AND
            #  - the spillway arc would carry no LP-side constraint of
            #    its own (no fmin floor, no finite fmax, no fcost).
            # The seepage waterway emitted later by
            # ``_process_seepages_filemb`` / ``_process_seepages`` is
            # the PLP-faithful one (its piecewise volume function drives
            # the forced flow); a parallel free spillway adds no LP
            # information and gives the LP two indistinguishable
            # columns between the same junctions.  On the CEN65
            # 2-year case this catches ELTORO_ver_37_38 ⇄
            # filt_ELTORO_37_38 (both routing to ABANICO).
            ser_ver = int(central.get("ser_ver", 0) or 0)
            seepage_dup = (central_id, ser_ver) in self._seepage_target_pairs
            ver_unconstrained = (
                (vert_fmin or 0.0) <= 0.0
                and (vert_fmax is None or math.isinf(vert_fmax))
                and (vert_fcost is None or vert_fcost <= 0.0)
            )
            if seepage_dup and ver_unconstrained:
                self._seepage_redundant_spillway_count += 1
                self._seepage_redundant_spillway_names.append(
                    f"{central_name}_ver_{central_id}_{ser_ver}"
                )
                # The seepage waterway emitted later carries the
                # PLP-faithful forced flow for this central; the
                # ``seepage_covers_spillway`` flag (consumed by the
                # ocean-fallback below) prevents us from trading a
                # ``_ver → downstream`` arc for a ``_ver → ocean`` arc
                # + a synthetic ``<central>_ocean`` junction (net
                # WORSE topology).  The reservoir's ``efin_cost`` /
                # ``soft_emin_cost`` soft penalties under
                # ``--auto-water-fail-cost`` already provide the
                # storage-level safety valve that the ocean spillway
                # used to backstop.
                ver_waterway = None
                seepage_covers_spillway = True
            else:
                ver_waterway = self._create_waterway(
                    central_name + "_ver",
                    central_id,
                    central["ser_ver"],
                    vert_fmin,
                    vert_fmax,
                    fcost=vert_fcost,
                )

        # **Spillway ocean fallback** — when ``ser_ver = 0`` AND PLP
        # would route excess water "to the ocean", encode the spill
        # capacity + cost directly on the central's own junction via
        # the new ``drain_capacity`` / ``drain_cost`` fields instead
        # of synthesising a ``<central>_ocean`` Junction and a
        # connecting ``_ver`` Waterway.  Two encodings produce the
        # same LP — the per-block drain column on ``JunctionLP`` is
        # added with ``uppb = drain_capacity`` and ``cost =
        # drain_cost``, matching the legacy ``Waterway.fmax`` /
        # ``Waterway.fcost`` on the synthetic spillway arc — but the
        # junction-level form saves one Junction + one Waterway per
        # terminal central and removes the LMAULE-class unbounded-
        # drain risk because ``drain_capacity`` ports the PLP
        # ``VertMax`` cap onto the LP-side drain column directly.
        #
        # This branch is now reached only by NON-drained serie/pasada
        # centrals (a never-drain sentinel such as ELTORO has no spill
        # exit at all, owner rule).  Drained reservoirs carry their spill on the
        # storage-drain column instead and are gated out below via
        # ``not reservoir_spillway_covers_spill``.  The motivating PLP path
        # is ``VertMax > 0``: use ``drain_capacity = VertMax`` and the
        # ``CVert`` default cost on ``drain_cost`` — the per-block spill cap
        # matches PLP's plpcnfce VertMax field (original LA_HIGUERA case).
        spill_covered = (
            seepage_covers_spillway or reservoir_spillway_covers_spill or drain_killed
        )
        if (
            ver_waterway is None
            and not self._drop_spillway_waterway
            and not spill_covered
            and central_type in ("embalse", "serie", "pasada")
        ):
            # This branch is reached only for centrals whose spill is NOT
            # already carried by a reservoir storage-drain column
            # (``reservoir_spillway_covers_spill`` is False here):
            # drained reservoirs carry their spill on that column instead,
            # never on a ``_ver`` arc.  ELTORO (``drain_killed``) never
            # reaches it: no spill and no rebalse at all.
            vert_max_for_spill = central.get("vert_max", 0.0) or 0.0
            spill_fmax: Optional[float] = None
            spill_fcost: Optional[float] = None
            if vert_max_for_spill > 0.0:
                # PLP "no limit" sentinel — VertMax ≥ 9000 m³/s means
                # "unbounded"; map to None so JunctionLP uses its +∞
                # default rather than baking the sentinel into the
                # LP upper bound and inflating coefficient kappa.
                if _is_plp_no_limit(float(vert_max_for_spill)):
                    self._plp_no_limit_count += 1
                    spill_fmax = math.inf
                else:
                    spill_fmax = float(vert_max_for_spill)
                spill_fcost = cvert_default
            if spill_fmax is not None:
                # **Collapse the spill-to-ocean into a source self-drain.**
                # The productive water already exits via this central's
                # turbine / ``_ver → real downstream`` / pmin flowrights;
                # the ``_ver → ocean`` arc only ever absorbed the
                # spill / consumptive remainder.  Rather than synthesise a
                # ``<central>_ocean`` Junction + a connecting ``_ver``
                # waterway, mark the source junction ``drain = True`` and
                # port the spill cap / cost onto its ``drain_capacity`` /
                # ``drain_cost`` columns (see ``JunctionLP::add_to_lp``).
                # An unbounded spill (``spill_fmax = +∞``) omits
                # ``drain_capacity`` so the C++ +∞ default applies — no
                # 1e30 sentinel — and a zero / missing cost omits
                # ``drain_cost``.  The source's other arcs (turbine,
                # ``_ver → downstream``, flowrights) are untouched.
                force_source_drain = True
                if math.isfinite(spill_fmax):
                    source_drain_capacity = spill_fmax
                if spill_fcost is not None and spill_fcost > 0.0:
                    source_drain_cost = spill_fcost

        # For embalse/serie/pasada centrals with ser_hid=0, the gen arc
        # has no PLP downstream junction.
        #
        # **Built-in Turbine waterway** (bus > 0 terminal turbines, e.g.
        # LA_HIGUERA): gtopt's ``Turbine.junction_a`` (with
        # ``junction_b`` unset) models the per-block water debit on the
        # central's own junction PLUS the power conversion in a single
        # primitive — no synthetic ``<central>_ocean`` Junction, no
        # ``<central>_gen`` Waterway needed.  Emitted further below.
        # Saves one Junction + one Waterway per terminal turbine
        # central.  Per-block ``Turbine.capacity`` carries the same
        # ``fmax = PotMax / Rendi`` cap the legacy gen Waterway had.
        #
        # **Legacy gen Waterway path** (bus == 0 transit-only or RoR
        # promotion): the gen Waterway carries per-stage plpmance
        # bounds via ``_transit_gen_waterways`` and is the reservoir's
        # ``junction_a`` anchor for ``--ror-as-reservoirs`` promotion.
        # Both rely on a concrete Waterway object to bind parquet refs
        # to, so we keep the ocean+gen_waterway pair for these cases.
        # ``use_builtin_turbine_waterway`` was resolved above (before the
        # gen Waterway creation) so eligible centrals never get a ``_gen``
        # arc in the first place.
        # A bus == 0 transit central with plpmance.dat per-stage flow
        # envelopes needs a concrete gen Waterway to bind
        # ``Waterway/fmin.parquet`` + ``Waterway/fmax.parquet`` refs
        # onto (see ``_write_transit_waterway_bounds``).  RoR-promotion
        # and pmin-flowright consumers likewise grep the gen Waterway by
        # name.  Only when NONE of these downstream consumers need the
        # gen Waterway can we collapse the ``_gen → ocean`` arc into a
        # source self-drain.
        gen_waterway_needed_downstream = (
            central_name in self._ror_reservoir_spec
            or central_name in self._pmin_flowright_centrals
            or (
                central.get("bus", 0) == 0
                and self.mance_parser is not None
                and self.mance_parser.get_mance_by_name(central_name) is not None
            )
        )
        if (
            central_type in ("embalse", "serie", "pasada")
            and gen_waterway is None
            and not use_builtin_turbine_waterway
            and not is_irrigation_diversion
        ):
            if not gen_waterway_needed_downstream:
                # **Collapse the gen-to-ocean into a source self-drain.**
                # No downstream consumer (transit plpmance bounds, RoR
                # promotion, pmin flowright) references this gen Waterway,
                # and the productive water already exits via the central's
                # other arcs (``_ver → real downstream``, flowrights).  The
                # ``_gen → ocean`` arc only ever absorbed the spill /
                # consumptive remainder, so mark the source junction
                # ``drain = True`` and port the gen flow cap onto its
                # ``drain_capacity`` column instead of synthesising a
                # ``<central>_ocean`` Junction + ``_gen`` Waterway.  An
                # unbounded gen flow (``gen_fmax is None``) omits
                # ``drain_capacity`` so the C++ +∞ default applies — no
                # 1e30 sentinel.
                force_source_drain = True
                if gen_fmax is not None and math.isfinite(gen_fmax):
                    if (
                        source_drain_capacity is None
                        or gen_fmax > source_drain_capacity
                    ):
                        source_drain_capacity = gen_fmax
                else:
                    # An unbounded gen path makes the source drain
                    # unbounded too — drop any finite cap a prior spill
                    # path may have set so the C++ +∞ default applies.
                    source_drain_capacity = None
            else:
                if synthetic_drain_uid is None:
                    self._ocean_junction_counter += 1
                    synthetic_drain_uid = (
                        _OCEAN_UID_OFFSET + self._ocean_junction_counter
                    )
                    ocean_name = f"{central_name}_ocean"
                    ocean_junction: Junction = {
                        "uid": synthetic_drain_uid,
                        "name": ocean_name,
                        "drain": True,
                    }
                    system["junction_array"].append(ocean_junction)
                    self._junction_names[synthetic_drain_uid] = ocean_name
                    _logger.debug(
                        "Created ocean drain junction '%s' (uid=%d) for "
                        "central '%s' — gen path",
                        ocean_name,
                        synthetic_drain_uid,
                        central_name,
                    )
                # Same `fmax = PotMax / Rendi` cap as the in-network gen
                # waterway path above — the ocean-drain branch handles
                # centrals with ``ser_hid = 0`` (no downstream PLP
                # central), so the synthetic ``<central>_ocean`` junction
                # becomes the gen-waterway target.  Without this cap the
                # waterway is unbounded and the LP can drain the upstream
                # source at any rate.  Symptom on the full CEN PLP case:
                # LA_HIGUERA (``ser_hid = 0``, ``ser_ver = 0``,
                # ``PotMax = 155``, ``Rendi = 3.12``) had a free gen
                # waterway, so the cascade-fix that removed the
                # spurious junction-drain exposed an unbounded gen path
                # at the same central.
                gen_waterway = self._create_waterway(
                    central_name + "_gen",
                    central_id,
                    synthetic_drain_uid,
                    fmax=gen_fmax,
                )

        # When a transit-only central (``bus = 0``, e.g. LMAULE,
        # B_LaMina) has plpmance.dat per-stage flow envelopes, wire
        # the per-stage bound onto the gen waterway: PLP fixes
        # ``qg<i>_b = PotMin = PotMax`` (forced flow) on these stages,
        # but gtopt has no generator entry to consume
        # Generator/pmin.parquet, so the parquet sat unused and the
        # waterway flowed freely up to the static cap.  We reuse the
        # already-extracted plpmance values, rekey them by gen
        # waterway uid, and emit Waterway/fmin.parquet +
        # Waterway/fmax.parquet (see ``_write_transit_waterway_bounds``).
        # Placed here so both gen-waterway creation paths (in-network
        # and the ``ser_hid = 0`` ocean fallback) are covered.
        if (
            gen_waterway is not None
            and central.get("bus", 0) == 0
            and self.mance_parser is not None
            and self.mance_parser.get_mance_by_name(central_name) is not None
        ):
            # Register only.  ``fmin``/``fmax`` string refs are set
            # later by ``_write_transit_waterway_bounds`` for the
            # subset whose parquet columns actually survive the
            # static-fill drop in ``ManceWriter._create_dataframe``.
            self._transit_gen_waterways.append(
                (central_id, gen_waterway["uid"], central_name, gen_waterway)
            )

        # Add waterways if they exist
        if gen_waterway:
            system["waterway_array"].append(gen_waterway)
            if central["bus"] > 0:  # Only create turbine if connected to bus
                # When the central is listed in the RoR-as-reservoirs CSV,
                # the authoritative turbine production factor comes from
                # that file — PLP efficiency may be a 1.0 placeholder.
                ror_spec = self._ror_reservoir_spec.get(central_name)
                production_factor = (
                    ror_spec.production_factor
                    if ror_spec is not None
                    else central["efficiency"]
                )
                turbine: Turbine = {
                    "uid": central_id,
                    "name": central_name,
                    "generator": central_name,
                    "waterway": gen_waterway["name"],
                    "production_factor": production_factor,
                }
                system["turbine_array"].append(turbine)
        elif use_builtin_turbine_waterway:
            # Built-in Turbine waterway path — Turbine.junction_a on the
            # central's own junction with ``junction_b`` unset models a
            # terminal drain natively.  Per-block ``capacity`` carries
            # the legacy gen-Waterway ``fmax = PotMax / Rendi`` cap.
            turbine_builtin: Turbine = {
                "uid": central_id,
                "name": central_name,
                "generator": central_name,
                "junction_a": central_name,
                "production_factor": central["efficiency"],
            }
            # ser_hid > 0 → wire the downstream junction onto junction_b
            # (mirrors the legacy ``_gen`` Waterway).  ser_hid = 0 leaves
            # junction_b unset: a terminal run-to-sea plant.
            ser_hid = int(central.get("ser_hid", 0) or 0)
            if ser_hid > 0:
                turbine_builtin["junction_b"] = self._junction_names.get(
                    ser_hid, str(ser_hid)
                )
            # Do NOT bound the turbine flow with gen_fmax = PotMax / Rendi:
            # the generator pmax already implies it via the conversion row
            # (gen = rate * flow  =>  flow <= pmax / rate), so it is redundant.
            # Leaving the flow unbounded (like a regular waterway flow) lets
            # gtopt presolve substitute the turbine_flow column out of the
            # junction balances.  A genuine input limit (e.g. the
            # volume-dependent plpcenpmax discharge curve) is still applied
            # separately as Turbine.capacity in the cenpmax path.
            system["turbine_array"].append(turbine_builtin)
            self._builtin_turbine_waterway_count += 1

        if ver_waterway:
            system["waterway_array"].append(ver_waterway)

        # Whether this central will be promoted to a daily-cycle reservoir
        # by the --ror-as-reservoirs feature (used below to emit the
        # reservoir record).  Eligibility: generation waterway exists, bus
        # is connected, and the central name is in the whitelist CSV.
        will_promote_ror = (
            gen_waterway is not None
            and central["bus"] > 0
            and central_name in self._ror_reservoir_spec
        )

        # Drain logic:
        # ``drain = True`` makes the central junction a system sink —
        # water can leave gtopt's network with no downstream balance,
        # which is the wrong default for embalse / serie / pasada
        # centrals that have a real generation outlet (``gen_waterway``)
        # OR a real spillway (``ver_waterway``).  PLP enforces volume
        # balance through the central's outlets only — there is no
        # implicit "to-sea" sink unless the central genuinely has no
        # outlet at all.
        #
        # **Embalse without ``ver_waterway``** (the previous form, set
        # ``drain = True`` for any embalse with ``ser_ver = 0``)
        # silently created a free water-escape valve on every embalse
        # whose spillway target is the sea.  Symptom on
        # the full CEN PLP case: LMAULE (gen_waterway → LOS_CONDORES,
        # ``ser_ver = 0``) was drained from 657 Hm³ to 0 in p1 by
        # sending all the storage out the LMAULE-junction drain at
        # zero cost, while PLP (no such drain) had to keep LMAULE
        # 115-758 Hm³ all year.  The cascade-infeasibility chain at
        # p27/p28 collapsed once this drain was removed.
        #
        # New rule (mass conservation): a reservoir / RoR / pass-through
        # junction NEVER carries ``drain = True`` — water there is either
        # stored, turbined, or spilled downstream, but never lost.  The
        # only junctions that may drain are:
        #   * a genuine spill-exit source junction (PLP ``ser_ver = 0`` /
        #     ``ser_hid = 0`` with a real spill/gen capacity to dispose of
        #     and NO downstream consumer of the gen Waterway) — the spill /
        #     consumptive remainder is shed through the source's own drain
        #     column (``force_source_drain`` above; capacity / cost ported
        #     onto ``drain_capacity`` / ``drain_cost``), or
        #   * the central's own junction ONLY when it has no physical
        #     outlet at all (``gen_waterway is None and
        #     ver_waterway is None``) — a true topological dead-end.
        #
        # The spillway-to-sea case (PLP ``ser_ver = 0`` with a non-zero
        # ``VertMax`` / vrebemb rebalse) is handled by the ocean-fallback
        # above, which now stamps ``drain = True`` on the source junction
        # itself (carrying ``spill_fmax`` / ``spill_fcost`` on its drain
        # column).  The central's productive outlets (turbine, ``_ver →
        # real downstream``, flowrights) stay on their own arcs — the LP
        # cannot teleport stored water out, only the surplus drains.
        #
        # ``--drop-spillway-waterway`` (opt-in, default False since the
        # 2026-04-28 LMAULE / ELTORO fix): the spillway arc has been
        # suppressed above so the central's own junction must absorb
        # any surplus water itself.  Force ``drain = True`` for the
        # embalse / serie / pasada types that previously got a
        # ``_ver`` arc.
        if (
            self._drop_spillway_waterway
            and central_type
            in (
                "embalse",
                "serie",
                "pasada",
            )
            and not is_irrigation_diversion
        ):
            # Irrigation diversions keep ``drain = False``: their surplus
            # returns downstream via the preserved ``_ver`` arc (above) and
            # the consumptive offtake is the FlowRight (below).  Forcing a
            # drain here would double-count the diversion and trip the
            # assertion in the irrigation-diversion block.
            drain = True
        elif force_source_drain:
            # The spill / consumptive remainder that used to flow out a
            # synthetic ``<central>_ocean`` arc is now shed through this
            # source junction's own drain column (capacity / cost ported
            # onto ``drain_capacity`` / ``drain_cost`` below).  The
            # central's productive outlets (turbine, ``_ver → real
            # downstream``, flowrights) remain on their own arcs.
            drain = True
        elif use_builtin_turbine_waterway:
            # Built-in Turbine waterway IS the central's physical
            # outlet (debits this junction every block).  Stamping
            # ``drain = True`` here would add a free escape valve on
            # top of the turbine — water could leave at zero cost
            # without producing power.  Keep ``drain = False`` so the
            # turbine's per-block capacity remains the binding cap.
            drain = False
        else:
            drain = gen_waterway is None and ver_waterway is None
        junction: Junction = {
            "uid": central_id,
            "name": central_name,
            "drain": drain,
        }
        # Source self-drain spill cap / cost (see ``force_source_drain``):
        # port the collapsed spill arc's ``fmax`` / ``fcost`` onto the
        # junction's drain column.  Omitted fields fall back to the C++
        # defaults (+∞ capacity / 0 cost in ``JunctionLP::add_to_lp``);
        # an unbounded spill therefore carries NO ``drain_capacity`` —
        # never a 1e30 sentinel.
        if force_source_drain:
            if source_drain_capacity is not None:
                junction["drain_capacity"] = source_drain_capacity
            if source_drain_cost is not None:
                junction["drain_cost"] = source_drain_cost
        system["junction_array"].append(junction)

        # **Irrigation-diversion FlowRight** — replace the gated-off free
        # gen-path drain (see ``is_irrigation_diversion`` above) with a
        # CONSUMPTIVE FlowRight (``direction = -1``) on the central's own
        # junction: water diverted for irrigation leaves the basin here while
        # the ``_ver`` arc returns the remainder downstream.  Pure
        # representation change — no irrigation *requirement* is invented.
        # ``fmin = 0`` (never forced); ``fmax`` ports the former gen-path
        # drain capacity (``PotMax / Rendi``) when finite, else unbounded;
        # ``fcost`` reuses the soft-flow-right fail cost.
        if is_irrigation_diversion:
            # ``drain == False`` is guaranteed (the gen-path drain was gated
            # off and the ``_ver`` arc exists); assert it so a future refactor
            # re-enabling the drain cannot silently double-count the offtake.
            assert not drain, (  # noqa: S101 - invariant / type narrowing
                f"irrigation-diversion central {central_name!r} unexpectedly "
                "kept drain=True"
            )
            fail_cost = resolve_flow_right_fail_cost(
                self.options, self.plpmat_parser, self.vrebemb_parser
            )
            flow_right: Dict[str, Any] = {
                "uid": _IRRIGATION_DIVERSION_UID_OFFSET + int(central_id),
                "name": f"{central_name}_irrigation_right",
                "purpose": _IRRIGATION_DIVERSION_PURPOSE,
                "junction_a": central_name,
                "consumptive": True,
                "direction": _FLOW_RIGHT_DIRECTION,
                "fmin": 0.0,
                "fcost": fail_cost,
            }
            # ``fmax`` MUST be explicit: the C++ FlowRight resolves a
            # missing fmax (no target) to ``fmin`` = 0, which would pin the
            # whole district offtake to zero.  PLP bounds this gen-path
            # withdrawal by ``PotMax / Rendi`` literally — including the
            # 9999 "no limit" sentinel — so port that value (a column
            # bound, no kappa impact); PotMax = 0 means PLP cannot divert.
            if gen_fmax is not None and math.isfinite(gen_fmax):
                flow_right["fmax"] = float(gen_fmax)
            elif gen_pot_max > 0.0 and gen_rendi > 0.0:
                flow_right["fmax"] = gen_pot_max / gen_rendi
            else:
                flow_right["fmax"] = 0.0
                _logger.warning(
                    "irrigation-diversion '%s': PotMax=%g / Rendi=%g gives no "
                    "diversion capacity — the district offtake is fixed at 0 "
                    "(as in PLP)",
                    central_name,
                    gen_pot_max,
                    gen_rendi,
                )
            system["flow_right_array"].append(flow_right)
            _logger.info(
                "irrigation-diversion: emitted consumptive FlowRight '%s' "
                "(uid=%d, junction_a=%s, fmax=%s, fcost=%g) and disabled the "
                "free gen-path source drain for serie central '%s' "
                "(bus=0, ser_hid=0, ser_ver=%d)",
                flow_right["name"],
                flow_right["uid"],
                central_name,
                flow_right.get("fmax", "unbounded"),
                fail_cost,
                central_name,
                int(central.get("ser_ver", 0) or 0),
            )

        # Promote to a daily-cycle reservoir when the central appears in
        # the --ror-as-reservoirs whitelist.  Eligibility was already
        # enforced by _load_ror_reservoir_spec (pasada/serie only, bus>0,
        # efficiency>0, and the name must be in the CSV).  We only emit
        # the reservoir when a generation waterway exists so the turbine
        # can drain it; otherwise the promotion is a no-op for this
        # central.  The reservoir sits on ``central_name`` junction, which
        # is ``gen_waterway.junction_a`` — i.e. the **upstream** endpoint
        # of the turbine's generation waterway, representing the local
        # daily pondage at the plant intake.
        if will_promote_ror:
            spec = self._ror_reservoir_spec[central_name]
            vmax = spec.vmax_hm3
            vmin = spec.vmin_hm3
            # Daily-cycle reservoirs omit the embalse-specific fields
            # (eini/efin/flow_conversion_rate/spillway_cost).  Cast out of
            # the strict Reservoir TypedDict to match the
            # battery_writer.get_regulation_reservoirs() pattern.
            #
            # * ``use_state_variable: false``: a daily-cyclic pond carries
            #   no state between phases (state belongs to the PLP embalses
            #   only); gtopt rejects daily_cycle with a state variable.
            # * ``fmin = -Qmax`` / ``fmax = +Qmax``: the extraction column
            #   is signed by design (charge < 0, discharge > 0), bounded by
            #   the plant's physical turbine flow Qmax = PLP pmax / real pf.
            # * No spillway field: without ``spillway_cost`` gtopt builds no
            #   drain column for the pond (the spill leaves through the
            #   junction's own waterways / drain), so there is nothing to
            #   bound.
            ror_reservoir: Dict[str, Any] = {
                "uid": central_id,
                "name": central_name,
                "junction": central_name,
                "emin": vmin,
                "emax": vmax,
                "capacity": vmax,
                "daily_cycle": True,
                "use_state_variable": False,
            }
            qmax = (
                gen_pot_max / spec.production_factor
                if gen_pot_max > 0.0 and spec.production_factor > 0.0
                else None
            )
            if qmax is not None:
                ror_reservoir["fmin"] = -qmax
                ror_reservoir["fmax"] = qmax
            else:
                _logger.warning(
                    "ror-as-reservoirs: %s has no pmax / production factor; "
                    "its pond extraction stays unbounded",
                    central_name,
                )
            system["reservoir_array"].append(cast(Reservoir, ror_reservoir))
            _logger.debug(
                "Promoted %s central '%s' to daily-cycle reservoir "
                "(vmax=%g hm3, prod_factor=%g MW/(m3/s))",
                central_type,
                central_name,
                vmax,
                self._ror_reservoir_spec[central_name].production_factor,
            )

        # Add flow if exists
        afluent = self._get_central_flow(central_name, central)
        if isinstance(afluent, float) and afluent == 0.0:
            return

        flow: Flow = {
            "uid": central_id,
            "name": central_name,
            "junction": central_name,
            "discharge": afluent,
        }
        if model := self._estimate_inflow_model(central_name):
            flow["inflow_model"] = model
        # ``--legacy-profile cen`` (snowmelt_apertures = keep): PLP
        # Hid_Indep = T, an inflow the backward apertures re-draw also in
        # FDesh (snowmelt) stages (plp2gtopt.snowmelt).
        if keeps_plp_snowmelt(self.options) and central.get("hid_indep"):
            flow["independent_hydrology"] = True
        system["flow_array"].append(flow)

    def _estimate_inflow_model(self, central_name: str) -> Optional[Dict[str, Any]]:
        """AR(1) inflow model for ``--inflow-model ar1`` (else ``None``).

        Estimated from the central's ``plpaflce.dat`` hydrology ensemble
        (see :mod:`.inflow_model`); degenerate series yield ``None`` so
        the Flow is emitted without a model — today's behaviour.
        """
        if self.options.get("inflow_model") != "ar1" or not self.aflce_parser:
            return None
        item = self.aflce_parser.get_item_by_name(central_name)
        if item is None:
            return None
        from .inflow_model import estimate_ar1_from_aflce  # noqa: PLC0415

        return estimate_ar1_from_aflce(item, self.block_parser)

    def _get_central_flow(
        self, central_name: str, central: Dict[str, Any]
    ) -> float | str:
        """Get flow value for central, checking aflce parser if available.

        When the aflce parser has data for this central, returns the string
        ``"discharge"`` which tells the C++ ``FlowLP`` (with
        ``ClassName = {"Flow", "flw"}``) to read from
        ``{input_directory}/Flow/discharge.parquet``.
        """
        if self.aflce_parser:
            aflce = self.aflce_parser.get_item_by_name(central_name)
            if aflce is not None:
                # Only emit the parquet reference when the central's column
                # actually survived AflceWriter's sparsity filter (a column
                # whose flow is constant-equal-to-afluent across all active
                # scenarios is dropped to keep the parquet compact, in which
                # case the scalar `afluent` is the faithful equivalent).
                # `process_afluents` stashes the kept uid set under
                # ``options["_aflce_emitted_uids"]``; falling back to scalar
                # avoids the dangling-reference crash:
                #   ``Can't find element 'NAME:<uid>' in table 'discharge'``
                emitted = self.options.get("_aflce_emitted_uids")
                if emitted is None:
                    return "discharge"
                uid = central.get("number")
                if uid is not None and int(uid) in emitted:
                    return "discharge"
                # Column filtered out — emit the scalar afluent (which is the
                # constant the filter detected) so the LP sees the same value.
        afluent: float = central.get("afluent", 0.0)
        return afluent

    def _load_ror_reservoir_spec(
        self, items: List[Dict[str, Any]]
    ) -> Dict[str, RorSpec]:
        """Resolve ``--ror-as-reservoirs`` selection against the CSV whitelist.

        Delegates to :func:`ror_equivalence_parser.resolve_ror_reservoir_spec`.
        When the caller has already resolved the spec (e.g. ``gtopt_writer``
        resolves it once before running ``process_afluents`` so the
        pasada-unscale map can be applied to the discharge parquet), it is
        passed in via ``options["_ror_spec_resolved"]`` and re-used here
        verbatim to avoid re-parsing the CSV.
        """
        from .ror_equivalence_parser import (  # noqa: PLC0415
            resolve_ror_reservoir_spec,
        )

        pre_resolved = self.options.get("_ror_spec_resolved")
        if pre_resolved is not None:
            return dict(pre_resolved)
        return resolve_ror_reservoir_spec(self.options, items)

    def _process_extractions(
        self,
        system: HydroSystemOutput,
        central_parser: CentralParser,
    ) -> None:
        """Process extraction centrals into waterways."""
        if not self.extrac_parser:
            return
        for i, extraction in enumerate(self.extrac_parser.extracs):
            upstream_name = extraction["name"]
            upstream_central = central_parser.get_central_by_name(upstream_name)
            if not upstream_central:
                _logger.warning(
                    "Upstream central '%s' not found in central parser.",
                    upstream_name,
                )
                continue

            downstream_name = extraction["downstream"]
            downstream_central = central_parser.get_central_by_name(downstream_name)
            if not downstream_central:
                _logger.warning(
                    "Downstream central '%s' not found for extraction '%s'.",
                    downstream_name,
                    upstream_name,
                )

                continue  # Skip invalid downstream

            waterway = self._create_waterway(
                upstream_name + "_extrac_" + str(i),
                upstream_central["number"],
                downstream_central["number"],
                fmin=0.0,
                fmax=extraction.get("max_extrac", 0.0),
            )
            if waterway:
                system["waterway_array"].append(waterway)

    def _process_reservoirs(
        self,
        system: HydroSystemOutput,
        central_parser: CentralParser,
        parquet_cols: Dict[str, List[str]],
    ) -> None:
        """Process reservoir centrals into reservoir elements."""
        reservoirs = central_parser.centrals_of_type.get("embalse", [])
        for central in reservoirs:
            central_name = central["name"]
            central_number = central["number"]
            pcol_name = self.pcol_name(central_name, central_number)

            emin = "emin" if pcol_name in parquet_cols["emin"] else central["emin"]
            emax = "emax" if pcol_name in parquet_cols["emax"] else central["emax"]

            # PLP-style spill routing: when `SerVer > 0` the reservoir's
            # vertimiento flows to the SerVer-named central's junction.
            # Set the optional `spill_junction` so gtopt's ReservoirLP wires
            # the drain column into that downstream junction's balance row
            # (matches PLP's `qv` chain).  When SerVer == 0 (drain to sea)
            # leave it unset — drain stays a pure storage sink.
            ser_ver = central.get("ser_ver", 0)
            spill_junction_name = self._junction_names.get(ser_ver) if ser_ver else None
            spill_junction_name = self._direct_spill_target(
                central_name, spill_junction_name
            )

            # VertMax>0 reservoirs route spill on a physical ``_ver`` waterway
            # (emitted in ``_process_central``, costed at CVert) and have their
            # storage-drain DISABLED here — keeping both would be a double
            # escape path.  The ``_ver`` arc already wires the spill to the
            # ser_ver downstream junction / ocean, so ``spill_junction`` (which
            # only routes the now-absent drain column) is left unset.
            spills_via_waterway = self._reservoir_spills_via_waterway(central)

            reservoir: Reservoir = {
                "uid": central["number"],
                "name": central["name"],
                "junction": central["name"],
                "eini": central["vol_ini"],
                "efin": central["vol_fin"],
                "emin": emin,
                "emax": emax,
                "capacity": central["emax"],
                # Extraction (qe) bounds are intentionally OMITTED — same as
                # plexos2gtopt.  PLP's `qe` (storage flow-balance) is
                # *unbounded* by default (LeeQeBnd: ±DINFTY), but emitting the
                # ±1e30 effective-infinity sentinel here made the C++
                # ReservoirLP use it verbatim → a FREE / unbounded extraction
                # column that blocks GPU first-order / heuristic LP solvers
                # (cuOpt PDLP / feasibility-jump cannot project it) and trips
                # cuOpt's "Free variable found" presolve warning.  By leaving
                # `fmin`/`fmax` unset the reservoir flow estimator
                # (gtopt_shared.reservoir_flow, run as the converter's final
                # pass) fills CONCRETE topology-derived bounds; if that pass
                # is disabled, the C++ ReservoirLP default (−9000 / 6000 m³/s)
                # applies — both finite, neither restricting feasibility (the
                # binding constraint is the energy box [emin, emax]).
                # Spillway cost & capacity (see ``_spillway_fields``):
                # ─ Reservoir is NOT a never-drain sentinel → activate the
                #   reservoir spillway/drain: emit ``spillway_cost = 0.0``
                #   (free) and omit ``spillway_capacity`` (C++ default
                #   +6000 m³/s, drain enabled).  The spill is carried
                #   entirely by this reservoir-drain column — no separate
                #   ``_ver`` waterway is emitted for the reservoir.
                # ─ Reservoir IS a never-drain sentinel (``ELTORO``) → no
                #   spillway/drain at all (both fields omitted, C++ drain
                #   gate closed), no ``_ver`` arc, no self-drain and
                #   no spill_junction: no spill and no rebalse at all.
                **self._spillway_fields(
                    central_name, drain_disabled=spills_via_waterway
                ),
                "flow_conversion_rate": 3.6 / 1000.0,
            }
            # Only a reservoir WITH a drain column gets a spill_junction:
            # a drain-killed sentinel (ELTORO) or a ``_ver``-waterway
            # reservoir has none, and a spill_junction (plus the spill
            # travel link the travel-time table would hang on it) would be
            # inert and contradictory.
            if (
                spill_junction_name is not None
                and not spills_via_waterway
                and "spillway_cost" in reservoir
                and self._spill_routed_downstream(central_name)
            ):
                reservoir["spill_junction"] = spill_junction_name
            self._apply_spill_mode(reservoir, central)
            self._apply_bottom_outlet(system, reservoir, central)
            self._apply_no_spill_reason(reservoir, central_name)

            # Energy scaling mode: energy scale for LP variables is now handled
            # exclusively via the ``variable_scales`` option in the planning
            # options section (written by GTOptWriter.process_variable_scales).
            # Do NOT emit energy_scale or energy_scale_mode on the reservoir.

            # PLP ``Hid_Indep='T'`` (``EstocFIndep`` in ``leecnfce.f:283``)
            # is intentionally NOT mapped to any storage field.  Its ONLY
            # effect in PLP is on the stochastic-class (aperture)
            # indexing: ``plp-fasedual.f:605-620`` / ``plp-progdin.f``
            # pick ``ApertInd2(IApert, IEta)`` (simulation-independent)
            # instead of ``ApertInd(IApert, ISimul, IEta)`` when fixing
            # the stochastic RHS.  It NEVER changes the storage dynamics:
            # PLP keeps full inter-stage state rows for these reservoirs
            # (e.g. CANUTILLAR ``vf64 - ve64 + 2.514 qrb64 = 528.705``,
            # and ``vf64`` dominates PLP's feasibility cuts).
            #
            # A previous translation mapped ``hid_indep=T`` →
            # ``daily_cycle = True`` (or ``use_state_variable = False``
            # under ``--plp-legacy``) to work around a p1 infeasibility
            # on the full CEN PLP case (CANUTILLAR: Afluen=126.3 exceeding
            # PotMax/Rendi=85.1 with VertMax=0 → no escape path).  That
            # zeroed the reservoirs' net stage storage change, removing
            # ~1,065 hm³ (CANUTILLAR) + ~290 hm³ (PILMAIQUEN) of
            # inter-stage flexibility that PLP's trajectories use, and
            # amputated their state variables from feasibility cuts.
            # The infeasibility concern is covered structurally now:
            # every non-sentinel reservoir gets a free storage-drain
            # spillway (``_spillway_fields``: spillway_cost=0.0, default
            # capacity 6000 m³/s), and ``VertMax > 0`` reservoirs route
            # spill through a physical ``_ver`` waterway — excess inflow
            # always has an escape path, so the state variable stays.

            # Soft minimum volume (plpminembh.dat "holgura" / slack)
            self._apply_soft_emin(reservoir, central_name)

            # ``--soft-storage-bounds``: relax the per-reservoir efin row
            # and route reservoir maintenance (plpmanem.dat) emin into
            # the soft_emin slack mechanism, priced at the same per-
            # reservoir cost (plpvrebemb / CVert / fallback).
            self._apply_soft_storage_bounds(reservoir, central_name, parquet_cols)

            # ``--soft-efin`` (hard_first): the efin target only.
            self._apply_soft_efin(reservoir, central_name, central)

            self._apply_daily_cycle(reservoir, central)
            self._apply_periodic_bounds(reservoir, central)

            # vmin is hard from the first block: a reservoir that starts
            # below it ramps up from eini (internal #1030).
            self._apply_emin_ramp(reservoir, central)

            system["reservoir_array"].append(reservoir)

    def _spill_routed_downstream(self, central_name: str) -> bool:
        """True when a reservoir's spill goes to PLP's ``ser_ver`` junction.

        ``--spill-destination downstream`` routes every reservoir; under the
        default ``sink`` only the ``--spill-downstream`` exceptions and the
        ``--daily-cycle-reservoirs`` are: a cyclic pond spills into its own
        river (owner rule 2026-12-24).
        """
        key = _spillway_key(central_name)
        return (
            self._spill_destination == "downstream"
            or key in self._spill_downstream
            or key in self._daily_cycle_reservoirs
        )

    def _reservoir_spills_via_waterway(self, central: Dict[str, Any]) -> bool:
        """True when a reservoir routes spill through a physical ``_ver`` arc.

        Per the PLP-faithful convention (user-confirmed): an ``embalse``
        reservoir with PLP ``VertMax > 0`` (spill allowed) gets a real
        spillway ``_ver`` waterway costed at CVert and has its redundant
        storage-drain DISABLED — so water has exactly one escape path
        (no double-escape arbitrage).  ``VertMax == 0`` / missing keeps the
        legacy storage-drain model.  ELTORO (``_DRAIN_KILLED_RESERVOIRS``) is
        already drain-less and keeps its own ``_ver`` / ocean path, so it is
        excluded here (its spill handling is unchanged).
        """
        if str(central.get("type", "")) != "embalse":
            return False
        if str(central.get("name", "")).upper() in self._DRAIN_KILLED_RESERVOIRS:
            return False
        # Sink spill or an overflow spill mode: the spill is carried by the
        # reservoir drain (capacity VertMax, cost 0), never by a ``_ver``
        # arc — the drain is the only spill path ``spill_mode`` governs.
        if self._spill_mode != "free" or not self._spill_routed_downstream(
            str(central.get("name", ""))
        ):
            return False
        vert_max = central.get("vert_max")
        return vert_max is not None and float(vert_max) > 0.0

    def _direct_spill_target(
        self, central_name: str, plp_target: Optional[str]
    ) -> Optional[str]:
        """Spill junction after ``--pehuenche-spill-route``.

        ``direct`` sends PEHUENCHE's spill to the COLBUN junction when the
        case has it; otherwise (or under ``plp``) the PLP SerVer junction.
        """
        if (
            self._pehuenche_spill_route != "direct"
            or _spillway_key(central_name) != "PEHUENCHE"
        ):
            return plp_target
        for name in self._junction_names.values():
            if _spillway_key(name) == "COLBUN":
                return name
        _logger.warning(
            "--pehuenche-spill-route direct: no COLBUN junction; PEHUENCHE "
            "keeps the PLP SerVer spill target %s",
            plp_target,
        )
        return plp_target

    def _apply_bottom_outlet(
        self,
        system: HydroSystemOutput,
        reservoir: Reservoir,
        central: Dict[str, Any],
    ) -> None:
        """``--cipreses-outlet river|capped``: bottom outlet + spillway.

        The non-turbine release of CIPRESES (Laguna La Invernada) becomes a
        cost-free waterway ``<name>_outlet`` to the PLP SerVer junction
        (the river at B_C_Isla), where the release reaches the irrigators;
        the drain keeps only the overflow role (``spill_mode = overflow``,
        capped by the spillway capacity), so it spills only when full and
        never carries the agreement release.  ``river`` (default): the
        outlet is the tunnel's drain valve, capped jointly with the
        turbine at the tunnel capacity by ``_writer_hydro`` (the spillway,
        400 m3/s, is an emergency overflow to the sink; owner decision
        2026-12-23); ``capped`` caps it at the cited outlet capacity and
        raises when none exists.
        """
        name = str(central["name"])
        if self._cipreses_outlet not in ("river", "capped") or (
            _spillway_key(name) != "CIPRESES"
        ):
            return
        row: float | None = None
        if self._cipreses_outlet == "capped":
            row = _outlet_capacity_table().get(_spillway_key(name))
            if row is None:
                raise ValueError(
                    "--cipreses-outlet capped needs a cited CIPRESES outlet "
                    f"capacity in {_OUTLET_TABLE.name} (none found); use river"
                )
        ser_ver = int(central.get("ser_ver", 0) or 0)
        target = self._junction_names.get(ser_ver) if ser_ver else None
        if self._cipreses_outlet == "river" and (
            target is None or "spillway_cost" not in reservoir
        ):
            # default mode: a case without the river node (reduced cases)
            # or without a drain (spill via a _ver waterway) keeps the
            # drain / waterway release; only an explicit capped request
            # is an error.
            _logger.info(
                "%s: --cipreses-outlet river skipped (%s); the release "
                "stays on the drain / spill waterway",
                name,
                "no SerVer junction" if target is None else "no drain",
            )
            return
        if target is None:
            raise ValueError(f"{name}: bottom outlet needs a SerVer junction")
        self._waterway_counter += 1
        outlet: Waterway = {
            "uid": self._waterway_counter,
            "name": f"{name}_outlet",
            "junction_a": str(reservoir["junction"]),
            "junction_b": target,
            "fmin": 0.0,
        }
        tunnel = self._tunnel_capacity(central)
        if tunnel is not None:
            # The drain valve sits on the turbine's adduction tunnel: the
            # turbine and the valve share its capacity (taken as the
            # turbine's PotMax / Rendi, 37.77 m3/s at CIPRESES; ENDESA
            # 1955 gives ~36 m3/s for the tunnel; owner 2026-12-23).
            row = tunnel if row is None else min(row, tunnel)
        if row is not None:
            outlet["fmax"] = row
        system["waterway_array"].append(outlet)
        reservoir["spill_mode"] = "overflow"
        reservoir["spillway_cost"] = 0.0
        if tunnel is not None:
            ucs = system.setdefault("user_constraint_array", [])  # type: ignore[typeddict-item]
            uid = 1 + max((int(u.get("uid", 0)) for u in ucs), default=0)
            ucs.append(
                {
                    "uid": uid,
                    "name": f"{name}_tunnel",
                    "expression": (
                        f"turbine('{name}').flow + "
                        f"waterway('{outlet['name']}').flow <= {tunnel:.10g}"
                    ),
                    "description": (
                        f"{name} tunnel: turbine + drain valve <= "
                        f"{tunnel:.6g} m3/s (shared adduction tunnel)"
                    ),
                }
            )

    @staticmethod
    def _tunnel_capacity(central: Dict[str, Any]) -> float | None:
        """Turbine flow capacity ``PotMax / Rendi`` [m3/s], or ``None``."""
        pmax = float(central.get("pmax", 0.0) or 0.0)
        eff = float(central.get("efficiency", 0.0) or 0.0)
        if pmax <= 0.0 or eff <= 0.0 or int(central.get("bus", 0) or 0) <= 0:
            return None
        return pmax / eff

    def _apply_spill_mode(self, reservoir: Reservoir, central: Dict[str, Any]) -> None:
        """Write ``spill_mode`` / ``spill_crest`` / the VertMax capacity.

        Only reservoirs with an enabled drain (``spillway_cost`` set) are
        touched.  A finite PLP ``VertMax > 0`` becomes the drain's
        ``spillway_capacity`` (the ``_ver`` arc that used to carry it is
        gone, see ``_reservoir_spills_via_waterway``).  Under an overflow
        mode, plpvrebemb ``VolReb`` (``10^3 m3``, same raw unit and scale
        as ``emax``) becomes ``spill_crest`` when it lies below ``emax``.
        """
        if "spillway_cost" not in reservoir:
            return
        vert_max = central.get("vert_max")
        if (
            vert_max is not None
            and "spillway_capacity" not in reservoir
            and self._spillway_capacity_mode != "default"
            and 0.0 < float(vert_max)
            and not _is_plp_no_limit(float(vert_max))
        ):
            reservoir["spillway_capacity"] = float(vert_max)
        if (
            "spillway_capacity" not in reservoir
            and self._spillway_capacity_mode != "none"
        ):
            table = (
                _spillway_capacity_table()
                if self._spillway_capacity_mode == "source"
                else {}
            )
            cap = table.get(_spillway_key(str(central["name"])))
            if cap is None:
                cap = SPILLWAY_CAPACITY_FALLBACK
                self._spillway_fallback.append(str(central["name"]))
            reservoir["spillway_capacity"] = cap
        if self._spill_mode == "free":
            return
        reservoir["spill_mode"] = self._spill_mode
        if reservoir.get("spillway_cost", 0.0) != 0.0:
            # The overflow spillway reproduces PLP's ``qrb <= vrbp`` rebalse
            # structurally and never carries a cost (owner 2026-12-06), even
            # with ``--plp-spill-costs``.
            _logger.warning(
                "%s: spill_mode=%s drops the --plp-spill-costs price %g "
                "(overflow spill is cost-free)",
                central["name"],
                self._spill_mode,
                reservoir["spillway_cost"],
            )
            reservoir["spillway_cost"] = 0.0
        vrebemb = self.vrebemb_parser
        item = vrebemb.get_item_by_name(central["name"]) if vrebemb else None
        if item is None:
            return
        crest = float(item["volume"]) * float(central.get("energy_scale", 1.0))
        emax = central.get("emax")
        if crest > 0.0 and (emax is None or crest < float(emax)):
            reservoir["spill_crest"] = crest

    @staticmethod
    def _apply_no_spill_reason(reservoir: Reservoir, central_name: str) -> None:
        """Stamp ``no_spill_reason`` on a no-spill-by-design reservoir.

        Only when the reservoir really has no spill route here (no drain
        cost, no spill junction): the flag documents the missing route,
        it never hides one that exists.  Metadata only (no LP effect).
        """
        reason = _NO_SPILL_BY_DESIGN.get(central_name.upper())
        if (
            reason is not None
            and "spillway_cost" not in reservoir
            and "spill_junction" not in reservoir
        ):
            reservoir["no_spill_reason"] = reason

    def _spillway_fields(
        self, central_name: str, *, drain_disabled: bool = False
    ) -> _ReservoirOptional:
        """Compute ``spillway_cost`` / ``spillway_capacity`` for one reservoir.

        EVERY reservoir gets its storage-drain (spillway) column ENABLED
        EXCEPT the never-drain sentinels in :pyattr:`_DRAIN_KILLED_RESERVOIRS`
        (currently ``ELTORO``) and reservoirs whose spill is carried by a
        physical ``_ver`` waterway (``drain_disabled=True``, set by
        ``_process_reservoirs`` for PLP ``VertMax > 0`` reservoirs — see
        :meth:`_reservoir_spills_via_waterway`).  This mirrors plexos2gtopt's
        ``build_reservoir_array`` spill block.  The translation is:

        - **Reservoir is NOT a never-drain sentinel** → *activate the
          reservoir spillway/drain* at zero cost.  We emit
          ``spillway_cost = 0.0`` (so the C++ ``StorageBase::add_to_lp``
          drain gate ``drain_cost.has_value()`` is satisfied) and **omit**
          ``spillway_capacity`` so ``ReservoirLP::spillway_capacity()``
          applies its finite ``+6000 m³/s`` default.  The gate's other
          half, ``drain_capacity.value_or(1.0) > 0``, is therefore
          satisfied and a *finite, free* per-block drain column is added
          to the energy balance.  The cost is **0**, not the vrebemb
          ``Costo de Rebalse``: the spill leaves the basin, and a non-zero
          drain cost generates spurious negative marginal prices.  No
          separate draining ``_ver`` waterway is emitted for these
          reservoirs (see ``_process_central``): the spill is represented
          solely by this reservoir-spillway column.  When ``ser_ver > 0``
          the reservoir's ``spill_junction`` (set in
          ``_process_reservoirs``) wires the drain column into the
          downstream junction balance, reproducing PLP's ``qv`` chain
          without a parallel arc.

          We do **not** re-introduce the ``1e30`` spillway_capacity
          sentinel here — it was removed as a free-column source — nor
          do we pin ``spillway_capacity = 0`` (which would *disable* the
          drain via the C++ gate).  Omitting the key is the minimal set
          of fields that activates a finite, free spill.

        - **Reservoir IS a never-drain sentinel** (``ELTORO``) → it gets
          *no* spillway/drain.  We return ``{}`` (both fields omitted), so
          ``drain_cost`` is unset and the C++ drain gate stays closed — no
          drain column.  Owner rule: ELTORO has no spill and no rebalse at
          all (``_process_central`` emits no ``_ver`` arc and no
          self-drain for it, and no spill_junction is written); its water
          leaves only through the turbine and the seepage arcs.  Note this means
          ``--plp-spill-costs`` does NOT reach ELTORO either: its PLP qrb
          price (5000) is not ported onto the ``_ver``/seepage arcs — the
          suppression logic in ``_process_central`` keys off "arc carries
          no fcost", and pricing that parallel path would change topology.

        Under ``--plp-spill-costs`` (opt-in, PLP-parity studies only) the
        activated drain is priced at the raw PLP cascade resolved by
        :meth:`_plp_spill_cost` instead of 0.  The mapping is
        unit-identical (both $/(m³/s·h)):

        - PLP: ``FO(qrb) = CostoReb·edur/(ScaleObj·FactTasa)``
          (``genpdreb.f::GenPDRebFO`` with ``SFPhi = ScaleObj·FPhi`` from
          ``pdmatvar.f`` and ``FPhi = FactTasa`` from ``leeeta.f``).
        - gtopt: drain-column objective = ``spillway_cost · block-duration
          · stage-discount / scale_objective`` (``storage_lp.hpp``
          ``CostHelper::block_ecost`` + ``flatten()``); plp2gtopt maps
          plpeta ``FactTasa`` → stage discount and ``--scale-objective
          1000`` matches PLP's ``ScaleObj = 1000`` runs.

        Verified on the CEN65 2-year case: LMAULE (price 5000, stage 25,
        744 h, FactTasa 1.057172) → PLP LP coefficient 3518.82 = gtopt
        drain coefficients summed over the stage's blocks.

        The ``VertMax > 0`` / ``drain_disabled`` reservoirs are already
        consistent under the flag: their spill rides the physical ``_ver``
        waterway whose ``fcost`` carries PLP's per-block ``qv`` price
        (``CVert``, see ``genpdver.f`` and ``_process_central``'s
        ``cvert_spill`` branch) — PLP prices ``qv`` at ``CVert``, not at
        the vrebemb ``Costo de Rebalse``, so no change is needed there.
        """
        if central_name.upper() in self._DRAIN_KILLED_RESERVOIRS or drain_disabled:
            # Never-drain sentinel (ELTORO), or a VertMax>0 reservoir whose
            # spill rides a physical ``_ver`` waterway → no spillway / drain
            # column.  A ``_ver`` reservoir keeps its spill arc in
            # ``_process_central``; ELTORO has no spill path at all.
            return {}

        if self._plp_spill_costs:
            # PLP-parity mode: raw vrebemb / CVert price on the drain
            # (no --spillway-cost-cap clamp).  See class docstring above.
            return {"spillway_cost": self._plp_spill_cost(central_name)}

        # Every other reservoir → activate the storage-drain at zero cost.
        # ``spillway_capacity`` is written by ``_apply_spill_mode``
        # (``--spillway-capacity``).  Cost is 0 (free): the PLP penalised
        # rebalse (plpvrebemb Costo de Rebalse, ``qrb <= vrbp`` rows) is
        # never emitted by default (owner 2026-12-06: spill leaves the
        # basin at no cost); a non-zero drain cost also produces spurious
        # negative marginal prices.
        return {"spillway_cost": 0.0}

    def _plp_spill_cost(self, central_name: str) -> float:
        """Raw PLP rebalse price for ``--plp-spill-costs`` drain pricing.

        Mirrors :meth:`_resolve_storage_bound_cost`'s source cascade but
        WITHOUT the ``vert_cost_cap`` clamp and WITHOUT the CLI /
        hard-coded fallbacks — parity studies need the exact PLP prices:

        1. ``plpvrebemb.dat`` — per-reservoir ``Costo de Rebalse``.
        2. ``plpmat.dat`` — global ``CVert`` (when > 0), $/dam³ × 3.6 →
           $/(m³/s·h) (``leemat.f:119``, ``genpdver.f:159``).  PLP has no
           qrb for non-vrebemb reservoirs (their ``qv`` is VertMax-bounded),
           so CVert is the closest per-flow spill price analogue for the
           storage-drain those reservoirs get in gtopt.
        3. ``0.0`` — free drain (identical to the flag-off behaviour).
        """
        if self.vrebemb_parser is not None:
            cost = self.vrebemb_parser.get_cost(central_name)
            if cost is not None and cost > 0:
                return float(cost)

        if self.plpmat_parser is not None:
            cvert = getattr(self.plpmat_parser, "vert_cost", 0.0) or 0.0
            if cvert > 0:
                # CVert is $/dam³ (leemat.f:119 scales it by 3.6); the
                # drain cost is $/(m³/s·h) like the vrebemb price above.
                return float(cvert) * PLP_DAM3_PER_FLOW_HOUR

        return 0.0

    def _apply_soft_emin(self, reservoir: Reservoir, central_name: str) -> None:
        """Add soft_emin and soft_emin_cost from plpminembh.dat if available.

        Builds per-stage arrays from the sparse minembh data.  Stages without
        data get 0 (no constraint).  The per-stage penalty is the file's
        ``EmbCostoH`` (leeminembh.f, $/dam³), written as $/hm³ (× 1000).
        A zero file cost means PLP's slack is free — the floor has no
        effect — so the stage is skipped, unless the user opts into a
        fallback price with ``--soft-emin-cost`` (default 0: no penalty
        that the source data does not define).  A negative value drops the
        plpminembh.dat floors altogether.
        """
        if not self.minembh_parser or not self.stage_parser:
            return

        entry = self.minembh_parser.get_minembh_by_name(central_name)
        if entry is None:
            return

        num_stages = self.stage_parser.num_stages
        default_cost = (
            float(self.options.get("soft_emin_cost", 0.0) or 0.0)
            if self.options
            else 0.0
        )
        if default_cost < 0:
            return  # ``--soft-emin-cost -1``: ignore plpminembh.dat entirely

        # Build per-stage arrays (0-indexed); minembh stages are 1-based.
        soft_emin_arr = [0.0] * num_stages
        soft_cost_arr = [0.0] * num_stages

        stages = entry["stage"]  # numpy int32 array, 1-based
        vmins = entry["vmin"]  # numpy float64 array [hm³]
        costs = entry["cost"]  # numpy float64 array [$/dam³]

        inert = 0
        for i, stage_num in enumerate(stages):
            idx = int(stage_num) - 1  # convert to 0-based
            if 0 <= idx < num_stages and float(vmins[i]) > 0:
                file_cost = float(costs[i])
                cost = file_cost if file_cost > 0 else default_cost
                if cost <= 0:
                    # Free slack in PLP (genpdminh.f: EmbCMinH <= 0 fixes
                    # vmh, no row) → the floor is inert; emitting it with
                    # an invented price would distort water values.
                    inert += 1
                    continue
                soft_emin_arr[idx] = float(vmins[i])
                # EmbCostoH is $ per dam³ of shortfall (genpdminh.f:
                # FO = EmbCMinH·ScaleVol/FPhi, volumes in dam³);
                # soft_emin_cost is $/hm³ and soft_emin is in hm³.
                soft_cost_arr[idx] = cost * _DAM3_PER_HM3

        if inert:
            _logger.info(
                "plpminembh: reservoir '%s': %d stage(s) with EmbCostoH = 0"
                " are inert in PLP and are not emitted",
                central_name,
                inert,
            )
        # Only add if there's at least one non-zero soft_emin
        if any(v > 0 for v in soft_emin_arr):
            reservoir["soft_emin"] = soft_emin_arr
            reservoir["soft_emin_cost"] = soft_cost_arr

    def _resolve_storage_bound_cost(self, central_name: str) -> float:
        """Per-reservoir penalty cost for soft efin / soft_emin slacks.

        Preference order (matches PLP's spill cost cascade):

        1. ``plpvrebemb.dat`` — explicit ``Costo de Rebalse`` for this
           reservoir.
        2. ``plpmat.dat`` — global ``CVert`` (when > 0).
        3. ``soft_emin_cost`` CLI default (``--soft-emin-cost``).
        4. Hard fallback ``1000.0`` \\$/hm³ so the slack is never priced
           at 0.

        Units: the result prices a volume slack, \\$/hm³.  The Costo de
        Rebalse is \\$/(m³/s·h) (``genpdreb.f``: ``FO(qrb) =
        EmbCReb·edur/FPhi``), so it is divided by 0.0036 hm³ per m³/s·h;
        ``CVert`` and ``--soft-emin-cost`` are \\$/dam³ (``leemat.f``
        scales CVert by FactTiempo), so they are multiplied by 1000.

        After resolution the value is clamped at ``vert_cost_cap`` (CLI
        ``--vert-cost-cap``, default 500.0).  Real PLP cases sometimes
        carry vrebemb costs of 5000 \\$/(m³/s·h) (1.4e6 \\$/hm³) which dominate the SDDP
        objective on iter-0 forward passes and produce an enormous UB
        until enough Benders cuts steer the trajectory; capping the
        per-slack price lets the gap close in fewer iterations at the
        cost of allowing slightly more spillage in the LP optimum.
        Set ``--vert-cost-cap=0`` to disable the cap.
        """
        cap = self.options.get("vert_cost_cap", 0.0) if self.options else 0.0
        cap = float(cap) if cap and cap > 0 else 0.0

        def _capped(value: float) -> float:
            return min(value, cap) if cap > 0 else value

        if self.vrebemb_parser is not None:
            cost = self.vrebemb_parser.get_cost(central_name)
            if cost is not None and cost > 0:
                return _capped(float(cost) / _HM3_PER_M3S_H)

        if self.plpmat_parser is not None:
            cvert = getattr(self.plpmat_parser, "vert_cost", 0.0) or 0.0
            if cvert > 0:
                return _capped(float(cvert) * _DAM3_PER_HM3)

        cli_cost = self.options.get("soft_emin_cost", 0.0) if self.options else 0.0
        if cli_cost and cli_cost > 0:
            return _capped(float(cli_cost) * _DAM3_PER_HM3)

        return _capped(1000.0)

    def _stage_volume_floor(self, central: Dict[str, Any], stage: int) -> float:
        """Hard volume floor of *stage* (1-based) [hm3].

        The central's ``vmin`` (``emin``), replaced by the plpmanem
        ``emin`` when the maintenance schedule lists that stage (PLP
        ``leemanem.f`` overwrites ``EmbVMin`` per stage).
        """
        floor = float(central.get("emin") or 0.0)
        if self.manem_parser is None:
            return floor
        entry = self.manem_parser.get_manem_by_name(str(central["name"]))
        if entry is None:
            return floor
        for stage_num, emin in zip(entry["stage"], entry["emin"], strict=False):
            if int(stage_num) == stage:
                floor = float(emin)
        return floor

    def _apply_daily_cycle(self, reservoir: Reservoir, central: Dict[str, Any]) -> None:
        """``--daily-cycle-reservoirs``: no volume state between stages.

        Every stage starts and ends with the PLP initial volume
        (``plpcnfce.dat``, inside the volume limits of the central); the
        final volume and its price have no meaning.  The
        spill goes to the river, so it is an overflow (never more than the
        inflow) unless ``--spill-mode`` already set a law: a free drain
        would release a day of storage in one block to feed the plant below.
        """
        central_name = str(central["name"])
        if _spillway_key(central_name) not in self._daily_cycle_reservoirs:
            return
        drop_volume_state(
            cast(Dict[str, Any], reservoir),
            emin=central.get("emin"),
            emax=central.get("emax"),
        )
        if "spillway_cost" in reservoir:
            reservoir.setdefault("spill_mode", "overflow")
        _logger.info(
            "daily cycle: reservoir '%s' has no volume state between stages, "
            "every stage starts and ends at %g hm3",
            central_name,
            reservoir.get("eini"),
        )

    def _apply_periodic_bounds(
        self, reservoir: Reservoir, central: Dict[str, Any]
    ) -> None:
        """``Reservoir.periodic_bounds`` under ``--typical-day-volume``.

        ``--typical-day-reservoir`` first; else, with ``auto``, ``none`` in a
        reservoir too large for the volume inside a day to matter and
        ``auto`` in the others: ``resolve_auto_bounds`` turns it into one name
        per stage when the case is complete.  gtopt has no such rule.
        """
        mode = (self.options or {}).get("typical_day_volume", "off")
        if mode == "off" or reservoir.get("daily_cycle"):
            return
        given = (self.options or {}).get("typical_day_reservoir") or {}
        bounds = given.get(_spillway_key(str(central["name"])))
        if bounds is None and mode == AUTO_BOUNDS:
            bounds = "none" if day_volume_is_small(central) else AUTO_BOUNDS
        if bounds is not None:
            reservoir["periodic_bounds"] = bounds

    def _apply_emin_ramp(self, reservoir: Reservoir, central: Dict[str, Any]) -> None:
        """``emin_ramp = from_eini`` for a reservoir that starts below vmin.

        Under ``strict_storage_emin = true`` (plp2gtopt's default) vmin
        bounds every block from the first one, so ``eini`` below the
        first stage's vmin would make the first blocks infeasible.  The
        ramp replaces the floor by the level deliverable from ``eini``
        until it reaches vmin (``emin_ramp.hpp``); reservoirs that start
        at or above vmin are left alone.  Nothing is written when the
        case selects the lax mode (no floor to ramp), nor on a daily-cycle
        reservoir: it ends every stage where it starts, so it never climbs
        out of a ramp, and gtopt brings its volume into the band of the stage.
        """
        if reservoir.get("daily_cycle"):
            return
        mo = (self.options or {}).get("model_options") or {}
        if not bool(mo.get("strict_storage_emin", True)):
            return
        eini = reservoir.get("eini")
        if not isinstance(eini, (int, float)):
            return
        floor = self._stage_volume_floor(central, 1)
        if float(eini) >= floor - 1e-9 * max(1.0, abs(floor)):
            return
        reservoir["emin_ramp"] = "from_eini"
        _logger.info(
            "emin ramp: reservoir '%s' starts at eini %.4f hm3 below vmin "
            "%.4f hm3: emin_ramp = from_eini",
            str(central.get("name", "?")),
            float(eini),
            floor,
        )

    def _terminal_volume_floor(self, central: Dict[str, Any]) -> float:
        """Hard volume floor of the last stage [hm3].

        The central's ``vmin`` (``emin``), replaced by the plpmanem
        ``emin`` when the maintenance schedule lists the last stage.
        """
        if self.stage_parser is None:
            return float(central.get("emin") or 0.0)
        return self._stage_volume_floor(central, int(self.stage_parser.num_stages))

    def _apply_soft_efin(
        self,
        reservoir: Reservoir,
        central_name: str,
        central: Dict[str, Any] | None = None,
    ) -> None:
        """Soft end-of-horizon target under ``--rules-mode hard_first``.

        ``--soft-efin on`` (the hard_first default) prices the shortfall
        of a non-trivial ``efin`` energy-equivalent: ``efin_cost = VOLL x
        energy factor`` (USD/hm3, ``WaterValueResolver.voll_volume_cost``:
        VOLL = mean cheapest falla rung, energy factor = cascade
        production factor down to the next reservoir).  ONLY efin: the
        plpmanem ``emin`` schedule and the plpminembh floors are left as
        they are (``--soft-storage-bounds`` is the switch that softens
        those too).  A reservoir that already has an ``efin_cost`` (that
        switch, a boundary-cut water value) keeps it; a zero energy
        factor (no generation down to the next reservoir) keeps efin
        hard, and so does an efin at or below the last stage's hard
        volume floor (``_terminal_volume_floor``): such an efin is the
        vmin floor itself (a rule, not a target; the column bound of
        ``strict_storage_emin = true`` already holds it, and the efin row
        is the only terminal floor if a user selects the lax mode).  Off
        under ``legacy`` and ``--soft-efin off``.
        """
        opts = self.options or {}
        if str(opts.get("rules_mode") or "hard_first") != "hard_first":
            return
        if str(opts.get("soft_efin") or "on") != "on":
            return
        efin = reservoir.get("efin")
        if not isinstance(efin, (int, float)) or efin <= 0:
            return
        if reservoir.get("efin_cost"):
            return
        # An efin at or below the hard floor (PLP vmin / the plpmanem
        # emin of the last stage) is that floor, not a target: it stays
        # hard.  Under strict_storage_emin = true (plp2gtopt's default
        # since internal #1030) the column bound already holds it; under
        # a user-selected lax mode the efin row is the only terminal
        # floor, and pricing it would soften vmin too.
        floor = self._terminal_volume_floor(central) if central else 0.0
        if float(efin) <= floor + 1e-9 * max(1.0, abs(floor)):
            _logger.info(
                "soft efin: reservoir '%s' efin %.4f hm3 is the hard volume "
                "floor (vmin %.4f hm3), not a target: efin kept hard",
                central_name,
                float(efin),
                floor,
            )
            return
        wvr = self._water_value_resolver
        if wvr is None:
            wvr = WaterValueResolver(
                central_parser=self.central_parser,
                cenre_parser=self.cenre_parser,
                options=opts,
            )
            self._water_value_resolver = wvr
        cost = wvr.voll_volume_cost(central_name)
        if cost <= 0.0:
            _logger.info(
                "soft efin: reservoir '%s' has no energy factor (no "
                "generation down to the next reservoir): efin kept hard",
                central_name,
            )
            return
        reservoir["efin_cost"] = cost
        _logger.info(
            "soft efin: reservoir '%s' efin %.4f hm3 soft, efin_cost "
            "%.2f USD/hm3 (VOLL %.2f USD/MWh x energy factor %.4f "
            "MWh/(m3/s*h))",
            central_name,
            float(efin),
            cost,
            wvr.voll,
            wvr.energy_factor(central_name),
        )

    def _apply_soft_storage_bounds(
        self,
        reservoir: Reservoir,
        central_name: str,
        parquet_cols: Dict[str, List[str]],
    ) -> None:
        """Relax per-reservoir efin and maintenance-emin to soft slacks.

        Gated by ``options["soft_storage_bounds"]`` (default FALSE — hard
        bounds; ``--plp-legacy`` keeps it off too).  When explicitly enabled
        via ``--soft-storage-bounds``:

        - If the reservoir has a non-trivial ``efin``, set
          ``efin_cost`` so the hard ``vol_end >= efin`` row becomes
          ``vol_end + slack >= efin`` priced at ``efin_cost``.
        - If reservoir maintenance (plpmanem.dat) populated a per-stage
          ``emin`` schedule for this reservoir AND ``soft_emin`` was
          not already set by ``_apply_soft_emin`` (plpminembh.dat),
          route the maintenance schedule into ``soft_emin`` priced at
          the same per-reservoir cost, and replace the hard ``emin``
          field with the static box floor (``central["emin"]``).

        Both costs share ``_resolve_storage_bound_cost`` (vrebemb →
        CVert → CLI → fallback).
        """
        # Default OFF (hard bounds) when the key is absent — matches the CLI
        # default (see ``--soft-storage-bounds`` / ``--no-soft-storage-bounds``
        # in ``_parsers.py``).  Callers opt INTO the soft slack by setting
        # ``soft_storage_bounds=True``.
        if self.options is None or not self.options.get("soft_storage_bounds", False):
            return

        # Resolve the per-reservoir slack price.  When the auto helper
        # is enabled, derive the price from the central's cascade lost
        # production factor (energy-equivalent of stored water) so the
        # slack is strictly above any electric demand-fail price.
        # Otherwise fall back to the legacy vrebemb / CVert / CLI
        # cascade.  ``central_number`` is needed both for the auto
        # helper and the manem reroute below; resolve it once.
        central_number: Optional[int] = None
        if self.central_parser is not None:
            central_number = next(
                (
                    c["number"]
                    for c in self.central_parser.centrals_of_type.get("embalse", [])
                    if c["name"] == central_name
                ),
                None,
            )

        if (
            self._water_value_resolver is not None
            and self._water_value_resolver.is_active
            and central_number is not None
        ):
            lost_pf = self._water_value_resolver.cascade_lost_pf(central_number)
            cost = self._water_value_resolver.efin_cost_for(central_name, lost_pf)
        else:
            cost = self._resolve_storage_bound_cost(central_name)

        # ─── efin → soft via efin_cost ──────────────────────────────────
        # The terminal soft cost is the reservoir's energy-production-factor
        # estimate (``anchor × cascade_lost_pf``) UNLESS boundary cuts are
        # available for this reservoir, in which case
        # ``WaterValueResolver.efin_cost_for`` OVERWRITES it with the cut
        # lower-bound water value (see ``_build_cut_water_values``).  The
        # overwrite is now done here in Python (the legacy C++
        # ``apply_boundary_cut_soft_costs`` pass was retired): no-cut
        # reservoirs keep the EPF estimate, cut reservoirs use the
        # SDDP-revealed marginal water value.
        efin = reservoir.get("efin")
        if efin is not None and efin > 0 and cost > 0.0:
            # A 0 water value is never written: a bare ``efin_cost: 0`` is
            # an input error in gtopt (#1104); no cost keeps efin hard.
            reservoir["efin_cost"] = cost

        # ─── maintenance emin → soft_emin (if not already populated) ────
        # The hard ``emin`` field currently holds the parquet-schedule
        # column name (``"emin"``) when manem data exists for this
        # reservoir.  Detect that and reroute.
        if reservoir.get("soft_emin") is not None:
            return  # already set by plpminembh — leave it alone

        # Look up the reservoir's per-stage manem emin schedule.
        if (
            self.manem_parser is None
            or self.central_parser is None
            or self.stage_parser is None
        ):
            return

        # ``central_number`` was resolved at the top of this method.
        if central_number is None:
            return
        pcol_name = self.pcol_name(central_name, central_number)
        if pcol_name not in parquet_cols.get("emin", []):
            return  # no manem data for this reservoir

        entry = self.manem_parser.get_manem_by_name(central_name)
        if entry is None:
            return

        num_stages = self.stage_parser.num_stages
        soft_emin_arr = [0.0] * num_stages
        soft_cost_arr = [0.0] * num_stages
        stages = entry["stage"]
        emins = entry["emin"]
        for i, stage_num in enumerate(stages):
            idx = int(stage_num) - 1
            if 0 <= idx < num_stages and float(emins[i]) > 0:
                soft_emin_arr[idx] = float(emins[i])
                soft_cost_arr[idx] = cost

        if any(v > 0 for v in soft_emin_arr):
            reservoir["soft_emin"] = soft_emin_arr
            reservoir["soft_emin_cost"] = soft_cost_arr
            # Static box floor only — let the schedule live in soft_emin.
            scalar_emin = self.central_parser.centrals_of_type["embalse"]
            for c in scalar_emin:
                if c["name"] == central_name:
                    reservoir["emin"] = c["emin"]
                    break

    @staticmethod
    def _find_reservoir(system: HydroSystemOutput, name: str) -> Optional[Reservoir]:
        """Find a reservoir dict by name in the system."""
        for r in system["reservoir_array"]:
            if r["name"] == name:
                return r
        return None

    def _adjust_seepage_v0(
        self, rsv: Reservoir, segments: List[Dict[str, Any]]
    ) -> List[Dict[str, Any]]:
        """Apply ``seepage_fix.adjust_seepage_segments``.

        ``emin`` is the reservoir's scalar ``emin`` (0 when it is a
        schedule), ``emax`` its scalar ``emax``, else ``capacity``.
        """
        mode = str(self.options.get("seepage_fix", DEFAULT_SEEPAGE_FIX))

        def scalar(key: str) -> Optional[float]:
            value = rsv.get(key)
            return float(value) if isinstance(value, (int, float)) else None

        emin = scalar("emin") or 0.0
        emax = scalar("emax")
        if emax is None:
            emax = scalar("capacity")
        if emax is None:
            return segments
        return adjust_seepage_segments(
            str(rsv.get("name", "?")), segments, emin, emax, mode=mode
        )

    def _fix_first_seepage_segment(
        self, rsv: Reservoir, segments: List[Dict[str, Any]]
    ) -> List[Dict[str, Any]]:
        """Force ``q_filt(vmin) = 0`` on the first piecewise seepage segment.

        ``vmin`` is the anchor volume of ``--seepage-anchor``
        (``seepage_fix.seepage_anchor_volume``): by default the LP's
        end-of-stage volume floor (0 under ``strict_storage_emin =
        false``, plp2gtopt's default; ``emin`` when strict), so the line
        is never negative where ``efin`` can go; ``emin`` anchors at the
        reservoir's ``emin`` as before.

        PLP's filtration curves are physically expected to drop to zero at
        an empty reservoir, but the raw data in plpfilemb.dat occasionally
        violates this (e.g. CIPRESES first segment yields a non-zero
        ``q_filt`` at ``vmin`` due to fitting noise).  Without correction
        the LP can be forced to discharge water that isn't physically in
        storage, breaking the SDDP forward pass near the lower volume
        bound.

        The fix anchors the first segment at two points:
        - ``q_filt(vmin) = 0`` (new constraint)
        - ``q_filt(seg2.volume)`` = original value at the joint with
          segment 2 (preserves continuity with the rest of the curve)

        This produces a slightly different (usually steeper) slope for
        segment 1 and a corresponding intercept; segments 2+ are left
        unchanged.

        When ``options['plp_legacy']`` is true the segments are emitted
        verbatim and only a warning is logged — for bit-for-bit PLP
        comparison work.
        """
        if not segments:
            return segments

        first = segments[0]
        slope = float(first.get("slope", 0.0))
        constant = float(first.get("constant", 0.0))

        emin_raw = rsv.get("emin", 0.0)
        emin = float(emin_raw) if isinstance(emin_raw, (int, float)) else 0.0
        # Anchor volume (``--seepage-anchor``): the LP's end-of-stage floor
        # by default — emin under plp2gtopt's strict_storage_emin = true.
        opts = self.options or {}
        vmin = seepage_anchor_volume(
            emin,
            mode=str(opts.get("seepage_anchor") or DEFAULT_SEEPAGE_ANCHOR),
            strict_storage_emin=bool(
                (opts.get("model_options") or {}).get("strict_storage_emin", True)
            ),
        )

        q_at_vmin = constant + slope * vmin
        if abs(q_at_vmin) <= 1e-9:
            return segments  # already zero — no fix needed

        rsv_name = rsv.get("name", "?")
        plp_legacy = bool(self.options.get("plp_legacy", False))

        if plp_legacy or len(segments) < 2:
            # In PLP-legacy mode keep raw coefficients; if there's no
            # second segment we can't anchor the new slope cleanly.
            mode = "plp-legacy preserved" if plp_legacy else "single segment"
            _logger.warning(
                "Reservoir '%s' seepage first segment: q(vmin=%.4f)=%.4f "
                "(expected 0); %s — no fix applied.",
                rsv_name,
                vmin,
                q_at_vmin,
                mode,
            )
            return segments

        seg2_vol = float(segments[1].get("volume", 0.0))
        if seg2_vol <= vmin:
            _logger.warning(
                "Reservoir '%s' seepage: second segment starts at vol=%.4f "
                "≤ vmin=%.4f; cannot anchor first-segment fix — skipping.",
                rsv_name,
                seg2_vol,
                vmin,
            )
            return segments

        # Anchor: q(vmin)=0 and q(seg2_vol)=q_at_seg2 (continuity).
        q_at_seg2 = constant + slope * seg2_vol
        new_slope = q_at_seg2 / (seg2_vol - vmin)
        new_constant = 0.0 - new_slope * vmin  # no -0.0

        _logger.warning(
            "Reservoir '%s' seepage first segment: q(vmin=%.4f)=%.4f → 0 "
            "(rebuilt: slope %.6g→%.6g, constant %.6g→%.6g, anchored at "
            "vol=%.4f with q=%.4f).",
            rsv_name,
            vmin,
            q_at_vmin,
            slope,
            new_slope,
            constant,
            new_constant,
            seg2_vol,
            q_at_seg2,
        )

        fixed = list(segments)
        fixed[0] = {
            **first,
            "slope": new_slope,
            "constant": new_constant,
        }
        return fixed

    def _append_reservoir_constraint(
        self,
        system: HydroSystemOutput,
        rsv: Reservoir,
        element: Dict[str, Any],
        system_key: str,
        embedded_key: str,
    ) -> None:
        """Append a reservoir constraint to system-level array or embedded."""
        if self._embed_reservoir_constraints:
            cast(Dict[str, Any], rsv).setdefault(embedded_key, []).append(element)
        else:
            cast(Dict[str, Any], system)[system_key].append(element)

    def _process_seepages(
        self,
        system: HydroSystemOutput,
        central_parser: CentralParser,
    ) -> None:
        """Process seepage data from plpcenfi.dat.

        Each entry links a central (waterway source) to a receiving
        reservoir with a slope/constant seepage model.
        """
        if not self.cenfi_parser:
            return

        # Build name→waterway name lookup from the already-created turbines
        turbine_waterway: Dict[str, str] = {
            t["name"]: t["waterway"] for t in system["turbine_array"] if "waterway" in t
        }

        seep_array = system["reservoir_seepage_array"]

        for entry in self.cenfi_parser.seepages:
            central_name = entry["name"]
            reservoir_name = entry["reservoir"]

            # Resolve waterway uid
            ww_uid = turbine_waterway.get(central_name)
            if ww_uid is None:
                central = central_parser.get_central_by_name(central_name)
                if central is None:
                    _logger.warning(
                        "ReservoirSeepage central '%s' not found; skipping.",
                        central_name,
                    )
                    continue
                ww_uid = central["name"]

            # Find the target reservoir
            rsv = self._find_reservoir(system, reservoir_name)
            if rsv is None:
                central = central_parser.get_central_by_name(reservoir_name)
                if central is not None:
                    rsv = self._find_reservoir(system, central["name"])
                if rsv is None:
                    _logger.warning(
                        "ReservoirSeepage reservoir '%s' not found; skipping.",
                        reservoir_name,
                    )
                    continue

            seep_idx = len(seep_array) + len(rsv.get("seepage", [])) + 1
            seepage: Dict[str, Any] = {
                "uid": rsv["uid"],
                "name": f"{rsv['name']}_seepage_{seep_idx}",
                "waterway": ww_uid,
                "reservoir": rsv["name"],
                "slope": entry["slope"],
                "constant": entry["constant"],
            }

            # Include piecewise segments when present
            segments = entry.get("segments", [])
            if segments:
                seepage["segments"] = [
                    {
                        "volume": seg["volume"],
                        "slope": seg["slope"],
                        "constant": seg["constant"],
                    }
                    for seg in segments
                ]

            self._append_reservoir_constraint(
                system, rsv, seepage, "reservoir_seepage_array", "seepage"
            )

    def _ensure_seepage_outlets(self, system: HydroSystemOutput) -> None:
        """Give a free drain to seepage junctions whose outlets are too small.

        A ``ReservoirSeepage`` row is an equality: the seepage waterway
        carries ``q = c + s·efin`` with the segment picked from the
        stage-initial volume — exactly PLP's ``FILT_LINE`` filtration
        (``plp-filtracv.f``: tramo from ``VolIni``, row ``qf − pend·V =
        const`` on the end-of-stage volume column, ``Sentido = 'E'``).
        When the receiving junction's outlets are capped below the
        largest ``q`` the line can produce on ``[emin, emax]``, the outlet
        capacity becomes a hidden upper bound on the reservoir volume and
        the junction balance dual turns negative (CIPRESES →
        FILT_CIPRESES: PotMax/Rendi = 20.1 m³/s and VertMax = 0, while the
        first tramo, chosen at a low initial volume and extrapolated to a
        full reservoir, asks for ~30 m³/s).  PLP's LP has the same cap;
        the excess is a linearisation artefact (the true curve stays
        below the outlet capacity), so it is discarded through a free
        ``drain`` instead of being routed downstream as phantom water.

        No cost is attached; the drain is bounded by ``q_max − outlet
        capacity`` when the capacity is a scalar.  ``--plp-legacy`` keeps
        PLP's capped topology and only logs the warning.
        """
        junctions = {
            str(j.get("name")): j
            for j in system.get("junction_array", [])
            if isinstance(j, dict)
        }
        waterways = {
            str(w.get("name")): w
            for w in system.get("waterway_array", [])
            if isinstance(w, dict)
        }
        reservoirs = {
            str(r.get("name")): r
            for r in system.get("reservoir_array", [])
            if isinstance(r, dict)
        }
        plp_legacy = bool(self.options.get("plp_legacy", False))

        def _num(value: Any) -> Optional[float]:
            if isinstance(value, (int, float)) and not isinstance(value, bool):
                return float(value)
            return None

        for seep in system.get("reservoir_seepage_array", []):
            ww = waterways.get(str(seep.get("waterway")))
            rsv = reservoirs.get(str(seep.get("reservoir")))
            if ww is None or rsv is None:
                continue
            jname = ww.get("junction_b")
            junction = junctions.get(str(jname)) if jname is not None else None
            if junction is None or junction.get("drain"):
                continue
            if any(r.get("junction") == jname for r in reservoirs.values()):
                continue  # a reservoir at the junction absorbs the seepage

            vmax = _num(rsv.get("emax"))
            if vmax is None:
                vmax = _num(rsv.get("capacity"))
            if vmax is None:
                continue
            vmin = _num(rsv.get("emin")) or 0.0
            segments = seep.get("segments") or [
                {"slope": seep.get("slope", 0.0), "constant": seep.get("constant")}
            ]
            q_max = max(
                float(seg.get("constant") or 0.0) + float(seg.get("slope") or 0.0) * v
                for seg in segments
                for v in (vmin, vmax)
            )

            cap: Optional[float] = 0.0
            unbounded = False
            for w in waterways.values():
                if w.get("junction_a") != jname:
                    continue
                fmax = w.get("fmax")
                if fmax is None:
                    unbounded = True
                    break
                fval = _num(fmax)
                cap = None if (cap is None or fval is None) else cap + fval
            if not unbounded and any(
                t.get("junction_a") == jname for t in system.get("turbine_array", [])
            ):
                cap = None  # turbine outlet: capacity not known here
            if unbounded or (cap is not None and q_max <= cap + 1e-9):
                continue

            cap_txt = "schedule" if cap is None else f"{cap:.4g} m3/s"
            if plp_legacy:
                _logger.warning(
                    "Seepage '%s' can force up to %.4g m3/s into junction '%s' "
                    "whose outlets carry %s; plp-legacy keeps the cap (the "
                    "outlet capacity bounds reservoir '%s' volume).",
                    seep.get("name"),
                    q_max,
                    jname,
                    cap_txt,
                    rsv.get("name"),
                )
                continue
            overflow = str(self.options.get("seepage_overflow", "sink") or "sink")
            spill_target = rsv.get("spill_junction")
            if overflow == "spill" and spill_target not in (None, jname):
                # ``--seepage-overflow spill``: the seepage the outlet
                # cannot carry rejoins the river where the reservoir
                # spills (CIPRESES: B_C_Isla, like Ojos de Agua's own
                # outlet) instead of leaving the basin through a sink.
                # Cost-free; capped like the drain it replaces.
                uid = 1 + max(
                    (int(w.get("uid", 0)) for w in system["waterway_array"]),
                    default=0,
                )
                overflow_ww = cast(
                    Waterway,
                    {
                        "uid": uid,
                        "name": f"{jname}_overflow_{uid}",
                        "junction_a": jname,
                        "junction_b": spill_target,
                        "fmin": 0.0,
                    },
                )
                if cap is not None:
                    overflow_ww["fmax"] = q_max - cap
                system["waterway_array"].append(overflow_ww)
                waterways[str(overflow_ww["name"])] = overflow_ww
                _logger.warning(
                    "Seepage '%s' can force up to %.4g m3/s into junction "
                    "'%s' whose outlets carry %s: added a free overflow "
                    "waterway to '%s' (reservoir '%s' spill junction).",
                    seep.get("name"),
                    q_max,
                    jname,
                    cap_txt,
                    spill_target,
                    rsv.get("name"),
                )
                continue
            if overflow == "spill":
                _logger.warning(
                    "--seepage-overflow spill: reservoir '%s' has no spill "
                    "junction; seepage junction '%s' keeps a sink drain.",
                    rsv.get("name"),
                    jname,
                )
            junction["drain"] = True
            if cap is not None:
                # Only the over-forecast above the outlet capacity may
                # leave: keeps the drain from soaking up seepage that has
                # zero downstream value but could still flow on.
                junction["drain_capacity"] = q_max - cap
            self._seepage_drain_names.append(str(jname))
            _logger.warning(
                "Seepage '%s' can force up to %.4g m3/s into junction '%s' "
                "whose outlets carry %s: added a free drain so the outlet "
                "capacity does not cap reservoir '%s' volume.",
                seep.get("name"),
                q_max,
                jname,
                cap_txt,
                rsv.get("name"),
            )

    def _process_seepages_filemb(
        self,
        system: HydroSystemOutput,
        central_parser: CentralParser,
    ) -> None:
        """Process seepages from plpfilemb.dat (primary PLP seepage model).

        Each entry in plpfilemb.dat provides:
        - ``embalse``: source reservoir name (filtered reservoir)
        - ``central``: receiving central name (destination of filtrated water)
        - ``mean_seepage``: mean flow [m³/s], used as initial slope fallback
        - ``segments``: piecewise-linear seepage curve (volume→slope/constant)

        A new seepage waterway is created from the source reservoir's
        junction to the receiving central's junction.  The source reservoir
        uid drives the volume-dependent LP update, exactly as described in
        the PLP Fortran subroutine ``LeeFilEmb`` / ``GenPDFilAi``.

        This method is called instead of ``_process_seepages`` when
        ``filemb_parser`` is available.
        """
        if not self.filemb_parser:
            return

        # Build a name→uid lookup from already-created reservoirs and junctions
        reservoir_name_map: Dict[str, str] = {
            r["name"]: r["name"] for r in system["reservoir_array"]
        }

        # Build central name→number lookup for receiving centrals
        central_number: Dict[str, int] = {}
        for central_entry in central_parser.centrals:
            central_number[str(central_entry["name"])] = int(central_entry["number"])

        for entry in self.filemb_parser.seepages:
            embalse_name = entry["embalse"]
            receiving_name = entry["central"]
            segments = entry.get("segments", [])

            # Resolve source reservoir name and number
            rsv_name = reservoir_name_map.get(embalse_name)
            embalse_central = central_parser.get_central_by_name(embalse_name)
            if rsv_name is None or embalse_central is None:
                if embalse_central is None:
                    _logger.warning(
                        "Filemb embalse '%s' not found; skipping.", embalse_name
                    )
                    continue
                rsv_name = embalse_central["name"]
            embalse_number = int(embalse_central["number"])

            # Resolve receiving central junction id (NomCen → gtopt junction)
            rcv_id = central_number.get(receiving_name)
            if rcv_id is None:
                _logger.warning(
                    "Filemb receiving central '%s' not found; skipping.",
                    receiving_name,
                )
                continue

            # Receiving central without a gtopt junction (a pasada with a
            # bus gets one, see ``water_receiving_pasadas``; a central with
            # no bus and no other hydro link does not): the waterway would
            # dangle.  --seepage-orphan-target drain sends
            # the seepage to a synthetic drain junction instead.
            junction_names = {str(j.get("name")) for j in system["junction_array"]}
            rcv_junction = self._junction_names.get(rcv_id, str(rcv_id))
            if (
                rcv_junction not in junction_names
                and self.options.get("seepage_orphan_target", "drain") == "drain"
            ):
                self._ocean_junction_counter += 1
                drain_uid = _OCEAN_UID_OFFSET + self._ocean_junction_counter
                drain_name = f"{embalse_name}_filt_ocean"
                system["junction_array"].append(
                    {"uid": drain_uid, "name": drain_name, "drain": True}
                )
                self._junction_names[drain_uid] = drain_name
                _logger.warning(
                    "Filemb seepage of '%s' goes to central '%s', which has "
                    "no junction in the gtopt case: routed to drain junction "
                    "'%s' (--seepage-orphan-target drain).",
                    embalse_name,
                    receiving_name,
                    drain_name,
                )
                rcv_id = drain_uid

            # Create a new seepage waterway from source reservoir's junction
            # to receiving central's junction (matching PLP GenPDFilAi behaviour)
            filt_waterway = self._create_waterway(
                f"filt_{embalse_name}",
                embalse_number,
                rcv_id,
            )
            if filt_waterway is None:
                _logger.warning(
                    "Filemb seepage waterway for '%s'→'%s' could not be created"
                    " (source == target?); skipping.",
                    embalse_name,
                    receiving_name,
                )
                continue
            system["waterway_array"].append(filt_waterway)

            # Find the source reservoir
            rsv = self._find_reservoir(system, rsv_name)
            if rsv is None:
                _logger.warning("Filemb reservoir '%s' not found; skipping.", rsv_name)
                continue

            # Apply the q(vmin)=0 fix to the first segment unless --plp-legacy
            # is set (in which case keep raw PLP coefficients).
            segments = self._fix_first_seepage_segment(rsv, segments)
            # Remove hidden vmin floors unless --seepage-fix raw.
            segments = self._adjust_seepage_v0(rsv, segments)

            # Use first segment's values as the default slope/constant
            default_slope = segments[0]["slope"] if segments else 0.0
            default_constant = segments[0]["constant"] if segments else 0.0

            seep_array = system["reservoir_seepage_array"]
            seep_idx = len(seep_array) + len(rsv.get("seepage", [])) + 1
            seepage: Dict[str, Any] = {
                "uid": rsv["uid"],
                "name": f"{rsv['name']}_seepage_{seep_idx}",
                "waterway": filt_waterway["name"],
                "reservoir": rsv["name"],
                "slope": default_slope,
                "constant": default_constant,
            }

            if segments:
                seepage["segments"] = [
                    {
                        "volume": seg["volume"],
                        "slope": seg["slope"],
                        "constant": seg["constant"],
                    }
                    for seg in segments
                ]

            self._append_reservoir_constraint(
                system, rsv, seepage, "reservoir_seepage_array", "seepage"
            )

    def _process_reservoir_discharge_limits(
        self,
        system: HydroSystemOutput,
        central_parser: CentralParser,
    ) -> None:
        """Process drawdown limit data from plpralco.dat.

        Creates ReservoirDischargeLimit elements that constrain the stage-average
        discharge from a reservoir as a piecewise-linear function of volume.
        By default the cap is on the net drawdown (turbine + spill net of
        inflows, as PLP); with ``--no-ralco-net-drawdown`` it is on the
        turbine flow, whose reference is resolved from the turbine.

        Reservoirs listed in ``--disable-discharge-limit-for`` are skipped:
        gtopt models the discharge-limit row as a hard inequality, but PLP
        relies on its soft ``vrbp``/``vrbn`` slack pair on the same row
        (``c6531..c6540``/``c6541..c6550`` family).  Without the slack, gtopt
        can become spuriously infeasible at iter-0 of an SDDP cascade once
        the forward pass drives the reservoir down to its emin floor.
        """
        if not self.ralco_parser:
            return

        # Optional CLI-provided exclusion list (comma-separated reservoir
        # names).  Empty / unset → emit all entries (legacy behaviour).
        disabled_raw = (
            self.options.get("disable_discharge_limit_for") if self.options else None
        )
        disabled_set: set[str] = set()
        if disabled_raw:
            disabled_set = set(
                split_names(
                    disabled_raw
                    if isinstance(disabled_raw, str)
                    else ",".join(disabled_raw)
                )
            )

        # Build reservoir name → flow-source maps.  A classic coupling
        # turbine carries its flow on a ``_gen`` Waterway (``waterway``
        # ref); a built-in Turbine waterway carries it on the Turbine
        # itself (``turbine`` ref).  ``ReservoirDischargeLimit`` accepts
        # EITHER — exactly one of ``waterway`` / ``turbine`` (see
        # ``reservoir_discharge_limit.hpp``), so built-in turbines are no
        # longer skipped here.
        turbine_waterway: Dict[str, str] = {}
        builtin_turbines: set[str] = set()
        for turbine in system["turbine_array"]:
            if "waterway" in turbine:
                turbine_waterway[turbine["name"]] = turbine["waterway"]
            else:
                builtin_turbines.add(turbine["name"])

        for entry in self.ralco_parser.reservoir_discharge_limits:
            rsv_name = entry["reservoir"]
            if rsv_name in disabled_set:
                _logger.info(
                    "Skipping plpralco discharge limit for reservoir '%s' "
                    "(disabled via --disable-discharge-limit-for).",
                    rsv_name,
                )
                continue
            segments = entry.get("segments", [])

            rsv = self._find_reservoir(system, rsv_name)
            if rsv is None:
                _logger.warning(
                    "Ralco reservoir '%s' not found in reservoir_array; skipping.",
                    rsv_name,
                )
                continue

            # Resolve the flow source: legacy ``_gen`` Waterway (coupling
            # turbine) or the built-in Turbine itself.
            ww_name = turbine_waterway.get(rsv_name)
            ddl_array = system["reservoir_discharge_limit_array"]
            ddl_idx = len(ddl_array) + len(rsv.get("discharge_limit", [])) + 1
            ddl: Dict[str, Any] = {
                "uid": rsv["uid"],
                "name": f"{rsv['name']}_dlim_{ddl_idx}",
                "reservoir": rsv["name"],
            }
            if (self.options or {}).get("ralco_net_drawdown", True):
                # Default: cap the net storage drawdown (turbine + spill net
                # of inflows, PLP ``qe``) — no flow source needed, spill
                # cannot bypass the cap.
                ddl["applies_to"] = "net_drawdown"
            elif ww_name:
                # ``--no-ralco-net-drawdown``: cap the turbine flow only; a
                # ``_gen`` Waterway and a built-in Turbine are equivalent.
                ddl["waterway"] = ww_name
            elif rsv_name in builtin_turbines:
                ddl["turbine"] = rsv_name
            else:
                _logger.warning(
                    "Ralco reservoir '%s' has no turbine flow source; skipping.",
                    rsv_name,
                )
                continue

            if segments:
                ddl["segments"] = [
                    {
                        "volume": seg["volume"],
                        "slope": seg["slope"],
                        "intercept": seg["intercept"],
                    }
                    for seg in segments
                ]

            self._append_reservoir_constraint(
                system, rsv, ddl, "reservoir_discharge_limit_array", "discharge_limit"
            )

    def _process_reservoir_efficiencies(
        self,
        system: HydroSystemOutput,
    ) -> None:
        """Process reservoir efficiency data and embed inside reservoirs.

        Each entry in plpcenre.dat links a central (turbine) to a reservoir
        and provides a piecewise-linear efficiency curve (rendimiento) that
        maps reservoir volume to turbine conversion rate [MW·s/m³].
        """
        if not self.cenre_parser:
            return

        # Build turbine name→uid lookup from already-created turbines
        turbine_name_map: Dict[str, str] = {
            t["name"]: t["name"] for t in system["turbine_array"]
        }

        for entry in self.cenre_parser.efficiencies:
            central_name = entry["name"]
            reservoir_name = entry["reservoir"]

            turb_uid = turbine_name_map.get(central_name)
            if turb_uid is None:
                central_data = self.central_parser.get_central_by_name(central_name)
                if central_data is not None and central_data.get("bus", 0) <= 0:
                    _logger.debug(
                        "Efficiency central '%s': reservoir-only central"
                        " (bus<=0), no turbine; skipping.",
                        central_name,
                    )
                else:
                    _logger.warning(
                        "Efficiency central '%s': no matching turbine found;"
                        " skipping efficiency entry.",
                        central_name,
                    )
                continue

            rsv = self._find_reservoir(system, reservoir_name)
            if rsv is None:
                _logger.warning(
                    "Efficiency reservoir '%s' not found; skipping.",
                    reservoir_name,
                )
                continue

            segments: List[ProductionFactorSegment] = [
                {
                    "volume": seg["volume"],
                    "slope": seg["slope"],
                    "constant": seg["constant"],
                }
                for seg in entry["segments"]
            ]

            pfac_array = system["reservoir_production_factor_array"]
            pfac_idx = len(pfac_array) + len(rsv.get("production_factor", [])) + 1
            pfac: Dict[str, Any] = {
                "uid": rsv["uid"],
                "name": f"{rsv['name']}_pfac_{pfac_idx}",
                "turbine": turb_uid,
                "reservoir": rsv["name"],
                "mean_production_factor": entry["mean_production_factor"],
                "segments": segments,
            }
            self._append_reservoir_constraint(
                system,
                rsv,
                pfac,
                "reservoir_production_factor_array",
                "production_factor",
            )

    def _process_cenpmax(
        self,
        system: HydroSystemOutput,
    ) -> None:
        """Process plpcenpmax.dat volume-dependent Pmax(V) curves.

        Default (``cenpmax_mode = off``): nothing is written.  In PLP the
        curve recovers both the pmax and the efficiency so that each plant
        sees the plpmance pmax; gtopt takes that pmax directly
        (``--cenpmax-check`` still compares it, see ``_check_cenpmax``).

        ``cenpmax_mode = discharge_limit`` (explicit only): each
        curve becomes a
        turbine ``ReservoirDischargeLimit`` (PLP's flow cap, see
        ``_emit_cenpmax_discharge_limit``) and the turbine flow cap is set
        to ``PotMax / Rendi``; the production factor is left alone.

        Legacy (``cenpmax_mode = production_factor``), for each entry:

        - Looks up the central to recover ``pmax`` and ``efficiency``
          (Rendi). Computes the physical flow cap ``flow_ref = pmax / Rendi``.
        - Fixes the turbine's generation waterway ``fmax`` to ``flow_ref``.
        - Emits a :class:`ReservoirProductionFactor` whose segments are the
          PLP ``{volume, slope, constant}`` curve scaled by ``1/flow_ref``,
          after converting PLP's range-based intercept form to gtopt's
          point-slope form (``_cenpmax_range_to_point_slope``;
          ``--cenpmax-form point-slope`` keeps the old raw copy).
          This turns the MW curve into a production-factor curve
          (``MW / (m³/s)``) because the LP flow variable is already bounded
          by ``flow_ref``, so ``PF(V) × flow_ref`` reproduces PLP's Pmax(V).

        Entries referencing unknown centrals, centrals with ``pmax <= 0`` /
        ``efficiency <= 0``, or centrals without a turbine (bus<=0) are
        skipped with a warning.  This method is additive to
        ``_process_reservoir_efficiencies`` and appends to the same
        ``reservoir_production_factor_array``.
        """
        if not self.cenpmax_parser:
            return
        mode = str(self.options.get("cenpmax_mode") or DEFAULT_CENPMAX_MODE)
        if mode == "off" and not self.options.get("cenpmax_check"):
            # Default: gtopt takes the plpmance / base pmax directly, so
            # plpcenpmax.dat (PLP's way to make each plant see that pmax)
            # is not needed (owner decision 2026-12-08).
            return

        # Turbine name → turbine dict (covers BOTH legacy coupling turbines
        # — which carry a ``waterway`` ref — and built-in turbines, which
        # carry the flow cap on ``capacity``).
        turbine_by_name: Dict[str, Turbine] = {
            t["name"]: t for t in system["turbine_array"]
        }

        # Waterway name → waterway dict (to set fmax in place)
        waterway_by_name: Dict[str, Waterway] = {
            w["name"]: w for w in system["waterway_array"]
        }

        for idx, entry in enumerate(self.cenpmax_parser.pmax_curves, start=1):
            central_name = entry["name"]
            reservoir_name = entry["reservoir"]

            central_data = self.central_parser.get_central_by_name(central_name)
            if central_data is None:
                _logger.warning(
                    "Cenpmax central '%s' not found in central_parser; skipping.",
                    central_name,
                )
                continue

            pot_max = float(central_data.get("pmax", 0.0) or 0.0)
            efficiency = float(central_data.get("efficiency", 0.0) or 0.0)

            if pot_max <= 0.0 or efficiency <= 0.0:
                _logger.warning(
                    "Cenpmax central '%s': pmax=%g, efficiency=%g — cannot "
                    "compute flow cap; skipping.",
                    central_name,
                    pot_max,
                    efficiency,
                )
                continue

            flow_ref = pot_max / efficiency

            turbine = turbine_by_name.get(central_name)
            if turbine is None:
                if central_data.get("bus", 0) <= 0:
                    _logger.debug(
                        "Cenpmax central '%s': reservoir-only central"
                        " (bus<=0), no turbine; skipping.",
                        central_name,
                    )
                else:
                    _logger.warning(
                        "Cenpmax central '%s': no matching turbine found; skipping.",
                        central_name,
                    )
                continue

            if mode == "off":
                pass  # --cenpmax-check only: nothing is written
            elif "waterway" in turbine:
                # Legacy coupling turbine: pin the gen Waterway's flow cap.
                waterway = waterway_by_name.get(turbine["waterway"])
                if waterway is None:
                    _logger.warning(
                        "Cenpmax central '%s': generation waterway '%s' not"
                        " found; skipping.",
                        central_name,
                        turbine["waterway"],
                    )
                    continue
                waterway["fmax"] = flow_ref
            else:
                # Built-in Turbine waterway: the flow cap lives on the
                # Turbine itself (``capacity``), not a separate gen Waterway.
                turbine["capacity"] = flow_ref

            rsv = self._find_reservoir(system, reservoir_name)
            if rsv is None:
                _logger.warning(
                    "Cenpmax reservoir '%s' not found; skipping PF entry.",
                    reservoir_name,
                )
                continue

            if self.options.get("cenpmax_check"):
                self._check_cenpmax(system, central_data, entry, efficiency, flow_ref)
            if mode == "off":
                continue
            if mode == "discharge_limit":
                self._emit_cenpmax_discharge_limit(
                    system, rsv, turbine, entry, efficiency, flow_ref, idx
                )
                continue

            # Convert the raw Pmax(V) curve to production-factor units by
            # dividing by `flow_ref` (MW → MW/(m³/s)).  Type as
            # ``List[Dict[str, float]]`` so the result composes with
            # ``_merge_pf_curves_min`` (which is intentionally curve-shape-
            # agnostic — the PLP / cenre / cenpmax curves all share the
            # same ``volume / slope / constant`` keys but appear in code
            # paths under different TypedDict aliases).
            range_form = (self.options or {}).get("cenpmax_form", "range") != (
                "point-slope"
            )
            cenpmax_pf_segments: List[Dict[str, float]]
            if range_form:
                cenpmax_pf_segments = _cenpmax_range_to_point_slope(
                    entry["segments"], flow_ref, central_name
                )
            else:
                # Pre-fix behaviour (--cenpmax-form point-slope): PLP's
                # intercept-form constants copied as point-slope values.
                cenpmax_pf_segments = [
                    {
                        "volume": float(seg["volume"]),
                        "slope": float(seg["slope"]) / flow_ref,
                        "constant": float(seg["constant"]) / flow_ref,
                    }
                    for seg in entry["segments"]
                ]

            # When plpcenre ALSO provides a PF curve for this reservoir,
            # merge the two sources by taking the MIN value at each
            # plpcenpmax breakpoint — the most restrictive curve wins,
            # matching PLP's combined physics where turbine flow is
            # bounded by BOTH Rendi (efficiency) and Pmax (power cap).
            # Emit a single replacement entry; drop the cenre one.
            pfac_array = system["reservoir_production_factor_array"]
            cenre_idx = next(
                (
                    i
                    for i, e in enumerate(pfac_array)
                    if e.get("reservoir") == rsv["name"]
                ),
                None,
            )

            scaled_segments = cenpmax_pf_segments
            if cenre_idx is not None:
                cenre_entry = pfac_array[cenre_idx]
                cenre_segs = cenre_entry.get("segments", [])
                if cenre_segs:
                    scaled_segments = (
                        _merge_pf_envelopes(cenpmax_pf_segments, cenre_segs)
                        if range_form
                        else _merge_pf_curves_min(cenpmax_pf_segments, cenre_segs)
                    )
                pfac_array.pop(cenre_idx)
                embedded = rsv.get("production_factor", [])
                if isinstance(embedded, list):
                    rsv["production_factor"] = [
                        e for e in embedded if e is not cenre_entry
                    ]
                _logger.warning(
                    "Reservoir '%s' has both plpcenre and plpcenpmax PF "
                    "curves — emitting MIN-envelope combined curve "
                    "(%d segments) in place of '%s'.",
                    rsv["name"],
                    len(scaled_segments),
                    cenre_entry.get("name", "?"),
                )

            # No second intercept -> point-slope conversion here: the range
            # form (default) already converted each curve with
            # ``_cenpmax_range_to_point_slope`` and merged the envelopes in
            # point-slope form (``_merge_pf_envelopes``); ``--cenpmax-form
            # point-slope`` keeps the pre-fix raw copy on purpose.

            pfac: Dict[str, Any] = {
                "uid": rsv["uid"],
                "name": f"{rsv['name']}_pmax_pfac_{idx}",
                "turbine": central_name,
                "reservoir": rsv["name"],
                "mean_production_factor": efficiency,
                "segments": scaled_segments,
            }
            self._append_reservoir_constraint(
                system,
                rsv,
                pfac,
                "reservoir_production_factor_array",
                "production_factor",
            )

    def _cenpmax_stage_cap(self, central_data: Dict[str, Any]) -> Dict[int, float]:
        """Largest plpmance / base pmax [MW] per stage of one central."""
        mance = (
            self.mance_parser.get_mance_by_name(str(central_data["name"]))
            if self.mance_parser is not None
            else None
        )
        blocks = list(getattr(self.block_parser, "blocks", None) or [])
        return stage_pmax(float(central_data.get("pmax", 0.0) or 0.0), mance, blocks)

    def _cenpmax_volume_range(self, reservoir: str) -> tuple[float, float, float]:
        """``(emin, emax, vol_ini)`` [hm3] of the curve's reservoir."""
        rsv = self.central_parser.get_central_by_name(reservoir) or {}
        emin = float(rsv.get("emin", 0.0) or 0.0)
        emax = float(rsv.get("emax", 0.0) or 0.0)
        vol_ini = float(rsv.get("vol_ini", emin) or emin)
        return emin, max(emax, emin), vol_ini

    def _check_cenpmax(
        self,
        system: HydroSystemOutput,
        central_data: Dict[str, Any],
        entry: Dict[str, Any],
        efficiency: float,
        flow_ref: float,
    ) -> None:
        """Three-way check of one curve (informational, every mode).

        Compares (a) PLP's Pmax(V), (b) ``pf(V) * qmax`` and (c) the
        plpmance / base pmax per stage at the curve breakpoints inside
        ``[emin, emax]``, at ``emin`` / ``emax`` and at the initial volume
        (PLP's stage-1 ``VolIni``); see
        :func:`plp2gtopt.cenpmax_check.three_way_rows`.
        """
        central = str(central_data["name"])
        emin, emax, vol_ini = self._cenpmax_volume_range(str(entry["reservoir"]))
        breaks = [float(s["volume"]) for s in entry.get("segments", [])]
        volumes = [v for v in breaks if emin <= v <= emax] + [emin, emax, vol_ini]
        pf_segments = next(
            (
                list(p.get("segments", []))
                for p in system["reservoir_production_factor_array"]
                if p.get("turbine") == central and p.get("segments")
            ),
            None,
        )
        self.cenpmax_check_rows.extend(
            three_way_rows(
                central,
                list(entry.get("segments", [])),
                pf_segments=pf_segments,
                rendi=efficiency,
                flow_ref=flow_ref,
                stage_cap=self._cenpmax_stage_cap(central_data),
                volumes=volumes,
            )
        )

    def _emit_cenpmax_discharge_limit(
        self,
        system: HydroSystemOutput,
        rsv: Reservoir,
        turbine: Turbine,
        entry: Dict[str, Any],
        efficiency: float,
        flow_ref: float,
        idx: int,
    ) -> None:
        """Write one plpcenpmax curve as a turbine ReservoirDischargeLimit.

        PLP (``Rendim`` in ``plp-rendim.f``, ``FPmaxvol`` in
        ``plp-fpmaxvol.f``) caps the turbine FLOW column at
        ``min(Pmax(V), PotMax) / Rendi`` with ``Pmax(V) = c_i + s_i V`` on
        the range segment ``v_i <= V < v_{i+1}`` and no curve cap below
        the first breakpoint; the production factor stays the plpcenre /
        Rendi one.  ``ReservoirDischargeLimit`` has exactly that form
        (range segments, ``flow_b <= intercept + slope * efin`` per
        block), so each curve maps 1:1 with ``intercept = c_i / Rendi``,
        ``slope = s_i / Rendi``.  A leading ``{0, 0, PotMax / Rendi}``
        segment reproduces the uncapped range below the first breakpoint
        (the turbine capacity ``PotMax / Rendi`` still applies there).
        """
        segments: List[Dict[str, float]] = []
        curve = entry.get("segments", [])
        if curve and float(curve[0].get("volume", 0.0)) > 0.0:
            segments.append({"volume": 0.0, "slope": 0.0, "intercept": flow_ref})
        segments.extend(
            {
                "volume": float(seg["volume"]),
                "slope": float(seg["slope"]) / efficiency,
                "intercept": float(seg["constant"]) / efficiency,
            }
            for seg in curve
        )
        if not segments:
            return

        ddl_array = system["reservoir_discharge_limit_array"]
        used = {int(d["uid"]) for d in ddl_array}
        used.update(int(d["uid"]) for d in rsv.get("discharge_limit", []))
        uid = int(rsv["uid"])
        while uid in used:
            uid += 1
        ddl: Dict[str, Any] = {
            "uid": uid,
            "name": f"{rsv['name']}_pmax_dlim_{idx}",
            "reservoir": rsv["name"],
        }
        if "waterway" in turbine:
            ddl["waterway"] = turbine["waterway"]
        else:
            ddl["turbine"] = turbine["name"]
        ddl["segments"] = segments
        self._append_reservoir_constraint(
            system, rsv, ddl, "reservoir_discharge_limit_array", "discharge_limit"
        )

    def _promote_reservoir_soft_emin_to_parquet(
        self, system: HydroSystemOutput
    ) -> None:
        """Normalise per-reservoir ``soft_emin`` / ``soft_emin_cost``
        emissions so the strict gtopt JSON parser accepts them.

        * ``soft_emin`` carries the per-stage minimum-energy floors and
          is genuinely time-varying, so it goes to
          ``Reservoir/soft_emin.parquet`` (one row per stage, one
          ``uid:N`` column per reservoir).  The reservoir's inline list
          is replaced with the FileSched string sentinel
          ``"soft_emin"``.
        * ``soft_emin_cost`` is a single penalty rate (either the CLI
          default or the per-reservoir resolved cost — see
          `_resolve_storage_bound_cost`).  Its emission as a 1-D
          repeating list was incidental: emit it as a scalar instead
          (`Real` is the first alternative in the TB variant, so the
          parser accepts it natively).

        gtopt's `OptTBRealFieldSched` is a
        ``variant<Real, vector<vector<Real>>, FileSched>`` — a 1-D
        inline array is not a valid shape, so without this promotion
        the strict daw::json parser bails out with
        ``Expected array type to begin with '['`` on the first scalar
        of the inline list.  Idempotent — a no-op when no reservoir
        has an inline list.
        """
        soft_emin_rows: list[tuple[int, int, float]] = []

        for reservoir in system.get("reservoir_array", []):
            uid = reservoir["uid"]
            soft_emin = reservoir.get("soft_emin")
            if isinstance(soft_emin, list):
                for stage_idx, v in enumerate(soft_emin):
                    soft_emin_rows.append((stage_idx + 1, uid, float(v)))
                # Post-rewrite the inline `list[float]` to a FileSched
                # reference string ("soft_emin").  The TypedDict shape
                # is the pre-rewrite contract — silence mypy on this
                # intentional in-place type change.
                reservoir["soft_emin"] = "soft_emin"  # type: ignore[typeddict-item]  # ty: ignore[invalid-assignment]

            soft_cost = reservoir.get("soft_emin_cost")
            if isinstance(soft_cost, list):
                # The per-stage list is the same scalar repeated (either
                # the CLI default or `_resolve_storage_bound_cost`).
                # Collapse to the first non-zero value, or 0.0 if the
                # list is all zeros (which means soft_emin itself was
                # also all zeros and the upstream paths would not have
                # set the list in the first place).
                non_zero = next((float(c) for c in soft_cost if float(c) > 0), 0.0)
                reservoir["soft_emin_cost"] = non_zero  # type: ignore[typeddict-item]  # ty: ignore[invalid-assignment]

        if not soft_emin_rows:
            return

        output_dir = (
            self.options["output_dir"] / "Reservoir"
            if "output_dir" in self.options
            else Path("Reservoir")
        )
        output_dir.mkdir(parents=True, exist_ok=True)

        df = pd.DataFrame(soft_emin_rows, columns=["stage", "uid", "value"])
        wide = (
            df.pivot(index="stage", columns="uid", values="value")
            .fillna(0.0)
            .reset_index()
        )
        wide.columns = ["stage"] + [f"uid:{c}" for c in wide.columns[1:]]
        self.write_dataframe(wide, output_dir, "soft_emin")

    def _write_parquet_files(self) -> Dict[str, List[str]]:
        """Write demand data to Parquet file format."""
        #
        # write the manem data
        #
        output_dir = (
            self.options["output_dir"] / "Reservoir"
            if "output_dir" in self.options
            else Path("Reservoir")
        )
        output_dir.mkdir(parents=True, exist_ok=True)
        manem_writer = ManemWriter(
            self.manem_parser,
            self.central_parser,
            self.stage_parser,
            self.options,
            block_parser=self.block_parser,
        )
        manem_cols = manem_writer.to_parquet(output_dir)

        #
        # collect the cols
        #

        return manem_cols

    def _write_transit_waterway_bounds(self) -> None:
        """Emit ``Waterway/fmin.parquet`` + ``Waterway/fmax.parquet``.

        Mirrors the per-stage plpmance flow envelope onto the gen
        waterway of every transit-only central (``bus = 0``, e.g.
        LMAULE, B_LaMina) that has plpmance entries.  These centrals
        have no generator entry, so the existing
        ``Generator/pmin.parquet`` columns sit unconsumed.  We rekey
        the columns from ``uid:<central_id>`` to ``uid:<gen_waterway_uid>``
        and write fresh parquet files in the Waterway subdirectory.
        Only sets ``fmin`` / ``fmax`` string refs on a gen waterway
        if the corresponding parquet column survives ManceWriter's
        static-fill drop (a column whose entries all match the
        central's static ``pmin`` / ``pmax`` is dropped — there is no
        per-stage override to wire).

        No-op when there are no transit centrals needing wiring or
        when the required parsers were not provided.
        """
        if not self._transit_gen_waterways:
            return
        if (
            self.mance_parser is None
            or self.block_parser is None
            or self.central_parser is None
        ):
            return

        names_set = {nm for _, _, nm, _ in self._transit_gen_waterways}
        items = [m for m in self.mance_parser.mances if m["name"] in names_set]
        if not items:
            return

        rename_map = {
            f"uid:{cid}": f"uid:{wuid}"
            for cid, wuid, _, _ in self._transit_gen_waterways
        }

        writer = ManceWriter(
            mance_parser=self.mance_parser,
            central_parser=self.central_parser,
            block_parser=self.block_parser,
            options=self.options,
        )
        df_pmin, df_pmax = writer.to_dataframe(items=items)
        df_fmin = df_pmin.rename(columns=rename_map)
        df_fmax = df_pmax.rename(columns=rename_map)

        out_dir = (
            self.options["output_dir"] / "Waterway"
            if "output_dir" in self.options
            else Path("Waterway")
        )
        out_dir.mkdir(parents=True, exist_ok=True)
        if not df_fmin.empty:
            writer.write_dataframe(df_fmin, out_dir, "fmin")
        if not df_fmax.empty:
            writer.write_dataframe(df_fmax, out_dir, "fmax")

        # Upgrade ``fmin`` / ``fmax`` to string refs on each gen
        # waterway whose column survived the parquet write.  Centrals
        # whose values matched the static fill (e.g. CLAJRUCUE/
        # RIO_TENO with all-zero pmin) keep their numeric defaults.
        fmin_uids = set(df_fmin.columns) if not df_fmin.empty else set()
        fmax_uids = set(df_fmax.columns) if not df_fmax.empty else set()
        wired_fmin = wired_fmax = 0
        for _, wuid, _, ww in self._transit_gen_waterways:
            col = f"uid:{wuid}"
            if col in fmin_uids:
                ww["fmin"] = "fmin"
                wired_fmin += 1
            if col in fmax_uids:
                ww["fmax"] = "fmax"
                wired_fmax += 1
        _logger.info(
            "Wrote per-stage Waterway fmin/fmax (%d/%d gen waterways) "
            "for transit central(s): %s",
            wired_fmin,
            wired_fmax,
            ", ".join(sorted(names_set)),
        )
