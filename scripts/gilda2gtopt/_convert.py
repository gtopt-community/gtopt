# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gilda case JSON -> gtopt planning JSON mapping (minimal HEMS subset)."""

from __future__ import annotations

from collections.abc import Mapping, Sequence
from typing import Any


class GildaUnsupported(ValueError):
    """Raised when the gilda case uses an element outside the minimal subset."""


def _sched(value: Any, nblocks: int, default: float) -> list[float]:
    """Expand a gilda NumberSched (scalar or list) to one value per block.

    Mirrors gilda ``get_value_at``: a list shorter than the block count
    falls back to ``default`` for the missing indexes.
    """
    if value is None:
        return [float(default)] * nblocks
    if isinstance(value, (int, float)):
        return [float(value)] * nblocks
    seq = [float(v) for v in value]
    out = list(seq[:nblocks])
    out.extend([float(default)] * (nblocks - len(out)))
    return out


#: gilda ``System`` lists outside the minimal subset -> the element name
#: used in issue #1050 and in the error message.
UNSUPPORTED_ELEMENTS: dict[str, str] = {
    "tssas": "TSSA (time-shiftable smart appliance)",
    "cesas": "CESA (controllable energy storage appliance)",
    "electric_cars": "EV (electric car)",
    "srtss": "SRTS (single-room thermal system)",
    "thermal_units": "thermal unit",
    "lines": "line",
}

_GRID_BUY_UID = 1000
_GRID_SELL_UID = 2000
_PV_UID = 3000


def _blocks(gilda: Mapping[str, Any]) -> tuple[list[float], list[float]]:
    """Block durations [h] and discount factors, from ``blocks`` or the
    ``block_durations`` shorthand (gilda ``SystemLP`` uses the latter only
    when ``blocks`` is empty)."""
    blocks = gilda.get("blocks") or []
    if blocks:
        durations = [float(b.get("duration", 1.0)) for b in blocks]
        discounts = [float(b.get("discount", 1.0)) for b in blocks]
        return durations, discounts
    durations = [float(d) for d in gilda.get("block_durations") or []]
    if not durations:
        raise GildaUnsupported("gilda case has no blocks")
    return durations, [1.0] * len(durations)


def _check_elements(gilda: Mapping[str, Any]) -> None:
    found = [
        f"'{key}' ({label})"
        for key, label in UNSUPPORTED_ELEMENTS.items()
        if gilda.get(key)
    ]
    if found:
        raise GildaUnsupported(
            f"gilda element(s) {', '.join(found)} not supported by "
            "gilda2gtopt (planned in issue #1050)"
        )


def _drop_or_raise(message: str, drop: bool, warnings: list[str]) -> None:
    """Record a dropped cost term, or raise when dropping is not allowed."""
    if not drop:
        raise GildaUnsupported(
            f"{message}; pass --drop-unsupported-costs "
            "(drop_unsupported_costs=True) to convert without it"
        )
    warnings.append(f"{message}; dropped, the objective excludes it")


def _scale(values: Sequence[float], factors: Sequence[float]) -> list[float]:
    return [v * f for v, f in zip(values, factors, strict=True)]


def _demand(
    d: Mapping[str, Any], bus: str, discounts: Sequence[float]
) -> dict[str, Any]:
    nblocks = len(discounts)
    load = _sched(d.get("load_sched"), nblocks, 0.0)
    cfail = _sched(d.get("cfail_sched"), nblocks, -1.0)
    item: dict[str, Any] = {
        "uid": int(d["uid"]),
        "name": str(d["name"]),
        "bus": bus,
        "lmax": [load],
    }
    priced = [c > 0 for c in cfail]
    if not any(priced):
        item["forced"] = True
        return item
    item["fcost"] = [
        [c * f if p else 0.0 for c, f, p in zip(cfail, discounts, priced, strict=True)]
    ]
    if not all(priced):
        # gilda: a block with cfail <= 0 serves the whole load.
        item["lmin"] = [[0.0 if p else x for x, p in zip(load, priced, strict=True)]]
    return item


def _grid(
    g: Mapping[str, Any],
    bus: str,
    discounts: Sequence[float],
    drop: bool,
    warnings: list[str],
) -> tuple[dict[str, Any], dict[str, Any] | None]:
    nblocks = len(discounts)
    uid = int(g["uid"])
    cap = float(g.get("capacity", 0.0))
    buy = _sched(g.get("energy_buy_price_sched"), nblocks, 0.0)
    sell = _scale(_sched(g.get("energy_sell_price_sched"), nblocks, 0.0), discounts)
    withdrawn = _sched(g.get("withdrawn_profile_sched"), nblocks, 1.0)
    injection = _sched(g.get("injection_profile_sched"), nblocks, 1.0)
    emisf = _sched(g.get("emission_factor_sched"), nblocks, 0.0)
    emisc = float(g.get("emission_cost", 0.0))
    tariff = float(g.get("power_tariff", 0.0))
    pfact = _sched(g.get("power_factor_sched"), nblocks, 0.0)
    if tariff > 0 and any(p > 0 for p in pfact):
        _drop_or_raise(
            f"grid '{g['name']}': power_tariff {tariff:g} (peak-withdrawal "
            "demand charge) has no gtopt recipe yet (issue #1050)",
            drop,
            warnings,
        )
    buy_cost = _scale(
        [b + emisc * f for b, f in zip(buy, emisf, strict=True)], discounts
    )
    gen = {
        "uid": _GRID_BUY_UID + uid,
        "name": f"{g['name']}_grid_buy",
        "bus": bus,
        "pmin": 0,
        "pmax": [[cap * w for w in withdrawn]],
        "gcost": [buy_cost],
        "capacity": cap,
    }
    if not any(s > 0 for s in sell):
        return gen, None
    # gilda adds the injection column only where the sell price is positive.
    sink = {
        "uid": _GRID_SELL_UID + uid,
        "name": f"{g['name']}_grid_sell",
        "bus": bus,
        "lmax": [
            [cap * i if s > 0 else 0.0 for s, i in zip(sell, injection, strict=True)]
        ],
        "sink_price": [[max(s, 0.0) for s in sell]],
    }
    return gen, sink


