"""Convert gtopt JSON cases to pandapower networks for DC OPF.

The conversion handles the subset of gtopt elements that pandapower
can model:

- **Bus** → ``net.bus``
- **Generator** → ``net.gen`` (and ``net.ext_grid`` for the reference bus)
- **Demand** → ``net.load``
- **Line** → ``net.line`` or ``net.trafo`` (depending on ``type`` field)

Hydro-specific elements (Junction, Waterway, Reservoir, Turbine, Flow,
ReservoirSeepage) are silently skipped since pandapower does not have
equivalents.

For multi-block / multi-scenario cases the converter produces one
pandapower network per (scenario, block) pair with the appropriate
demand and generator profiles applied.

Scenario and block parameters always use **UIDs** (as they appear in
the JSON ``scenario_array`` / ``block_array``), never 0-based C++
indices.

Usage::

    from gtopt2pp.convert import convert, load_gtopt_case

    # Load a gtopt JSON case and get a pandapower net for block UID 1
    case = load_gtopt_case("ieee_9b.json")
    net = convert(case, scenario=1, block=1)

    # Run pandapower DC OPF
    import pandapower as pp
    pp.rundcopp(net)
"""

import math
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Literal

import pandapower as pp

from gtopt_shared.case_files import load_case_planning
from gtopt_shared.field_sched import (
    TABLE_EXTENSIONS_CSV,
    TABLE_EXTENSIONS_PARQUET,
    read_table_file,
)

_BASE_MVA = 100.0
# kV of a bus with no Bus.voltage and no physical-unit line (per-unit case)
_DEFAULT_KV = 110.0
# pandapower's own "unrated" current (``from_ppc`` writes RATE_A = 0 as
# ``max_i_ka = 99999``): a gtopt line with no ``tmax`` (absent = unlimited)
# gets it, so a round trip through pp2gtopt stays unrated.
# Any finite gtopt tmax, however large, is converted as a real rating.
_PP_UNRATED_KA = 99999.0
# Relative voltage-level difference threshold above which a line connecting
# two buses is auto-promoted to a pandapower transformer.  5% catches all
# real-world inter-voltage-level connections (e.g. 100 kV vs 110 kV = 9.1%)
# while avoiding false positives for minor nominal-voltage differences within
# the same level (e.g. 110 kV vs 112 kV = 1.8%).
_VOLTAGE_THRESHOLD = 0.05


def load_gtopt_case(path: str | Path) -> dict[str, Any]:
    """Load a gtopt JSON case file.

    The returned dict includes a ``_case_dir`` key with the directory
    containing the JSON file, used for resolving FieldSched file
    references.

    Parameters
    ----------
    path
        Path to the ``.json`` file.

    Returns
    -------
    dict
        The parsed JSON as a Python dictionary (with ``_case_dir``).

    Raises
    ------
    FileNotFoundError
        If *path* does not exist.
    """
    p = Path(path)
    if not p.exists():
        raise FileNotFoundError(f"gtopt case not found: {p}")
    case = load_case_planning(p)
    case["_case_dir"] = str(p.parent.resolve())
    return case


def _build_bus_ref_map(
    system: dict[str, Any],
) -> dict[Any, int]:
    """Build a mapping from bus UID or name → 0-based pandapower bus index.

    gtopt JSON allows bus references by integer UID or by name string.
    This map resolves both to the pandapower index.
    """
    ref_map: dict[Any, int] = {}
    for i, bus in enumerate(system.get("bus_array", [])):
        uid = bus.get("uid")
        name = bus.get("name", "")
        if uid is not None:
            ref_map[uid] = i
        if name:
            ref_map[name] = i
    return ref_map


def _get_bus_uid_to_idx(system: dict[str, Any]) -> dict[int, int]:
    """Build a mapping from gtopt bus UID → 0-based pandapower bus index."""
    bus_array = system.get("bus_array", [])
    return {int(b["uid"]): i for i, b in enumerate(bus_array)}


def _get_reference_bus_uid(system: dict[str, Any]) -> int | None:
    """Return the UID of the reference bus (theta = 0), or None."""
    for bus in system.get("bus_array", []):
        if "reference_theta" in bus:
            return int(bus["uid"])
    return None


def _uid_to_index(
    uid: int,
    array: list[dict[str, Any]],
    label: str,
) -> int:
    """Convert a UID to a 0-based array index.

    Raises
    ------
    ValueError
        If *uid* is not found in *array*.
    """
    for i, elem in enumerate(array):
        if elem.get("uid") == uid:
            return i
    raise ValueError(
        f"{label} UID {uid} not found; available UIDs: {[e.get('uid') for e in array]}"
    )


def _first_uid(
    array: list[dict[str, Any]],
    label: str,
) -> int:
    """Return the UID of the first element in *array*.

    Raises
    ------
    ValueError
        If *array* is empty.
    """
    if not array:
        raise ValueError(f"No {label} defined in the simulation")
    uid = array[0].get("uid")
    if uid is None:
        raise ValueError(f"First {label} has no uid field")
    return int(uid)


@dataclass(frozen=True)
class SchedIndex:
    """0-based position of one block in gtopt's inline FieldSched matrices.

    gtopt lays inline schedules out per axis (``UidToVectorIdx`` in
    ``include/gtopt/uididx_traits.hpp``): ``block`` counts from the owning
    stage's ``first_block``, not from the start of ``block_array``.
    """

    scenario: int
    stage: int
    block: int


