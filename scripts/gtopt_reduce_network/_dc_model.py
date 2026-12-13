# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Lossless DC network model shared by the PTDF fit and the loop shifts.

gtopt's KVL row of a line is ``f = B · (θ_a − θ_b − φ)`` with
``B = V² / (τ · X)`` [MW/rad] (``τ`` the tap ratio, ``φ`` the phase shift);
the reducer keeps reactances per-unit on ``MVA_BASE`` (``x = X·S/V²``), so
``B = MVA_BASE / (τ · x)``.  An edge list ``(a, b, x)`` over node indices
``0..n-1`` and per-sample node injections ``p`` [MW] give the edge flows
[MW]; every connected component is grounded at its first node, and the
injections of a component must sum to zero (they do when they come from
flows by KCL).
"""

from __future__ import annotations

from dataclasses import dataclass

import numpy as np
from scipy.sparse.csgraph import connected_components
from scipy.sparse import coo_matrix

from gtopt_reduce_network._topology import MVA_BASE


@dataclass(slots=True)
class DcNetwork:
    """Edges ``a[k] -> b[k]`` with susceptance ``b_mw[k]`` [MW/rad]."""

    n_nodes: int
    a: np.ndarray  # int, shape (m,)
    b: np.ndarray  # int, shape (m,)
    b_mw: np.ndarray  # float, shape (m,)

    @classmethod
    def from_reactance(
        cls,
        n_nodes: int,
        a: np.ndarray,
        b: np.ndarray,
        x_pu: np.ndarray,
        tap: np.ndarray | None = None,
    ) -> DcNetwork:
        """Edges from per-unit reactances (``MVA_BASE``) and tap ratios."""
        t = np.ones(len(x_pu)) if tap is None else np.asarray(tap, dtype=float)
        return cls(
            n_nodes=n_nodes,
            a=np.asarray(a, dtype=np.int64),
            b=np.asarray(b, dtype=np.int64),
            b_mw=MVA_BASE / (np.asarray(x_pu, dtype=float) * t),
        )

    def incidence(self) -> np.ndarray:
        """Edge x node incidence ``K`` (+1 at ``a``, −1 at ``b``)."""
        k = np.zeros((len(self.a), self.n_nodes))
        rows = np.arange(len(self.a))
        k[rows, self.a] = 1.0
        k[rows, self.b] = -1.0
        return k

    def _grounded(self) -> np.ndarray:
        """Boolean mask of the reference node of every component."""
        adj = coo_matrix(
            (np.ones(len(self.a)), (self.a, self.b)),
            shape=(self.n_nodes, self.n_nodes),
        )
        _, labels = connected_components(adj, directed=False)
        ref = np.zeros(self.n_nodes, dtype=bool)
        seen: set[int] = set()
        for i, lab in enumerate(labels):
            if int(lab) not in seen:
                seen.add(int(lab))
                ref[i] = True
        return ref

    def angle_operator(self) -> np.ndarray:
        """``Z`` (nodes x nodes): ``θ = Z · p`` with every reference angle
        0 [rad per MW]."""
        k = self.incidence()
        lap = k.T @ (self.b_mw[:, None] * k)
        free = ~self._grounded()
        z = np.zeros((self.n_nodes, self.n_nodes))
        if free.any():
            sub = lap[np.ix_(free, free)]
            z[np.ix_(free, free)] = np.linalg.inv(sub)
        return z

    def ptdf(self) -> np.ndarray:
        """Edge x node PTDF [MW/MW] (``f = PTDF · p`` without shifts)."""
        k = self.incidence()
        out: np.ndarray = (self.b_mw[:, None] * k) @ self.angle_operator()
        return out

    def flows(self, p: np.ndarray, shift_rad: np.ndarray | None = None) -> np.ndarray:
        """Edge flows [MW] for injections ``p`` (samples x nodes) and
        phase shifts ``shift_rad`` (edges, or samples x edges)."""
        out: np.ndarray = np.atleast_2d(p) @ self.ptdf().T
        if shift_rad is not None:
            out = out + np.atleast_2d(shift_rad) @ self.shift_response().T
        return out

    def shift_response(self) -> np.ndarray:
        """Edge x edge: flow change [MW] per rad of phase shift on each
        edge, no injections (``f = B (K θ − φ)``, ``Kᵀ f = 0``)."""
        k = self.incidence()
        bk = self.b_mw[:, None] * k
        # θ = Z Kᵀ B φ ; f = B K θ − B φ
        out: np.ndarray = bk @ self.angle_operator() @ (
            k.T * self.b_mw[None, :]
        ) - np.diag(self.b_mw)
        return out

    def loop_matrix(self) -> np.ndarray:
        """``M = B K Z Kᵀ`` (edges x edges); ``I − M`` maps a relative
        change of an edge's susceptance to the flows."""
        k = self.incidence()
        out: np.ndarray = (self.b_mw[:, None] * k) @ self.angle_operator() @ k.T
        return out
