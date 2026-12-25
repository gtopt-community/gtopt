# -*- coding: utf-8 -*-

"""LNG terminal expansion: ``lng.json`` → gtopt ``LngTerminal`` entities.

This module reads the canonical ``lng.json`` intermediate file produced by
``plp2gtopt`` (via :class:`~plp2gtopt.gnl_parser.GnlParser`) and emits a
gtopt-compatible system fragment containing ``lng_terminal_array`` entries.

Unlike the irrigation agreements, LNG expansion is a straightforward field
mapping — no Jinja2 templates are needed.

PLP field mapping
-----------------

.. list-table::
   :header-rows: 1

   * - PLP field
     - gtopt ``LngTerminal`` field
     - Notes
   * - VMax
     - ``emax``
     - m³
   * - Vini
     - ``eini``
     - m³
   * - CVer
     - ``flare_cost``
     - $/m³ LNG (``genpdgnl.f:133``) ÷ ``regas_factor`` 0.6 → $/km³ of
       gas.  Only with ``allow_venting`` (``plp2gtopt --legacy-profile
       cen``): ``surplus_mode = "flare"`` at a terminal-local GasNode
       ``<name>_gas`` (the gas-side flare needs one), with
       ``flare_capacity`` = 0.6 × VMax km³/h (PLP's vent is uncapped).
       Default: LNG is never vented (``surplus_mode`` unset = hard) and
       the tank's hard ``emax`` is the room bound for each cargo.
   * - CAlm
     - ``ecost``
     - PLP: $/m³/day on the end-of-stage volume (``genpdgnl.f:132,339``).
       gtopt charges ``ecost`` [$/m³] on every block's end volume with no
       time factor, so it is emitted per (stage, block) as
       ``CAlm × duration_b / 24``.
   * - GnlRen × Efficiency
     - ``generators[].heat_rate``
     - ``1 / (GnlRen × Efficiency × 3.6)`` [m³_LNG/MWh]
   * - Deliveries
     - ``delivery``
     - per-stage total volume [m³]
   * - mean of GnlRen × Efficiency × 3.6
     - ``mean_production_factor``
     - MWh per m³ (prices the SDDP state slack at demand_fail_cost; gtopt's
       fallback is 5).  Warned when outside [0.1, 100] (carrier scale).
   * - CReg / Efficiency
     - linked ``Generator.gcost``
     - $/MWh.  PLP replaces each linked central's variable cost with
       ``CReg / Rendim`` (``genpdgnl.f:363``, read after ``plpcosce.dat``):
       the tank gas is priced by the tank balance dual, the plant pays
       only regasification.  See :func:`linked_generator_gcost`.
   * - CGnl
     - —
     - read but unused by PLP (``genpdgnl.f:331``, never stored).
"""

from __future__ import annotations

import json
import logging
from pathlib import Path
from typing import Any

_logger = logging.getLogger(__name__)

#: MWh → GJ conversion factor (1 MWh = 3.6 GJ).
_MWH_TO_GJ = 3.6

#: PLP stores the holding cost CAlm per day: ``TGnl%CAlm = CAlm/24``
#: (``genpdgnl.f:339``) turns it into $/m³/h, and the objective charges
#: ``CAlm/24 × edur`` on the end-of-stage volume (``genpdgnl.f:132``).
_HOURS_PER_DAY = 24.0

# gtopt LngTerminal.default_regas_factor [km³ gas per m³ LNG].
_REGAS_FACTOR = 0.6

#: Accepted MWh-per-volume-unit range of an LP carrier (owner rule: the
#: MWh factor of every carrier lies in [0.1, 100], ideally ~1).
_MWH_FACTOR_RANGE = (0.1, 100.0)


def _compute_heat_rate(gnlren: float, efficiency: float) -> float:
    """Compute the gtopt heat_rate [m³_LNG/MWh] from PLP efficiencies.

    PLP models fuel consumption as::

        V_consumed = P × Δt / (GnlRen × Efficiency × 3600)

    where the ``3600`` is really ``3.6 × 1000`` (MWh→GJ × m³→km³ scaling
    artifact).  gtopt uses a direct heat_rate [m³_LNG/MWh]::

        heat_rate = 1.0 / (GnlRen × Efficiency × 3.6)
    """
    product = gnlren * efficiency * _MWH_TO_GJ
    if product <= 0.0:
        raise ValueError(
            f"Invalid GnlRen×Efficiency product: {gnlren} × {efficiency}"
            f" = {gnlren * efficiency} (must be > 0)"
        )
    return 1.0 / product


