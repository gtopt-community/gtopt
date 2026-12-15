# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt-stability outputs of a PSS/E case: network case and side-car.

``--stab`` writes ``<out>/<name>.net.json`` (the AC network case of
:mod:`psse2gtopt.stab_case`, keyed by the planning's uids) and
``<out>/<name>.stab_repairs.csv`` when a data repair was applied;
``--dyr FILE`` adds ``<out>/<name>.dyn.json`` (the schema v2 side-car of
:mod:`psse2gtopt.dyr`, with the repairs in ``network_repair_array``).

With the side-car every unit that got a rotating synchronous machine
model carries its status explicitly in the network case: ``active =
true`` (RAW ``STAT = 1``; units out of service are not converted), so
one online at 0 MW (a condenser) is not taken for a unit left on by
mistake (gtopt-stability rule ``status.online_zero_mw``).  Without the
side-car the RAW does not tell a machine from a converter: no field.
"""

from __future__ import annotations

import csv
import io
import json
import logging
from collections import Counter
from pathlib import Path
from typing import Any

from gtopt_shared.atomic_write import write_text_atomic

from .ac_raw import parse_ac_raw
from .dyr import build_sidecar, parse_dyr
from .stab_case import apply_to_planning, build_stab_case

logger = logging.getLogger(__name__)

_REPAIR_FIELDS = ("element", "uid", "name", "kind", "detail")
# side-car arrays of rotating synchronous machines (GENCLS only with
# inertia: H = 0 without infinite_inertia is an ideal source)
_SYNCHRONOUS_ARRAYS = (
    "gencls_array",
    "genrou_array",
    "gensal_array",
    "genroe_array",
    "gensae_array",
    "sixth_array",
)


def mark_synchronous_in_service(case: dict[str, Any], sidecar: dict[str, Any]) -> int:
    """Set ``active = true`` (after ``name``) on every generator of *case*
    with a rotating synchronous model in *sidecar*; the count."""
    sync: set[int] = set()
    for array in _SYNCHRONOUS_ARRAYS:
        for rec in sidecar.get(array) or []:
            if (
                array == "gencls_array"
                and not float(rec.get("h") or 0.0)
                and not rec.get("infinite_inertia")
            ):
                continue
            sync.add(int(rec["generator"]))
    gens = case.get("generator_array") or []
    marked = 0
    for k, g in enumerate(gens):
        if int(g["uid"]) not in sync:
            continue
        rec = {key: val for key, val in g.items() if key != "active"}
        items = list(rec.items())
        at = next((i + 1 for i, (key, _) in enumerate(items) if key == "name"), 1)
        items.insert(at, ("active", True))
        gens[k] = dict(items)
        marked += 1
    return marked


def _json(path: Path, data: dict[str, Any]) -> None:
    write_text_atomic(path, json.dumps(data, indent=2, ensure_ascii=False) + "\n")


def repairs_csv(repairs: list[dict[str, Any]]) -> str:
    """The repairs as CSV text (one row per element)."""
    buf = io.StringIO()
    writer = csv.DictWriter(buf, fieldnames=_REPAIR_FIELDS, lineterminator="\n")
    writer.writeheader()
    for rec in repairs:
        writer.writerow({k: rec.get(k, "") for k in _REPAIR_FIELDS})
    return buf.getvalue()


def write_stab_outputs(
    raw_file: Path,
    planning: dict[str, Any],
    planning_file: Path,
    options: dict[str, Any],
) -> dict[str, Path]:
    """Write the stability outputs next to ``planning_file``.

    The network repairs are applied to ``planning`` too (in place): the
    caller writes the planning **after** this call.
    """
    out_dir = planning_file.parent
    name = planning_file.stem
    ac = parse_ac_raw(raw_file)
    stab = build_stab_case(
        ac,
        planning,
        name,
        island=options.get("stab_island") or "main",
        z_min=float(options.get("stab_z_min", 1e-4)),
        z_min_tap=float(options.get("stab_z_min_tap", 1e-3)),
    )
    changed = apply_to_planning(planning, stab)
    if changed:
        logger.warning(
            "network repairs applied to the planning too: %s",
            ", ".join(f"{k} {n}" for k, n in sorted(changed.items())),
        )
    paths: dict[str, Path] = {"network": out_dir / f"{name}.net.json"}
    if stab.repairs:
        kinds = Counter(r["kind"] for r in stab.repairs)
        logger.warning(
            "stability network repairs: %s",
            ", ".join(f"{k} {n}" for k, n in sorted(kinds.items())),
        )
        paths["repairs"] = out_dir / f"{name}.stab_repairs.csv"
        write_text_atomic(paths["repairs"], repairs_csv(stab.repairs))
    dyr_file = options.get("dyr")
    if dyr_file:
        dyr_path = Path(dyr_file)
        result = build_sidecar(
            parse_dyr(dyr_path),
            ac,
            stab.units,
            source_file=dyr_path.name,
            planning=planning_file.name,
            network=paths["network"].name,
            unmodeled_generator=options.get("unmodeled_generator") or "constant_power",
            network_case=stab.case,
        )
        if stab.repairs:
            result.sidecar["network_repair_array"] = stab.repairs
        mark_synchronous_in_service(stab.case, result.sidecar)
        paths["dynamics"] = out_dir / f"{name}.dyn.json"
        _json(paths["dynamics"], result.sidecar)
        logger.info(
            "dyr %s: mapped %s; unmapped %d records",
            dyr_path.name,
            ", ".join(f"{k} {n}" for k, n in sorted(result.mapped.items())) or "none",
            sum(u["count"] for u in result.unmapped),
        )
        for u in result.unmapped:
            logger.info("  unmapped %s x%d: %s", u["block"], u["count"], u["reason"])
        by_text: dict[str, list[str]] = {}
        for text in result.warnings:
            unit, _, what = text.partition(": ")
            by_text.setdefault(what, []).append(unit)
        for what, names in sorted(by_text.items()):
            logger.warning(
                "dyr x%d: %s (%s%s)",
                len(names),
                what,
                ", ".join(names[:3]),
                ", ..." if len(names) > 3 else "",
            )
    _json(paths["network"], stab.case)  # after the side-car: active fields
    return paths