SchedDims = Literal["T", "TB", "STB"]

# Axes of each FieldSched flavour, outermost first (C++ ``TRealFieldSched``,
# ``TBRealFieldSched`` and ``STBRealFieldSched``).
_SCHED_AXES: dict[str, tuple[str, ...]] = {
    "T": ("stage",),
    "TB": ("stage", "block"),
    "STB": ("scenario", "stage", "block"),
}


def _sched_index(
    simulation: dict[str, Any],
    scenario_idx: int,
    block_idx: int,
) -> SchedIndex:
    """Locate global block *block_idx* in its stage.

    Stages own ``count_block`` consecutive blocks from ``first_block``
    (a missing ``count_block`` takes every remaining block, like the C++
    ``std::dynamic_extent`` default).  Without a ``stage_array`` the whole
    horizon is a single stage.

    Raises
    ------
    ValueError
        If no stage covers *block_idx*.
    """
    stages = simulation.get("stage_array")
    if not stages:
        return SchedIndex(scenario_idx, 0, block_idx)
    for stage_idx, stage in enumerate(stages):
        first = int(stage.get("first_block", 0))
        count = stage.get("count_block")
        if block_idx >= first and (count is None or block_idx < first + int(count)):
            return SchedIndex(scenario_idx, stage_idx, block_idx - first)
    raise ValueError(f"block index {block_idx} is not covered by any stage")


def _resolve_field_sched(
    field: Any,
    idx: SchedIndex,
    dims: SchedDims,
) -> float | None:
    """Resolve a FieldSched value to a scalar for one (scenario, stage, block).

    FieldSched can be:
    - A scalar (int/float) → return directly
    - An inline matrix nested per *dims* → ``[stage]`` (T),
      ``[stage][block]`` (TB) or ``[scenario][stage][block]`` (STB)
    - A string (FileSched) → not supported, return None
    - None → return None

    An index past the end of the matrix yields None (value not given).

    Raises
    ------
    ValueError
        If the inline matrix nesting does not match *dims*.
    """
    if field is None or isinstance(field, str):
        # str: FileSched (Parquet file reference) — cannot resolve without I/O
        return None
    if isinstance(field, (int, float)):
        return float(field)
    if not isinstance(field, list):
        return None
    axes = _SCHED_AXES[dims]
    value: Any = field
    for axis in axes:
        if not isinstance(value, list):
            raise ValueError(
                f"{dims} FieldSched needs {len(axes)} nested list level(s): {field!r}"
            )
        pos = getattr(idx, axis)
        if pos >= len(value):
            return None
        value = value[pos]
    if isinstance(value, list):
        raise ValueError(
            f"{dims} FieldSched needs {len(axes)} nested list level(s): {field!r}"
        )
    return float(value)


def _resolve_field_sched_with_file(
    field: Any,
    idx: SchedIndex,
    dims: SchedDims,
    case_dir: str | None,
    input_dir: str,
    class_name: str,
    element_uid: int | None,
    element_name: str | None,
    scenario_uid: int | None,
    block_uid: int | None,
    preferred_format: str = "parquet",
) -> float | None:
    """Resolve a FieldSched value, reading from file if needed.

    For scalar and list types, delegates to :func:`_resolve_field_sched`.
    For string (FileSched) references, reads the external Parquet/CSV
    file using the gtopt input file conventions.
    """
    if field is None:
        return None
    if isinstance(field, (int, float)):
        return float(field)
    if isinstance(field, list):
        return _resolve_field_sched(field, idx, dims)
    if isinstance(field, str) and case_dir is not None:
        return _read_file_sched_value(
            case_dir,
            input_dir,
            class_name,
            field,
            element_uid,
            element_name,
            scenario_uid,
            block_uid,
            preferred_format,
        )
    return None