def _build_delivery_schedule(
    deliveries: list[dict[str, Any]],
    num_stages: int,
) -> list[float]:
    """Build a per-stage delivery array from sparse (stage, volume) entries.

    Stages without deliveries get 0.0.  Stage indices in ``deliveries`` are
    1-based (PLP convention).
    """
    schedule = [0.0] * num_stages
    for entry in deliveries:
        stage_idx = int(entry["stage"])
        if 1 <= stage_idx <= num_stages:
            schedule[stage_idx - 1] = float(entry["volume"])
    return schedule


def _build_holding_cost(
    calm_per_day: float,
    stage_block_durations: list[list[float]],
) -> list[list[float]]:
    """Per-(stage, block) ``ecost`` [$/m³] from PLP's CAlm [$/m³/day].

    gtopt charges ``ecost`` on the end volume of every block, with no time
    factor (``StorageBase``: ``ecost × prob × discount`` per block column).
    PLP charges ``CAlm/24 × stage_hours`` on the end-of-stage volume.
    ``ecost_b = CAlm × duration_b / 24`` makes the gtopt charge the
    time-weighted holding cost ``Σ_b CAlm/24 × duration_b × V_b``, which
    equals PLP's term exactly for single-block stages.
    """
    return [
        [calm_per_day * float(dur) / _HOURS_PER_DAY for dur in blocks]
        for blocks in stage_block_durations
    ]


def expand_terminal(
    terminal: dict[str, Any],
    uid: int,
    num_stages: int,
    stage_block_durations: list[list[float]] | None = None,
    allow_venting: bool = False,
) -> dict[str, Any]:
    """Convert a single PLP terminal dict to a gtopt ``LngTerminal`` entity.

    Parameters
    ----------
    terminal:
        One element of ``lng.json["terminals"]``.
    uid:
        Unique ID to assign to this terminal.
    num_stages:
        Total number of planning stages (for delivery schedule sizing).
    stage_block_durations:
        Block durations [h] of each stage, in stage order.  Needed to
        convert the per-day holding cost CAlm; without it a non-zero CAlm
        is dropped with a warning.
    allow_venting:
        Keep PLP's priced vent (the PLP-parity form): ``surplus_mode =
        "flare"`` at the GasNode ``<name>_gas`` (see
        :func:`flare_gas_node`), ``flare_cost = CVer / 0.6`` [$/km³] and
        an uncapped-in-practice ``flare_capacity = 0.6 × VMax`` [km³/h].
        Default ``False``: LNG is never vented (hard take-or-pay) and the
        gas must be burned before the tank's ``emax`` room bound is hit.

    Returns
    -------
    dict
        A gtopt ``LngTerminal`` JSON-compatible dict.
    """
    gnlren = float(terminal["gnlren"])
    generators = []
    for gen in terminal.get("generators", []):
        efficiency = float(gen["efficiency"])
        generators.append(
            {
                "generator": gen["name"],
                "heat_rate": _compute_heat_rate(gnlren, efficiency),
            }
        )

    mwh_factors = [
        gnlren * float(gen["efficiency"]) * _MWH_TO_GJ
        for gen in terminal.get("generators", [])
    ]

    deliveries = terminal.get("deliveries", [])
    delivery: float | list[float] | None = None
    if deliveries:
        delivery = _build_delivery_schedule(deliveries, num_stages)

    result: dict[str, Any] = {
        "uid": uid,
        "name": terminal["name"],
        "emax": float(terminal["vmax"]),
        "eini": float(terminal["vini"]),
        "use_state_variable": True,
    }
    if allow_venting:
        # PLP's vent is a liquid outlet at CVer [$/m³ LNG]; gtopt flares
        # vapour at the terminal's gas node, so the cost goes per km³ of
        # gas and the uncapped PLP vent becomes one tank volume per hour.
        result["surplus_mode"] = "flare"
        result["gas_node"] = flare_gas_node_name(str(terminal["name"]))
        result["flare_cost"] = float(terminal["cver"]) / _REGAS_FACTOR
        result["flare_capacity"] = _REGAS_FACTOR * float(terminal["vmax"])
    # Otherwise no outlet: surplus_mode unset = hard (LNG is burned,
    # never vented).

    # Optional costs — only emit when non-zero
    calm = float(terminal.get("calm", 0.0))
    if calm > 0.0:
        if stage_block_durations:
            result["ecost"] = _build_holding_cost(calm, stage_block_durations)
        else:
            _logger.warning(
                "lng: terminal %s: CAlm = %g $/m3/day needs the block"
                " durations to become a per-block ecost; holding cost dropped",
                terminal["name"],
                calm,
            )

    if delivery is not None:
        result["delivery"] = delivery

    if generators:
        result["generators"] = generators
        # MWh per m³ (genpdgnl.f:36 GnlRen·Rendim·3.6e3 per 10³ m³): the
        # SDDP state-slack price [$/m³] = demand_fail_cost [$/MWh] × this
        # factor.
        mpf = sum(mwh_factors) / len(mwh_factors)
        result["mean_production_factor"] = mpf
        lo, hi = _MWH_FACTOR_RANGE
        if not lo <= mpf <= hi:
            _logger.warning(
                "lng: terminal %s: %g MWh per volume unit is outside"
                " [%g, %g]; check the plpcnfgnl.dat volume unit (LP scale)",
                terminal["name"],
                mpf,
                lo,
                hi,
            )

    return result


