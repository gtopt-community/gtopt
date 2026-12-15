"""Aperture writer — convert PLP aperture definitions to gtopt format.

Reads the parsed PLP aperture index files (``plpidape.dat`` /
``plpidap2.dat``) and writes:

1. An ``aperture_array`` in the simulation JSON block — each entry maps an
   aperture UID to a ``source_scenario`` UID with equal probability.
   Sorted **wettest → driest** by global ``flow × duration`` across the
   whole horizon when affluent data is available; falls back to PLP
   first-appearance order otherwise.
2. Per-phase ``Phase.apertures`` lists sorted **wettest → driest** by
   per-phase wetness — pairs with ``SddpOptions.num_apertures`` to pick
   the top-N wettest per phase per cascade level.
3. Optionally, Parquet files in an ``aperture_directory`` when the aperture
   references a hydrology class that is *not* part of the forward-scenario
   set, requiring separate affluent data.
"""

import collections
import logging
from typing import Any, Dict, List, Optional, Tuple

from pathlib import Path

import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq

from gtopt_shared.aperture_merge import (
    DEFAULT_SNOWMELT_APERTURES,
    hydrology_apertures,
    hydrology_weights,
    merged_probabilities,
    rebuild_repeated_block,
    set_phase_apertures,
)
from gtopt_shared.aperture_order import order_wettest_first, wetness_sort_key
from gtopt_shared.csv_io import write_csv
from gtopt_shared.dataframe import to_long_layout
from gtopt_shared.safe_archive import require_plain_name
from gtopt_shared.parquet import (
    DEFAULT_COMPRESSION as _DEFAULT_COMPRESSION,
    probe_parquet_codec as _probe_parquet_codec,
)


_LOG = logging.getLogger(__name__)


def _unique_hydro_indices(
    idape_parser: Any,
    idap2_parser: Any,
    num_simulations: int,
    num_stages: int,
) -> set[int]:
    """Collect all unique 1-based hydrology indices referenced by apertures."""
    indices: set[int] = set()

    if idap2_parser is not None:
        for entry in idap2_parser.items:
            indices.update(entry["indices"])

    if idape_parser is not None:
        for entry in idape_parser.items:
            indices.update(entry["indices"])

    return indices


def warn_repeated_apertures(
    idap2_parser: Any,
    *,
    skip_stages: Optional[set[int]] = None,
) -> List[str]:
    """Report the hydrologies an operator repeats in ``plpidap2.dat``.

    ``plpidap2.dat`` is the list gtopt's apertures are built from.  A
    hydrology listed several times in a stage (e.g. a dry year repeated
    to reinforce a condition) is ONE aperture whose probability is the
    number of repeats over the list length
    (``Phase.aperture_probabilities``): logged as information.  The
    deshielo stages (*skip_stages*) are left out: they have their own
    warning (:func:`plp2gtopt.snowmelt.report_deshielo`).
    """
    skip = skip_stages or set()
    messages: List[str] = []
    for entry in idap2_parser.items if idap2_parser is not None else []:
        if int(entry["stage"]) in skip:
            continue
        indices = list(entry.get("indices", []))
        counts = collections.Counter(indices)
        repeats = sorted((h, n) for h, n in counts.items() if n > 1)
        if not repeats:
            continue
        listed = ", ".join(
            f"hydrology {h} {n} times (weight {n}/{len(indices)})" for h, n in repeats
        )
        messages.append(
            f"plpidap2.dat stage {int(entry['stage'])}: aperture list repeats "
            f"{listed}: merged into one aperture with that probability."
        )
    for text in messages:
        _LOG.info("%s", text)
    return messages


class ApertureResult:
    """Result of ``build_aperture_array``.

    Attributes
    ----------
    aperture_array : list of dict
        Aperture definitions for ``simulation.aperture_array``.
    extra_scenarios : list of dict
        Aperture-only scenarios to append to ``simulation.scenario_array``.
        These carry ``input_directory`` pointing to the aperture directory
        so the C++ reads their flow data from there.
    """

    __slots__ = ("aperture_array", "extra_scenarios")

    def __init__(
        self,
        aperture_array: List[Dict[str, Any]],
        extra_scenarios: List[Dict[str, Any]],
    ) -> None:
        self.aperture_array = aperture_array
        self.extra_scenarios = extra_scenarios


