# -*- coding: utf-8 -*-

"""Parser for the RoR-as-reservoirs equivalence CSV file.

The reusable CSV parsing core (:class:`RorSpec`,
:func:`parse_ror_equivalence_file`, :func:`parse_ror_selection`) now lives
in ``gtopt_expand.ror_expand``.  This module re-exports those symbols for
backward compatibility and adds the PLP-specific helpers that depend on
parsed central data:

* :func:`resolve_ror_reservoir_spec` — resolves a selection against PLP
  central data (validates type, bus, efficiency, pmax cross-check).
* :func:`pasada_unscale_map` — builds the ``{name: plp_rendi/pf}``
  unscale map for promoted pasada centrals.
* :func:`chain_production_factor` / :func:`pond_energy_mwh` — the energy a
  full pond holds through the serie chain below it, used by the
  ``--ror-as-reservoirs-min-mwh`` threshold.
"""

from __future__ import annotations

import logging
from typing import Any, Dict, List, Mapping

from gtopt_expand.ror_expand import (  # noqa: F401
    PMAX_MATCH_TOL,
    RorSpec,
    parse_ror_equivalence_file,
    parse_ror_selection,
)

_ELIGIBLE_TYPES: frozenset[str] = frozenset({"pasada", "serie"})

#: Default ``--ror-as-reservoirs-min-mwh``: ponds holding less energy than
#: this (through the serie chain below them) are not promoted.
DEFAULT_ROR_MIN_MWH: float = 0.5

#: hm³ -> MWh at 1 MW/(m³/s): 1e6 m³ / 3600 s/h.
_HM3_TO_MWH_PER_PF: float = 1.0e6 / 3600.0

_logger = logging.getLogger(__name__)


def chain_production_factor(
    name: str,
    production_factor: float,
    centrals: List[Dict[str, Any]],
) -> tuple[float, list[str]]:
    """Production factor of a pond's water down the serie chain [MW/(m³/s)].

    ``production_factor`` (the plant's own, from the whitelist) plus the PLP
    efficiency of every generating (``bus > 0``) ``serie`` central reached
    by following ``ser_hid`` (the turbined-water link; non-generating serie
    nodes are passed through), stopping at an ``embalse`` (its storage
    takes over), at any other central type, at a missing number or at a
    cycle.
    Returns ``(pf_chain, [downstream serie names])``.
    """
    by_name = {c.get("name"): c for c in centrals}
    by_number = {int(c["number"]): c for c in centrals if "number" in c}
    total = float(production_factor)
    below: list[str] = []
    central = by_name.get(name)
    seen: set[int] = (
        {int(central["number"])} if central and "number" in central else set()
    )
    nxt = int((central or {}).get("ser_hid", 0) or 0)
    while nxt > 0 and nxt not in seen:
        seen.add(nxt)
        down = by_number.get(nxt)
        if down is None or down.get("type") != "serie":
            break
        if int(down.get("bus", 0) or 0) > 0:  # a generating serie
            total += float(down.get("efficiency", 0.0) or 0.0)
            below.append(str(down.get("name")))
        nxt = int(down.get("ser_hid", 0) or 0)
    return total, below


def pond_energy_mwh(vmax_hm3: float, pf_chain: float) -> float:
    """Energy of a full pond [MWh]: ``vmax·1e6·pf_chain/3600``."""
    return vmax_hm3 * _HM3_TO_MWH_PER_PF * pf_chain


def _check_central(name: str, central: Dict[str, Any], spec: RorSpec) -> None:
    """Raise ``ValueError`` when ``central`` cannot host a daily pond."""
    ctype = central.get("type", "")
    if ctype == "embalse":
        raise ValueError(
            f"--ror-as-reservoirs: central '{name}' is a PLP embalse, "
            "already a state Reservoir: a promotion would duplicate it"
        )
    if ctype not in _ELIGIBLE_TYPES:
        raise ValueError(
            f"--ror-as-reservoirs: central '{name}' has type "
            f"'{ctype}', expected one of {sorted(_ELIGIBLE_TYPES)}"
        )
    if central.get("bus", 0) <= 0:
        raise ValueError(
            f"--ror-as-reservoirs: central '{name}' has bus<=0 "
            f"so no turbine would drain the reservoir"
        )
    if float(central.get("efficiency", 0.0) or 0.0) <= 0.0:
        raise ValueError(
            f"--ror-as-reservoirs: central '{name}' has "
            f"efficiency<=0; cannot drain a daily-cycle reservoir"
        )
    if spec.pmax_mw is None:
        return
    plp_pmax = float(central.get("pmax", 0.0) or 0.0)
    if plp_pmax <= 0.0:
        _logger.warning(
            "--ror-as-reservoirs: cannot cross-check pmax for "
            "'%s' — PLP pmax is missing or zero; CSV says "
            "pmax_mw=%.3f MW",
            name,
            spec.pmax_mw,
        )
        return
    rel = abs(spec.pmax_mw - plp_pmax) / plp_pmax
    if rel > PMAX_MATCH_TOL:
        _logger.warning(
            "--ror-as-reservoirs: pmax mismatch for '%s' — "
            "CSV=%.3f MW vs PLP=%.3f MW (relative gap %.1f%% "
            "> %.0f%% tolerance); check for name collision "
            "or stale worksheet",
            name,
            spec.pmax_mw,
            plp_pmax,
            rel * 100.0,
            PMAX_MATCH_TOL * 100.0,
        )