def _read_file_sched_value(
    case_dir: str,
    input_dir: str,
    class_name: str,
    field_name: str,
    element_uid: int | None,
    element_name: str | None,
    scenario_uid: int | None,
    block_uid: int | None,
    preferred_format: str,
) -> float | None:
    """Read a single value from a FieldSched Parquet/CSV file."""

    # Build table path (mirrors C++ build_table_path)
    if "@" in field_name:
        parts = field_name.split("@", 1)
        base = str(Path(case_dir) / input_dir / parts[0] / parts[1])
    else:
        base = str(Path(case_dir) / input_dir / class_name / field_name)

    # Try to load with format fallback
    extensions = (
        TABLE_EXTENSIONS_PARQUET
        if preferred_format == "parquet"
        else TABLE_EXTENSIONS_CSV
    )

    df = None
    for ext in extensions:
        fpath = Path(base + ext)
        if not fpath.exists():
            continue
        try:
            df = read_table_file(fpath)
            break
        except Exception:  # noqa: BLE001, S112  # pylint: disable=broad-exception-caught
            continue

    if df is None:
        return None

    # ── Long-format detection ──────────────────────────────────────────
    # gtopt's output writer was migrated to a long layout: every
    # FieldSched Parquet/CSV now ships ``{scenario?, stage?, block?, uid, value}``
    # rows instead of one column per uid.  Detect that shape first.
    if "uid" in df.columns and "value" in df.columns and element_uid is not None:
        filtered = df[df["uid"] == element_uid]
        if scenario_uid is not None and "scenario" in filtered.columns:
            filtered = filtered[filtered["scenario"] == scenario_uid]
        if block_uid is not None and "block" in filtered.columns:
            filtered = filtered[filtered["block"] == block_uid]
        if not filtered.empty:
            return float(filtered["value"].iloc[0])
        # Fall back to the unfiltered (single-uid) row when scenario/block
        # filtering eliminated everything — matches the wide-format
        # behaviour below where missing scenario/block dims fall through
        # to the first row.
        uid_rows = df[df["uid"] == element_uid]
        if not uid_rows.empty:
            return float(uid_rows["value"].iloc[0])
        return None

    # ── Legacy wide-format ─────────────────────────────────────────────
    # Older fixtures still ship `{scenario, block, uid:1, uid:2, …}` files;
    # try those next (one column per element).
    col = None
    if element_uid is not None:
        uid_col = f"uid:{element_uid}"
        if uid_col in df.columns:
            col = uid_col
    if col is None and element_name and element_name in df.columns:
        col = element_name
    if col is None and element_uid is not None:
        if str(element_uid) in df.columns:
            col = str(element_uid)
    if col is None:
        return None

    # Filter by scenario/block UIDs
    filtered = df
    if scenario_uid is not None and "scenario" in filtered.columns:
        filtered = filtered[filtered["scenario"] == scenario_uid]
    if block_uid is not None and "block" in filtered.columns:
        filtered = filtered[filtered["block"] == block_uid]

    if filtered.empty:
        if not df.empty:
            return float(df[col].iloc[0])
        return None

    return float(filtered[col].iloc[0])


def _pu_to_ohm(x_pu: float, base_kv: float, base_mva: float = 100.0) -> float:
    """Convert per-unit reactance to Ohm."""
    z_base = base_kv**2 / base_mva
    return x_pu * z_base


def _num(value: Any) -> float | None:
    """A scalar JSON number as float (schedules / file refs -> None)."""
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    return float(value)


def _incident_line_kv(
    system: dict[str, Any], bus_ref_map: dict[Any, int]
) -> dict[int, float]:
    """pp bus index -> kV of its physical-unit lines (largest; #969).

    A transformer modelled as a line carries its impedance on one side's
    kV, so a bus takes the kV only from non-transformer lines.
    """
    out: dict[int, float] = {}
    for line in system.get("line_array", []):
        kv = _num(line.get("voltage"))
        if kv is None or kv <= 0.0 or line.get("type") == "transformer":
            continue
        for end in ("bus_a", "bus_b"):
            idx = _resolve_bus_ref(line.get(end), bus_ref_map)
            if idx is not None:
                out[idx] = max(out.get(idx, 0.0), kv)
    return out


def _gen_ac_fields(gen: dict[str, Any]) -> dict[str, float]:
    """pandapower ``vm_pu`` / ``min_q_mvar`` / ``max_q_mvar`` of a unit."""
    out: dict[str, float] = {}
    for src, dst in (("vset", "vm_pu"), ("qmin", "min_q_mvar"), ("qmax", "max_q_mvar")):
        value = _num(gen.get(src))
        if value is not None:
            out[dst] = value
    return out


@dataclass(frozen=True)
class PhysicalBranch:  # pylint: disable=too-many-instance-attributes
    """A gtopt line in physical units (``Line.voltage`` set), see #969."""

    name: str
    kv: float  # the kV the ohm values are given on
    x_ohm: float
    r_ohm: float = 0.0
    shunt_q: float = 0.0  # total charging [MVAr at kv]
    tap: float = 1.0  # off-nominal ratio at bus_a
    shift_deg: float = 0.0
    tmax: float = math.inf  # MW, inf = unrated
    transformer: bool = False


