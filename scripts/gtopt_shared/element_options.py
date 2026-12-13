# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Per-element and element-subset converter options, one convention.

Every gtopt converter option that applies to ONE element or to a
SELECTED SET of elements follows the convention of
``docs/scripts/converter-options-convention.md``:

* **Subset** (``--foo NAMES``): element names separated by commas; the
  flag is repeatable and the occurrences accumulate
  (``--foo A,B --foo C`` == ``--foo A,B,C``).  The first explicit
  occurrence replaces a built-in default list; ``--foo ''`` clears it.
* **Per-element value** (``--foo-for NAME=VALUE``): repeatable, and one
  occurrence may carry several comma-separated pairs
  (``--foo-for A=1,B=2``).  A later pair for the same key wins.  The
  plain ``--foo VALUE`` flag is the default every element without an
  override keeps.  ``NAME:VALUE`` is the old spelling of some options;
  where a converter used it, it is still accepted with a deprecation
  warning (:func:`parse_name_value` with ``legacy_colon=True``).
* **Globs**: a token with ``*``, ``?`` or ``[...]`` is an
  :func:`fnmatch.fnmatchcase` pattern over the element names.  An exact
  name wins over a pattern; between patterns the later one wins.
* **Matching**: by element name, exact and case-sensitive unless the
  option documents otherwise (``case_sensitive=False``).
* **Unknown names**: an error that lists the closest valid names.
  Options that used to ignore unknown names silently keep running, with a
  WARNING (same text) instead, until ``--strict-names`` is given
  (:func:`on_unknown_policy`).
* **Config files**: a converter that reads defaults from
  ``~/.gtopt.conf`` takes the same text (``foo = A,B`` /
  ``foo_for = A=1,B=2``); :func:`split_names` and
  :func:`parse_name_values` parse it.

