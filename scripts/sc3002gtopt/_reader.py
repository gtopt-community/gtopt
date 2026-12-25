# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Read the 300-bus energy + reserve pricing workbook (``10.21227/fcqy-6y53``).

Sheets read: ``gen_dispatch``, ``dem_dispatch``, ``flow_dispatch``,
``precos`` and ``summary``.  ``flow_dispatch`` lists 822 directed branch
rows (two parallel circuits for each of the 411 physical IEEE-300
branches; rows 413..823 leave the ``line`` index blank).
"""

from __future__ import annotations

import math
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

Row = list[Any]


class DatasetError(ValueError):
    """A malformed or incomplete 300-bus pricing workbook."""


@dataclass(frozen=True)
class GenOffer:
    """One generator row of ``gen_dispatch``."""

    gen_id: int
    bus: int
    pmax: float
    rup_max: float
    rdn_max: float
    energy_cost: float
    up_cost: float
    dn_cost: float
    g0: float
    rup0: float
    rdn0: float


@dataclass(frozen=True)
class LoadOffer:
    """One bus row of ``dem_dispatch``."""

    bus: int
    dmax: float
    rup_max: float
    rdn_max: float
    utility: float
    up_cost: float
    dn_cost: float
    d0: float
    rup0: float
    rdn0: float


@dataclass(frozen=True)
class Arc:
    """One directed branch row of ``flow_dispatch``."""

    arc_id: int
    bus_from: int
    bus_to: int
    rate_a: float
    f0: float


@dataclass(frozen=True)
class BusPrice:
    """One row of ``precos``."""

    bus: int
    p_energy: float
    p_gen_up: float
    p_gen_dn: float
    p_security: float


@dataclass
class Sc300Data:
    """All tables read from the workbook."""

    name: str
    gens: list[GenOffer] = field(default_factory=list)
    demands: list[LoadOffer] = field(default_factory=list)
    arcs: list[Arc] = field(default_factory=list)
    prices: list[BusPrice] = field(default_factory=list)
    summary: dict[str, dict[str, float]] = field(default_factory=dict)
    n_contingencies: int = 0

    @property
    def buses(self) -> list[int]:
        out = {g.bus for g in self.gens} | {d.bus for d in self.demands}
        out |= {a.bus_from for a in self.arcs} | {a.bus_to for a in self.arcs}
        return sorted(out)


def _num(val: Any, ctx: str) -> float:
    if val is None or isinstance(val, bool):
        raise DatasetError(f"missing or non-numeric value at {ctx}")
    try:
        out = float(val)
    except (TypeError, ValueError) as exc:
        raise DatasetError(f"non-numeric value {val!r} at {ctx}") from exc
    if not math.isfinite(out):
        raise DatasetError(f"non-finite value {val!r} at {ctx}")
    return out


def _bus(val: Any, ctx: str) -> int:
    return int(round(_num(val, ctx)))


def _rows(ws: Any) -> tuple[list[str], list[Row]]:
    it = ws.iter_rows(values_only=True)
    hdr = next((list(r) for r in it if any(v is not None for v in r)), None)
    if hdr is None:
        raise DatasetError(f"empty sheet {ws.title!r}")
    names = [str(v).strip() if v is not None else "" for v in hdr]
    data = [list(r) for r in it if any(v is not None for v in r)]
    return names, data


def _col(hdr: list[str], name: str, sheet: str) -> int:
    if name not in hdr:
        raise DatasetError(f"sheet {sheet!r} missing column {name!r}")
    return hdr.index(name)


def read_workbook(path: Path | str) -> Sc300Data:
    """Read ``300_case_results.xlsx`` into :class:`Sc300Data`."""
    import openpyxl  # noqa: PLC0415  (heavy optional dependency)

    p = Path(path)
    if not p.is_file():
        raise DatasetError(f"workbook not found: {p}")
    wb = openpyxl.load_workbook(p, read_only=True, data_only=True)
    try:
        needed = {"gen_dispatch", "dem_dispatch", "flow_dispatch", "precos", "summary"}
        missing = needed - set(wb.sheetnames)
        if missing:
            raise DatasetError(f"{p.name}: missing sheets {sorted(missing)}")
        sheets = {name: _rows(wb[name]) for name in needed}
    finally:
        wb.close()

    data = Sc300Data(name=p.stem)
    hdr, rows = sheets["gen_dispatch"]
    c = {
        k: _col(hdr, k, "gen_dispatch")
        for k in (
            "bus",
            "Pmax",
            "Rupmax",
            "Rdnmax",
            "c_g",
            "q_g_up",
            "q_g_dn",
            "g",
            "r_gup",
            "r_gdn",
        )
    }
    for i, r in enumerate(rows, 1):
        data.gens.append(
            GenOffer(
                gen_id=i,
                bus=_bus(r[c["bus"]], f"gen[{i}].bus"),
                pmax=_num(r[c["Pmax"]], f"gen[{i}].Pmax"),
                rup_max=_num(r[c["Rupmax"]], f"gen[{i}].Rupmax"),
                rdn_max=_num(r[c["Rdnmax"]], f"gen[{i}].Rdnmax"),
                energy_cost=_num(r[c["c_g"]], f"gen[{i}].c_g"),
                up_cost=_num(r[c["q_g_up"]], f"gen[{i}].q_g_up"),
                dn_cost=_num(r[c["q_g_dn"]], f"gen[{i}].q_g_dn"),
                g0=_num(r[c["g"]], f"gen[{i}].g"),
                rup0=_num(r[c["r_gup"]], f"gen[{i}].r_gup"),
                rdn0=_num(r[c["r_gdn"]], f"gen[{i}].r_gdn"),
            )
        )
    data.n_contingencies = max(0, len(hdr) - c["r_gdn"] - 1)

    hdr, rows = sheets["dem_dispatch"]
    c = {
        k: _col(hdr, k, "dem_dispatch")
        for k in (
            "bus",
            "D_max",
            "Rdupmax",
            "Rddnmax",
            "w",
            "q_dup",
            "q_ddn",
            "d",
            "r_dup",
            "rd_dn",
        )
    }
    for i, r in enumerate(rows, 1):
        data.demands.append(
            LoadOffer(
                bus=_bus(r[c["bus"]], f"dem[{i}].bus"),
                dmax=_num(r[c["D_max"]], f"dem[{i}].D_max"),
                rup_max=_num(r[c["Rdupmax"]], f"dem[{i}].Rdupmax"),
                rdn_max=_num(r[c["Rddnmax"]], f"dem[{i}].Rddnmax"),
                utility=_num(r[c["w"]], f"dem[{i}].w"),
                up_cost=_num(r[c["q_dup"]], f"dem[{i}].q_dup"),
                dn_cost=_num(r[c["q_ddn"]], f"dem[{i}].q_ddn"),
                d0=_num(r[c["d"]], f"dem[{i}].d"),
                rup0=_num(r[c["r_dup"]], f"dem[{i}].r_dup"),
                rdn0=_num(r[c["rd_dn"]], f"dem[{i}].rd_dn"),
            )
        )

    hdr, rows = sheets["flow_dispatch"]
    c = {k: _col(hdr, k, "flow_dispatch") for k in ("fbus", "tbus", "rateA", "f")}
    for i, r in enumerate(rows, 1):
        data.arcs.append(
            Arc(
                arc_id=i,
                bus_from=_bus(r[c["fbus"]], f"arc[{i}].fbus"),
                bus_to=_bus(r[c["tbus"]], f"arc[{i}].tbus"),
                rate_a=_num(r[c["rateA"]], f"arc[{i}].rateA"),
                f0=_num(r[c["f"]], f"arc[{i}].f"),
            )
        )

    hdr, rows = sheets["precos"]
    c = {k: _col(hdr, k, "precos") for k in ("barra", "p_e", "p_rgup", "p_rgdn", "p_s")}
    for i, r in enumerate(rows, 1):
        data.prices.append(
            BusPrice(
                bus=_bus(r[c["barra"]], f"precos[{i}].barra"),
                p_energy=_num(r[c["p_e"]], f"precos[{i}].p_e"),
                p_gen_up=_num(r[c["p_rgup"]], f"precos[{i}].p_rgup"),
                p_gen_dn=_num(r[c["p_rgdn"]], f"precos[{i}].p_rgdn"),
                p_security=_num(r[c["p_s"]], f"precos[{i}].p_s"),
            )
        )

    hdr, rows = sheets["summary"]
    for r in rows:
        label = next(
            (
                v
                for v in r
                if isinstance(v, str) and v.strip() in ("Arroyo", "Proposed")
            ),
            None,
        )
        if label is not None:
            data.summary[str(label)] = {
                hdr[j]: _num(r[j], f"summary.{label}.{hdr[j]}")
                for j in range(len(hdr))
                if hdr[j] and j < len(r) and isinstance(r[j], int | float)
            }
    if not data.gens or not data.demands or not data.arcs:
        raise DatasetError(f"{p.name}: empty dispatch tables")
    return data
