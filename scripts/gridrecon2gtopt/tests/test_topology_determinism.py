# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The feeder routes do not depend on the per-process string hash.

``gridrecon2gtopt build`` gave a different case on every run (aysen_sea:
the co-located transformers swapped places, the case JSON and
``segments.csv`` changed): the clipped street graph and the connected
components came from networkx sets of string node names, so node / edge
order, and with it the Steiner tie-breaks, followed ``PYTHONHASHSEED``.
"""

from __future__ import annotations

import json
import os
import subprocess
import sys
from pathlib import Path

import networkx as nx
import numpy as np

from gridrecon2gtopt.topology import _clip, _connect_components

_PROBE = r"""
import json
import networkx as nx
from gridrecon2gtopt.topology import Terminal, build_feeder_tree

streets = nx.Graph()
coords = {f"s{i}": (100.0 * i, 0.0) for i in range(6)}
coords |= {f"t{i}": (100.0 * i, 100.0) for i in range(6)}
for n, (x, y) in coords.items():
    streets.add_node(n, x=x, y=y)
for i in range(5):
    for row in "st":
        streets.add_edge(f"{row}{i}", f"{row}{i + 1}", length=100.0, w=100.0)
for i in range(6):
    streets.add_edge(f"s{i}", f"t{i}", length=100.0, w=100.0)
# a city far away: the clip keeps < half of the nodes (networkx then
# iterates its node filter set)
for i in range(40):
    streets.add_node(f"far{i}", x=1e6 + i, y=1e6)
# pairs of co-located transformers: routes tie at distance 0
terms = [
    Terminal(f"tx{k}{j}", 100.0 * k + 5.0, 50.0, 100.0, 10.0)
    for k in range(1, 6)
    for j in "ab"
]
tree = build_feeder_tree("f1", (0.0, -50.0), terms, streets)
print(json.dumps([list(tree.xy), tree.edges]))
"""


def _run(seed: int) -> str:
    env = {**os.environ, "PYTHONHASHSEED": str(seed)}
    root = Path(__file__).resolve().parents[2]
    env["PYTHONPATH"] = os.pathsep.join(
        [str(root), *filter(None, [env.get("PYTHONPATH")])]
    )
    proc = subprocess.run(  # noqa: S603 - argument list, no shell
        [sys.executable, "-c", _PROBE],
        capture_output=True,
        text=True,
        check=True,
        env=env,
    )
    return proc.stdout


def test_feeder_tree_is_the_same_for_every_hash_seed() -> None:
    runs = {seed: _run(seed) for seed in (1, 2, 3, 4)}
    first = runs[1]
    nodes, edges = json.loads(first)
    assert len(nodes) >= 11 and edges
    assert all(out == first for out in runs.values())


def test_clip_keeps_street_order_and_attributes() -> None:
    g = nx.Graph()
    for i, name in enumerate(["z", "a", "m", "far"]):
        g.add_node(name, x=float(i if name != "far" else 1e6), y=0.0)
    g.add_edge("z", "a", length=1.0, w=1.0)
    g.add_edge("a", "m", length=2.0, w=2.0)
    g.add_edge("m", "far", length=3.0, w=3.0)
    out = _clip(g, np.array([0.0, 2.0]), np.array([0.0, 0.0]), 10.0)
    assert list(out.nodes) == ["z", "a", "m"]
    assert list(out.edges(data="length")) == [("z", "a", 1.0), ("a", "m", 2.0)]
    out.nodes["z"]["x"] = 99.0  # a copy, not a view
    assert g.nodes["z"]["x"] == 0.0


def test_connect_components_joins_largest_first() -> None:
    g = nx.Graph()
    for name, x in (("b", 0.0), ("c", 1.0), ("a", 10.0), ("d", 30.0)):
        g.add_node(name, x=x, y=0.0)
    g.add_edge("b", "c", length=1.0, w=1.0)
    _connect_components(g)
    assert nx.is_connected(g)
    assert g.has_edge("c", "a") and g.has_edge("a", "d")