def _flow(b: Mapping[str, Any], key: str, fallback: str, default: float) -> float:
    """gilda ``Battery.get_*``: a negative directional value falls back."""
    value = float(b.get(key, -1.0))
    return value if value >= 0 else float(b.get(fallback, default))


def _battery(
    b: Mapping[str, Any],
    bus: str,
    discounts: Sequence[float],
    drop: bool,
    warnings: list[str],
) -> dict[str, Any]:
    nblocks = len(discounts)
    cap = float(b.get("capacity", 0.0))
    efin_price = float(b.get("efin_price", 0.0))
    if efin_price != 0.0:
        _drop_or_raise(
            f"bess '{b['name']}': efin_price {efin_price:g} (terminal "
            "stored-energy value) has no gtopt equivalent (efin_cost only "
            "prices a shortfall below efin)",
            drop,
            warnings,
        )
    dcost = float(b.get("discharge_cost", 0.0))
    emax = _sched(b.get("emax_profile_sched"), nblocks, 1.0)
    emin = _sched(b.get("emin_profile_sched"), nblocks, 0.0)
    return {
        "uid": int(b["uid"]),
        "name": str(b["name"]),
        "bus": bus,
        "emax": [[cap * x for x in emax]],
        "emin": [[cap * x for x in emin]],
        "eini": float(b.get("eini", 0.0)),
        "efin": float(b.get("efin", 0.0)),
        "pmax_charge": _flow(b, "max_flow_in", "max_flow", 0.0),
        "pmax_discharge": _flow(b, "max_flow_out", "max_flow", 0.0),
        "input_efficiency": _flow(b, "efficiency_in", "efficiency", 1.0),
        "output_efficiency": _flow(b, "efficiency_out", "efficiency", 1.0),
        "discharge_cost": [[dcost * f for f in discounts]],
        "annual_standing_loss": 0.0,
        "capacity": cap,
        "use_state_variable": True,
        "daily_cycle": False,
    }


def convert_case(
    gilda: Mapping[str, Any], *, drop_unsupported_costs: bool = False
) -> tuple[dict[str, Any], list[str]]:
    """Convert a gilda case dict to a gtopt planning dict.

    Returns ``(planning, warnings)``.  Raises :class:`GildaUnsupported`
    for an element outside the minimal subset (TSSA, CESA, EV, SRTS,
    thermal unit, line) and for a cost term gtopt cannot express
    (``power_tariff``, ``efin_price``); with *drop_unsupported_costs*
    those cost terms are dropped with a warning instead.  See the
    package README for the mapping table.
    """
    warnings: list[str] = []
    durations, discounts = _blocks(gilda)
    nblocks = len(durations)
    _check_elements(gilda)

    buses = {int(b["uid"]): str(b["name"]) for b in gilda.get("buses", [])}
    if not buses:
        raise GildaUnsupported("gilda case has no buses")

    def bus_name(uid: Any) -> str:
        key = int(uid)
        if key not in buses:
            raise GildaUnsupported(f"unknown bus uid {key}")
        return buses[key]

    demand_array = [
        _demand(d, bus_name(d["bus_uid"]), discounts) for d in gilda.get("demands", [])
    ]
    generator_array: list[dict[str, Any]] = []
    for g in gilda.get("grids", []):
        gen, sink = _grid(
            g, bus_name(g["bus_uid"]), discounts, drop_unsupported_costs, warnings
        )
        generator_array.append(gen)
        if sink is not None:
            demand_array.append(sink)

    generator_profile_array: list[dict[str, Any]] = []
    for s in gilda.get("local_sources", []):
        uid = int(s["uid"])
        cap = float(s.get("capacity", 0.0))
        name = f"{s['name']}_pv"
        generator_array.append(
            {
                "uid": _PV_UID + uid,
                "name": name,
                "bus": bus_name(s["bus_uid"]),
                "pmin": 0,
                "pmax": cap,
                "gcost": 0,
                "capacity": cap,
            }
        )
        generator_profile_array.append(
            {
                "uid": uid,
                "name": f"{name}_profile",
                "generator": name,
                "profile": [[_sched(s.get("generation_profile_sched"), nblocks, 1.0)]],
            }
        )

    battery_array = [
        _battery(b, bus_name(b["bus_uid"]), discounts, drop_unsupported_costs, warnings)
        for b in gilda.get("besss", [])
    ]

    planning: dict[str, Any] = {
        "options": {
            "annual_discount_rate": 0.0,
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": False,
                "use_kirchhoff": True,
                "scale_objective": 1000,
                "demand_fail_cost": 1000,
            },
        },
        "simulation": {
            "block_array": [
                {"uid": i + 1, "duration": d} for i, d in enumerate(durations)
            ],
            "stage_array": [
                {"uid": 1, "first_block": 0, "count_block": nblocks, "active": 1}
            ],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {
            "name": str(gilda.get("name") or "gilda"),
            "bus_array": [
                {"uid": uid, "name": name} for uid, name in sorted(buses.items())
            ],
            "generator_array": generator_array,
            "demand_array": demand_array,
            "battery_array": battery_array,
            "generator_profile_array": generator_profile_array,
        },
    }
    return planning, warnings
