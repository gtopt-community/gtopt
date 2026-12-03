# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Optional network check: DC power flow on the actual injections.

The truth of the simulator is a single-area balance; the network check
evaluates the branch flows the actual dispatch would produce, with
line trips changing the topology.  ``check = dc``: B-theta flows via the
PTDF of the in-service lines (first bus = slack).  A trip that islands
the network is reported (``islanded``) and the flows of that step are
skipped.  An AC check is an extension point (:class:`NetworkCheck`):
anything with ``flows(injections) -> FlowResult`` plugs in.
"""

from __future__ import annotations

import math
from dataclasses import dataclass, field
from typing import Protocol

import numpy as np

from gtopt_opsim.config import LineSpec, NetworkSpec


@dataclass(slots=True)
class FlowResult:
    """Branch flows of one evaluation."""

    flows: dict[str, float] = field(default_factory=dict)  # MW, a -> b
    islanded: bool = False

    def overloads(self, lines: list[LineSpec]) -> dict[str, float]:
        """MW above rating per in-service line (only the positive ones)."""
        out = {}
        for ln in lines:
            if ln.name in self.flows:
                over = abs(self.flows[ln.name]) - ln.rating
                if over > 1e-9:
                    out[ln.name] = over
        return out


class NetworkCheck(Protocol):
    """Evaluates the flows of bus injections [MW, + = generation]."""

    def flows(self, injections: dict[str, float]) -> FlowResult:
        """Flows of one snapshot."""

    def set_in_service(self, line: str, in_service: bool) -> None:
        """Change the topology."""


class DcNetwork:
    """B-theta DC power flow (PTDF recomputed on topology changes)."""

    def __init__(self, spec: NetworkSpec) -> None:
        """Index buses and lines."""
        self.spec = spec
        self.bus_idx = {b: i for i, b in enumerate(spec.buses)}
        self.in_service = {ln.name: True for ln in spec.lines}
        self._ptdf: np.ndarray | None = None
        self._active: list[LineSpec] = []
        self._islanded = False
        self._rebuild()

    def set_in_service(self, line: str, in_service: bool) -> None:
        """Trip / restore a line."""
        if line not in self.in_service:
            raise KeyError(f"unknown line {line!r}")
        self.in_service[line] = in_service
        self._rebuild()

    def _connected(self) -> bool:
        parent = list(range(len(self.bus_idx)))

        def find(i: int) -> int:
            while parent[i] != i:
                parent[i] = parent[parent[i]]
                i = parent[i]
            return i

        for ln in self._active:
            a, b = find(self.bus_idx[ln.bus_a]), find(self.bus_idx[ln.bus_b])
            parent[a] = b
        return len({find(i) for i in range(len(parent))}) == 1

    def _rebuild(self) -> None:
        self._active = [ln for ln in self.spec.lines if self.in_service[ln.name]]
        n = len(self.bus_idx)
        self._islanded = not self._connected()
        if self._islanded:
            self._ptdf = None
            return
        m = len(self._active)
        bf = np.zeros((m, n))
        bbus = np.zeros((n, n))
        for k, ln in enumerate(self._active):
            a, b = self.bus_idx[ln.bus_a], self.bus_idx[ln.bus_b]
            y = 1.0 / ln.reactance
            bf[k, a], bf[k, b] = y, -y
            bbus[a, a] += y
            bbus[b, b] += y
            bbus[a, b] -= y
            bbus[b, a] -= y
        ptdf = np.zeros((m, n))
        if n > 1:
            ptdf[:, 1:] = bf[:, 1:] @ np.linalg.inv(bbus[1:, 1:])
        self._ptdf = ptdf

    def flows(self, injections: dict[str, float]) -> FlowResult:
        """Flows of the bus injections (the slack takes the mismatch)."""
        if self._islanded or self._ptdf is None:
            return FlowResult(islanded=True)
        inj = np.zeros(len(self.bus_idx))
        for bus, mw in injections.items():
            inj[self.bus_idx[bus]] += mw
        f = self._ptdf @ inj
        return FlowResult(
            flows={ln.name: float(f[k]) for k, ln in enumerate(self._active)}
        )

    def rating(self, line: str) -> float:
        """Rating of a line [MW]."""
        for ln in self.spec.lines:
            if ln.name == line:
                return ln.rating
        return math.inf
