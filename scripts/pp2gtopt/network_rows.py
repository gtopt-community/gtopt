# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Network fingerprint rows of the SOURCE pandapower / MATPOWER network.

The rows (``gtopt_check_fingerprint``, ``gtopt-network-v1``) are built
from the source data, not from the gtopt case pp2gtopt writes:

* a MATPOWER case: the source ``bus`` / ``branch`` matrices (kept by
  :func:`pp2gtopt.convert._load_matpower`);
* any other pandapower net: pandapower's own MATPOWER-format model of it
  (``pandapower.converter.to_ppc``).

Units: series r / x in Ohm/kV^2 (= p.u. on 1 MVA: ``R_pu / baseMVA``),
charging b in MVAr (``BR_B * baseMVA``), bus shunt ``BS`` in MVAr at
1 p.u., tap (MATPOWER ``TAP``, 0 = 1), shift [deg], bus ``BASE_KV``.
Element uids are the gtopt uids of the case (bus = pandapower index + 1,
branch = the converter's line order), so ``diff_network_rows`` of these
rows and the case's rows (``planning_network_rows``) shows any change
the conversion made.  In-service elements only: gtopt leaves inactive
lines out of its rows; a source branch the converter drops (|x| below
its floor) is reported by a warning.
"""

from __future__ import annotations

import copy
import logging
import math
from pathlib import Path
from typing import Any

import numpy as np
import pandapower as pp
from pandapower.converter.pypower import to_ppc

from gtopt_check_fingerprint._network import (
    NetworkRow,
    branch_row_per_unit,
    bus_row_per_unit,
    write_network_rows,
)

logger = logging.getLogger(__name__)

# MATPOWER column indices
_BUS_I, _BS, _BASE_KV = 0, 5, 9
_F_BUS, _T_BUS, _BR_R, _BR_X, _BR_B = 0, 1, 2, 3, 4
_TAP, _SHIFT, _BR_STATUS = 8, 9, 10


def _ppc_of(net: pp.pandapowerNet) -> tuple[dict[str, Any], dict[Any, int]]:
    """The MATPOWER-format source model and ``(table, idx) -> branch row``.

    Bus rows are in pandapower bus order (row ``i`` = ``net.bus`` row
    ``i``).
    """
    bus = net.get("gtopt_ppc_bus")
    branch = net.get("gtopt_ppc_branch")
    lookups = net.get("_from_ppc_lookups")
    if bus is not None and branch is not None and lookups and "branch" in lookups:
        lk = lookups["branch"]
        by_key = {
            (str(t), int(e)): i
            for i, (e, t) in enumerate(zip(lk["element"], lk["element_type"]))
        }
        source: dict[str, Any] = {
            "baseMVA": float(net.get("gtopt_ppc_base", net.sn_mva)),
            "bus": np.atleast_2d(np.asarray(bus, dtype=float)),
            "branch": np.atleast_2d(np.asarray(branch, dtype=float)),
        }
        return source, by_key
    work = copy.deepcopy(net)
    ppc_raw = to_ppc(work, init="flat", calculate_voltage_angles=True)
    look = work._pd2ppc_lookups  # pylint: disable=protected-access
    bus_rows = np.asarray(look["bus"])[np.asarray(net.bus.index, dtype=int)]
    ppc: dict[str, Any] = {
        "baseMVA": float(ppc_raw["baseMVA"]),
        "bus": np.real(np.asarray(ppc_raw["bus"]))[bus_rows],
        "branch": np.real(np.asarray(ppc_raw["branch"])),
    }
    # branch rows still reference ppc bus numbers: renumber to pp order
    ppc_to_pos = {int(r): k for k, r in enumerate(bus_rows)}
    ppc["bus"][:, _BUS_I] = np.arange(len(bus_rows))
    for col in (_F_BUS, _T_BUS):
        ppc["branch"][:, col] = [ppc_to_pos[int(v)] for v in ppc["branch"][:, col]]
    rows: dict[Any, int] = {}
    for table, (start, end) in look.get("branch", {}).items():
        idx = list(getattr(net, table).index)
        for k in range(end - start):
            rows[(str(table), int(idx[k]))] = start + k
    return ppc, rows


def source_network_rows(
    net: pp.pandapowerNet,
    branch_keys: list[tuple[str, int]],
    *,
    bus_uids: list[int] | None = None,
    branch_uids: list[int] | None = None,
    orient: dict[int, tuple[int, int]] | None = None,
) -> list[NetworkRow]:
    """The rows of *net*; *branch_keys* = ``(table, idx)`` of gtopt line uid 1..

    *bus_uids* (per ``net.bus`` row, default index + 1) and *branch_uids*
    (per key, default 1..) give other uids; *orient* = ``uid -> (bus_a,
    bus_b)`` writes a branch the model holds the other way round in that
    orientation (tap ``t`` at one end with ``z`` = tap ``1/t`` at the
    other with ``z * t^2``, shift negated).
    """
    ppc, row_of = _ppc_of(net)
    base = ppc["baseMVA"]
    uids = bus_uids or [int(idx) + 1 for idx in net.bus.index]
    line_uids = branch_uids or list(range(1, len(branch_keys) + 1))
    # THE row builder (gtopt_check_fingerprint): MATPOWER BS [MW at 1 p.u.]
    # / BR_R, BR_X, BR_B [p.u.] / SHIFT [deg] go in as p.u. on baseMVA.
    out = [
        bus_row_per_unit(uid, float(row[_BS]) / base, float(row[_BASE_KV]), base)
        for row, uid in zip(ppc["bus"], uids, strict=True)
    ]
    # MATPOWER bus number -> gtopt uid (bus row k is pandapower bus k)
    num_to_uid = {
        int(row[_BUS_I]): uid for row, uid in zip(ppc["bus"], uids, strict=True)
    }
    used: set[int] = set()
    for uid, key in zip(line_uids, branch_keys, strict=True):
        i = row_of.get(key)
        if i is None:
            continue
        used.add(i)
        br = ppc["branch"][i]
        tap = float(br[_TAP]) or 1.0
        ends = (num_to_uid[int(br[_F_BUS])], num_to_uid[int(br[_T_BUS])])
        z2, shift = 1.0, float(br[_SHIFT])
        if orient is not None and orient.get(uid) == ends[::-1]:
            ends, z2, tap, shift = ends[::-1], tap * tap, 1.0 / tap, -shift
        out.append(
            branch_row_per_unit(
                uid,
                ends[0],
                ends[1],
                r=float(br[_BR_R]) * z2,
                x=float(br[_BR_X]) * z2,
                b=float(br[_BR_B]),
                tap=tap,
                shift_rad=shift * math.pi / 180.0,
                s_base_mva=base,
            )
        )
    dropped = sum(
        1 for i, br in enumerate(ppc["branch"]) if i not in used and br[_BR_STATUS] != 0
    )
    if dropped:
        logger.warning(
            "network rows: %d in-service source branch(es) have no gtopt line",
            dropped,
        )
    return out


def write_source_network_rows(
    output_path: Path, net: pp.pandapowerNet, branch_keys: list[tuple[str, int]]
) -> Path:
    """Write ``<dir>/<stem>.network_rows.json`` next to *output_path*."""
    path = output_path.with_name(f"{output_path.stem}.network_rows.json")
    write_network_rows(path, source_network_rows(net, branch_keys))
    return path