The helpers here are pure: argparse actions to collect the raw tokens,
and resolvers that check them against the element set of the case once
it is known.
"""

from __future__ import annotations

import argparse
import difflib
import fnmatch
import logging
from collections.abc import Callable, Iterable, Mapping, Sequence
from dataclasses import dataclass, field
from typing import Any, Generic, Literal, TypeVar

__all__ = [
    "GLOB_CHARS",
    "ElementListAction",
    "ElementValueAction",
    "ElementValues",
    "expand_values",
    "OnUnknown",
    "UnknownElementError",
    "add_strict_names_argument",
    "closest_names",
    "is_glob",
    "on_unknown_policy",
    "parse_name_value",
    "parse_name_values",
    "resolve_names",
    "resolve_values",
    "split_names",
    "unknown_names_message",
]

_logger = logging.getLogger(__name__)

V = TypeVar("V")

#: Characters that make a token an ``fnmatch`` pattern.
GLOB_CHARS = frozenset("*?[")

#: What to do with a token that matches no element.
OnUnknown = Literal["error", "warn", "ignore"]


class UnknownElementError(ValueError):
    """A per-element option names an element the case does not have."""


def split_names(text: str | None) -> list[str]:
    """Split a comma-separated name list; blanks are dropped.

    ``None`` and ``""`` give ``[]``.
    """
    if not text:
        return []
    return [tok.strip() for tok in str(text).split(",") if tok.strip()]


def is_glob(token: str) -> bool:
    """True when *token* is an ``fnmatch`` pattern (``*``, ``?``, ``[``)."""
    return any(ch in GLOB_CHARS for ch in token)


def parse_name_value(
    token: str,
    *,
    option: str,
    legacy_colon: bool = False,
) -> tuple[str, str]:
    """Split one ``NAME=VALUE`` token into ``(name, value)`` strings.

    The value is what follows the LAST ``=`` (element names may hold
    ``=`` only if the value does not).  With ``legacy_colon`` a token
    without ``=`` is read as the old ``NAME:VALUE`` spelling (split at
    the last ``:``) and a deprecation warning is logged.

    Raises:
        ValueError: no separator, or an empty name or value.
    """
    tok = token.strip()
    if "=" in tok:
        name, _, value = tok.rpartition("=")
    elif legacy_colon and ":" in tok:
        name, _, value = tok.rpartition(":")
        _logger.warning(
            "%s: 'NAME:VALUE' (%r) is deprecated; write 'NAME=VALUE' "
            "(docs/scripts/converter-options-convention.md)",
            option,
            tok,
        )
    else:
        raise ValueError(f"{option}: expected NAME=VALUE, got {tok!r}")
    name, value = name.strip(), value.strip()
    if not name or not value:
        raise ValueError(f"{option}: expected NAME=VALUE, got {tok!r}")
    return name, value


def parse_name_values(
    specs: str | Iterable[str] | None,
    value_type: Callable[[str], V],
    *,
    option: str,
    legacy_colon: bool = False,
    bare_value: V | None = None,
) -> dict[str, V]:
    """Parse ``NAME=VALUE[,NAME=VALUE...]`` specs into an ordered dict.

    *specs* is one string or several (the occurrences of a repeatable
    flag).  A later pair for the same name wins.  With *bare_value* a
    token without a separator is ``NAME`` alone and gets that value
    (the ``--lift-line-caps L1,L2=3`` form).

    Raises:
        ValueError: a malformed token or a value *value_type* rejects.
    """
    if specs is None:
        return {}
    items = [specs] if isinstance(specs, str) else list(specs)
    out: dict[str, V] = {}
    for spec in items:
        for tok in split_names(spec):
            if bare_value is not None and "=" not in tok and ":" not in tok:
                out[tok] = bare_value
                continue
            name, raw = parse_name_value(tok, option=option, legacy_colon=legacy_colon)
            try:
                out[name] = value_type(raw)
            except (TypeError, ValueError) as exc:
                raise ValueError(f"{option}: bad value in {tok!r}: {exc}") from exc
    return out


class ElementListAction(argparse.Action):
    """argparse action of a subset option: repeatable, comma lists.

    Stores a ``list[str]`` of tokens (names or glob patterns).  The first
    explicit occurrence replaces the parser default (a default given as a
    comma string or a list); an empty value (``--foo ''``) clears the
    list collected so far.

    With ``as_text=True`` the action stores the comma-joined string
    instead (``"A,B,C"``, ``""`` when cleared), for converters whose
    downstream code reads the option as one comma string.
    """

    def __init__(
        self,
        option_strings: Sequence[str],
        dest: str,
        *,
        as_text: bool = False,
        **kwargs: Any,
    ) -> None:
        super().__init__(option_strings, dest, **kwargs)
        self.as_text = as_text

    def __call__(
        self,
        parser: argparse.ArgumentParser,
        namespace: argparse.Namespace,
        values: str | Sequence[Any] | None,
        option_string: str | None = None,
    ) -> None:
        current = getattr(namespace, self.dest, None)
        if current is None or current is self.default:
            current = []
        elif isinstance(current, str):
            current = split_names(current)
        text = values if isinstance(values, str) else ",".join(map(str, values or []))
        tokens = split_names(text)
        result = [*current, *tokens] if tokens else []
        setattr(namespace, self.dest, ",".join(result) if self.as_text else result)


class ElementValueAction(argparse.Action):
    """argparse action of a per-element value option (``NAME=VALUE``).

    Repeatable; one occurrence may hold several comma-separated pairs.
    Stores an ordered ``dict[str, V]``; the parser default (a dict, a
    ``NAME=VALUE`` string or ``None``) is replaced by the first explicit
    occurrence, so a ``~/.gtopt.conf`` default never leaks into an
    explicit command line.

    Keyword arguments (besides argparse's own):

    ``value_type``
        converts the VALUE string (default ``str``).
    ``value_choices``
        allowed VALUE strings, checked before ``value_type``.
    ``legacy_colon``
        accept the old ``NAME:VALUE`` spelling with a deprecation warning.
    ``bare_value``
        value of a token given as ``NAME`` alone (``None``: an error).
    """

    def __init__(
        self,
        option_strings: Sequence[str],
        dest: str,
        *,
        value_type: Callable[[str], Any] = str,
        value_choices: Sequence[str] | None = None,
        legacy_colon: bool = False,
        bare_value: Any = None,
        **kwargs: Any,
    ) -> None:
        kwargs.setdefault("metavar", "NAME=VALUE")
        super().__init__(option_strings, dest, **kwargs)
        self.value_type = value_type
        self.value_choices = tuple(value_choices) if value_choices else None
        self.legacy_colon = legacy_colon
        self.bare_value = bare_value

    def _convert(self, raw: str) -> Any:
        if self.value_choices is not None and raw not in self.value_choices:
            raise ValueError(
                f"invalid choice {raw!r} (choose from {', '.join(self.value_choices)})"
            )
        return self.value_type(raw)

    def __call__(
        self,
        parser: argparse.ArgumentParser,
        namespace: argparse.Namespace,
        values: str | Sequence[Any] | None,
        option_string: str | None = None,
    ) -> None:
        option = option_string or "/".join(self.option_strings)
        current = getattr(namespace, self.dest, None)
        if current is self.default or not isinstance(current, dict):
            current = {}
        text = values if isinstance(values, str) else ",".join(map(str, values or []))
        try:
            pairs = parse_name_values(
                text,
                self._convert,
                option=option,
                legacy_colon=self.legacy_colon,
                bare_value=self.bare_value,
            )
        except ValueError as exc:
            raise argparse.ArgumentError(self, str(exc)) from exc
        setattr(namespace, self.dest, {**current, **pairs})


def add_strict_names_argument(parser: argparse.ArgumentParser) -> None:
    """Register ``--strict-names`` (unknown element names are errors).

    Without it, options that used to ignore unknown names keep the run
    going with a WARNING; options that always rejected them still do.
    """
    parser.add_argument(
        "--strict-names",
        dest="strict_names",
        action=argparse.BooleanOptionalAction,
        default=False,
        help=(
            "an element name or glob that matches nothing in a per-element "
            "option is an ERROR for every option (without it: a WARNING "
            "for the options that used to ignore it; see "
            "docs/scripts/converter-options-convention.md)"
        ),
    )


def on_unknown_policy(options: Mapping[str, Any] | Any) -> OnUnknown:
    """``"error"`` under ``--strict-names``, else ``"warn"``.

    *options* is an argparse namespace or a converter option dict.
    """
    if isinstance(options, Mapping):
        strict = options.get("strict_names", False)
    else:
        strict = getattr(options, "strict_names", False)
    return "error" if strict else "warn"


def closest_names(token: str, names: Iterable[str], n: int = 3) -> list[str]:
    """Up to *n* valid names closest to *token* (case-insensitive first)."""
    pool = list(dict.fromkeys(str(x) for x in names))
    folded = token.casefold()
    same_case = [x for x in pool if x.casefold() == folded and x != token]
    by_folded: dict[str, str] = {}
    for x in pool:
        by_folded.setdefault(x.casefold(), x)
    close = [
        by_folded[m]
        for m in difflib.get_close_matches(folded, list(by_folded), n=n, cutoff=0.6)
    ]
    return list(dict.fromkeys([*same_case, *close]))[:n]


def unknown_names_message(
    unknown: Sequence[str], names: Iterable[str], *, option: str, kind: str
) -> str:
    """Message for *unknown* tokens, with the closest valid names."""
    pool = list(names)
    parts = []
    for tok in unknown:
        hint = closest_names(tok, pool)
        parts.append(
            f"{tok!r} (closest: {', '.join(hint)})"
            if hint
            else f"{tok!r} (no close match)"
        )
    return f"{option}: no {kind} matches " + "; ".join(parts)


def _report_unknown(
    unknown: Sequence[str],
    names: Iterable[str],
    *,
    option: str,
    kind: str,
    on_unknown: OnUnknown,
) -> None:
    if not unknown or on_unknown == "ignore":
        return
    msg = unknown_names_message(unknown, names, option=option, kind=kind)
    if on_unknown == "error":
        raise UnknownElementError(msg)
    _logger.warning("%s (ignored; --strict-names makes this an error)", msg)


def _matcher(token: str, *, case_sensitive: bool, glob: bool) -> Callable[[str], bool]:
    key = token if case_sensitive else token.casefold()
    if glob and is_glob(token):
        return lambda name: fnmatch.fnmatchcase(
            name if case_sensitive else name.casefold(), key
        )
    return lambda name: (name if case_sensitive else name.casefold()) == key


def resolve_names(
    tokens: Iterable[str] | str | None,
    names: Iterable[str],
    *,
    option: str,
    kind: str = "element",
    on_unknown: OnUnknown = "error",
    case_sensitive: bool = True,
    glob: bool = True,
) -> list[str]:
    """Resolve subset *tokens* (names, globs) against the element *names*.

    Returns the matched element names in the order of *names* (no
    duplicates).  A token that matches nothing is reported per
    *on_unknown*: raise :class:`UnknownElementError`, log a WARNING, or
    nothing.
    """
    toks = (
        split_names(tokens)
        if isinstance(tokens, str) or tokens is None
        else list(tokens)
    )
    pool = list(dict.fromkeys(str(x) for x in names))
    hit: set[str] = set()
    unknown: list[str] = []
    for tok in toks:
        match = _matcher(tok, case_sensitive=case_sensitive, glob=glob)
        found = [x for x in pool if match(x)]
        if not found:
            unknown.append(tok)
        hit.update(found)
    _report_unknown(unknown, pool, option=option, kind=kind, on_unknown=on_unknown)
    return [x for x in pool if x in hit]


@dataclass(frozen=True)
class ElementValues(Generic[V]):
    """Resolved per-element values: an override per element, else *default*."""

    default: V
    overrides: dict[str, V] = field(default_factory=dict)

    def get(self, name: str) -> V:
        """Value of element *name* (its override, else the default)."""
        return self.overrides.get(name, self.default)

    def __contains__(self, name: object) -> bool:
        return name in self.overrides


def expand_values(
    spec: Mapping[str, V] | None,
    names: Iterable[str],
    *,
    option: str,
    kind: str = "element",
    on_unknown: OnUnknown = "error",
    case_sensitive: bool = True,
    glob: bool = True,
) -> dict[str, V]:
    """Expand a ``{NAME_or_GLOB: value}`` spec to ``{element: value}``.

    Precedence per element: an exact-name key, else the LAST glob key
    that matches it.  Elements no key matches are absent.  Keys matching
    no element are reported per *on_unknown* (see :func:`resolve_names`).
    """
    pool = list(dict.fromkeys(str(x) for x in names))
    overrides: dict[str, V] = {}
    exact: dict[str, V] = {}
    unknown: list[str] = []
    for key, value in (spec or {}).items():
        match = _matcher(key, case_sensitive=case_sensitive, glob=glob)
        found = [x for x in pool if match(x)]
        if not found:
            unknown.append(key)
            continue
        target = overrides if glob and is_glob(key) else exact
        for x in found:
            target[x] = value
    overrides.update(exact)
    _report_unknown(unknown, pool, option=option, kind=kind, on_unknown=on_unknown)
    return overrides


def resolve_values(
    spec: Mapping[str, V] | None,
    names: Iterable[str],
    *,
    default: V,
    option: str,
    kind: str = "element",
    on_unknown: OnUnknown = "error",
    case_sensitive: bool = True,
    glob: bool = True,
) -> ElementValues[V]:
    """Resolve a ``{NAME_or_GLOB: value}`` spec against element *names*.

    Each element gets its :func:`expand_values` value, else *default*.
    """
    return ElementValues(
        default=default,
        overrides=expand_values(
            spec,
            names,
            option=option,
            kind=kind,
            on_unknown=on_unknown,
            case_sensitive=case_sensitive,
            glob=glob,
        ),
    )
