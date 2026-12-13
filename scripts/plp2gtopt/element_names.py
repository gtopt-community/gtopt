# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Resolve plp2gtopt's per-element options against the parsed PLP case.

Runs once, right after the PLP files are parsed and before any writer
reads the options (``convert_plp_case``).  Each per-element option is
checked against the element names of the case, its glob patterns are
expanded, and the option is rewritten in place to the concrete names, so
the writers keep doing plain name lookups.

Unknown names follow ``docs/scripts/converter-options-convention.md``:
options that always rejected them (``--line-override``,
``--ror-as-reservoirs``) still do, in their own code; the options here
used to ignore them silently and now log a WARNING with the closest
valid names, or fail under ``--strict-names``.  A built-in default list
(``--spill-downstream``'s CEN head ponds) is never reported: a case
without those reservoirs is normal.
"""

from __future__ import annotations

from collections.abc import Iterable, Mapping
from typing import Any

from gtopt_shared.element_options import (
    on_unknown_policy,
    parse_name_values,
    resolve_names,
    expand_values,
    split_names,
)

from ._parsers import CEN_SPILL_DOWNSTREAM

__all__ = ["resolve_element_options", "spillway_key"]


def spillway_key(name: str) -> str:
    """Key of a central name for ``--spill-downstream``.

    Upper case without a ``CL_`` prefix: the option matches names
    case-insensitively and ignores the prefix (documented exception to
    the case-sensitive rule).
    """
    key = name.strip().upper()
    return key[3:] if key.startswith("CL_") else key


def _names(parser: Any, attr: str) -> list[str]:
    items = getattr(parser, attr, None) or []
    return [str(x["name"]) for x in items if isinstance(x, Mapping) and "name" in x]


def _as_tokens(value: Any) -> list[str]:
    if value is None:
        return []
    if isinstance(value, str):
        return split_names(value)
    return [str(x).strip() for x in value if str(x).strip()]


def _resolve_spill_downstream(
    options: dict[str, Any], centrals: list[str], on_unknown: Any
) -> None:
    raw = options.get("spill_downstream")
    if raw is None:
        return
    tokens = _as_tokens(raw)
    is_default = isinstance(raw, str) and split_names(raw) == split_names(
        CEN_SPILL_DOWNSTREAM
    )
    keys = {spillway_key(c): c for c in centrals}
    hit = resolve_names(
        [spillway_key(t) for t in tokens],
        keys,
        option="--spill-downstream",
        kind="central",
        on_unknown="ignore" if is_default else on_unknown,
    )
    # Keep the default's names even when absent (the writer ignores them).
    names = tokens if is_default else [keys[k] for k in hit]
    options["spill_downstream"] = ",".join(names)


def resolve_element_options(
    parsed_data: Mapping[str, Any], options: dict[str, Any]
) -> None:
    """Check and expand the per-element options of *options* in place.

    *parsed_data* is ``PLPParser.parsed_data``.  Rewrites:

    * ``spill_downstream``: comma string of matched central names;
    * ``disable_discharge_limit_for``: comma string of central names;
    * ``tech_overrides``: ``{central: type}`` with globs expanded;
    * ``lift_line_caps``: ``{line: factor}`` with globs expanded.

    ``reservoir_energy_scale`` / ``battery_energy_scale`` are resolved by
    the variable-scales writer, against the emitted reservoirs and
    batteries.
    """
    on_unknown = on_unknown_policy(options)
    centrals = _names(parsed_data.get("central_parser"), "centrals")
    lines = _names(parsed_data.get("line_parser"), "lines")

    _resolve_spill_downstream(options, centrals, on_unknown)

    if options.get("disable_discharge_limit_for"):
        hit = resolve_names(
            _as_tokens(options["disable_discharge_limit_for"]),
            centrals,
            option="--disable-discharge-limit-for",
            kind="central",
            on_unknown=on_unknown,
        )
        options["disable_discharge_limit_for"] = ",".join(hit)

    if options.get("tech_overrides"):
        options["tech_overrides"] = expand_values(
            options["tech_overrides"],
            centrals,
            option="--tech-overrides",
            kind="central",
            on_unknown=on_unknown,
        )

    lift = options.get("lift_line_caps")
    if lift:
        spec = lift if isinstance(lift, Mapping) else _lift_spec(lift)
        options["lift_line_caps"] = expand_values(
            spec,
            lines,
            option="--lift-line-caps",
            kind="line",
            on_unknown=on_unknown,
        )


def _lift_spec(value: str | Iterable[str]) -> dict[str, float]:
    from .main import DEFAULT_LIFT_LINE_CAPS_FACTOR  # noqa: PLC0415

    return parse_name_values(
        value,
        float,
        option="--lift-line-caps",
        legacy_colon=True,
        bare_value=DEFAULT_LIFT_LINE_CAPS_FACTOR,
    )
