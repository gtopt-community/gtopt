# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Topology: thin wrapper over the existing checks (never copied here).

* electrical: :func:`gtopt_check_topology.analyse_planning` (islands,
  loops, bridges, negative impedance, voltage mixing, hydro outflow);
* hydro hygiene: ``gtopt-net hydro-check``
  (:mod:`gtopt_reduce_network._hydro_check` on
  :mod:`gtopt_shared.hydro_graph`), when that module is installed.
"""

from __future__ import annotations

from pathlib import Path
from typing import Any

from gtopt_shared.case_files import load_case_planning


def run_topology(case_json: str | Path) -> dict[str, Any]:
    """Both reports as one JSON-able dict (``hydro`` is ``None`` when
    the hydro checks are not available in this install)."""
    path = Path(case_json)
    planning = load_case_planning(path)
    # pylint: disable-next=import-outside-toplevel
    from gtopt_check_topology import analyse_planning

    # pylint: disable-next=import-outside-toplevel
    from gtopt_check_topology._render import report_to_json

    report = analyse_planning(planning, bundle=path.name, case_dir=path.parent)
    out: dict[str, Any] = {
        "electrical": report_to_json(report),
        "electrical_fatal": bool(
            report.negative_impedance or report.islands_unsupplied
        ),
        "hydro": None,
    }
    try:
        # pylint: disable-next=import-outside-toplevel
        from gtopt_reduce_network._hydro_check import run_checks

        # pylint: disable-next=import-outside-toplevel
        from gtopt_shared.hydro_graph import build_hydro_graph
    except ImportError:  # hydro hygiene not merged in this install
        return out
    graph = build_hydro_graph(planning, path.parent)
    out["hydro"] = run_checks(graph).as_dict()
    return out


def topology_summary(data: dict[str, Any]) -> list[str]:
    """Markdown lines for the report summary."""
    el = data.get("electrical") or {}
    lines = ["## Topology", ""]
    keys = [
        k
        for k in ("islands", "bridges", "dangerous_cycles", "negative_impedance")
        if k in el
    ]
    for k in keys:
        v = el[k]
        lines.append(f"- electrical {k}: {len(v) if isinstance(v, list) else v}")
    lines.append(f"- electrical fatal: {data.get('electrical_fatal')}")
    hy = data.get("hydro")
    if hy is None:
        lines.append(
            "- hydro hygiene: not available (gtopt-net hydro-check not installed)"
        )
    else:
        sev = hy.get("severity", {})
        lines.append(
            "- hydro hygiene: " + ", ".join(f"{k} {v}" for k, v in sev.items())
        )
    return lines
