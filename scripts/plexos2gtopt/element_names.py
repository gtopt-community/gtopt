# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Check plexos2gtopt's per-element options against the converted case.

The PLEXOS element lists (``--plexos-never-drain``, ``--cogen-must-run``,
``--loss-tangent-lines``, ``--loss-sos2-lines``, ``--lift-line-caps``,
``--no-lift-lines``, ``--water-value-factor``) are consumed deep in the
extractors by plain name lookups, and used to ignore a name that matches
nothing.  :func:`check_element_options` runs once on the finished
planning (before it is written) and reports every such name with the
closest valid ones, per ``docs/scripts/converter-options-convention.md``:
a WARNING, or an error under ``--strict-names``.  The shipped default
lists (``--lift-line-caps`` / ``--no-lift-lines`` CEN curations) are
never reported: a bundle without those lines is normal.

``--emission-import-buses`` already rejects unknown buses itself.
"""

from __future__ import annotations

from collections.abc import Mapping
from typing import Any

from gtopt_shared.cli_flags import (
    DEFAULT_LIFT_LINE_CAPS_PLEXOS,
    DEFAULT_NO_LIFT_LINES_PLEXOS,
)
from gtopt_shared.element_options import (
    on_unknown_policy,
    resolve_names,
    split_names,
)

__all__ = ["check_element_options"]


def _names(system: Mapping[str, Any], array: str) -> list[str]:
    return [
        str(x["name"])
        for x in system.get(array, []) or []
        if isinstance(x, Mapping) and "name" in x
    ]


def _cogen_tokens(value: Any) -> list[str]:
    if isinstance(value, tuple) and len(value) == 2:
        names, force_all = value
        return [] if force_all else sorted(str(n) for n in names)
    toks = split_names(value) if isinstance(value, str) else []
    return [] if any(t.lower() == "all" for t in toks) else toks


def check_element_options(
    planning: Mapping[str, Any], options: Mapping[str, Any]
) -> None:
    """Report option names that match no element of *planning*.

    Raises :class:`gtopt_shared.element_options.UnknownElementError`
    under ``strict_names``; logs a WARNING otherwise.
    """
    from .gtopt_writer import parse_water_value_factor  # noqa: PLC0415

    system = planning.get("system", {}) or {}
    lines = _names(system, "line_array")
    reservoirs = _names(system, "reservoir_array")
    generators = _names(system, "generator_array")
    on_unknown = on_unknown_policy(options)

    def check(tokens: list[str], pool: list[str], option: str, kind: str) -> None:
        if tokens:
            resolve_names(
                tokens,
                pool,
                option=option,
                kind=kind,
                on_unknown=on_unknown,
                glob=False,
            )

    def explicit(key: str, default: str) -> list[str]:
        toks = split_names(options.get(key))
        return [] if toks == split_names(default) else toks

    check(
        split_names(options.get("plexos_never_drain")),
        reservoirs,
        "--plexos-never-drain",
        "reservoir",
    )
    check(
        _cogen_tokens(options.get("cogen_must_run")),
        generators,
        "--cogen-must-run",
        "generator",
    )
    check(
        split_names(options.get("loss_tangent_lines")),
        lines,
        "--loss-tangent-lines",
        "line",
    )
    check(
        split_names(options.get("loss_sos2_lines")), lines, "--loss-sos2-lines", "line"
    )
    check(
        explicit("lift_line_caps", DEFAULT_LIFT_LINE_CAPS_PLEXOS),
        lines,
        "--lift-line-caps",
        "line",
    )
    check(
        explicit("no_lift_lines", DEFAULT_NO_LIFT_LINES_PLEXOS),
        lines,
        "--no-lift-lines",
        "line",
    )
    check(
        list(parse_water_value_factor(options.get("water_value_factor"))),
        reservoirs,
        "--water-value-factor",
        "reservoir",
    )
