# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""PTDF-fitted corridor reactances (``--reactance-rule ptdf-fit``).

, docs/network-reduction-equivalent-accuracy.md. The
series-parallel equivalent ignores the impedances inside each cluster, so
the reduced network splits the flow among parallel paths (loops) unlike
the full one, by an amount that depends on the operating point.  This
rule keeps the reduced topology and fits the AC corridor reactances to
the full network's corridor flows at a REPRESENTATIVE set of operating
points: the stage / block dispatches of a gtopt solution of the full
case (``Line/flow_sol``).

The fit, per sample ``s`` (scenario, stage, block) with weight ``w_s``:

* targets ``F_s`` [MW]: the full solution's flows summed per reduced edge
  (AC corridor, or a protected line kept as is), signed by the edge's
  ``bus_a`` -> ``bus_b`` orientation; DC lines are left out;
* injections ``P_s = Kᵀ F_s`` [MW] per cluster (group KCL), so the reduced
  model sees exactly the flows' own balance, losses and DC links
  included;
* model ``f_s(x) = B K Z(x) P_s`` (lossless DC, ``_dc_model``);
* minimise over ``u = ln x`` of the corridors that lie on a loop
  (bridges carry ``P`` whatever their reactance, so they keep the
  series-parallel value):

      Σ_s w_s ‖f_s(x) − F_s‖² + Σ_c (λ · (u_c − u⁰_c) / ln 10)²

  ``λ`` [MW per decade, ``fit_regularization_mw``] pulls toward the
  series-parallel ``x⁰`` (it also fixes the reactances the samples do
  not see), ``|u_c − u⁰_c| <= fit_max_decades · ln 10`` and
  ``x_c >= X_FLOOR_PU`` (10x the reducer's DC-reactance threshold, so a
  fitted corridor is never re-read as DC).  The defaults (30 MW/decade,
  1 decade) come from the IEEE 39 -> 18 bench: wider
  bounds or a weaker pull buy < 0.2 MW of RMS in- and out-of-sample and
  let ill-determined corridors run to the bound.  Weights:
  ``duration`` (block hours, normalised to mean 1) or ``uniform``.
  Bounded trust-region least squares (SciPy ``trf``) with the analytic
  Jacobian ``∂f/∂u_k = −b_k Δθ_k (e_k − M_{:,k})``, ``M = B K Z Kᵀ``.