def resolve_ror_reservoir_spec(
    options: Mapping[str, Any],
    central_items: List[Dict[str, Any]],
    all_centrals: List[Dict[str, Any]] | None = None,
) -> Dict[str, RorSpec]:
    """Resolve the ``--ror-as-reservoirs`` selection against the PLP case.

    Pure helper shared by ``JunctionWriter`` (to emit daily-cycle
    reservoirs) and ``AflceWriter`` (to un-scale the discharge inflow
    of promoted pasada centrals).

    Args:
        options: The gtopt writer options dict.  Reads
            ``ror_as_reservoirs`` (selection string),
            ``ror_as_reservoirs_file`` (CSV path) and
            ``ror_as_reservoirs_min_mwh`` (energy threshold, default
            :data:`DEFAULT_ROR_MIN_MWH`).
        central_items: List of central dicts from the active PLP case.
        all_centrals: Every PLP central (for the serie chain of the
            energy threshold); defaults to ``central_items``.

    Every candidate is logged in one info table (name, vmax, pf, chain pf,
    energy, status).  A candidate whose pond energy
    OWN energy ``vmax·1e6·pf/3600`` [MWh] (the plant's own production
    factor, as gtopt) is below the threshold is skipped; the cascade
    energy (``pf_chain``) is only reported.
    With ``all``, a whitelist entry absent from the case is skipped (info);
    an explicitly named one is an error.

    Returns:
        ``{name: RorSpec}`` for every eligible promoted central.
        Empty dict when the feature is disabled.

    Raises:
        ValueError: on any validation failure.
    """
    raw_selection = options.get("ror_as_reservoirs")
    selection = parse_ror_selection(raw_selection)
    csv_path = options.get("ror_as_reservoirs_file")

    if selection is None:
        return {}

    if csv_path is None:
        from ._parsers import DEFAULT_ROR_RESERVOIRS_FILE

        csv_path = DEFAULT_ROR_RESERVOIRS_FILE

    from pathlib import Path

    whitelist = parse_ror_equivalence_file(Path(csv_path))

    if selection:
        unknown = sorted(selection - whitelist.keys())
        if unknown:
            raise ValueError(
                f"--ror-as-reservoirs: central(s) not in whitelist "
                f"CSV '{csv_path}': {unknown}"
            )
        requested = {name: whitelist[name] for name in selection}
    else:
        requested = dict(whitelist)

    raw_min = options.get("ror_as_reservoirs_min_mwh")
    min_mwh = DEFAULT_ROR_MIN_MWH if raw_min is None else float(raw_min)
    chain_items = all_centrals if all_centrals is not None else central_items
    items_by_name = {c["name"]: c for c in central_items}
    resolved: Dict[str, RorSpec] = {}
    table: list[str] = []
    for name, spec in requested.items():
        central = items_by_name.get(name)
        if central is None:
            if selection:
                raise ValueError(
                    f"--ror-as-reservoirs: central '{name}' listed in the "
                    f"whitelist is not present in the current PLP case"
                )
            table.append(f"  {name:<22} {'-':>9} {'-':>7} {'-':>8} {'-':>10}  absent")
            continue
        _check_central(name, central, spec)
        pf_chain, below = chain_production_factor(
            name, spec.production_factor, chain_items
        )
        # The threshold uses the plant's OWN energy (its own pf, the
        # definition gtopt uses); the cascade energy is reported only.
        energy = pond_energy_mwh(spec.vmax_hm3, spec.production_factor)
        cascade = pond_energy_mwh(spec.vmax_hm3, pf_chain)
        status = "promoted" if energy >= min_mwh else f"skipped (< {min_mwh:g} MWh)"
        table.append(
            f"  {name:<22} {spec.vmax_hm3:9.4g} {spec.production_factor:7.3g} "
            f"{energy:10.1f} {pf_chain:8.3g} {cascade:10.1f}  {status}"
            + (f" via {'+'.join(below)}" if below else "")
        )
        if energy < min_mwh:
            continue
        resolved[name] = spec

    _logger.info(
        "RoR-as-reservoirs candidates (min %g MWh, own energy):\n"
        "  %-22s %9s %7s %10s %8s %10s  %s\n%s",
        min_mwh,
        "name",
        "vmax_hm3",
        "pf",
        "E_own_MWh",
        "pf_chain",
        "E_cascade",
        "status",
        "\n".join(table),
    )
    _logger.info(
        "RoR-as-reservoirs: promoting %d central(s) to daily-cycle reservoirs: %s",
        len(resolved),
        sorted(resolved),
    )
    return resolved


def pasada_unscale_map(
    resolved: Mapping[str, RorSpec],
    central_items: List[Dict[str, Any]],
) -> Dict[str, float]:
    """Build the ``{name: plp_rendi/production_factor}`` map for promoted pasadas.

    PLP generates ``Rendi × flow`` MW from a pasada.  Most pasadas carry
    the placeholder ``Rendi = 1.0`` with MW-equivalent inflows
    (``physical_flow × real_production_factor``); to promote one to a
    daily-cycle volume-reservoir the aflce inflow must be divided by the
    real production factor so the reservoir balance is in physical m³/s.
    The general factor ``Rendi / real_pf`` keeps the energy
    (``Rendi·flow = real_pf·flow·Rendi/real_pf``) and is the identity for a
    pasada whose PLP ``Rendi`` already is the real factor.

    Serie centrals are **not** included: PLP stores serie efficiency as
    the real MW/(m³/s) and the aflce flow is already physical.
    """
    if not resolved:
        return {}
    items_by_name = {c["name"]: c for c in central_items}
    scale: Dict[str, float] = {}
    for name, spec in resolved.items():
        central = items_by_name.get(name)
        if central is None:
            continue
        if central.get("type", "") != "pasada":
            continue
        rendi = float(central.get("efficiency", 1.0) or 1.0)
        scale[name] = rendi / spec.production_factor
    return scale