def aperture_scenario_uid_offset(max_scenario_uid: int) -> int:
    """UID offset for decoupled (cache-backed) aperture scenarios.

    Returns the smallest power of ten strictly greater than
    ``max_scenario_uid`` (minimum 100), so
    ``offset + hydro_1based`` never collides with a forward scenario UID
    and stays human-decodable (e.g. forward uids 51..68 → offset 100 →
    aperture scenario 151 = raw aflce column 51).
    """
    offset = 100
    while offset <= max_scenario_uid:
        offset *= 10
    return offset


def build_aperture_array(
    idap2_parser: Any,
    scenario_hydro_map: Dict[int, int],
    num_stages: int,
    max_scenario_uid: int = 0,
    aperture_directory: str = "",
    aflce_parser: Any = None,
    block_parser: Any = None,
    decouple_forward: bool = False,
) -> ApertureResult:
    """Build the ``aperture_array`` for the simulation JSON block.

    Uses ``plpidap2.dat`` (simulation-independent) as the primary source.
    ``plpidap2.dat`` is **stage-indexed**: each stage entry lists the 1-based
    hydrology class indices that serve as apertures at that stage.  The global
    aperture set is the union of all stages 1..``num_stages``.

    Ordering:
      * When ``aflce_parser`` and ``block_parser`` are provided, entries are
        sorted by **global wetness descending** (wettest first → driest last)
        via :func:`compute_global_wetness`, with deterministic uid-ascending
        tiebreak.  The C++ solver, when ``Phase.apertures`` is empty, falls
        back to iterating ``aperture_array`` in this order.
      * When either parser is ``None`` (thermal-only / partial data),
        entries fall back to **first-appearance order** from
        ``plpidap2.dat`` — preserves legacy behaviour for callers that
        don't have affluent data wired through.

    Hydrologies that are in the forward scenario set reuse the existing
    scenario UID.  Hydrologies that are **not** in the forward set get a
    new aperture-only scenario UID (starting above ``max_scenario_uid``)
    and are returned in ``extra_scenarios`` so the caller can append them
    to ``scenario_array``.

    Parameters
    ----------
    idap2_parser
        Parsed ``plpidap2.dat`` data (``IdAp2Parser``), or ``None``.
    scenario_hydro_map : dict
        Maps 0-based hydrology index → gtopt scenario UID.
    num_stages : int
        Number of output stages (only stages 1..num_stages are considered).
    max_scenario_uid : int
        Largest existing scenario UID; new aperture-only scenarios start
        above this value.
    aperture_directory : str
        Path to the aperture data directory (used as ``input_directory``
        for aperture-only scenarios).
    aflce_parser, block_parser
        Parsed ``plpaflce.dat`` / ``plpblo.dat`` data.  Optional — passing
        ``None`` disables the global wetness sort and falls back to
        first-appearance order.
    decouple_forward : bool
        When True, NO aperture aliases a forward scenario: every aperture
        hydro becomes a cache-backed scenario (raw static aflce column
        written to the ``aperture_directory``) under a collision-free UID
        (``aperture_scenario_uid_offset(max_scenario_uid) + hydro_1based``).
        Required when the forward scenarios rotate their hydrology column
        per stage (``plpidsim.dat`` with January-boundary rotation):
        ``plpidap2.dat`` aperture classes reference RAW aflce columns per
        stage, while the C++ backward pass reads a forward
        ``source_scenario``'s (now rotated) in-memory data — the legacy
        alias would feed the wrong year from the first rotation boundary
        on (see ``sddp_aperture.cpp`` ``apply_aperture_update``).

    Returns
    -------
    ApertureResult
        ``.aperture_array`` and ``.extra_scenarios``.
    """
    if idap2_parser is None:
        return ApertureResult([], [])

    # Collect the union of all used stages' aperture indices preserving
    # first-appearance order.  plpidap2.dat is stage-indexed — we must
    # iterate over all output stages, not only stage 1.
    seen: set[int] = set()
    unique_hydros: list[int] = []
    for entry in idap2_parser.items:
        if 1 <= entry["stage"] <= num_stages:
            for h in entry["indices"]:
                if h not in seen:
                    seen.add(h)
                    unique_hydros.append(h)

    # Fallback: if num_stages filter yielded nothing, use the first entry
    if not unique_hydros and idap2_parser.items:
        for h in idap2_parser.items[0]["indices"]:
            if h not in seen:
                seen.add(h)
                unique_hydros.append(h)

    if not unique_hydros:
        return ApertureResult([], [])

    # Sort by global wetness desc when affluent data is available.
    # Hydros not seen in the wetness map fall back to 0.0 → sort to the
    # dry end with uid-ascending tiebreak; preserves determinism.
    if aflce_parser is not None and block_parser is not None:
        global_wetness = compute_global_wetness(
            aflce_parser,
            block_parser,
            num_stages,
        )
        if global_wetness:
            unique_hydros.sort(key=wetness_sort_key(global_wetness))

    num_apertures = len(unique_hydros)
    prob = 1.0 / num_apertures

    # Track aperture-only hydrologies — these need extra scenarios in
    # scenario_array so the C++ solver can find them.  The scenario UID
    # matches the Fortran 1-based hydrology index (PLP convention).
    aperture_hydro_seen: set[int] = set()

    aperture_array: List[Dict[str, Any]] = []
    extra_scenarios: List[Dict[str, Any]] = []

    # Only emit aperture-only entries when an `aperture_directory` is
    # configured.  Without it the C++ aperture solver has nowhere to
    # load the per-hydrology affluent data from — at runtime it logs
    # `SDDP Aperture [...]: source_scenario X not found and no
    # aperture cache, skipping` for every wrapped hydro and falls
    # back to a Benders cut (which is what would happen without
    # apertures at all, but with a misleading warning per cell per
    # iteration).  Worse, the spurious entries break the
    # `validate_planning::check_aperture_references` invariant added
    # in this same change set: phase apertures that reference
    # aperture uids whose source_scenario isn't in scenario_array.
    #
    # Observed on the full CEN PLP case: plpidap2.dat's late stages wrap to
    # PLP hydros 01 and 02 (1-based hydros 1 and 2).  Those hydros'
    # 0-based indices (0 and 1) are NOT in the forward scenario set
    # (which uses 0-based hydros 50..65 → scenario uids 51..66), so
    # the pre-fix code emitted apertures uid=1 and uid=2 with
    # source_scenario=1 and =2 — neither of which exist as scenarios.
    # With `aperture_directory` blank, those apertures are dead
    # weight and pollute every phase's aperture list.  When it IS
    # configured (and `write_aperture_afluents` populates the
    # parquet directory), the legacy behaviour is preserved.
    have_aperture_directory = bool(aperture_directory)

    # Decoupled mode is only viable when the aperture directory exists —
    # without it there is nowhere to serve the raw-column data from.
    if decouple_forward and not have_aperture_directory:
        _LOG.warning(
            "build_aperture_array: decouple_forward requested but no "
            "aperture_directory configured; falling back to forward-"
            "scenario aliasing (aperture data may be wrong for rotated "
            "stages)"
        )
        decouple_forward = False

    uid_offset = aperture_scenario_uid_offset(max_scenario_uid)

    for hydro_1based in unique_hydros:
        hydro_0based = hydro_1based - 1
        # Look up the gtopt scenario UID for this hydrology.  Under
        # ``decouple_forward`` the forward alias is skipped entirely:
        # apertures must read the RAW static aflce column, which only
        # the aperture cache provides once the forward data rotates.
        scenario_uid = (
            None if decouple_forward else scenario_hydro_map.get(hydro_0based)
        )
        if scenario_uid is None:
            if not have_aperture_directory:
                # Skip entirely: no place to source the affluent data
                # from, and the runtime would silently drop these
                # apertures with a confusing source_scenario warning.
                continue
            # Cache-backed scenario UID.  Legacy (non-decoupled): the
            # Fortran 1-based hydro index (PLP convention; safe — the
            # hydro is not in the forward set).  Decoupled: offset the
            # index so it can never collide with a forward scenario UID
            # (the C++ resolves source_scenario against the forward set
            # FIRST and would silently read rotated data on collision).
            scenario_uid = (
                uid_offset + hydro_1based if decouple_forward else hydro_1based
            )
            if hydro_0based not in aperture_hydro_seen:
                aperture_hydro_seen.add(hydro_0based)
                extra_scenarios.append(
                    {
                        "uid": scenario_uid,
                        "hydrology": hydro_0based,
                        "input_directory": aperture_directory,
                    }
                )

        aperture_array.append(
            {
                "uid": hydro_1based,
                "source_scenario": scenario_uid,
                "probability_factor": prob,
            }
        )

    # Re-normalise probability_factor across the surviving apertures
    # so the SDDP backward-pass aggregation stays a proper expectation
    # (sum == 1).  Skipping this would leave the per-aperture weight at
    # `1 / num_apertures` even after we dropped some — under-counting
    # the recourse cost.
    if aperture_array:
        new_prob = 1.0 / len(aperture_array)
        for ap in aperture_array:
            ap["probability_factor"] = new_prob

    return ApertureResult(aperture_array, extra_scenarios)


