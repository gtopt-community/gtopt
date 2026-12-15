# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Network rows of a gtopt planning JSON (Python mirror of gtopt's C++).

``planning_network_rows`` gives, for one stage of a planning document,
the rows ``acpf::network_rows`` (``source/ac_network.cpp``) builds from
the loaded system: every bus (``kv`` = ``Bus.voltage`` or 0, ``b`` =
``Bus.shunt_q`` [MVAr at 1 p.u.]); every line active in the stage with
both ends on known, different buses -- an ``ac`` row (r / x in
Ohm/kV^2, ``b`` = ``Line.shunt_q`` [MVAr], tap, shift [deg]) when its
reactance is set, else a ``dc`` row.  Per-unit lines (no ``voltage``)
are on ``pu_base_mva``.  The rows come from THE row builder
(``_network.branch_row_per_unit`` & co.), fed the p.u. values on a
1 MVA base exactly as ``acpf::network_from_system`` computes them.

The converters (pp2gtopt, psse2gtopt, gtopt2pp, ...) write the rows of
their SOURCE network; ``diff_network_rows`` of the two tables shows what
a conversion changed. Only scalar and per-stage list
values are read: a field given as a file reference raises ``ValueError``.
"""

from __future__ import annotations

from typing import Any

import math

from gtopt_check_fingerprint._network import (
    NetworkRow,
    branch_row_per_unit,
    bus_row_per_unit,
    dc_row,
    sort_rows,
)

#: ``AcCheckConfig::base_mva`` default, the base of per-unit lines.
DEFAULT_PU_BASE_MVA = 100.0
#: the base of the rows themselves (Ohm/kV^2 = p.u. on 1 MVA)
_S_BASE = 1.0


def _stage_value(value: Any, stage: int, what: str) -> float | None:
    """A scalar, or the ``stage``-th entry of a per-stage list."""
    if value is None:
        return None
    if isinstance(value, bool):
        return float(value)
    if isinstance(value, (int, float)):
        return float(value)
    if isinstance(value, list) and value:
        item = value[min(stage, len(value) - 1)]
        if isinstance(item, list):  # [stage][block]: the stage's first block
            item = item[0] if item else None
        return _stage_value(item, 0, what)
    raise ValueError(f"{what}: unsupported value {value!r} (file schedule?)")


def _is_active(entry: dict[str, Any], stage: int, what: str) -> bool:
    active = _stage_value(entry.get("active"), stage, what)
    return active is None or active != 0.0


def planning_network_rows(
    planning: dict[str, Any],
    stage: int = 0,
    pu_base_mva: float = DEFAULT_PU_BASE_MVA,
) -> list[NetworkRow]:
    """The canonical network rows of stage ``stage`` (0-based) of ``planning``.

    ``planning`` is a gtopt planning document (``{"system": {...}}``) or
    its ``system`` object.
    """
    system = planning.get("system", planning)
    buses = system.get("bus_array", [])
    uid_of: dict[Any, int] = {}
    rows: list[NetworkRow] = []
    for bus in buses:
        uid = int(bus["uid"])
        uid_of[uid] = uid
        if "name" in bus:
            uid_of[bus["name"]] = uid
        what = f"Bus {uid}"
        rows.append(
            bus_row_per_unit(
                uid,
                (_stage_value(bus.get("shunt_q"), stage, what) or 0.0) / _S_BASE,
                _stage_value(bus.get("voltage"), stage, what) or 0.0,
                _S_BASE,
            )
        )
    for line in system.get("line_array", []):
        uid = int(line["uid"])
        what = f"Line {uid}"
        a, b = uid_of.get(line.get("bus_a")), uid_of.get(line.get("bus_b"))
        if a is None or b is None or a == b or not _is_active(line, stage, what):
            continue

        def val(key: str, entry: dict[str, Any] = line, w: str = what) -> float | None:
            return _stage_value(entry.get(key), stage, w)

        x = val("reactance")
        if x is None:
            rows.append(dc_row(uid, a, b))
            continue
        kv = val("voltage")
        # acpf::impedance_base on the 1 MVA row base
        zbase = (kv * kv if kv is not None and kv > 0.0 else pu_base_mva) / _S_BASE
        tap = val("tap_ratio")
        rows.append(
            branch_row_per_unit(
                uid,
                a,
                b,
                r=(val("resistance") or 0.0) / zbase,
                x=x / zbase,
                b=(val("shunt_q") or 0.0) / _S_BASE,
                tap=1.0 if tap is None else tap,
                shift_rad=(val("phase_shift_deg") or 0.0) * math.pi / 180.0,
                s_base_mva=_S_BASE,
            )
        )
    return sort_rows(rows)
