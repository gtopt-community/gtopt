# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Price-taker gtopt case from exogenous hourly price scenarios.

``gtopt_private_eval`` reads marginal prices from a solved gtopt case.  A
merchant project that does not move the price (a 1 MW wind or solar
plant, a small battery) is evaluated against **external** price
scenarios — a forecaster's, an SDDP study's (e.g. IEEE DataPort
hpne-gs66, Brazil NE 2025, 200 SDDP (PSR) simulated price scenarios
coupled with wind and solar generation) — by solving a price-taker case
whose bus price **is** the given price:

* per bus, a fixed load ``L`` (the projects' capacity + 1 MW) and a
  ``market`` generator of capacity ``2 L`` priced at the scenario
  price; the projects at the bus inject their profile, the market unit
  supplies the rest and stays marginal (strictly inside its bounds), so
  ``Bus/balance_dual`` equals the given price in every (scenario, block);
* each project is a ``Generator`` with a ``GeneratorProfile`` (p.u. of its
  capacity, one profile per scenario) and a spillover cost (``scost``)
  above the most negative price, so it is never curtailed (must-take).

Inputs are wide hourly CSVs (one row per hour, one column per scenario;
the hpne-gs66 layout ``month;day;hour;<label>;_1;…;_200``), plain files
or ``archive.zip::member``.

Time reduction (``--reduce``):

* ``none`` — every hour is a block (exact; large: 8760 × scenarios);
* ``month_hour`` (default) — one block per (month, hour of day) with
  duration = the number of hours averaged (the days of the month).  With
  ``--pricing capture`` (default) every project gets its own bus whose
  price is the generation-weighted price of the cell,
  ``Σ p·g / Σ g``, so energy **and** revenue of each project are exact;
  ``--pricing spot`` uses one bus at the mean price (the covariance of
  price and output inside a cell is lost; the summary prints the
  revenue error).
"""

from __future__ import annotations

import argparse
import io
import json
import sys
import zipfile
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd

#: Hours of each month of a non-leap year.
MONTH_HOURS = (744, 672, 744, 720, 744, 720, 744, 744, 720, 744, 720, 744)
#: Spillover cost of the projects above the most negative price
#: [currency/MWh]: keeps them at full output (must-take) at zero or
#: slightly negative prices; it never sets the bus price.
SPILL_COST = 0.01


@dataclass(frozen=True)
class Series:
    """Hourly values ``(hours, scenarios)`` with the month of each hour."""

    values: np.ndarray
    month: np.ndarray
    scenarios: list[str]


def _open(spec: str) -> io.TextIOBase:
    """Open ``path`` or ``archive.zip::member`` as text (never extracted)."""
    if "::" in spec:
        archive, member = spec.split("::", 1)
        with zipfile.ZipFile(archive) as zf:
            data = zf.read(member)
        return io.StringIO(data.decode("utf-8-sig"))
    return open(spec, encoding="utf-8-sig")  # noqa: SIM115 (closed by caller)


def read_wide(spec: str, sep: str = ";", index_cols: int = 4) -> Series:
    """Read a wide hourly CSV: ``index_cols`` leading columns, then scenarios.

    The month comes from a ``month`` column when there is one, else from
    the row position in a non-leap year.
    """
    with _open(spec) as fh:
        df = pd.read_csv(fh, sep=sep)
    if df.shape[1] <= index_cols:
        raise ValueError(
            f"{spec}: no scenario columns after {index_cols} index columns"
        )
    scen = [str(c) for c in df.columns[index_cols:]]
    values = (
        df.iloc[:, index_cols:].apply(pd.to_numeric, errors="raise").to_numpy(float)
    )
    cols = {str(c).strip().lower(): c for c in df.columns[:index_cols]}
    if "month" in cols:
        month = df[cols["month"]].to_numpy(int)
    else:
        if len(df) != sum(MONTH_HOURS):
            raise ValueError(f"{spec}: {len(df)} rows and no 'month' column")
        month = np.repeat(np.arange(1, 13), MONTH_HOURS)
    if np.isnan(values).any():
        raise ValueError(f"{spec}: missing values")
    return Series(values, month, scen)


@dataclass(frozen=True)
class Reduced:
    """Blocks of the case: durations [h] and per-(scenario, block) values."""

    duration: np.ndarray  # (blocks,)
    price: dict[str, np.ndarray]  # bus -> (scenarios, blocks)
    profile: dict[str, np.ndarray]  # project -> (scenarios, blocks)
    bus_of: dict[str, str]  # project -> bus


def reduce_series(
    price: Series,
    profiles: dict[str, Series],
    reduce: str = "month_hour",
    pricing: str = "capture",
    scenarios: int | None = None,
) -> Reduced:
    """Aggregate the hourly series into the blocks of the case."""
    n_h = price.values.shape[0]
    for name, s in profiles.items():
        if s.values.shape != price.values.shape:
            raise ValueError(
                f"profile {name}: shape {s.values.shape} != price {price.values.shape}"
            )
    ns = (
        price.values.shape[1]
        if scenarios is None
        else min(scenarios, price.values.shape[1])
    )
    p = price.values[:, :ns].T  # (S, H)
    g = {k: v.values[:, :ns].T for k, v in profiles.items()}

    if reduce == "none":
        dur = np.ones(n_h)
        bus_of = dict.fromkeys(profiles, "spot")
        return Reduced(dur, {"spot": p}, g, bus_of)
    if reduce != "month_hour":
        raise ValueError(f"unknown reduce mode {reduce!r}")

    hour_of_day = np.arange(n_h) % 24
    cells = [(m, h) for m in range(1, 13) for h in range(24)]
    masks = [(price.month == m) & (hour_of_day == h) for m, h in cells]
    dur = np.array([mk.sum() for mk in masks], float)
    if (dur == 0).any():
        raise ValueError("month_hour: a (month, hour) cell has no hours")

    def mean(a: np.ndarray) -> np.ndarray:
        return np.stack([a[:, mk].mean(axis=1) for mk in masks], axis=1)

    prof = {k: mean(v) for k, v in g.items()}
    if pricing == "spot":
        return Reduced(dur, {"spot": mean(p)}, prof, dict.fromkeys(profiles, "spot"))
    if pricing != "capture":
        raise ValueError(f"unknown pricing mode {pricing!r}")
    prices: dict[str, np.ndarray] = {}
    for k, gk in g.items():
        num = np.stack([(p[:, mk] * gk[:, mk]).sum(axis=1) for mk in masks], axis=1)
        den = np.stack([gk[:, mk].sum(axis=1) for mk in masks], axis=1)
        flat = mean(p)
        prices[k] = np.where(den > 0.0, num / np.where(den > 0.0, den, 1.0), flat)
    return Reduced(dur, prices, prof, {k: k for k in profiles})


def revenue_check(
    price: Series, profiles: dict[str, Series], red: Reduced
) -> dict[str, dict[str, float]]:
    """Mean yearly revenue and energy per project: hourly vs the case."""
    ns = next(iter(red.price.values())).shape[0]
    out: dict[str, dict[str, float]] = {}
    for k, s in profiles.items():
        exact_rev = float((price.values[:, :ns] * s.values[:, :ns]).sum() / ns)
        exact_mwh = float(s.values[:, :ns].sum() / ns)
        bus = red.bus_of[k]
        red_rev = float((red.price[bus] * red.profile[k] * red.duration).sum() / ns)
        red_mwh = float((red.profile[k] * red.duration).sum() / ns)
        out[k] = {
            "revenue_exact": exact_rev,
            "revenue_case": red_rev,
            "revenue_error_pct": 100.0 * (red_rev - exact_rev) / exact_rev
            if exact_rev
            else 0.0,
            "energy_mwh": exact_mwh,
            "energy_case_mwh": red_mwh,
            "capture_price": exact_rev / exact_mwh if exact_mwh else 0.0,
        }
    return out


def build_case(
    red: Reduced,
    capacity: dict[str, float],
    finance: dict[str, dict[str, float]] | None = None,
    name: str = "price_taker",
) -> dict[str, Any]:
    """gtopt planning JSON of the price-taker case."""
    finance = finance or {}
    ns, nb = next(iter(red.price.values())).shape
    buses = sorted(set(red.bus_of.values()))
    peak = max(float(np.max(v)) for v in red.price.values())
    # must-take: spilling must cost more than the most negative price saves
    floor = min(float(np.min(v)) for v in red.price.values())
    scost = SPILL_COST + max(0.0, -floor)
    bus_array, gens, profs, dems = [], [], [], []
    for i, b in enumerate(buses, start=1):
        load = sum(capacity[k] for k, bb in red.bus_of.items() if bb == b) + 1.0
        bus_array.append({"uid": i, "name": b})
        dems.append(
            {
                "uid": i,
                "name": f"load_{b}",
                "bus": b,
                "lmax": load,
                "capacity": load,
                "fcost": max(10.0 * peak, 1000.0),
            }
        )
        gens.append(
            {
                "uid": i,
                "name": f"market_{b}",
                "bus": b,
                "type": "market",
                # above the load, so the unit is never at a bound (a unit at
                # its capacity would hand the price to the load's fail cost)
                "capacity": 2.0 * load,
                "gcost": [
                    [[round(float(x), 6) for x in red.price[b][s]]] for s in range(ns)
                ],
            }
        )
    for j, (k, b) in enumerate(sorted(red.bus_of.items()), start=len(buses) + 1):
        gen: dict[str, Any] = {
            "uid": j,
            "name": k,
            "bus": b,
            "gcost": 0.0,
            "capacity": capacity[k],
        }
        gen.update(finance.get(k, {}))
        gens.append(gen)
        profs.append(
            {
                "uid": j,
                "name": f"{k}_profile",
                "generator": k,
                "scost": scost,
                "profile": [
                    [[round(float(x), 6) for x in red.profile[k][s]]] for s in range(ns)
                ],
            }
        )
    return {
        "options": {
            "annual_discount_rate": 0.0,
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": len(buses) == 1,
                "use_kirchhoff": False,
                "scale_objective": 1000,
                "demand_fail_cost": max(10.0 * peak, 1000.0),
            },
        },
        "simulation": {
            "block_array": [
                {"uid": b + 1, "duration": float(red.duration[b])} for b in range(nb)
            ],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": nb}],
            "scenario_array": [
                {"uid": s + 1, "probability_factor": 1.0 / ns} for s in range(ns)
            ],
        },
        "system": {
            "name": name,
            "bus_array": bus_array,
            "demand_array": dems,
            "generator_array": gens,
            "generator_profile_array": profs,
        },
    }


# ── CLI: gtopt_private_eval price-taker ──────────────────────────────


def _kv(items: list[str], what: str) -> dict[str, str]:
    out = {}
    for item in items:
        if "=" not in item:
            raise ValueError(f"{what} {item!r}: expected NAME=VALUE")
        k, v = item.split("=", 1)
        out[k.strip()] = v.strip()
    return out


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        prog="gtopt_private_eval price-taker",
        description=(
            "Write a price-taker gtopt case whose bus price is an exogenous "
            "hourly price (one column per scenario), with projects that "
            "inject hourly profiles; solve it with gtopt and evaluate it "
            "with gtopt_private_eval --existing."
        ),
    )
    p.add_argument(
        "--price", required=True, help="wide hourly price CSV (path or zip::member)"
    )
    p.add_argument(
        "--profile",
        action="append",
        default=[],
        required=True,
        help="NAME=CSV hourly output per MW installed (repeatable)",
    )
    p.add_argument(
        "--capacity", action="append", default=[], help="NAME=MW (default 1)"
    )
    p.add_argument("--sep", default=";", help="CSV separator (default ';')")
    p.add_argument(
        "--index-cols", type=int, default=4, help="leading non-scenario columns"
    )
    p.add_argument("--scenarios", type=int, help="keep the first N scenarios")
    p.add_argument("--reduce", choices=("month_hour", "none"), default="month_hour")
    p.add_argument("--pricing", choices=("capture", "spot"), default="capture")
    p.add_argument(
        "--price-scale",
        type=float,
        default=1.0,
        help="multiply prices (e.g. an FX rate to the capex currency)",
    )
    p.add_argument(
        "--finance",
        action="append",
        default=[],
        help="NAME.FIELD=VALUE on a project (overnight_capcost, economic_life, wacc, ...)",
    )
    p.add_argument("-o", "--output", type=Path, required=True, help="planning JSON")
    p.add_argument("--name", default="price_taker")
    p.add_argument(
        "--json", action="store_true", help="print the revenue check as JSON"
    )
    return p


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    try:
        price = read_wide(args.price, args.sep, args.index_cols)
        if args.price_scale != 1.0:
            price = Series(
                price.values * args.price_scale, price.month, price.scenarios
            )
        profiles = {
            k: read_wide(v, args.sep, args.index_cols)
            for k, v in _kv(args.profile, "--profile").items()
        }
        capacity = {k: 1.0 for k in profiles}
        capacity.update(
            {k: float(v) for k, v in _kv(args.capacity, "--capacity").items()}
        )
        finance: dict[str, dict[str, float]] = {}
        for key, val in _kv(args.finance, "--finance").items():
            proj, _, field = key.partition(".")
            if proj not in profiles or not field:
                raise ValueError(
                    f"--finance {key}: expected PROJECT.FIELD with a known project"
                )
            finance.setdefault(proj, {})[field] = float(val)
        red = reduce_series(price, profiles, args.reduce, args.pricing, args.scenarios)
        case = build_case(red, capacity, finance, args.name)
        check = revenue_check(price, profiles, red)
    except (OSError, ValueError, KeyError, zipfile.BadZipFile) as exc:
        print(f"price-taker: error: {exc}", file=sys.stderr)
        return 2
    args.output.write_text(json.dumps(case) + "\n", encoding="utf-8")
    if args.json:
        print(json.dumps(check, indent=2))
    else:
        for k, c in check.items():
            print(
                f"{k}: {c['energy_mwh']:.1f} MWh/yr per scenario, capture price "
                f"{c['capture_price']:.2f}, case revenue error "
                f"{c['revenue_error_pct']:+.3f} %"
            )
        print(f"wrote {args.output}")
    return 0
