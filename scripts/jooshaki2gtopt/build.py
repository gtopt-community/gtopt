# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""A Jooshaki reliability network as a gtopt LinDistFlow planning.

Mapping (one stage, one 8760 h block, so the yearly reliability costs of
the ``ReliabilityZone`` enter the objective unscaled):

* node -> ``Bus`` + ``Demand`` (``lmax`` = average load [MW],
  ``customers``);
* substation -> ``Bus`` with ``reference_theta`` (a radiality root) and a
  free ``Generator``;
* section -> ``Line`` with ``length`` [km], ``failure_rate`` [1/(km·yr)]
  (the workbook's rate per year divided by the length), ``repair_time``
  and ``switching_time`` [h]; switchable per ``switchable``;
* tie line -> switchable ``Line`` with no failure rate (``ties =
  "switchable"``) or left out (``"open"``, the default: phase 1 has no
  back-feeding);
* objective -> one ``ReliabilityZone``: ``eens_cost`` = EENS weight,
  linear incentives with rates = SAIDI / SAIFI weights and zero
  benchmarks (TSG 2020: min w·(EENS + SAIDI + SAIFI)), or the workbook's
  five-zone reward-penalty scheme (``objective = "scheme"``).

The workbooks carry no impedances: lines get ``ohm_per_km`` at ``kv`` and
the buses no voltage band, so the electrical rows never bind.
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Any

from .reader import Network

#: Lines with no length in the workbook get this length [km].
UNIT_LENGTH = 1.0


@dataclass(frozen=True)
class BuildOptions:
    """Knobs of the generated planning."""

    #: ``all`` (every section switchable: reconfiguration) or ``none``
    #: (sections fixed in service; tie lines are always switchable).
    switchable: str = "all"
    #: Tie lines: ``open`` (left out) or ``switchable``.
    ties: str = "open"
    #: Sections forced out of service (left out of the planning).
    open_branches: tuple[str, ...] = ()
    #: ``auto`` (``scheme`` when the workbook has one, else ``weights``),
    #: ``weights`` or ``scheme``.
    objective: str = "auto"
    eens_weight: float | None = None
    saidi_weight: float | None = None
    saifi_weight: float | None = None
    #: Override of every repair time [h/km of section length].
    repair_time_per_km: float | None = None
    #: Switching time [h] of sections that have none in the workbook.
    switching_time: float = 0.0
    #: Override of the substations (node names, e.g. ``n21``).
    substations: tuple[str, ...] = ()
    kv: float = 20.0
    ohm_per_km: tuple[float, float] = (0.3, 0.35)
    #: Line rating [MW]; ``None`` = 2 x total load.
    rating_mw: float | None = None
    scale_objective: float = 1000.0
    upstream_form: str = "feeder_label"


def _uid(name: str, taken: set[int], counter: list[int]) -> int:
    digits = name[1:] if name[:1] == "n" else ""
    if digits.isdigit() and int(digits) not in taken:
        return int(digits)
    while counter[0] in taken:
        counter[0] += 1
    return counter[0]


def build_planning(net: Network, opts: BuildOptions | None = None) -> dict[str, Any]:
    """The gtopt planning (JSON dict) of ``net``."""
    opts = opts or BuildOptions()
    subs = list(opts.substations) or list(net.substations)
    if not subs:
        raise ValueError(f"{net.name}: no substation (use --substations)")
    names: list[str] = [n.name for n in net.nodes if n.name not in subs]
    for b in net.branches:
        for end in (b.bus_a, b.bus_b):
            if end not in names and end not in subs:
                names.append(end)
    for s in subs:
        if s not in names:
            names.append(s)
    unknown = [o for o in opts.open_branches if o not in {b.name for b in net.branches}]
    if unknown:
        raise ValueError(f"--open-branches: unknown section(s) {', '.join(unknown)}")

    taken: set[int] = set()
    counter = [1]
    uids: dict[str, int] = {}
    for name in names:
        uid = _uid(name, taken, counter)
        taken.add(uid)
        uids[name] = uid

    total_load = sum(n.load_mw for n in net.nodes if n.name not in subs)
    rating = opts.rating_mw or max(2.0 * total_load, 1.0)
    r_km, x_km = opts.ohm_per_km

    buses = []
    for name in names:
        bus: dict[str, Any] = {"uid": uids[name], "name": name, "voltage": opts.kv}
        if name in subs:
            bus["reference_theta"] = 0
        buses.append(bus)
    generators = [
        {
            "uid": k,
            "name": f"sub_{s}",
            "bus": uids[s],
            "gcost": 0,
            "pmax": 10.0 * rating,
            "qmin": -10.0 * rating,
            "qmax": 10.0 * rating,
        }
        for k, s in enumerate(subs, start=1)
    ]
    demands = [
        {
            "uid": k,
            "name": f"d_{n.name}",
            "bus": uids[n.name],
            "lmax": n.load_mw,
            "customers": n.customers,
        }
        for k, n in enumerate(
            (n for n in net.nodes if n.name not in subs and n.load_mw >= 0), start=1
        )
    ]
    lines = []
    for k, b in enumerate(net.branches, start=1):
        if b.name in opts.open_branches or (b.tie and opts.ties == "open"):
            continue
        length = b.length_km if b.length_km and b.length_km > 0 else UNIT_LENGTH
        line: dict[str, Any] = {
            "uid": k,
            "name": b.name,
            "bus_a": uids[b.bus_a],
            "bus_b": uids[b.bus_b],
            "voltage": opts.kv,
            "resistance": r_km * length,
            "reactance": x_km * length,
            "tmax_ab": rating,
            "tmax_ba": rating,
            "length": length,
        }
        if b.failure_rate_yr is not None and not b.tie:
            line["failure_rate"] = b.failure_rate_yr / length
            repair = b.repair_h
            if opts.repair_time_per_km is not None:
                repair = opts.repair_time_per_km * length
            line["repair_time"] = repair or 0.0
            line["switching_time"] = (
                b.switching_h if b.switching_h is not None else opts.switching_time
            )
        if opts.switchable == "all" or b.tie:
            line["switchable"] = True  # a tie is always switchable
        lines.append(line)

    zone = _zone(net, opts)
    return {
        "options": {
            "annual_discount_rate": 0.0,
            "model_options": {
                "use_single_bus": False,
                "use_kirchhoff": True,
                "use_line_losses": False,
                "scale_objective": opts.scale_objective,
                "network_model": "lindistflow",
                "ldf_radiality": True,
                "reliability_mode": "radial_flow",
                "reliability_upstream_form": opts.upstream_form,
            },
        },
        "simulation": {
            "block_array": [{"uid": 1, "duration": 8760}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {
            "name": net.name,
            "bus_array": buses,
            "generator_array": generators,
            "demand_array": demands,
            "line_array": lines,
            "reliability_zone_array": [zone],
        },
    }


def _zone(net: Network, opts: BuildOptions) -> dict[str, Any]:
    objective = opts.objective
    if objective == "auto":
        objective = "scheme" if net.scheme else "weights"
    zone: dict[str, Any] = {"uid": 1, "name": net.name}
    if objective == "scheme":
        if not net.scheme:
            raise ValueError(f"{net.name}: the workbook has no reward-penalty scheme")
        revenue = net.other.get(
            "revenue for delivering one unit of energy to the customers"
        )
        eens = opts.eens_weight if opts.eens_weight is not None else revenue
        if eens is not None:
            zone["eens_cost"] = eens
        for index, params in sorted(net.scheme.items()):
            for key, value in sorted(params.items()):
                zone[f"{index}_{key}"] = value
        return zone

    def weight(given: float | None, key: str) -> float:
        return given if given is not None else net.weights.get(key, 1.0)

    zone["eens_cost"] = weight(opts.eens_weight, "eens")
    zone["saidi_incentive_rate"] = weight(opts.saidi_weight, "saidi")
    zone["saidi_benchmark"] = 0.0
    zone["saifi_incentive_rate"] = weight(opts.saifi_weight, "saifi")
    zone["saifi_benchmark"] = 0.0
    return zone