def _compute_wetness_over_stages(
    aflce_parser: Any,
    block_parser: Any,
    valid_plp_stages: set[int],
) -> Dict[int, float]:
    """Inner reducer shared by :func:`compute_phase_wetness` and
    :func:`compute_global_wetness`.

    Iterates ``aflce_parser`` once, summing ``flow × duration`` for every
    block whose 1-based PLP stage is in ``valid_plp_stages``.  Returns
    ``hydro_1based → total_water``; hydrologies with no contribution are
    omitted.
    """
    if aflce_parser is None or block_parser is None or not valid_plp_stages:
        return {}

    # Block-number -> duration for blocks falling inside the window.
    block_dur: Dict[int, float] = {}
    for blk in block_parser.items:
        if int(blk["stage"]) in valid_plp_stages:
            block_dur[int(blk["number"])] = float(blk["duration"])

    if not block_dur:
        return {}

    wetness: Dict[int, float] = {}
    for central in aflce_parser.items:
        flow = central.get("flow")
        block_nums = central.get("block")
        if flow is None or block_nums is None or flow.size == 0:
            continue

        # Build a duration vector aligned with this central's block order.
        # Blocks not in the window contribute 0 → row drops out of the
        # sum.  One numpy multiply per central, no Python inner loop.
        dur_vec = np.fromiter(
            (block_dur.get(int(b), 0.0) for b in block_nums),
            dtype=np.float64,
            count=len(block_nums),
        )
        if not dur_vec.any():
            continue

        # NaN -> 0 so a single missing flow value doesn't poison the
        # whole hydro's ranking (apertures would all sort to NaN-end
        # otherwise).
        flow_clean = np.nan_to_num(flow, nan=0.0)
        contrib = (flow_clean * dur_vec[:, None]).sum(axis=0)  # (num_hydros,)
        for h0, val in enumerate(contrib):
            if val:
                hydro_1based = h0 + 1
                wetness[hydro_1based] = wetness.get(hydro_1based, 0.0) + float(val)

    return wetness


