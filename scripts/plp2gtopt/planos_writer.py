"""Writer for gtopt boundary-cuts CSV files.

Converts the output of :class:`PlanosParser` into the CSV format understood
by the SDDP solver's boundary-cut loader:

**Boundary-cuts CSV** (``load_boundary_cuts()``)::

    iteration,scene,rhs,Reservoir1,Reservoir2,...
    1,1,-5000.0,0.25,0.75,...

Column headers after ``rhs`` are the state-variable names (reservoirs or
junctions) that the solver maps to LP columns.  The ``scene`` column
contains the **scene UID** (matching the ``uid`` field in gtopt's
``scene_array``).

The legacy leading ``name`` column was retired in 2026-05 (PLP itself
never emitted one); cut identity now lives in the structured
``(iteration, scene, rhs)`` tuple and log diagnostics format from those
fields directly.

The legacy ``write_hot_start_cuts_csv`` ("hot-start planos") path was
also retired in 2026-05 — those cuts are gtopt's own format and now
travel via the typed Parquet writer / loader (``cuts_input_file``).

Probability (2026-12-19)
------------------------

Cut files hold every cut at UNIT probability: a PLP plane is the future
cost of its plane hydrology at full magnitude and is written as it is.
gtopt weighs a cut at load by the probability, in the run that reads it,
of the scene whose future it bounds (``α ≥ p_s (rhs + g·x)``) under
``combined`` / ``separated`` / ``multicut``; under ``phi_expectation``
the ``φ_j`` terminal columns, priced ``p_s/NVarPhi``, carry the weight.
So one plane set serves any scene selection (``--hydrologies`` subsets,
unequal probabilities); the former ``1/NVarPhi`` pre-division assumed
equal probabilities and ``N_gtopt = NVarPhi``.  The uniform
``grad_scale`` gradient unit conversion (``$/dam³ → $/hm³``, ×1000 for
PLP planos input — see the parameter docstring for the 2026-07-12
FEscala correction) applies in every mode (a physical-unit conversion,
not a probability weight).
"""

import logging
from pathlib import Path
from typing import Any, Dict, List, Optional

import pyarrow as pa
import pyarrow.csv as pacsv

logger = logging.getLogger(__name__)


def _apply_alias(name: str, alias: Optional[Dict[str, str]]) -> str:
    """Return ``alias[name]`` if ``alias`` is set and contains ``name``."""
    if alias is None:
        return name
    return alias.get(name, name)


#: irrigation_sign_form = balance_cost: VolumeRights emitted as the
#: complement ``r = A - g`` of a PLP up-counter ``g``, keyed by the gtopt
#: name, with the PLP state names that denote ``g`` (gtopt_expand
#: ``laja.tson``: the anticipated-spending counter IVGAF, ``A`` = the
#: right's emax).
COMPLEMENT_STATES: Dict[str, tuple[str, ...]] = {
    "laja_vol_gasto_anticipado": ("IVGAF", "laja_vol_gasto_anticipado"),
}


def complement_cut_states(
    cuts: List[Dict[str, Any]],
    reservoir_names: List[str],
    complements: Dict[str, float],
    name_alias: Optional[Dict[str, str]] = None,
    grad_scale: float = 1.0,
) -> tuple[List[Dict[str, Any]], List[Dict[str, Any]]]:
    """Rewrite the cut columns of complemented states (balance_cost).

    A CSV cut reads ``alpha >= rhs + sum_i c_i x_i`` with ``c_i`` in
    USD/hm3 after ``grad_scale``.  For a state ``g`` written as
    ``r = A - g``, ``c g = c A - c r``: the column becomes ``-c`` and
    ``rhs += c A``, with ``c`` taken AFTER the scale (the rhs is in
    objective units).  ``complements`` maps the gtopt state name to
    ``A`` [hm3].  Returns the rewritten cuts (new dicts; the input is
    untouched) and one manifest record per rewritten state.
    """
    hits: Dict[str, tuple[str, float]] = {}
    for plp_name in reservoir_names:
        gname = _apply_alias(plp_name, name_alias)
        for state, aliases in COMPLEMENT_STATES.items():
            if state in complements and (gname in aliases or plp_name in aliases):
                hits[plp_name] = (state, float(complements[state]))
    if not hits:
        return cuts, []
    out: List[Dict[str, Any]] = []
    for cut in cuts:
        coeffs = dict(cut.get("coefficients", {}))
        rhs = float(cut["rhs"])
        for plp_name, (_, cap) in hits.items():
            c = float(coeffs.get(plp_name, 0.0))
            if c:
                rhs += c * grad_scale * cap
                coeffs[plp_name] = -c
        out.append({**cut, "rhs": rhs, "coefficients": coeffs})
    records = [
        {
            "state": state,
            "plp_column": plp_name,
            "rewrite": "complement r = A - g: coefficient -c, rhs += c*A",
            "A_hm3": cap,
            "scale": grad_scale,
        }
        for plp_name, (state, cap) in hits.items()
    ]
    return out, records