def _add_physical_branch(
    net: pp.pandapowerNet,
    idx_a: int,
    idx_b: int,
    br: PhysicalBranch,
    base_mva: float,
) -> None:
    """Add a physical-unit gtopt line to *net* as a pandapower line / trafo.

    The per-unit impedance on the system base, ``z = (R + jX) / (kv^2 /
    base)``, and the charging ``b = shunt_q / base`` are kept exactly:
    a line is written at its from-bus kV (ohm and nF per km of a 1 km
    line); a transformer (``type`` transformer, a tap / shift, or buses of
    different kV) gets ``vk`` / ``vkr`` on ``sn_mva = base`` and its tap
    on the HV side.  gtopt holds the tap at ``bus_a`` with the impedance
    on the ``bus_b`` side (MATPOWER); with ``bus_a`` on the LV side that
    is a tap ``1/t`` on the HV side and an impedance ``z * t^2``.
    """
    z_base = br.kv * br.kv / base_mva
    r_pu, x_pu = br.r_ohm / z_base, br.x_ohm / z_base
    b_pu = br.shunt_q / base_mva
    kv_a = float(net.bus.at[idx_a, "vn_kv"])
    kv_b = float(net.bus.at[idx_b, "vn_kv"])
    kv_max = max(kv_a, kv_b)
    different_kv = kv_max > 0 and abs(kv_a - kv_b) / kv_max > _VOLTAGE_THRESHOLD
    tap = br.tap if br.tap > 0.0 else 1.0
    if not (br.transformer or different_kv or tap != 1.0 or br.shift_deg != 0.0):
        zb_from = kv_a * kv_a / base_mva
        omega = 2.0 * math.pi * float(net.f_hz)
        rated = 0.0 < br.tmax < math.inf and kv_a > 0.0
        pp.create_line_from_parameters(
            net,
            from_bus=idx_a,
            to_bus=idx_b,
            length_km=1.0,
            r_ohm_per_km=r_pu * zb_from,
            x_ohm_per_km=x_pu * zb_from,
            c_nf_per_km=b_pu / (omega * zb_from) * 1e9,
            max_i_ka=br.tmax / (kv_a * math.sqrt(3)) if rated else _PP_UNRATED_KA,
            name=br.name,
        )
        return
    if kv_a >= kv_b:
        hv_bus, lv_bus, hv_kv, lv_kv = idx_a, idx_b, kv_a, kv_b
        tap_hv, scale = tap, 1.0
    else:
        hv_bus, lv_bus, hv_kv, lv_kv = idx_b, idx_a, kv_b, kv_a
        tap_hv, scale = 1.0 / tap, tap * tap
    r_pu, x_pu = r_pu * scale, x_pu * scale
    vk = math.hypot(r_pu, x_pu) * 100.0
    sn_mva = br.tmax if 0.0 < br.tmax < math.inf else base_mva
    pp.create_transformer_from_parameters(
        net,
        hv_bus=hv_bus,
        lv_bus=lv_bus,
        sn_mva=base_mva,
        vn_hv_kv=hv_kv,
        vn_lv_kv=lv_kv,
        vkr_percent=r_pu * 100.0,
        vk_percent=max(vk, 0.01),
        pfe_kw=0.0,
        i0_percent=0.0,
        shift_degree=br.shift_deg,
        tap_side="hv",
        tap_changer_type="Ratio",
        tap_neutral=0,
        tap_min=-1,
        tap_max=1,
        tap_pos=int(math.copysign(1, tap_hv - 1.0)) if tap_hv != 1.0 else 0,
        tap_step_percent=abs(tap_hv - 1.0) * 100.0,
        max_loading_percent=100.0 * sn_mva / base_mva,
        name=br.name,
    )
    if b_pu:
        # transformer charging (MATPOWER BR_B): half at each terminal
        for bus in (idx_a, idx_b):
            pp.create_shunt(net, bus=bus, q_mvar=-br.shunt_q / 2.0, p_mw=0.0)


def _resolve_bus_ref(
    ref: Any,
    bus_ref_map: dict[Any, int],
) -> int | None:
    """Resolve a bus reference (int UID or str name) to a pp bus index."""
    if ref is None:
        return None
    if ref in bus_ref_map:
        return bus_ref_map[ref]
    # Try integer conversion for string-encoded UIDs
    if isinstance(ref, str):
        try:
            int_ref = int(ref)
            if int_ref in bus_ref_map:
                return bus_ref_map[int_ref]
        except ValueError:
            pass
    return None