def compute_phase_wetness(
    aflce_parser: Any,
    block_parser: Any,
    phase: Dict[str, Any],
    num_stages: int,
) -> Dict[int, float]:
    """Sum ``flow × duration`` over a phase for every hydrology.

    For each hydrology h, returns the total water (flow × block-duration)
    summed across every central in ``aflce_parser`` and every block whose
    PLP stage falls within the phase window.  Used by
    :func:`build_phase_apertures` to sort per-phase apertures **wettest →
    driest**, so the gtopt SDDP backward pass running with
    ``aperture_chunk_mode = per_scene`` (or ``chunked``) groups similar
    bounds into the same chunk and gets warm-start reuse on the shared LP
    clone.

    Returns an empty dict when either parser is ``None`` (thermal-only
    cases, or callers that don't have the affluent / block data wired
    through).  The caller falls back to UID order in that case.

    Parameters
    ----------
    aflce_parser
        Parsed ``plpaflce.dat`` data (``AflceParser``), or ``None``.
        Each entry exposes ``flow`` (``(num_blocks, num_hydros)`` numpy
        array) and ``block`` (numpy array of block numbers).
    block_parser
        Parsed ``plpblo.dat`` data (``BlockParser``), or ``None``.  Each
        item exposes ``number``, ``stage`` (1-based PLP), and ``duration``.
    phase : dict
        Phase definition with ``first_stage`` (0-based) and ``count_stage``.
    num_stages : int
        Number of output stages (clamps the phase window upper bound).

    Returns
    -------
    dict
        Mapping ``hydro_1based -> total_water`` (units: whatever
        ``aflce.flow × block.duration`` is — only the ranking matters).
        Hydrologies with no contribution are omitted.
    """
    if aflce_parser is None or block_parser is None:
        return {}

    first_stage_0 = int(phase.get("first_stage", 0))
    count = int(phase.get("count_stage", 0))
    last_plp_stage = min(first_stage_0 + count, num_stages)
    if last_plp_stage <= first_stage_0:
        return {}
    # PLP stages are 1-based; phase first_stage is 0-based.
    valid_plp_stages = set(range(first_stage_0 + 1, last_plp_stage + 1))
    return _compute_wetness_over_stages(
        aflce_parser,
        block_parser,
        valid_plp_stages,
    )