def write_boundary_cuts_csv(
    cuts: List[Dict[str, Any]],
    reservoir_names: List[str],
    output_path: Path | str,
    name_alias: Optional[Dict[str, str]] = None,
    grad_scale: float = 1.0,
) -> Path:
    """Write boundary cuts to a CSV file in gtopt format.

    Parameters
    ----------
    cuts
        List of cut dicts, each with keys ``iteration``, ``scene``, ``rhs``,
        and ``coefficients`` (a dict mapping reservoir names to floats).
        The ``scene`` value is the scene UID.  A legacy ``name`` key, if
        present on the input dicts, is ignored (no longer emitted to disk).
    reservoir_names
        Ordered list of reservoir/junction names for column headers.
    output_path
        Path for the output CSV file.
    name_alias
        Optional ``{plp_name: gtopt_name}`` map applied to the header row so
        the solver can resolve state variables by the gtopt-side name.
        Cut coefficients remain keyed by the original PLP names; missing
        keys pass through unchanged.
    grad_scale
        UNIFORM physical-unit conversion applied to every gradient
        coefficient (never to ``rhs``).  For PLP planos input pass
        ``1000.0``: ``plpplem2.dat`` gradients are ``$/(10³ m³)``
        (= $/dam³, PLP's native "miles de m³" volume unit) for EVERY
        reservoir, and gtopt volumes are hm³.

        History (2026-07-12): this replaces the former per-reservoir
        ``fescala_map`` scaling ``10^(FEscala-6)``, which mis-read
        plem1's ``FEscala`` as a per-file unit exponent.  ``FEscala``
        is a pure LP-numerics column scale that CANCELS in the planos
        round trip — PLP's writer divides the internal gradient by
        ``ScaleVol`` (``plp-gdbdple.f:45``) and its reader multiplies
        it back at LP assembly (``defprbpd.f:775``,
        ``coef = PlaCFRho*(ScaleVol/ScalePhi)``) — so the on-disk
        gradient is $/dam³ regardless of FEscala.  Pinned empirically:
        the uniform-$/dam³ plane evaluation at plpemb.csv terminal
        volumes reproduces PLP's pdlin UB terminal component
        (2.0210e9 on the 2-year no-convenios case, per-sim range
        1.87–2.10e9) exactly, while the FEscala-scaled evaluation
        leaves a 0.3e9 hole; plem1's own VolMax column (dam³ for all
        FEscala values: ELTORO 5585888 dam³ = 5586 hm³ = Lago Laja)
        confirms the file-unit reading.

    Returns
    -------
    Path
        The path to the written CSV file.
    """
    output_path = Path(output_path)
    output_path.parent.mkdir(parents=True, exist_ok=True)

    # Aliased reservoir header names — also the keys we'll use to build
    # the Arrow columns below.  Coefficient lookup still uses the
    # original PLP names (per the ``name_alias`` docstring contract).
    aliased_names = [_apply_alias(r, name_alias) for r in reservoir_names]

    # Build column-major Python lists once, then hand them to PyArrow.
    # This mirrors the typed Arrow schema the gtopt-side loader expects
    # (``arrow::csv::TableReader`` with explicit int32 / float64 column
    # types), so the round-trip stays bit-exact through float64 storage
    # without the ``f"{:.10g}"`` text-formatting dance.
    iterations: List[int] = []
    scenes: List[int] = []
    rhs_values: List[float] = []
    state_columns: Dict[str, List[float]] = {a: [] for a in aliased_names}

    for cut in cuts:
        iterations.append(int(cut.get("iteration", 0)))
        scenes.append(int(cut["scene"]))
        # rhs never gets `grad_scale`: it is a unit conversion for the
        # gradient coefficients (∂/∂vol); the rhs is already in objective
        # units.  Unit probability: no scenario weight (module docstring).
        rhs_values.append(float(cut["rhs"]))
        coeffs = cut.get("coefficients", {})
        for rname, aliased in zip(reservoir_names, aliased_names):
            state_columns[aliased].append(float(coeffs.get(rname, 0.0)) * grad_scale)

    fields = [
        pa.field("iteration", pa.int32()),
        pa.field("scene", pa.int32()),
        pa.field("rhs", pa.float64()),
    ] + [pa.field(name, pa.float64()) for name in aliased_names]
    columns: List[pa.Array] = [
        pa.array(iterations, type=pa.int32()),
        pa.array(scenes, type=pa.int32()),
        pa.array(rhs_values, type=pa.float64()),
    ] + [pa.array(state_columns[name], type=pa.float64()) for name in aliased_names]
    table = pa.Table.from_arrays(columns, schema=pa.schema(fields))

    # ``include_header=True`` (the default) writes a header row keyed
    # by the Arrow schema's field names — matches what the gtopt-side
    # reader expects to detect ``has_iteration_col`` and to resolve
    # state-variable column names.  ``quoting_style="needed"`` keeps
    # data cells unquoted unless they contain ``,`` / ``"`` / newline.
    # ``quoting_header="none"`` does the same for the header row;
    # PyArrow's default treats ``"needed"`` AND ``"all_valid"`` as
    # "quote every header" for the header row (per ``WriteOptions``
    # docs), so we force ``"none"`` to keep the field names readable
    # for downstream tools that grep / sed the header.
    write_options = pacsv.WriteOptions(
        quoting_style="needed",
        quoting_header="none",
    )
    pacsv.write_csv(table, str(output_path), write_options=write_options)

    logger.debug(
        "Wrote %d boundary cuts to %s (%d state variables)",
        len(cuts),
        output_path,
        len(reservoir_names),
    )
    return output_path


# ``write_hot_start_cuts_csv`` was retired in 2026-05.  The "hot-start
# planos" CSV format was gtopt's own internal cut format; internal cuts
# now travel via the typed Parquet writer / loader (driven by the
# gtopt-side ``cuts_input_file`` / ``cuts_output_file`` options).  Only
# the PLP-compatible *boundary* cuts above are still emitted as CSV.