The result is a reactance per corridor (gtopt's own line model, nothing
new in the LP); the resistance keeps the series-parallel ``R/X``.  The
fit report (per corridor ``x⁰``, ``x``, and the weighted RMS / max flow
error before and after, MW) is returned for ``<case>.ptdf_fit.json``.
"""

from __future__ import annotations

import logging
import math
from collections.abc import Iterable
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import networkx as nx
import numpy as np
import pandas as pd
from scipy.optimize import least_squares

from gtopt_reduce_network._aggregate import AggregatedLine
from gtopt_reduce_network._dc_model import DcNetwork
from gtopt_reduce_network._topology import LineGraph

logger = logging.getLogger(__name__)

SAMPLE_KEYS = ("scenario", "stage", "block")
FIT_WEIGHTS = ("duration", "uniform")
_LN10 = math.log(10.0)
#: lowest fitted reactance [p.u. on MVA_BASE]
X_FLOOR_PU = 1e-3


# ---------------------------------------------------------------------------
# Reading a gtopt solution
# ---------------------------------------------------------------------------


def read_long_table(path: Path) -> pd.DataFrame:
    """A long (scenario, stage, block, uid, value) gtopt table as rows
    (scenario, stage, block) x uid columns (missing: 0)."""
    df = pd.read_parquet(path)
    keys = [k for k in SAMPLE_KEYS if k in df.columns]
    if "uid" not in df.columns or "value" not in df.columns or not keys:
        raise ValueError(f"{path}: not a long (stage, block, uid, value) table")
    out = df.pivot_table(
        index=keys, columns="uid", values="value", aggfunc="sum"
    ).fillna(0.0)
    out.columns = [int(c) for c in out.columns]
    return out


def read_line_flows(output_dir: str | Path) -> pd.DataFrame:
    """Line flows [MW] of a gtopt output directory: rows (scenario, stage,
    block), one column per line uid (absent rows: 0 MW).  Reads
    ``Line/flow_sol.parquet``, else ``flowp_sol − flown_sol``."""
    root = Path(output_dir) / "Line"
    flow = root / "flow_sol.parquet"
    if flow.exists():
        return read_long_table(flow)
    fp, fn = root / "flowp_sol.parquet", root / "flown_sol.parquet"
    if fp.exists():
        pos = read_long_table(fp)
        if fn.exists():
            pos = pos.sub(read_long_table(fn), fill_value=0.0)
        return pos
    raise FileNotFoundError(f"no Line/flow_sol.parquet (or flowp_sol) under {root}")


def block_durations(case_json: dict[str, Any]) -> dict[int, float]:
    """Block uid -> duration [h] from ``simulation.block_array`` (1 h when
    absent)."""
    out: dict[int, float] = {}
    for i, blk in enumerate(case_json.get("simulation", {}).get("block_array", [])):
        out[int(blk.get("uid", i + 1))] = float(blk.get("duration", 1.0))
    return out


def select_samples(flows: pd.DataFrame, blocks: Iterable[int] | None) -> pd.DataFrame:
    """Rows of ``flows`` whose block uid is in ``blocks`` (all if None)."""
    if blocks is None:
        return flows
    keep = set(int(b) for b in blocks)
    sel = flows[flows.index.get_level_values("block").isin(keep)]
    if sel.empty:
        raise ValueError(f"no flow samples for blocks {sorted(keep)}")
    return sel


def parse_block_list(text: str) -> list[int]:
    """``"1-12,15,20-22"`` -> block uids."""
    out: list[int] = []
    for part in text.split(","):
        part = part.strip()
        if not part:
            continue
        if "-" in part:
            lo, hi = part.split("-", 1)
            out.extend(range(int(lo), int(hi) + 1))
        else:
            out.append(int(part))
    if not out:
        raise ValueError(f"empty block list {text!r}")
    return out


# ---------------------------------------------------------------------------
# The fit problem
# ---------------------------------------------------------------------------


@dataclass(slots=True)
class ReducedEdges:
    """The reduced AC network the fit sees."""

    nodes: list[int]  # cluster bus uids
    uids: list[int]  # reduced line uid per edge
    a: np.ndarray
    b: np.ndarray
    x0: np.ndarray  # p.u. on MVA_BASE
    fitted: np.ndarray  # bool: corridor on a loop, not protected

    def network(self, x: np.ndarray) -> DcNetwork:
        """The DC model with reactances ``x``."""
        return DcNetwork.from_reactance(len(self.nodes), self.a, self.b, x)


@dataclass(slots=True)
class FitResult:
    """The fitted reactances and the error before / after [MW]."""

    x: np.ndarray
    rms_before_mw: float
    rms_after_mw: float
    max_before_mw: float
    max_after_mw: float
    n_samples: int
    n_fitted: int
    status: str
    per_edge: list[dict[str, Any]] = field(default_factory=list)


def _bridges(n: int, a: np.ndarray, b: np.ndarray) -> np.ndarray:
    g = nx.MultiGraph()
    g.add_nodes_from(range(n))
    for k, (u, v) in enumerate(zip(a.tolist(), b.tolist())):
        g.add_edge(u, v, key=k)
    # parallel edges are never bridges; nx.bridges ignores multi-edges, so
    # check multiplicity explicitly
    mult: dict[tuple[int, int], int] = {}
    for u, v in zip(a.tolist(), b.tolist()):
        key = (min(u, v), max(u, v))
        mult[key] = mult.get(key, 0) + 1
    simple = nx.Graph(g)
    br = {(min(u, v), max(u, v)) for u, v in nx.bridges(simple)}
    return np.array(
        [
            (min(u, v), max(u, v)) in br and mult[(min(u, v), max(u, v))] == 1
            for u, v in zip(a.tolist(), b.tolist())
        ],
        dtype=bool,
    )


def build_reduced_edges(
    agg_lines: list[AggregatedLine],
    graph: LineGraph,
    cluster_of_bus: dict[int, int],
    protected_line_uids: set[int],
) -> ReducedEdges:
    """The AC corridors plus the protected AC lines (fixed x)."""
    nodes = sorted(set(cluster_of_bus.values()))
    ix = {u: i for i, u in enumerate(nodes)}
    uids: list[int] = []
    a: list[int] = []
    b: list[int] = []
    x0: list[float] = []
    fit: list[bool] = []
    for ln in agg_lines:
        if ln.is_dc or ln.reactance is None:
            continue
        uids.append(ln.uid)
        a.append(ix[ln.bus_a_uid])
        b.append(ix[ln.bus_b_uid])
        x0.append(float(ln.reactance))
        fit.append(True)
    dc = graph.line_is_dc
    for i, uid in enumerate(graph.line_uids):
        if uid not in protected_line_uids or (dc is not None and dc[i]):
            continue
        ca = cluster_of_bus[graph.bus_uids[int(graph.line_a[i])]]
        cb = cluster_of_bus[graph.bus_uids[int(graph.line_b[i])]]
        if ca == cb:
            continue
        uids.append(int(uid))
        a.append(ix[ca])
        b.append(ix[cb])
        x0.append(float(graph.line_x[i]))
        fit.append(False)
    aa = np.array(a, dtype=np.int64)
    bb = np.array(b, dtype=np.int64)
    fitted = np.array(fit, dtype=bool) & ~_bridges(len(nodes), aa, bb)
    return ReducedEdges(nodes, uids, aa, bb, np.array(x0), fitted)


def corridor_targets(
    edges: ReducedEdges,
    graph: LineGraph,
    cluster_of_bus: dict[int, int],
    protected_line_uids: set[int],
    flows: pd.DataFrame,
) -> np.ndarray:
    """Samples x edges: the full flows summed per reduced edge [MW]."""
    ix = {u: i for i, u in enumerate(edges.nodes)}
    pair_edge: dict[tuple[int, int], int] = {}
    uid_edge = {u: e for e, u in enumerate(edges.uids)}
    for e, (u, v) in enumerate(zip(edges.a.tolist(), edges.b.tolist())):
        if edges.uids[e] not in protected_line_uids:
            pair_edge[(min(u, v), max(u, v))] = e
    out = np.zeros((len(flows), len(edges.uids)))
    dc = graph.line_is_dc
    cols = set(flows.columns)
    for i, uid in enumerate(graph.line_uids):
        if dc is not None and dc[i]:
            continue
        ca = ix[cluster_of_bus[graph.bus_uids[int(graph.line_a[i])]]]
        cb = ix[cluster_of_bus[graph.bus_uids[int(graph.line_b[i])]]]
        if ca == cb:
            continue
        k: int | None = (
            uid_edge[uid]
            if uid in protected_line_uids
            else pair_edge.get((min(ca, cb), max(ca, cb)))
        )
        if k is None:
            raise ValueError(
                f"line {uid}: no reduced AC edge between clusters "
                f"{edges.nodes[ca]} and {edges.nodes[cb]}"
            )
        if uid not in cols:
            continue  # gtopt omits all-zero rows: 0 MW
        sign = 1.0 if ca == int(edges.a[k]) else -1.0
        out[:, k] += sign * flows[uid].to_numpy()
    return out


def sample_weights(
    flows: pd.DataFrame, durations: dict[int, float], mode: str
) -> np.ndarray:
    """Per-sample weights, mean 1."""
    if mode not in FIT_WEIGHTS:
        raise ValueError(f"fit weight must be one of {FIT_WEIGHTS}, got {mode!r}")
    if mode == "uniform":
        return np.ones(len(flows))
    blocks = flows.index.get_level_values("block")
    w = np.array([durations.get(int(b), 1.0) for b in blocks], dtype=float)
    return w / w.mean()


def fit_reactances(
    edges: ReducedEdges,
    targets: np.ndarray,
    weights: np.ndarray,
    *,
    regularization_mw: float = 30.0,
    max_decades: float = 1.0,
) -> FitResult:
    """Fit ``ln x`` of the ``edges.fitted`` corridors (module docstring)."""
    if regularization_mw < 0.0 or max_decades <= 0.0:
        raise ValueError("fit_regularization_mw >= 0 and fit_max_decades > 0")
    k_inc = DcNetwork.from_reactance(
        len(edges.nodes), edges.a, edges.b, edges.x0
    ).incidence()
    p = targets @ k_inc  # samples x nodes (Kᵀ F per sample)
    sw = np.sqrt(weights)[:, None]
    idx = np.flatnonzero(edges.fitted)
    u0 = np.log(edges.x0)

    def x_of(u: np.ndarray) -> np.ndarray:
        x = edges.x0.copy()
        x[idx] = np.exp(u)
        return x

    def residual(u: np.ndarray) -> np.ndarray:
        f = edges.network(x_of(u)).flows(p)
        reg = regularization_mw * (u - u0[idx]) / _LN10
        return np.concatenate([(sw * (f - targets)).ravel(), reg])

    def jacobian(u: np.ndarray) -> np.ndarray:
        net = edges.network(x_of(u))
        theta = p @ net.angle_operator().T  # samples x nodes
        dth = theta @ k_inc.T  # samples x edges (Δθ)
        im = np.eye(len(edges.uids)) - net.loop_matrix()
        # ∂f_e/∂u_k = −b_k Δθ_k (I − M)_{e,k}
        j = -(sw[:, :, None] * im[None, :, idx]) * (
            net.b_mw[idx][None, None, :] * dth[:, None, idx]
        )
        reg = np.eye(len(idx)) * regularization_mw / _LN10
        return np.vstack([j.reshape(-1, len(idx)), reg])

    before = edges.network(edges.x0).flows(p) - targets
    if len(idx) == 0:
        x_fit = edges.x0.copy()
        status = "nothing to fit (no corridor on a loop)"
    else:
        span = max_decades * _LN10
        lo = np.maximum(u0[idx] - span, math.log(X_FLOOR_PU))
        hi = np.maximum(u0[idx] + span, math.log(2.0 * X_FLOOR_PU))
        sol = least_squares(
            residual,
            np.clip(u0[idx], lo, hi),
            jac=jacobian,
            bounds=(lo, hi),
            method="trf",
        )
        x_fit = x_of(sol.x)
        status = str(sol.message)
    after = edges.network(x_fit).flows(p) - targets

    def wrms(e: np.ndarray) -> float:
        return float(np.sqrt(np.sum(weights[:, None] * e * e) / e.size))

    res = FitResult(
        x=x_fit,
        rms_before_mw=wrms(before),
        rms_after_mw=wrms(after),
        max_before_mw=float(np.max(np.abs(before))) if before.size else 0.0,
        max_after_mw=float(np.max(np.abs(after))) if after.size else 0.0,
        n_samples=len(targets),
        n_fitted=len(idx),
        status=status,
    )
    for k, uid in enumerate(edges.uids):
        res.per_edge.append(
            {
                "uid": uid,
                "bus_a": edges.nodes[int(edges.a[k])],
                "bus_b": edges.nodes[int(edges.b[k])],
                "fitted": bool(edges.fitted[k]),
                "x0_pu": float(edges.x0[k]),
                "x_pu": float(x_fit[k]),
                "max_error_before_mw": float(np.max(np.abs(before[:, k]))),
                "max_error_after_mw": float(np.max(np.abs(after[:, k]))),
            }
        )
    return res


@dataclass(slots=True)
class PtdfFitConfig:
    """Inputs of ``--reactance-rule ptdf-fit``."""

    flows_dir: str
    blocks: tuple[int, ...] = ()
    regularization_mw: float = 30.0
    max_decades: float = 1.0
    weight: str = "duration"
    case_json: dict[str, Any] = field(default_factory=dict)


def apply_ptdf_fit(
    agg_lines: list[AggregatedLine],
    graph: LineGraph,
    cluster_of_bus: dict[int, int],
    protected_line_uids: set[int],
    cfg: PtdfFitConfig,
) -> dict[str, Any]:
    """Fit and write the reactances into ``agg_lines`` (R keeps its R/X);
    returns the fit report (JSON-ready)."""
    flows = select_samples(read_line_flows(cfg.flows_dir), cfg.blocks or None)
    edges = build_reduced_edges(agg_lines, graph, cluster_of_bus, protected_line_uids)
    targets = corridor_targets(edges, graph, cluster_of_bus, protected_line_uids, flows)
    weights = sample_weights(flows, block_durations(cfg.case_json), cfg.weight)
    res = fit_reactances(
        edges,
        targets,
        weights,
        regularization_mw=cfg.regularization_mw,
        max_decades=cfg.max_decades,
    )
    by_uid = {ln.uid: ln for ln in agg_lines}
    for k, uid in enumerate(edges.uids):
        ln = by_uid.get(uid)
        if ln is None or not edges.fitted[k] or ln.reactance is None:
            continue
        scale = float(res.x[k]) / float(ln.reactance)
        ln.reactance = float(res.x[k])
        ln.resistance = float(ln.resistance) * scale
    logger.info(
        "ptdf-fit: %d samples, %d corridors fitted; corridor flow error "
        "RMS %.3f -> %.3f MW, max %.3f -> %.3f MW (%s)",
        res.n_samples,
        res.n_fitted,
        res.rms_before_mw,
        res.rms_after_mw,
        res.max_before_mw,
        res.max_after_mw,
        res.status,
    )
    return {
        "rule": "ptdf-fit",
        "flows_dir": str(cfg.flows_dir),
        "blocks": list(cfg.blocks),
        "weight": cfg.weight,
        "regularization_mw_per_decade": cfg.regularization_mw,
        "max_decades": cfg.max_decades,
        "n_samples": res.n_samples,
        "n_fitted": res.n_fitted,
        "status": res.status,
        "rms_error_before_mw": res.rms_before_mw,
        "rms_error_after_mw": res.rms_after_mw,
        "max_error_before_mw": res.max_before_mw,
        "max_error_after_mw": res.max_after_mw,
        "corridor_array": res.per_edge,
    }