def compute_global_wetness(
    aflce_parser: Any,
    block_parser: Any,
    num_stages: int,
) -> Dict[int, float]:
    """Sum ``flow × duration`` over the entire planning horizon for every
    hydrology.

    Mirror of :func:`compute_phase_wetness` but with the window covering
    every PLP stage ``1..num_stages``.  Used by :func:`build_aperture_array`
    to sort the global aperture entries **wettest → driest**, so the C++
    fallback path (when ``Phase.apertures`` is empty) iterates the
    aperture set in the same direction as the per-phase lists.

    Returns ``{}`` when either parser is ``None`` or ``num_stages <= 0``.
    """
    if num_stages <= 0:
        return {}
    valid_plp_stages = set(range(1, num_stages + 1))
    return _compute_wetness_over_stages(
        aflce_parser,
        block_parser,
        valid_plp_stages,
    )


def build_phase_apertures(
    idap2_parser: Any,
    aperture_array: List[Dict[str, Any]],
    phase_array: List[Dict[str, Any]],
    num_stages: int,
    aflce_parser: Any = None,
    block_parser: Any = None,
    *,
    snowmelt_stages: Optional[set[int]] = None,
    snowmelt_mode: str = DEFAULT_SNOWMELT_APERTURES,
    scenario_array: Optional[List[Dict[str, Any]]] = None,
) -> None:
    """Populate ``apertures`` on each phase from per-stage PLP aperture data.

    PLP's ``plpidap2.dat`` stores aperture indices **per stage**; a gtopt
    phase covers one or more PLP stages.  Per stage, the list is merged
    (:func:`gtopt_shared.aperture_merge.merged_probabilities`): a
    hydrology listed *k* times is one aperture with probability *k / n*.
    In an ``FDesh`` (snowmelt) stage under ``snowmelt_mode = rebuild``
    (default) the repeated block is replaced by every PLP hydrology
    (:func:`~gtopt_shared.aperture_merge.rebuild_repeated_block`, weights
    from *scenario_array* when it weighs them all, else uniform);
    ``keep`` (``--legacy-profile cen``) only merges.  The phase
    probability of a hydrology is the entry-weighted mean over its stages
    (``sum n_s p_s / sum n_s``), i.e. the old multiplicity weight when
    nothing is rebuilt.

    Each phase lists every hydrology ONCE, sorted **wettest → driest**
    (total ``flow × duration`` over the phase's blocks; ties on uid
    ascending; plain uid order without ``aflce_parser`` /
    ``block_parser``), so ``SddpOptions.num_apertures = N`` keeps the N
    wettest.  ``aperture_probabilities`` is written only on a phase whose
    probabilities are not uniform (gtopt's default weight).

    Compaction: the per-phase fields are omitted when every phase's list
    equals its projection onto the global ``aperture_array`` order and
    carries no ``aperture_probabilities`` — the C++ fallback (empty
    ``Phase.apertures`` → iterate ``aperture_array``) is then identical.

    The function modifies ``phase_array`` **in place**.
    """
    if idap2_parser is None or not aperture_array or not phase_array:
        return
    snow = snowmelt_stages or set()
    rebuild = snowmelt_mode == "rebuild"

    # Build a mapping: 1-based hydrology index → aperture UID
    # We need to reconstruct which hydro each aperture references.
    # build_aperture_array assigns UIDs sequentially from unique_hydros,
    # so we rebuild the same unique_hydros list to create the reverse map.
    seen: set[int] = set()
    unique_hydros: list[int] = []
    for entry in idap2_parser.items:
        if 1 <= entry["stage"] <= num_stages:
            for h in entry["indices"]:
                if h not in seen:
                    seen.add(h)
                    unique_hydros.append(h)
    if not unique_hydros and idap2_parser.items:
        for h in idap2_parser.items[0]["indices"]:
            if h not in seen:
                seen.add(h)
                unique_hydros.append(h)

    # Only consider hydros that actually have a matching entry in
    # `aperture_array` — `build_aperture_array` drops aperture-only
    # hydros when `aperture_directory` isn't configured (see the
    # parallel comment block in that function).  Walking
    # unique_hydros directly would re-introduce the dropped uids in
    # phase apertures, breaking the invariant
    # "every phase aperture uid is declared in the global array"
    # that `validate_planning::check_aperture_references` asserts.
    declared_aperture_uids = {a["uid"] for a in aperture_array}
    hydro_to_aperture_uid: Dict[int, int] = {}
    for hydro_1based in unique_hydros:
        if hydro_1based in declared_aperture_uids:
            hydro_to_aperture_uid[hydro_1based] = hydro_1based

    by_uid = {int(a["uid"]): a for a in aperture_array}
    hydrologies, hydrology_weight = hydrology_weights(
        aperture_array, scenario_array or []
    )
    representative = hydrology_apertures(aperture_array)

    # (PLP stages are 1-based; phase["first_stage"] is 0-based.)
    phase_sets: List[Tuple[List[int], Dict[int, float]]] = []
    for phase in phase_array:
        first_stage_0 = phase["first_stage"]
        count = phase["count_stage"]
        mass: Dict[int, float] = {}
        entries = 0
        for stage_0 in range(first_stage_0, first_stage_0 + count):
            plp_stage = stage_0 + 1  # convert to 1-based PLP stage
            if plp_stage > num_stages:
                break
            uids = [
                hydro_to_aperture_uid[h]
                for h in idap2_parser.get_apertures(plp_stage) or []
                if h in hydro_to_aperture_uid
            ]
            if not uids:
                continue
            probs, counts = merged_probabilities(uids, by_uid)
            if rebuild and plp_stage in snow:
                probs = rebuild_repeated_block(
                    probs, counts, hydrologies, hydrology_weight
                )
            for src, p in probs.items():
                mass[src] = mass.get(src, 0.0) + len(uids) * p
            entries += len(uids)
        uid_prob = {
            representative.get(src, src): m / entries for src, m in mass.items()
        }
        wetness = compute_phase_wetness(aflce_parser, block_parser, phase, num_stages)
        phase_sets.append((order_wettest_first(uid_prob, wetness), uid_prob))

    # Omit per-phase apertures only when the C++ fallback (empty
    # Phase.apertures → iterate aperture_array in order, default
    # weights) would produce identical behaviour.
    global_order = [a["uid"] for a in aperture_array]

    def _projected(uids: List[int]) -> List[int]:
        s = set(uids)
        return [u for u in global_order if u in s]

    probe: Dict[str, Any] = {}
    all_match_global = all(
        uids == _projected(uids) and not set_phase_apertures(probe, uids, prob, by_uid)
        for uids, prob in phase_sets
    )
    if all_match_global:
        return
    for phase, (uids, prob) in zip(phase_array, phase_sets):
        if set_phase_apertures(phase, uids, prob, by_uid):
            _LOG.info(
                "phase %s: %d aperture(s) with merged probabilities %s",
                phase.get("uid"),
                len(uids),
                ", ".join(f"{u}:{prob[u]:.4g}" for u in uids),
            )


