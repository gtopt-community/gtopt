#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tables of the reduction-equivalent bench.
Reads ``run_bench.py``'s OUT_DIR and writes ``OUT_DIR/tables/``:

* ``equivalent_error.csv`` -- (C) lossless DC corridor error [MW] of the
  reduced network against the full one at the SAME injections (the full
  solution's flows; reduced injections by group KCL), per option
  ``current`` (series-parallel), ``fit`` (ptdf-fit on the train blocks),
  ``shifts`` (series-parallel + per-block loop shifts) and ``fit+shifts``,
  on the TRAIN blocks 1-12 (in-sample) and the TEST blocks 13-24
  (out-of-sample).  A test block uses the shifts of the train block with
  the nearest total load (a shift is calibrated where a dispatch is
  known; the iterated hook recalibrates instead, see ``dispatch.csv``).
* ``dispatch.csv`` -- (D) the gtopt LP on each reduced case against the
  full case over the 24 h: LMP error per full bus [USD/MWh] (the reduced
  bus price against each member bus's), unit dispatch differences [MW],
  dispatch cost [USD], the reduced dispatch projected on the full
  network (lossless DC): corridor flow error against the reduced LP's
  flows [MW] and full-line overloads [MW].
* ``congestion.csv`` -- binding hours per corridor (full lines mapped to
  their corridor, or ``intra:<group>``) for the full case and each
  reduced run.

    python3 analyze.py OUT_DIR [--iterations K]
"""

from __future__ import annotations

import argparse
import csv
import json
import math
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd
from gtopt_reduce_network._busmap import load_busmap
from gtopt_reduce_network._io import Case, load_case
from gtopt_reduce_network._loop_shifts import (
    full_dc_network,
    full_injections,
    reduced_edges_of_case,
)
from gtopt_reduce_network._ptdf_fit import (
    corridor_targets,
    read_line_flows,
    read_long_table,
)

TRAIN = set(range(1, 13))
TOL_MW = 1e-3


class Bench:  # pylint: disable=too-few-public-methods,too-many-instance-attributes
    """The full case, its DC model and the partition."""

    def __init__(self, out: Path) -> None:
        self.out = out
        self.full = load_case(out / "ieee39_day.json")
        self.fnet, self.fgraph = full_dc_network(self.full)
        self.busmap = {
            r.original_bus_uid: r.cluster_bus_uid
            for r in load_busmap(out / "red" / "sp" / "reduced.busmap.csv")
        }
        self.cluster = {b: self.busmap.get(b, b) for b in self.fgraph.bus_uids}
        self.full_out = out / "runs" / "full" / "output"
        self.flows = read_line_flows(self.full_out)
        self.blocks = self.flows.index.get_level_values("block").to_numpy()
        lines = self.full.array("line_array")
        self.tmax = {
            int(ln["uid"]): (
                float(ln.get("tmax_ab", math.inf)),
                float(ln.get("tmax_ba", math.inf)),
            )
            for ln in lines
        }

    def edges(self, name: str) -> tuple[Any, set[int], Case]:
        """Reduced edges of ``red/<name>/reduced.json``."""
        red = load_case(self.out / "red" / name / "reduced.json")
        e, prot = reduced_edges_of_case(red, set(self.fgraph.line_uids))
        return e, prot, red

    def targets(self, edges: Any, prot: set[int], flows: pd.DataFrame) -> np.ndarray:
        """Full flows summed per reduced edge [MW]."""
        return corridor_targets(edges, self.fgraph, self.cluster, prot, flows)


def _stats(err: np.ndarray, uids: list[int]) -> dict[str, Any]:
    if err.size == 0:
        return {"max_error_mw": 0.0, "worst_corridor": "", "rms_error_mw": 0.0}
    k = int(np.argmax(np.max(np.abs(err), axis=0)))
    return {
        "max_error_mw": round(float(np.max(np.abs(err))), 3),
        "worst_corridor": uids[k],
        "rms_error_mw": round(float(np.sqrt(np.mean(err * err))), 3),
    }


def equivalent_error(b: Bench) -> list[dict[str, Any]]:
    """(C), see the module docstring."""
    load = (
        read_long_table(b.full_out / "Demand" / "load_sol.parquet")
        .sum(axis=1)
        .to_numpy()
    )
    train = np.array([int(x) in TRAIN for x in b.blocks])
    rows: list[dict[str, Any]] = []
    for eq, label in (("sp", "current"), ("fit", "fit")):
        edges, prot, _ = b.edges(eq)
        tgt = b.targets(edges, prot, b.flows)
        net = edges.network(edges.x0)
        model = (tgt @ net.incidence()) @ net.ptdf().T
        base = model - tgt
        h = net.shift_response()
        phi = np.array([np.linalg.lstsq(h, -e, rcond=None)[0] for e in base])
        tr = np.flatnonzero(train)
        nearest = np.array([tr[int(np.argmin(np.abs(load[tr] - lo)))] for lo in load])
        shifted = base + phi[nearest] @ h.T
        for opt, err in (
            (label, base),
            (f"{label}+shifts" if eq == "fit" else "shifts", shifted),
        ):
            for split, mask in (
                ("in-sample (blocks 1-12)", train),
                ("out-of-sample (blocks 13-24)", ~train),
            ):
                rows.append(
                    {"option": opt, "set": split, **_stats(err[mask], edges.uids)}
                )
    order = ["current", "fit", "shifts", "fit+shifts"]
    rows.sort(key=lambda r: (order.index(r["option"]), r["set"]))
    return rows


def _prices(out: Path) -> pd.DataFrame:
    return read_long_table(out / "Bus" / "balance_dual.parquet")


def _binding(flows: pd.DataFrame, tmax: dict[int, tuple[float, float]]) -> pd.DataFrame:
    """Samples x line: True where the flow is at its limit."""
    out = pd.DataFrame(False, index=flows.index, columns=flows.columns)
    for uid in flows.columns:
        ab, ba = tmax.get(int(uid), (math.inf, math.inf))
        f = flows[uid]
        out[uid] = (f >= ab - TOL_MW) | (f <= -ba + TOL_MW)
    return out


def _corridor_label(b: Bench, uid: int, edges: Any) -> str:
    i = b.fgraph.line_uids.index(uid)
    ca = b.cluster[b.fgraph.bus_uids[int(b.fgraph.line_a[i])]]
    cb = b.cluster[b.fgraph.bus_uids[int(b.fgraph.line_b[i])]]
    if ca == cb:
        return f"intra:{ca}"
    for k, eu in enumerate(edges.uids):
        na, nb = edges.nodes[int(edges.a[k])], edges.nodes[int(edges.b[k])]
        if {na, nb} == {ca, cb}:
            return f"{eu} ({min(na, nb)}-{max(na, nb)})"
    return f"?({ca}-{cb})"


def dispatch_tables(
    b: Bench, runs: dict[str, tuple[str, str]]
) -> tuple[list[dict], list[dict]]:
    """(D): per run the LMP / dispatch / projection errors and the
    congestion table."""
    lam_f = _prices(b.full_out)
    gen_f = read_long_table(b.full_out / "Generator" / "generation_sol.parquet")
    cost = {int(g["uid"]): float(g["gcost"]) for g in b.full.array("generator_array")}
    edges_sp, _, _ = b.edges("sp")
    cong: dict[str, dict[str, int]] = {}
    full_bind = _binding(b.flows, b.tmax)
    for uid in full_bind.columns:
        n = int(full_bind[uid].sum())
        if n:
            lab = _corridor_label(b, int(uid), edges_sp)
            cong.setdefault(lab, {})["full"] = cong.get(lab, {}).get("full", 0) + n
    cost_full = float(sum((gen_f[u] * cost[u]).sum() for u in gen_f.columns))
    rows: list[dict[str, Any]] = [
        {
            "run": "full",
            "dispatch_cost_usd": round(cost_full, 1),
            "full_price_spread_max_usd_mwh": round(
                float((lam_f.max(axis=1) - lam_f.min(axis=1)).max()), 3
            ),
        }
    ]
    for label, (eq, run) in runs.items():
        out = b.out / "runs" / run / "output"
        red = load_case(b.out / "red" / eq / "reduced.json")
        lam_r = _prices(out).reindex(lam_f.index)
        err = np.array(
            [
                lam_r[b.cluster[int(fb)]].to_numpy() - lam_f[fb].to_numpy()
                for fb in lam_f.columns
            ]
        )
        gen_r = (
            read_long_table(out / "Generator" / "generation_sol.parquet")
            .reindex(gen_f.index)
            .fillna(0.0)
        )
        dgen = gen_r.reindex(columns=gen_f.columns, fill_value=0.0) - gen_f
        cost_r = float(sum((gen_r[u] * cost[u]).sum() for u in gen_r.columns))
        # projection of the reduced dispatch on the full network
        inj = full_injections(b.full, out)
        p = np.zeros((len(inj), b.fnet.n_nodes))
        for bus, s in inj.items():
            p[:, b.fgraph.bus_index[int(bus)]] = s.to_numpy()
        ac = [u for u, d in zip(b.fgraph.line_uids, b.fgraph.line_is_dc) if not d]
        pf = pd.DataFrame(p @ b.fnet.ptdf().T, index=inj.index, columns=ac)
        edges, prot = reduced_edges_of_case(red, set(b.fgraph.line_uids))
        tgt = b.targets(edges, prot, pf)
        fr = read_line_flows(out).reindex(
            index=inj.index, columns=edges.uids, fill_value=0.0
        )
        proj_err = fr.to_numpy() - tgt
        over = 0.0
        n_over = 0
        for uid in pf.columns:
            ab, ba = b.tmax.get(int(uid), (math.inf, math.inf))
            o = np.maximum(pf[uid].to_numpy() - ab, -ba - pf[uid].to_numpy())
            over = max(over, float(o.max()))
            n_over += int((o > TOL_MW).sum())
        rows.append(
            {
                "run": label,
                "lmp_mean_abs_error_usd_mwh": round(float(np.nanmean(np.abs(err))), 3),
                "lmp_max_abs_error_usd_mwh": round(float(np.nanmax(np.abs(err))), 3),
                "dispatch_max_abs_diff_mw": round(
                    float(dgen.abs().to_numpy().max()), 3
                ),
                "dispatch_mean_redispatch_mw": round(
                    float(dgen.abs().sum(axis=1).mean() / 2), 3
                ),
                "dispatch_cost_usd": round(cost_r, 1),
                "projection_max_corridor_error_mw": round(
                    float(np.max(np.abs(proj_err))), 3
                ),
                "projection_rms_corridor_error_mw": round(
                    float(np.sqrt(np.mean(proj_err**2))), 3
                ),
                "projected_max_overload_mw": round(over, 3),
                "projected_overloaded_line_hours": n_over,
            }
        )
        rb = _binding(
            read_line_flows(out),
            {
                int(ln["uid"]): (
                    float(ln.get("tmax_ab", math.inf)),
                    float(ln.get("tmax_ba", math.inf)),
                )
                for ln in red.array("line_array")
            },
        )
        for uid in rb.columns:
            n = int(rb[uid].sum())
            if n:
                k = edges.uids.index(int(uid)) if int(uid) in edges.uids else None
                lab = (
                    f"{uid} ({min(edges.nodes[int(edges.a[k])], edges.nodes[int(edges.b[k])])}-"
                    f"{max(edges.nodes[int(edges.a[k])], edges.nodes[int(edges.b[k])])})"
                    if k is not None
                    else str(uid)
                )
                cong.setdefault(lab, {})[label] = n
    cols = ["full", *runs]
    crow = [
        {"corridor": k, **{c: v.get(c, 0) for c in cols}}
        for k, v in sorted(cong.items())
    ]
    return rows, crow


def _write(path: Path, rows: list[dict[str, Any]]) -> None:
    keys: list[str] = []
    for r in rows:
        keys += [k for k in r if k not in keys]
    with path.open("w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=keys)
        w.writeheader()
        w.writerows(rows)


def main(argv: list[str] | None = None) -> int:
    """Write the three tables (module docstring)."""
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("out", type=Path)
    ap.add_argument("--iterations", type=int, default=3)
    args = ap.parse_args(argv)
    b = Bench(args.out.resolve())
    tables = args.out / "tables"
    tables.mkdir(exist_ok=True)
    k = args.iterations
    runs = {
        "current": ("sp", "sp/it0"),
        "fit": ("fit", "fit/it0"),
        **{f"shifts it{i}": ("sp_shift", f"sp_shift/it{i}") for i in range(1, k + 1)},
        **{
            f"fit+shifts it{i}": ("fit_shift", f"fit_shift/it{i}")
            for i in range(1, k + 1)
        },
    }
    c_rows = equivalent_error(b)
    d_rows, cong = dispatch_tables(b, runs)
    _write(tables / "equivalent_error.csv", c_rows)
    _write(tables / "dispatch.csv", d_rows)
    _write(tables / "congestion.csv", cong)
    print(
        json.dumps(
            {"equivalent_error": c_rows, "dispatch": d_rows, "congestion": cong},
            indent=1,
        )
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
