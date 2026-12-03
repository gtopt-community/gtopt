# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""A fake gtopt for the decomposed-VAD unit tests (no binary needed).

It writes the output streams the readers consume, in gtopt's CSV layout,
from a closed-form "solution": a feeder imports its demand (capped by the
head cap, the rest at the outage price), the upstream buys the MV
withdrawal at the HV price and the Benders master keeps the incumbent
head profile with ``alpha`` = the highest cut.
"""

from __future__ import annotations

import re
from pathlib import Path
from typing import Any

from opendss2gtopt.vad_decomp import (
    HEAD_DEFICIT,
    HEAD_LINK,
    HEAD_SRC,
    SOURCE,
)
from opendss2gtopt.vad_decomp_run import Solved, block_weights, flat_profile

DEFICIT = 795.0


def _write(out: Path, cls: str, fld: str, rows: list[tuple[Any, ...]]) -> None:
    d = out / cls
    d.mkdir(parents=True, exist_ok=True)
    lines = ['"scenario","stage","block","uid","value"']
    lines += [",".join(str(v) for v in r) for r in rows]
    (d / f"{fld}_s0_p0.csv").write_text("\n".join(lines) + "\n", encoding="utf-8")


def _block_rows(
    planning: dict[str, Any], uid: int, vals: list[float]
) -> list[tuple[Any, ...]]:
    rows = []
    for st in planning["simulation"]["stage_array"]:
        f, n = int(st["first_block"]), int(st["count_block"])
        for b in range(f, f + n):
            rows.append((1, st["uid"], b + 1, uid, vals[b]))
    return rows


def _stage_rows(
    planning: dict[str, Any], uid: int, val: float
) -> list[tuple[Any, ...]]:
    return [(0, st["uid"], 0, uid, val) for st in planning["simulation"]["stage_array"]]


def _uid(arr: list[dict[str, Any]], name: str) -> int:
    return next(int(e["uid"]) for e in arr if e["name"] == name)


def _load(planning: dict[str, Any], nb: int, prefix: str = "") -> list[float]:
    tot = [0.0] * nb
    for d in planning["system"].get("demand_array", []):
        if (
            not str(d["name"]).startswith(prefix)
            or d.get("fcost") == 0.0
            or str(d["name"]).endswith("_up")
        ):
            continue
        for t, v in enumerate(flat_profile(d.get("lmax", 0.0), nb)):
            tot[t] += v
    return tot


class FakeGtopt:
    """Callable with the :data:`SolveFn` signature."""

    def __init__(self, root: Path, *, moves: int = 0) -> None:
        self.root = root
        self.moves = moves  # master iterations that drop P to the box edge
        self.calls: list[str] = []
        self.cases: dict[str, dict[str, Any]] = {}
        self.fill_room = False  # Lagrangian case: u at its box

    def __call__(self, planning: dict[str, Any], tag: str, mip: bool) -> Solved:
        self.calls.append(tag)
        self.cases[tag] = planning
        out = self.root / tag / "out"
        out.mkdir(parents=True, exist_ok=True)
        nb = len(planning["simulation"]["block_array"])
        w = block_weights(planning)
        system = planning["system"]
        names = {b["name"] for b in system["bus_array"]}
        if HEAD_SRC in names:
            obj = self._feeder(planning, out, nb, w)
        elif "decision_variable_array" in system:
            obj = self._master(planning, out, nb, w)
        else:
            obj = self._upstream(planning, out, nb, w)
        (out / "solution.csv").write_text(
            f"scene,phase,status,status_name,obj_value\n0,0,0,optimal,{obj!r}\n",
            encoding="utf-8",
        )
        return Solved(planning=planning, out=out, obj=obj, seconds=0.01)

    def _feeder(self, pl: dict[str, Any], out: Path, nb: int, w: list[float]) -> float:
        system = pl["system"]
        gens = system["generator_array"]
        src = next(g for g in gens if g["name"] == SOURCE)
        need = _load(pl, nb)
        capped = isinstance(src.get("pmax"), list)
        cap = flat_profile(src["pmax"], nb) if capped else [1e9] * nb
        gcost = flat_profile(src.get("gcost", 0.0), nb)
        p = [min(a, c) for a, c in zip(need, cap)]
        short = [a - x for a, x in zip(need, p)]
        lam = [
            (DEFICIT if s > 1e-9 else 0.0) if capped else c
            for s, c in zip(short, gcost)
        ]
        obj = 100.0 + sum(c * x * wt for c, x, wt in zip(gcost, p, w))
        obj += sum(DEFICIT * s * wt for s, wt in zip(short, w))
        src_bus = _uid(system["bus_array"], HEAD_SRC)
        link = _uid(system["line_array"], HEAD_LINK)
        _write(out, "Generator", "generation_sol", _block_rows(pl, int(src["uid"]), p))
        _write(
            out,
            "Generator",
            "qgen_sol",
            _block_rows(pl, int(src["uid"]), [0.5 * x for x in p]),
        )
        _write(out, "Bus", "balance_dual", _block_rows(pl, src_bus, lam))
        _write(out, "Bus", "qbalance_dual", _block_rows(pl, src_bus, [0.0] * nb))
        _write(out, "Line", "vdrop_dual", _block_rows(pl, link, [1.0] * nb))
        _write(out, "Line", "loss_sol", _block_rows(pl, link, [0.01] * nb))
        exp = [e for e in system["line_array"] if "expcap" in e]
        if exp:
            e = exp[0]
            _write(
                out,
                "Line",
                "capainst_sol",
                _stage_rows(pl, int(e["uid"]), float(e.get("capacity", 0)) + 1.0),
            )
        assert all(g["name"] != HEAD_DEFICIT or g["gcost"] > 0 for g in gens)
        return obj

    def _upstream(
        self, pl: dict[str, Any], out: Path, nb: int, w: list[float]
    ) -> float:
        system = pl["system"]
        price = float(system["generator_array"][0].get("gcost", 0.0))
        load = _load(pl, nb)
        rows: list[tuple[Any, ...]] = []
        for b in system["bus_array"]:
            rows += _block_rows(pl, int(b["uid"]), [price] * nb)
        _write(out, "Bus", "balance_dual", rows)
        exp = [ln for ln in system["line_array"] if "expcap" in ln]
        cap_rows: list[tuple[Any, ...]] = []
        for ln in exp:
            cap_rows += _stage_rows(
                pl, int(ln["uid"]), float(ln.get("capacity", 0)) + 4.0
            )
        _write(out, "Line", "capainst_sol", cap_rows)
        ref = exp[0] if exp else system["line_array"][0]
        _write(out, "Line", "loss_sol", _block_rows(pl, int(ref["uid"]), [0.1] * nb))
        obj = 10.0 + sum(price * x * wt for x, wt in zip(load, w))
        if any(str(d["name"]).endswith("_up") for d in system["demand_array"]) and (
            "decision_variable_array" not in system
        ):  # Lagrangian upstream half: g = p, u = 0, so nothing is bought
            obj = 10.0
            lrows: list[tuple[Any, ...]] = []
            for d in system["demand_array"]:
                if str(d["name"]).endswith("_up"):
                    room = flat_profile(d["lmax"], nb)
                    lam = flat_profile(d["fcost"], nb)
                    fill = room if self.fill_room else [0.0] * nb
                    lrows += _block_rows(pl, int(d["uid"]), fill)
                    obj += sum(a * b * c for a, b, c in zip(room, lam, w))
            for g in system["generator_array"]:
                if str(g["name"]).endswith("_dn"):
                    # g = p, priced at lam: obj += lam.p (P_up = 0 + u)
                    p = flat_profile(g["pmax"], nb)
                    lam = flat_profile(g["gcost"], nb)
                    obj += sum(a * b * c for a, b, c in zip(p, lam, w))
            _write(out, "Demand", "load_sol", lrows)
        return obj

    def _master(self, pl: dict[str, Any], out: Path, nb: int, w: list[float]) -> float:
        system = pl["system"]
        price = float(system["generator_array"][0]["gcost"])
        obj = self._upstream(pl, out, nb, w)
        move = self.moves > 0 and any(
            isinstance(d.get("lmax"), list)
            and d["name"].endswith("_up")
            and max(flat_profile(d["lmax"], nb)) > 0.0
            for d in system["demand_array"]
        )
        if move:
            self.moves -= 1
        dn_rows: list[tuple[Any, ...]] = []
        up_rows: list[tuple[Any, ...]] = []
        dv_rows: list[tuple[Any, ...]] = []
        for dv in system["decision_variable_array"]:
            name = str(dv["name"])
            if not name.startswith("alpha_"):
                continue
            tag = name[len("alpha_") :]
            dn = next(g for g in system["generator_array"] if g["name"] == f"{tag}_dn")
            g = flat_profile(dn["pmax"], nb) if move else [0.0] * nb
            obj -= sum(price * x * wt for x, wt in zip(g, w))
            dn_rows += _block_rows(pl, int(dn["uid"]), g)
            up = next(d for d in system["demand_array"] if d["name"] == f"{tag}_up")
            up_rows += _block_rows(pl, int(up["uid"]), [0.0] * nb)
            best = 0.0
            for uc in system.get("user_constraint_array", []):
                if uc["name"].startswith(f"cut_{tag}_"):
                    m = re.search(r">= ([-0-9.]+)", uc["expression"])
                    assert m is not None
                    best = max(best, float(m.group(1)))
            dv_rows.append((1, 1, 1, int(dv["uid"]), best))
            obj += best
        _write(out, "Generator", "generation_sol", dn_rows)
        _write(out, "Demand", "load_sol", up_rows)
        _write(out, "DecisionVariable", "value_sol", dv_rows)
        return obj
