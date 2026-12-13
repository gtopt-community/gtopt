# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Recover the eliminated leaves from a solved leaf-reduced case.

Reads the reduced run's ``Generator/generation_sol``, ``Demand/load_sol``,
``Generator/qgen_sol`` and ``Bus/vsq_sol`` (any output layout, through
``gtopt_shared.output_reader``) and the mapping file written by the
``leaf-eliminate`` command, then rebuilds per block:

* the branch flows ``P_ab``, ``Q_ab`` of every eliminated branch: the net
  withdrawal of the subtree it fed, with the true losses of its
  descendants, and for a lossy branch feeding its leaf the sending-end
  flow ``f`` with ``f - loss(f)`` = that withdrawal (gtopt's flow column);
* the leaf squared voltages ``w_l = w_j - kr P_l - kx Q_l``, top-down from
  the surviving junctions;
* the loss certificate: the branch loss booked by the reduced case
  (``booked_expected``: the forced loss demand; ``drop``: 0) against the
  loss the line's own model gives at the recovered branch flow, with the true
  losses of the descendants replacing their booked ones (bottom-up).

The certificate reports the largest per-block error [MW] and the
duration-weighted total error [MWh], also as a percentage of the true
eliminated-branch losses.
"""

from __future__ import annotations

import json
import math
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd

from gtopt_shared.dataframe import write_parquet
from gtopt_shared.output_reader import open_results

from gtopt_reduce_network._leaf_losses import LossModel

_KEYS = ("scene", "phase", "scenario", "stage", "block")


@dataclass(slots=True)
class LeafRecovery:
    """Recovered leaf voltages / branch flows and the loss certificate."""

    buses: pd.DataFrame  # keys + uid, vsq, vmag
    lines: pd.DataFrame  # keys + uid, p_mw, q_mvar, loss_booked_mw, loss_true_mw
    certificate: dict[str, Any]


def save_mapping(mapping: dict[str, Any], path: str | Path) -> None:
    """Write the leaf mapping file (JSON)."""
    p = Path(path)
    p.parent.mkdir(parents=True, exist_ok=True)
    with p.open("w", encoding="utf-8") as f:
        json.dump(mapping, f, indent=1)


def load_mapping(path: str | Path) -> dict[str, Any]:
    """Read a leaf mapping file."""
    with Path(path).open(encoding="utf-8") as f:
        data = json.load(f)
    if not isinstance(data, dict) or data.get("format") != "gtopt_leaf_elimination/1":
        raise ValueError(f"{path}: not a gtopt leaf-elimination mapping")
    return data


def _wide(out: Any, stem: str) -> pd.DataFrame | None:
    df = out.read_pandas(stem)
    if df is None or df.empty:
        return None
    keys = [k for k in _KEYS if k in df.columns and df[k].notna().all()]
    return df.pivot_table(index=keys, columns="uid", values="value", aggfunc="sum")


def recover_leaves(mapping: dict[str, Any], out_dir: str | Path) -> LeafRecovery:
    """Rebuild the eliminated leaves of the solved reduced run in @p out_dir."""
    out = open_results(out_dir)
    gen = _wide(out, "Generator/generation_sol")
    load = _wide(out, "Demand/load_sol")
    qgen = _wide(out, "Generator/qgen_sol")
    vsq = _wide(out, "Bus/vsq_sol")
    frames = [f for f in (gen, load, qgen, vsq) if f is not None]
    if not frames:
        raise ValueError(f"{out_dir}: no generation / load / vsq results")
    index = frames[0].index
    for f in frames[1:]:
        index = index.union(f.index)

    def col(frame: pd.DataFrame | None, uid: int) -> np.ndarray:
        if frame is None or uid not in frame.columns:
            return np.zeros(len(index))
        return frame[uid].reindex(index).fillna(0.0).to_numpy(dtype=float)

    leaves = mapping["leaves"]
    loss_branch = {
        int(leaf["loss"]["demand_uid"]): int(leaf["line_uid"])
        for leaf in leaves
        if leaf["loss"].get("demand_uid") is not None
    }
    p_lp: dict[int, np.ndarray] = {}
    q_lp: dict[int, np.ndarray] = {}
    p_true: dict[int, np.ndarray] = {}
    loss_true: dict[int, np.ndarray] = {}
    loss_booked: dict[int, np.ndarray] = {}
    for leaf in leaves:  # bottom-up: descendants first
        line = int(leaf["line_uid"])
        p = np.zeros(len(index))
        q = np.zeros(len(index))
        correction = np.zeros(len(index))
        for el in leaf["moved"]:
            uid = int(el["uid"])
            if el["kind"] == "demand":
                x = col(load, uid)
                p += x
                q += float(el["q_ratio"]) * x
                if el["is_loss"]:
                    child = loss_branch[uid]
                    correction += loss_true[child] - x
            else:
                x = col(gen, uid)
                p -= x
                q -= (
                    col(qgen, uid)
                    if el["q_mode"] == "qgen"
                    else float(el["q_ratio"]) * x
                )
        q_lp[line] = q
        p_true[line] = p + correction
        model_d = leaf["loss"].get("model")
        model = LossModel.from_dict(model_d) if model_d else None
        if model is not None:
            # the branch flow is the sending-end flow (loss included when
            # the junction feeds the leaf), as in the full model
            p_lp[line] = np.array([model.flow_to_leaf(x) for x in p_true[line]])
            loss_true[line] = np.array([model.branch_loss(x) for x in p_true[line]])
        else:
            p_lp[line] = p_true[line]
            loss_true[line] = np.full(len(index), math.nan)
        dem = leaf["loss"].get("demand_uid")
        loss_booked[line] = (
            col(load, int(dem)) if dem is not None else np.zeros(len(index))
        )

    w: dict[int, np.ndarray] = {}
    for leaf in reversed(leaves):  # top-down: junctions first
        j = int(leaf["junction_uid"])
        wj = w[j] if j in w else col(vsq, j)
        line = int(leaf["line_uid"])
        w[int(leaf["bus_uid"])] = (
            wj - float(leaf["kr"]) * p_lp[line] - float(leaf["kx"]) * q_lp[line]
        )

    keys = index.to_frame(index=False)
    bus_rows = []
    for uid, wv in w.items():
        frame = keys.copy()
        frame["uid"] = uid
        frame["vsq"] = wv
        frame["vmag"] = np.sqrt(np.maximum(wv, 0.0))
        bus_rows.append(frame)
    line_rows = []
    for leaf in leaves:
        line = int(leaf["line_uid"])
        sgn = -1.0 if leaf["leaf_is_a"] else 1.0  # P_ab = sgn * P_leaf
        frame = keys.copy()
        frame["uid"] = line
        frame["p_mw"] = sgn * p_lp[line]
        frame["q_mvar"] = sgn * q_lp[line]
        frame["loss_booked_mw"] = loss_booked[line]
        frame["loss_true_mw"] = loss_true[line]
        line_rows.append(frame)
    buses = pd.concat(bus_rows, ignore_index=True) if bus_rows else pd.DataFrame()
    lines = pd.concat(line_rows, ignore_index=True) if line_rows else pd.DataFrame()
    cert = _certificate(mapping, lines)
    return LeafRecovery(buses=buses, lines=lines, certificate=cert)


def _certificate(mapping: dict[str, Any], lines: pd.DataFrame) -> dict[str, Any]:
    cert: dict[str, Any] = {
        "loss_policy": mapping["loss_policy"],
        "model_change": bool(mapping.get("model_change", False)),
        "branches": int(lines["uid"].nunique()) if not lines.empty else 0,
    }
    if lines.empty:
        cert.update(
            max_abs_error_mw=0.0,
            total_abs_error_mwh=0.0,
            total_true_loss_mwh=0.0,
            total_booked_loss_mwh=0.0,
            error_pct_of_losses=0.0,
        )
        return cert
    durations = {int(k): float(v) for k, v in mapping.get("block_duration", {}).items()}
    dur = (
        lines["block"].map(durations).fillna(1.0).to_numpy(dtype=float)
        if "block" in lines.columns
        else np.ones(len(lines))
    )
    true = lines["loss_true_mw"].to_numpy(dtype=float)
    booked = lines["loss_booked_mw"].to_numpy(dtype=float)
    known = np.isfinite(true)
    err = np.abs(booked - true)[known]
    total_true = float(np.sum(true[known] * dur[known]))
    total_err = float(np.sum(err * dur[known]))
    cert.update(
        max_abs_error_mw=float(err.max()) if err.size else 0.0,
        total_abs_error_mwh=total_err,
        total_true_loss_mwh=total_true,
        total_booked_loss_mwh=float(np.sum(booked * dur)),
        error_pct_of_losses=100.0 * total_err / total_true if total_true > 0 else 0.0,
        unmodelled_branches=int(lines.loc[~known, "uid"].nunique()),
    )
    return cert


def save_recovery(rec: LeafRecovery, out_dir: str | Path) -> dict[str, Path]:
    """Write ``leaf_bus.parquet``, ``leaf_line.parquet`` and
    ``leaf_certificate.json`` under @p out_dir."""
    d = Path(out_dir)
    d.mkdir(parents=True, exist_ok=True)
    paths = {
        "buses": d / "leaf_bus.parquet",
        "lines": d / "leaf_line.parquet",
        "certificate": d / "leaf_certificate.json",
    }
    write_parquet(rec.buses, paths["buses"])
    write_parquet(rec.lines, paths["lines"])
    with paths["certificate"].open("w", encoding="utf-8") as f:
        json.dump(rec.certificate, f, indent=1)
    return paths