def convert(
    case: dict[str, Any],
    scenario: int | None = None,
    block: int | None = None,
    base_mva: float = _BASE_MVA,
) -> pp.pandapowerNet:
    """Convert a gtopt JSON case to a pandapower network.

    Produces a pandapower network suitable for ``pp.rundcopp()`` (DC OPF).
    Demand and generator values are resolved for the specified
    (scenario, block) pair.

    Parameters
    ----------
    case
        Parsed gtopt JSON (as returned by :func:`load_gtopt_case`).
    scenario
        Scenario **UID** (as in the JSON ``scenario_array``).
        ``None`` defaults to the first scenario's UID.
    block
        Block **UID** (as in the JSON ``block_array``).
        ``None`` defaults to the first block's UID.
    base_mva
        System base MVA for impedance conversions (default 100).

    Returns
    -------
    pp.pandapowerNet
        A pandapower network with buses, generators, loads, and lines
        populated from the gtopt case.
    """
    system = case.get("system", {})
    simulation = case.get("simulation", {})
    options = case.get("options", {})

    # File-reading context
    case_dir = case.get("_case_dir")
    input_dir = options.get("input_directory", "input")
    preferred_fmt = options.get("input_format", "parquet")

    scenarios = simulation.get("scenario_array", [{"uid": 1}])
    blocks = simulation.get("block_array", [{"uid": 1, "duration": 1}])

    # Resolve UID → 0-based index for FieldSched lookup
    if scenario is None:
        scenario = _first_uid(scenarios, "scenario")
    scenario_idx = _uid_to_index(scenario, scenarios, "scenario")

    if block is None:
        block = _first_uid(blocks, "block")
    block_idx = _uid_to_index(block, blocks, "block")
    sched_idx = _sched_index(simulation, scenario_idx, block_idx)

    # Shorthand for resolving a FieldSched with file fallback
    def _rfs(
        field: Any,
        dims: SchedDims,
        cls: str,
        elem_uid: int | None = None,
        elem_name: str | None = None,
    ) -> float | None:
        return _resolve_field_sched_with_file(
            field,
            sched_idx,
            dims,
            case_dir,
            input_dir,
            cls,
            elem_uid,
            elem_name,
            scenario,
            block,
            preferred_fmt,
        )

    bus_ref_map = _build_bus_ref_map(system)
    ref_bus_uid = _get_reference_bus_uid(system)

    net = pp.create_empty_network(
        name=system.get("name", "gtopt_case"),
        sn_mva=base_mva,
    )

    # ── Buses ─────────────────────────────────────────────────────────────
    kv_by_bus = _incident_line_kv(system, bus_ref_map)
    for i, bus in enumerate(system.get("bus_array", [])):
        bus_uid = bus.get("uid")
        # Bus.voltage, else the kV of its physical-unit lines (#969), else
        # the historical 110 kV placeholder (per-unit cases).
        vn_kv = float(bus.get("voltage") or kv_by_bus.get(i, _DEFAULT_KV))
        limits = {
            key: float(bus[src])
            for key, src in (("min_vm_pu", "vmin_pu"), ("max_vm_pu", "vmax_pu"))
            if isinstance(bus.get(src), (int, float))
        }
        pp.create_bus(
            net,
            vn_kv=vn_kv,
            name=bus.get("name", f"b{bus_uid}"),
            index=i,
            **limits,
        )
        shunt_q = bus.get("shunt_q")
        if isinstance(shunt_q, (int, float)) and shunt_q:
            # gtopt shunt_q > 0 injects (capacitor); pandapower q > 0 absorbs
            pp.create_shunt(net, bus=i, q_mvar=-float(shunt_q), p_mw=0.0)

    # ── Generators ────────────────────────────────────────────────────────
    gen_profiles = _build_gen_profile_map(system, sched_idx)

    # Determine the reference bus index.  When no bus carries
    # ``reference_theta``, fall back to the bus of the first generator
    # (matching the DC-OPF convention used by PLP and gtopt itself, where
    # bus 1 is the implicit slack).  If there are no generators at all,
    # fall back to the first bus in the network (index 0).
    if ref_bus_uid is None:
        generator_array = system.get("generator_array", [])
        if generator_array:
            first_gen_bus_ref = generator_array[0].get("bus")
            fallback_bus_idx = _resolve_bus_ref(first_gen_bus_ref, bus_ref_map)
        else:
            fallback_bus_idx = 0 if net.bus is not None and len(net.bus) else None
    else:
        fallback_bus_idx = None  # ref_bus_uid drives the slack selection below

    for gen in system.get("generator_array", []):
        gen_uid = int(gen["uid"])
        gen_name = gen.get("name", "")
        bus_ref = gen.get("bus")
        bus_idx = _resolve_bus_ref(bus_ref, bus_ref_map)
        if bus_idx is None:
            continue

        pmax = _rfs(gen.get("pmax"), "TB", "Generator", gen_uid, gen_name)
        if pmax is None:
            cap_val = _rfs(
                gen.get("capacity"),
                "T",
                "Generator",
                gen_uid,
                gen_name,
            )
            pmax = cap_val if cap_val is not None else 0.0

        # Apply generator profile if available
        profile_factor = gen_profiles.get(gen_uid, 1.0)
        effective_pmax = pmax * profile_factor

        pmin = _rfs(gen.get("pmin"), "TB", "Generator", gen_uid, gen_name)
        if pmin is None:
            pmin = 0.0

        gcost_val = _rfs(gen.get("gcost"), "TB", "Generator", gen_uid, gen_name)
        gcost = gcost_val if gcost_val is not None else 0.0

        # Decide whether this generator becomes the ext_grid (slack).
        # Priority: explicit reference_theta bus → first-generator fallback.
        if ref_bus_uid is not None:
            is_slack = _resolve_bus_ref(bus_ref, bus_ref_map) == _resolve_bus_ref(
                ref_bus_uid, bus_ref_map
            )
        else:
            is_slack = bus_idx == fallback_bus_idx
            if is_slack:
                fallback_bus_idx = None  # consume the fallback slot

        ac_fields = _gen_ac_fields(gen)
        if is_slack:
            # ext_grid: the reference generator
            pp.create_ext_grid(
                net,
                bus=bus_idx,
                max_p_mw=effective_pmax,
                min_p_mw=pmin,
                name=gen.get("name", f"g{gen_uid}"),
                **ac_fields,
            )
            # Add cost for ext_grid
            pp.create_poly_cost(
                net,
                element=net.ext_grid.index[-1],
                et="ext_grid",
                cp1_eur_per_mw=gcost,
                cp0_eur=0.0,
                cp2_eur_per_mw2=0.0,
            )
        else:
            gen_idx = pp.create_gen(
                net,
                bus=bus_idx,
                p_mw=effective_pmax * 0.5,  # initial dispatch guess
                max_p_mw=effective_pmax,
                min_p_mw=pmin,
                name=gen.get("name", f"g{gen_uid}"),
                controllable=True,
                slack=False,
                **ac_fields,
            )
            pp.create_poly_cost(
                net,
                element=gen_idx,
                et="gen",
                cp1_eur_per_mw=gcost,
                cp0_eur=0.0,
                cp2_eur_per_mw2=0.0,
            )

    # If no ext_grid was created at all (no generators in the case or all
    # generators were skipped due to unresolvable bus references), add a
    # zero-cost ext_grid on the first available bus so that pandapower
    # diagnostics and power-flow tools have a valid reference bus.
    if len(net.ext_grid) == 0 and len(net.bus) > 0:
        pp.create_ext_grid(net, bus=0, name="slack")

    # ── Demands (loads) ───────────────────────────────────────────────────
    demand_profiles = _build_demand_profile_map(system, sched_idx)

    for dem in system.get("demand_array", []):
        dem_uid = int(dem["uid"])
        dem_name = dem.get("name", "")
        bus_ref = dem.get("bus")
        bus_idx = _resolve_bus_ref(bus_ref, bus_ref_map)
        if bus_idx is None:
            continue

        # The demand magnitude is the per-block ``lmax`` schedule.  Some
        # gtopt fixtures (notably the small SDDP.jl-derived hydro
        # benchmarks under ``cases/hydro_*_sddpjl``) leave ``lmax``
        # unset and put the same value on the expansion-planning
        # ``capacity`` field; gtopt's LP build treats the two as
        # interchangeable when ``capacity`` is a plain scalar.  Mirror
        # that lenient interpretation here so the pandapower DC OPF
        # sees the real load rather than silently dispatching against
        # a zero demand.
        lmax = _rfs(dem.get("lmax"), "TB", "Demand", dem_uid, dem_name)
        if lmax is None:
            lmax = _rfs(dem.get("capacity"), "T", "Demand", dem_uid, dem_name)
        if lmax is None:
            lmax = 0.0

        # Apply demand profile if available
        profile_factor = demand_profiles.get(dem_uid, 1.0)
        effective_load = lmax * profile_factor

        qload = _rfs(dem.get("qload"), "TB", "Demand", dem_uid, dem_name)
        q_mvar = (qload or 0.0) * profile_factor
        if effective_load > 0.0 or q_mvar:
            pp.create_load(
                net,
                bus=bus_idx,
                p_mw=max(effective_load, 0.0),
                q_mvar=q_mvar,
                name=dem.get("name", f"d{dem_uid}"),
            )

    # ── Lines ─────────────────────────────────────────────────────────────
    for line in system.get("line_array", []):
        line_uid = line.get("uid")
        line_name = line.get("name", "")
        bus_a_ref = line.get("bus_a")
        bus_b_ref = line.get("bus_b")
        idx_a = _resolve_bus_ref(bus_a_ref, bus_ref_map)
        idx_b = _resolve_bus_ref(bus_b_ref, bus_ref_map)
        if idx_a is None or idx_b is None:
            continue

        def _lf(
            key: str,
            dims: SchedDims = "T",
            entry: dict[str, Any] = line,
            uid: Any = line_uid,
            name: str = line_name,
        ) -> float | None:
            return _rfs(entry.get(key), dims, "Line", uid, name)

        line_kv = _lf("voltage")
        if line_kv is not None and line_kv > 0.0:
            # Physical units (#969): R / X [ohm] and charging shunt_q
            # [MVAr] on the line's own kV, rated by tmax, with the real
            # tap / phase shift (not folded into X).
            tmax_phys = min(
                v if v is not None else math.inf
                for v in (_lf("tmax_ab", "TB"), _lf("tmax_ba", "TB"))
            )
            _add_physical_branch(
                net,
                idx_a,
                idx_b,
                PhysicalBranch(
                    name=line_name or f"l{bus_a_ref}_{bus_b_ref}",
                    kv=line_kv,
                    x_ohm=_lf("reactance") or 0.0,
                    r_ohm=_lf("resistance") or 0.0,
                    shunt_q=_lf("shunt_q") or 0.0,
                    tap=_lf("tap_ratio") or 1.0,
                    shift_deg=_lf("phase_shift_deg") or 0.0,
                    tmax=tmax_phys,
                    transformer=line.get("type") == "transformer",
                ),
                base_mva,
            )
            continue

        x_pu_val = _rfs(
            line.get("reactance"),
            "T",
            "Line",
            line_uid,
            line_name,
        )
        x_pu = x_pu_val if x_pu_val is not None else 0.01

        # Off-nominal tap ratio scales the effective reactance: gtopt's
        # Kirchhoff row encodes  -θ_a + θ_b + τ·x · (f_p − f_n) = −φ_rad,
        # so for the pandapower DC OPF we fold the tap into x.
        tap_val = _rfs(line.get("tap_ratio"), "T", "Line", line_uid, line_name)
        tap_ratio = tap_val if (tap_val is not None and tap_val > 0.0) else 1.0
        x_pu_eff = tap_ratio * x_pu

        # Phase shift (degrees), zero when absent.  Non-zero phase shift
        # forces the pandapower mapping to be a transformer because the
        # `pp.create_line_from_parameters` API has no `shift_degree`.
        shift_deg_val = _rfs(
            line.get("phase_shift_deg"), "T", "Line", line_uid, line_name
        )
        phase_shift_deg = shift_deg_val if shift_deg_val is not None else 0.0

        line_type = line.get("type", "line")

        # Auto-detect transformer: a line connecting buses at significantly
        # different voltage levels must be modelled as a pandapower transformer
        # to avoid "different_voltage_levels_connected" diagnostics and
        # implausible impedance values.  A 5% relative threshold catches
        # inter-voltage-level connections (e.g. 100 kV vs 110 kV = 9.1%) while
        # avoiding false positives from very minor nominal-voltage differences
        # within the same voltage level (e.g. 110 kV vs 112 kV = 1.8%).
        if line_type != "transformer":
            _kv_a = float(net.bus.at[idx_a, "vn_kv"])
            _kv_b = float(net.bus.at[idx_b, "vn_kv"])
            _kv_max = max(_kv_a, _kv_b)
            if _kv_max > 0 and abs(_kv_a - _kv_b) / _kv_max > _VOLTAGE_THRESHOLD:
                line_type = "transformer"
        # Non-zero phase shift can only be modelled on a pandapower
        # transformer (the `pp.line` element has no shift_degree field).
        if phase_shift_deg != 0.0:
            line_type = "transformer"

        tmax_ab_val = _rfs(
            line.get("tmax_ab"),
            "TB",
            "Line",
            line_uid,
            line_name,
        )
        tmax_ab = tmax_ab_val if tmax_ab_val is not None else math.inf

        tmax_ba_val = _rfs(
            line.get("tmax_ba"),
            "TB",
            "Line",
            line_uid,
            line_name,
        )
        tmax_ba = tmax_ba_val if tmax_ba_val is not None else math.inf

        tmax = min(tmax_ab, tmax_ba)

        display_name = line_name or f"l{bus_a_ref}_{bus_b_ref}"

        if line_type == "transformer":
            # Model as transformer.
            # Use the system base MVA as the transformer rating so that
            # vk_percent = x_pu_eff * 100 stays on the same per-unit base
            # as the gtopt reactance.  `x_pu_eff` already folds in the
            # off-nominal tap ratio (`tap_ratio · X`) so the DC OPF row
            # ``-θ_a + θ_b + τ·X·(f_p−f_n) = −φ_rad`` is preserved
            # bit-for-bit in the pandapower transformer model.
            sn_mva = base_mva
            vk_percent = x_pu_eff * 100.0

            kv_a = float(net.bus.at[idx_a, "vn_kv"])
            kv_b = float(net.bus.at[idx_b, "vn_kv"])
            # pandapower requires vn_hv_kv >= vn_lv_kv; assign buses accordingly
            if kv_a >= kv_b:
                hv_bus, lv_bus = idx_a, idx_b
                hv_kv, lv_kv = kv_a, kv_b
            else:
                hv_bus, lv_bus = idx_b, idx_a
                hv_kv, lv_kv = kv_b, kv_a

            pp.create_transformer_from_parameters(
                net,
                hv_bus=hv_bus,
                lv_bus=lv_bus,
                sn_mva=sn_mva,
                vn_hv_kv=hv_kv,
                vn_lv_kv=lv_kv,
                vkr_percent=0.0,
                vk_percent=max(vk_percent, 0.01),
                pfe_kw=0.0,
                i0_percent=0.0,
                shift_degree=phase_shift_deg,
                name=display_name,
            )
        else:
            # Model as standard line.  pp.line has no phase_shift_deg
            # field, but tap_ratio is captured by scaling the effective
            # reactance — already folded into `x_pu_eff` above.
            from_kv = float(net.bus.at[idx_a, "vn_kv"])
            x_ohm = _pu_to_ohm(x_pu_eff, from_kv, base_mva)

            # pandapower needs max_i_ka for thermal limit (must be > 0)
            if 0.0 < tmax < math.inf and from_kv > 0.0:
                max_i_ka = tmax / (from_kv * math.sqrt(3))
            else:
                max_i_ka = _PP_UNRATED_KA

            pp.create_line_from_parameters(
                net,
                from_bus=idx_a,
                to_bus=idx_b,
                length_km=1.0,
                r_ohm_per_km=0.0,
                x_ohm_per_km=x_ohm,
                c_nf_per_km=0.0,
                max_i_ka=max_i_ka,
                name=display_name,
            )

    return net