def write_aperture_afluents(
    aflce_parser: Any,
    central_parser: Any,
    block_parser: Any,
    aperture_hydros: List[int],
    forward_hydros: set[int],
    output_dir: Path,
    options: Optional[Dict[str, Any]] = None,
    hydro_uid_map: Optional[Dict[int, int]] = None,
) -> None:
    """Write discharge Parquet files for aperture-only hydrology classes.

    Only hydrologies that are NOT in the forward-scenario set need separate
    files in the aperture directory.  The output format matches the standard
    gtopt ``Flow/discharge.parquet`` layout so the solver can load
    them using the same reader.

    Parameters
    ----------
    aflce_parser
        Parsed ``plpaflce.dat`` data.
    central_parser
        Parsed ``plpcnfce.dat`` data.
    block_parser
        Parsed ``plpblo.dat`` data.
    aperture_hydros : list of int
        0-based hydrology indices used by apertures.
    forward_hydros : set of int
        0-based hydrology indices already in the forward-scenario set.
    output_dir : Path
        Base directory for aperture data files (the ``aperture_directory``).
    options : dict, optional
        Conversion options.
    """
    # Determine which hydros need separate files
    extra_hydros = sorted(set(aperture_hydros) - forward_hydros)
    if not extra_hydros:
        return

    flow_dir = output_dir / "Flow"
    flow_dir.mkdir(parents=True, exist_ok=True)

    if aflce_parser is None or central_parser is None or block_parser is None:
        return

    # block_parser provides the ordered list of blocks (block-indexed info).
    # plpidap2/plpidape are stage-indexed; we use them only to determine
    # *which* hydrology indices are extra — not to drive the block iteration.
    blocks = block_parser.items

    for central_data in aflce_parser.items:
        # The name becomes a file name under flow_dir: refuse separators.
        central_name = require_plain_name(central_data["name"], what="central name")
        # plpaflce.dat stores flow data as a 2-D numpy array:
        # shape = (num_central_blocks, num_hydrologies).
        # Key is "flow" (not "flows").
        flow_matrix = central_data.get("flow")
        if flow_matrix is None or len(flow_matrix) == 0:
            continue

        # The afflce block list may not start at 1; build a mapping so we
        # can look up the correct row by block number.
        central_block_nums = central_data.get("block")  # numpy array of block numbers
        block_num_to_row: Dict[int, int] = {}
        if central_block_nums is not None:
            for row_idx, blk_num in enumerate(central_block_nums):
                block_num_to_row[int(blk_num)] = row_idx

        num_hydro_cols: int = flow_matrix.shape[1] if len(flow_matrix.shape) > 1 else 0

        # One scenario column per extra hydrology
        stage_col: List[int] = []
        block_col: List[int] = []
        value_cols: Dict[int, List[float]] = {}
        for hydro_0based in extra_hydros:
            # Use the assigned scenario UID from the map, or fallback
            # to 1-based hydrology index for backward compatibility.
            scenario_uid = (
                hydro_uid_map[hydro_0based]
                if hydro_uid_map and hydro_0based in hydro_uid_map
                else hydro_0based + 1
            )
            value_cols[scenario_uid] = []

        for block in blocks:
            block_num = block["number"]
            stage_num = block.get("stage", 1)
            mat_row: Optional[int] = block_num_to_row.get(block_num)

            for hydro_0based in extra_hydros:
                scenario_uid = (
                    hydro_uid_map[hydro_0based]
                    if hydro_uid_map and hydro_0based in hydro_uid_map
                    else hydro_0based + 1
                )
                if mat_row is not None and hydro_0based < num_hydro_cols:
                    value = float(flow_matrix[mat_row, hydro_0based])
                else:
                    if mat_row is None:
                        _LOG.debug(
                            "Block %d not found in afluent data for central %s; using 0.0",
                            block_num,
                            central_name,
                        )
                    value = 0.0
                value_cols[scenario_uid].append(value)

            stage_col.append(stage_num)
            block_col.append(block_num)

        if not value_cols:
            continue

        arrays: Dict[str, Any] = {
            "stage": pa.array(stage_col, type=pa.int32()),
            "block": pa.array(block_col, type=pa.int32()),
        }
        for scen_uid, values in sorted(value_cols.items()):
            arrays[f"uid:{scen_uid}"] = pa.array(values, type=pa.float64())

        table = pa.table(arrays)
        # Emit the tidy long layout gtopt's reader expects (default),
        # matching BaseWriter.write_dataframe.  ``layout: "wide"`` / excel
        # keep the wide intermediate for tooling.
        if (options or {}).get("layout", "long") == "long" and not (options or {}).get(
            "excel_output", False
        ):
            long_df = to_long_layout(table.to_pandas())
            if long_df is not None:
                table = pa.Table.from_pandas(long_df, preserve_index=False)
        fmt = (options or {}).get("output_format", "parquet")
        if fmt == "csv":
            out_path = flow_dir / f"{central_name}.csv"
            write_csv(table, out_path)
        else:
            out_path = flow_dir / f"{central_name}.parquet"
            comp = _probe_parquet_codec(
                (options or {}).get("compression", _DEFAULT_COMPRESSION)
            )
            comp_level = (options or {}).get("compression_level")
            pq_kw: dict[str, Any] = {}
            if comp:
                pq_kw["compression"] = comp
            if comp_level:
                pq_kw["compression_level"] = int(comp_level)
            pq.write_table(table, out_path, **pq_kw)