def linked_generator_gcost(config: dict[str, Any]) -> dict[str, float]:
    """Variable cost [$/MWh] PLP gives each LNG-linked central.

    PLP's ``LeeTermGnl`` overwrites the central's cost from
    ``plpcosce.dat`` with ``CenCVar = CReg / Rendim`` for every stage
    (``genpdgnl.f:363``; ``LeeGnl`` runs after ``LeeCosCen`` in
    ``plp-main.F``).  The gas burnt is priced only by the tank balance
    dual, so a plant cost that still carries the fuel price would count
    the gas twice.  Returns ``{generator_name: CReg / Efficiency}``; a
    central linked to several terminals takes the last one (as PLP).
    """
    out: dict[str, float] = {}
    for terminal in config.get("terminals", []):
        creg = float(terminal.get("creg", 0.0))
        for gen in terminal.get("generators", []):
            efficiency = float(gen["efficiency"])
            if efficiency <= 0.0:
                raise ValueError(
                    f"Invalid efficiency {efficiency} for generator"
                    f" {gen['name']} (must be > 0)"
                )
            out[str(gen["name"])] = creg / efficiency
    return out


def flare_gas_node_name(terminal_name: str) -> str:
    """Name of the terminal-local GasNode of a PLP-parity vent."""
    return f"{terminal_name}_gas"


def expand_lng(
    config: dict[str, Any],
    num_stages: int,
    uid_start: int = 1,
    stage_block_durations: list[list[float]] | None = None,
    allow_venting: bool = False,
) -> dict[str, Any]:
    """Expand an ``lng.json`` config into a gtopt system fragment.

    Parameters
    ----------
    config:
        The full ``lng.json`` structure (``{"terminals": [...]}``).
    num_stages:
        Total number of planning stages.
    uid_start:
        First UID to assign to LNG terminals (auto-incremented).
    stage_block_durations:
        Block durations [h] per stage (see :func:`expand_terminal`).
    allow_venting:
        Keep PLP's priced vent (see :func:`expand_terminal`).

    Returns
    -------
    dict
        A system fragment: ``{"lng_terminal_array": [...]}``, plus the
        terminal-local ``gas_node_array`` (uid = terminal uid) when
        ``allow_venting`` gives the terminals a gas-side flare.
    """
    terminals = config.get("terminals", [])
    lng_array = []
    gas_nodes = []
    for idx, terminal in enumerate(terminals):
        uid = uid_start + idx
        entry = expand_terminal(
            terminal,
            uid,
            num_stages,
            stage_block_durations,
            allow_venting=allow_venting,
        )
        lng_array.append(entry)
        if "gas_node" in entry:
            gas_nodes.append({"uid": uid, "name": entry["gas_node"]})
    fragment: dict[str, Any] = {"lng_terminal_array": lng_array}
    if gas_nodes:
        fragment["gas_node_array"] = gas_nodes
    return fragment


def expand_lng_from_file(
    input_path: str | Path,
    num_stages: int,
    uid_start: int = 1,
    allow_venting: bool = False,
) -> dict[str, Any]:
    """Read ``lng.json`` from disk and expand into gtopt entities.

    Parameters
    ----------
    input_path:
        Path to the canonical ``lng.json`` file.
    num_stages:
        Total number of planning stages.
    uid_start:
        First UID to assign to LNG terminals.
    allow_venting:
        Keep PLP's priced vent (see :func:`expand_terminal`).

    Returns
    -------
    dict
        A system fragment: ``{"lng_terminal_array": [...]}``.
    """
    with open(input_path, "r", encoding="utf-8") as fh:
        config = json.load(fh)
    return expand_lng(config, num_stages, uid_start, allow_venting=allow_venting)