def _build_gen_profile_map(
    system: dict[str, Any],
    idx: SchedIndex,
) -> dict[int, float]:
    """Build a generator UID → profile factor map for the given block."""
    # Build name→uid map for generators so name-based references resolve
    gen_name_to_uid: dict[str, int] = {
        g["name"]: int(g["uid"])
        for g in system.get("generator_array", [])
        if "name" in g and "uid" in g
    }
    profiles: dict[int, float] = {}
    for gp in system.get("generator_profile_array", []):
        gen_ref = gp.get("generator", gp.get("uid", 0))
        if isinstance(gen_ref, str):
            gen_uid = gen_name_to_uid.get(gen_ref, 0)
        else:
            gen_uid = int(gen_ref)
        profile = gp.get("profile")
        if profile is None:
            continue
        factor = _resolve_field_sched(profile, idx, "STB")
        if factor is not None:
            profiles[gen_uid] = factor
    return profiles


def _build_demand_profile_map(
    system: dict[str, Any],
    idx: SchedIndex,
) -> dict[int, float]:
    """Build a demand UID → profile factor map for the given block."""
    profiles: dict[int, float] = {}
    for dp in system.get("demand_profile_array", []):
        dem_uid = int(dp.get("demand", dp.get("uid", 0)))
        profile = dp.get("profile")
        if profile is None:
            continue
        factor = _resolve_field_sched(profile, idx, "STB")
        if factor is not None:
            profiles[dem_uid] = factor
    return profiles


