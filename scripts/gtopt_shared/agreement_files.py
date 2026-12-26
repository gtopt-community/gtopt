"""Irrigation agreements in their own case files, out of the uninodal levels.

``plp2gtopt`` writes each agreement as a file pair
(``<tag>_water_rights.json`` in ``system.system_files`` + ``<tag>.pampl``).
A cascade level can then leave the pair out (``exclude_files``): the
uninodal levels solve WITHOUT the agreements, the network levels with them
(owner decisions 2026-12-22/23).  ``gtopt_daily`` works on the merged base
case, so it splits the agreements into the same files again on writing.
"""

from __future__ import annotations

import json
import logging
from collections.abc import Mapping, Sequence
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from gtopt_shared.case_files import fragment_paths
from gtopt_shared.json_input import load_json

_LOG = logging.getLogger(__name__)


@dataclass(frozen=True)
class AgreementFile:
    """What one ``system_files`` fragment owns: element names by array."""

    name: str
    elements: Mapping[str, frozenset[str]] = field(default_factory=dict)
    pampl: tuple[str, ...] = ()


def agreement_files(
    planning: Mapping[str, Any], path: str | Path
) -> tuple[AgreementFile, ...]:
    """The agreement fragments of the case *planning* loaded from *path*."""
    out = []
    for frag in fragment_paths(planning, path):
        system = load_json(frag).get("system") or {}
        out.append(
            AgreementFile(
                frag.name,
                {
                    key: frozenset(str(e["name"]) for e in val)
                    for key, val in system.items()
                    if key.endswith("_array")
                },
                tuple(str(f) for f in system.get("user_constraint_files") or []),
            )
        )
    return tuple(out)


def case_file_names(files: Sequence[AgreementFile]) -> list[str]:
    """Basenames of the file pairs, as ``exclude_files`` takes them."""
    return [n for f in files for n in (f.name, *(Path(p).name for p in f.pampl))]


def split_agreements(
    system: dict[str, Any], files: Sequence[AgreementFile], out_dir: Path
) -> None:
    """Move the agreements of a merged *system* into their files, in place."""
    for f in files:
        own: dict[str, Any] = {}
        for key, names in f.elements.items():
            array = system.get(key) or []
            own[key] = [e for e in array if e.get("name") in names]
            system[key] = [e for e in array if e.get("name") not in names]
        if f.pampl:
            rest = system.get("user_constraint_files") or []
            own["user_constraint_files"] = [p for p in rest if p in f.pampl]
            system["user_constraint_files"] = [p for p in rest if p not in f.pampl]
        with (out_dir / f.name).open("w", encoding="utf-8") as fh:
            json.dump({"system": own}, fh, indent=1)
        system.setdefault("system_files", []).append(f.name)


def exclude_from_uninodal(
    options: Mapping[str, Any], names: Sequence[str]
) -> list[str]:
    """``exclude_files = names`` on the uninodal cascade levels, in place.

    ``use_single_bus`` is read with the cascade inheritance (a level that
    does not state it keeps the previous level's value, the first one the
    planning ``model_options``).  The last level always keeps the
    agreements.  Returns the names of the levels changed.
    """
    levels = (options.get("cascade_options") or {}).get("level_array") or []
    if not names:
        return []
    single_bus = bool(
        (options.get("model_options") or {}).get(
            "use_single_bus", options.get("use_single_bus", False)
        )
    )
    stamped: list[str] = []
    for index, level in enumerate(levels):
        level_opts = level.get("model_options") or {}
        if "use_single_bus" in level_opts:
            single_bus = bool(level_opts["use_single_bus"])
        if not single_bus:
            continue
        if index == len(levels) - 1:
            _LOG.warning(
                "cascade: last level %s is uninodal; it keeps the agreements",
                level.get("name", index),
            )
            continue
        level["exclude_files"] = list(names)
        stamped.append(str(level.get("name", index)))
    if stamped:
        _LOG.info(
            "cascade: uninodal levels %s solve without the agreements "
            "(exclude_files %s)",
            ", ".join(stamped),
            ", ".join(names),
        )
    return stamped


#: ``per_stage`` list of an operation table: 1 in the stages that close a
#: calendar month.  What an agreement asks of a month holds there.
MONTH_END_LIST = "cierra_mes"


def month_ends(months: Sequence[Any]) -> list[float]:
    """1 where the next stage has another month, and in the last stage."""
    following = [*months[1:], None]
    return [float(m != n) for m, n in zip(months, following)]