def convert_all_blocks(
    case: dict[str, Any],
    scenario: int | None = None,
    base_mva: float = _BASE_MVA,
) -> list[pp.pandapowerNet]:
    """Convert a gtopt case to one pandapower network per block.

    Parameters
    ----------
    case
        Parsed gtopt JSON.
    scenario
        Scenario **UID**.  ``None`` defaults to the first scenario.
    base_mva
        System base MVA.

    Returns
    -------
    list[pp.pandapowerNet]
        One network per block in the simulation.
    """
    simulation = case.get("simulation", {})
    blocks = simulation.get("block_array", [{"uid": 1, "duration": 1}])
    return [
        convert(
            case,
            scenario=scenario,
            block=int(b["uid"]),
            base_mva=base_mva,
        )
        for b in blocks
    ]


def run_dcopp(
    case: dict[str, Any],
    scenario: int | None = None,
    block: int | None = None,
) -> pp.pandapowerNet:
    """Convert and solve a DC OPF for a single (scenario, block).

    Parameters
    ----------
    case
        Parsed gtopt JSON.
    scenario
        Scenario **UID**.  ``None`` defaults to the first scenario.
    block
        Block **UID**.  ``None`` defaults to the first block.

    Returns
    -------
    pp.pandapowerNet
        The solved pandapower network (results in ``net.res_*`` tables).

    Raises
    ------
    RuntimeError
        If the DC OPF fails to converge.
    """
    net = convert(case, scenario=scenario, block=block)
    pp.rundcopp(net)
    if not net.OPF_converged:
        raise RuntimeError(
            f"pandapower DC OPF failed to converge (scenario={scenario}, block={block})"
        )
    return net


def run_diagnostic(
    net: pp.pandapowerNet,
) -> dict[str, Any]:
    """Run pandapower diagnostic on a network and return the results.

    Parameters
    ----------
    net
        A pandapower network (as returned by :func:`convert`).

    Returns
    -------
    dict[str, Any]
        Dictionary whose keys are diagnostic check names (e.g.
        ``"different_voltage_levels_connected"``,
        ``"disconnected_elements"``) and values describe the issues
        found.  An empty dict means no issues were detected.
    """
    return pp.diagnostic(net, report_style=None)


def format_diagnostic(diag: dict[str, Any]) -> str:
    """Format a pandapower diagnostic dict as a human-readable report.

    Parameters
    ----------
    diag
        Dictionary returned by :func:`run_diagnostic`.

    Returns
    -------
    str
        A multi-line string summarising the diagnostic findings.
        Returns ``"No issues found."`` when *diag* is empty.
    """
    if not diag:
        return "No issues found."

    lines: list[str] = []
    for check_name, details in diag.items():
        lines.append(f"  {check_name}:")
        if isinstance(details, dict):
            for sub_key, sub_val in details.items():
                lines.append(f"    {sub_key}: {sub_val}")
        elif isinstance(details, list):
            for item in details:
                lines.append(f"    - {item}")
        else:
            lines.append(f"    {details}")
    return "\n".join(lines)


def get_ac_opf_requirements() -> dict[str, str]:
    """Return a description of additional data needed for AC OPF.

    pandapower's AC OPF (``pp.runopp()``) requires additional electrical
    parameters that are not present in the standard gtopt JSON:

    - **Line resistance** (``r_ohm_per_km``): gtopt only stores reactance.
    - **Shunt capacitance** (``c_nf_per_km``): for charging susceptance.
    - **Reactive power limits** (``min_q_mvar``, ``max_q_mvar``): for
      generators.
    - **Reactive load** (``q_mvar``): for demand entries.
    - **Voltage limits** (``min_vm_pu``, ``max_vm_pu``): per bus.
    - **Transformer parameters** (``vkr_percent``, ``pfe_kw``,
      ``i0_percent``): for real transformer losses.

    These can be included in the gtopt JSON as extension fields in the
    ``ac_opf`` sub-object of each element.  For example::

        {
            "uid": 1, "name": "l1_2",
            "bus_a": 1, "bus_b": 2,
            "reactance": 0.05,
            "ac_opf": {
                "r_pu": 0.01,
                "b_pu": 0.02,
                "rate_a_mva": 100.0
            }
        }

    Returns
    -------
    dict[str, str]
        Mapping from parameter name to description.
    """
    return {
        "line.r_pu": (
            "Line series resistance in per-unit. "
            "Include as ac_opf.r_pu in the line element."
        ),
        "line.b_pu": (
            "Line shunt susceptance in per-unit. "
            "Include as ac_opf.b_pu in the line element."
        ),
        "generator.min_q_mvar": (
            "Minimum reactive power output in Mvar. "
            "Include as ac_opf.min_q_mvar in the generator element."
        ),
        "generator.max_q_mvar": (
            "Maximum reactive power output in Mvar. "
            "Include as ac_opf.max_q_mvar in the generator element."
        ),
        "demand.q_mvar": (
            "Reactive load in Mvar. Include as ac_opf.q_mvar in the demand element."
        ),
        "bus.min_vm_pu": (
            "Minimum bus voltage magnitude in per-unit. "
            "Include as ac_opf.min_vm_pu in the bus element."
        ),
        "bus.max_vm_pu": (
            "Maximum bus voltage magnitude in per-unit. "
            "Include as ac_opf.max_vm_pu in the bus element."
        ),
        "transformer.vkr_percent": (
            "Transformer real short-circuit voltage in percent. "
            "Include as ac_opf.vkr_percent in the transformer line element."
        ),
    }
