# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--check-options``: resolve, validate and echo a tool's options.

Every console script parses its command line through
:func:`parse_args_checked`.  It adds ``--check-options`` to the parser;
with the flag the tool parses every option (command line, ``.gtopt.conf``
defaults already folded into the parser, environment defaults), runs the
tool's own option validator when one is given, prints the effective
options as one JSON document on stdout and exits:

* ``0`` -- every option is valid;
* ``2`` -- an option is invalid (one ``<prog>: error: ...`` line on
  stderr naming it, the argparse convention).

No input is read and nothing is written, so the flag is cheap and safe
for scripts, the options fuzz harness (``tools/fuzz_options.py``) and
the option-effect verification.  gtopt itself has the same flag.

The flag is accepted before and after a subcommand (``tool --check-options
sub ...`` and ``tool sub ... --check-options``).  A tool whose effective
options are only known after a post-parse step (``--legacy-profile``
toggles, a ``--from-state`` snapshot reload) passes that step as
``resolve=``, so the JSON shows the values the run would use.
"""

from __future__ import annotations

import argparse
import json
import math
import re
import sys
from collections.abc import Callable, Sequence
from enum import Enum
from pathlib import PurePath
from typing import Any, NoReturn

CHECK_OPTIONS_FLAG = "--check-options"
CHECK_OPTIONS_HELP = (
    "resolve and validate every option, print the effective options as "
    "JSON on stdout and exit (0 = valid, 2 = invalid) without reading "
    "any input or writing any output"
)

#: A validator returns ``None`` when the options are valid, else the
#: error message (one line, naming the option).
Validator = Callable[[argparse.Namespace], "str | None"]

#: A resolver completes the parsed options in place (or returns a new
#: namespace): legacy-profile toggles, a state-snapshot reload.
Resolver = Callable[[argparse.Namespace], "argparse.Namespace | None"]


def add_check_options_argument(parser: argparse.ArgumentParser) -> None:
    """Add ``--check-options`` to *parser* and to each of its subcommand
    parsers (recursively) unless they already have it.

    In a subcommand parser the flag defaults to ``argparse.SUPPRESS``:
    argparse copies every attribute of the subcommand's namespace over
    the parent's, so a ``False`` default there would undo a
    ``--check-options`` typed before the subcommand."""
    _add_flag(parser, default=False)


def _add_flag(parser: argparse.ArgumentParser, *, default: Any) -> None:
    actions = parser._actions  # pylint: disable=protected-access
    if not any(CHECK_OPTIONS_FLAG in a.option_strings for a in actions):
        parser.add_argument(
            CHECK_OPTIONS_FLAG,
            dest="check_options",
            action="store_true",
            default=default,
            help=CHECK_OPTIONS_HELP,
        )
    for action in actions:
        if isinstance(action, argparse._SubParsersAction):  # pylint: disable=protected-access
            seen: set[int] = set()
            for sub in action.choices.values():
                if id(sub) not in seen:  # aliases share one parser
                    seen.add(id(sub))
                    _add_flag(sub, default=argparse.SUPPRESS)


def _jsonable(value: Any) -> Any:
    """*value* as a JSON value (paths and enums as strings, non-finite
    floats as their repr)."""
    if value is None or isinstance(value, (bool, int, str)):
        return value
    if isinstance(value, float):
        return value if math.isfinite(value) else repr(value)
    if isinstance(value, Enum):
        return value.name
    if isinstance(value, PurePath):
        return str(value)
    if isinstance(value, dict):
        return {str(k): _jsonable(v) for k, v in value.items()}
    if isinstance(value, (list, tuple, set, frozenset)):
        return [_jsonable(v) for v in value]
    return repr(value)


#: Option destinations whose value is a credential (``--api-key``,
#: ``--user-key`` with its ``$CEN_USER_KEY`` default, ``--password``,
#: ...).  ``--check-options`` output lands in CI logs and fuzz records,
#: so these values are never echoed, only whether they are set.
_SECRET_DEST_RX = re.compile(
    r"(?i)(?:^|_)(?:api_?key|user_?key|access_?key|private_?key|secret|"
    r"password|passwd|passphrase|token|auth|credentials?)$"
)

#: Secret-looking query parameters inside string values (a ``--base-url``
#: carrying ``?user_key=...``).
_SECRET_QUERY_RX = re.compile(
    r"(?i)\b(user_?key|api_?key|access_token|token|key|signature|"
    r"x-amz-signature|x-amz-credential|x-amz-security-token|password)"
    r"=([^&\s'\"]+)"
)

REDACTED = "***"


def _redact_value(value: Any) -> Any:
    """*value* with secret query parameters scrubbed from its strings."""
    if isinstance(value, str):
        return _SECRET_QUERY_RX.sub(r"\1=" + REDACTED, value)
    if isinstance(value, list):
        return [_redact_value(v) for v in value]
    if isinstance(value, dict):
        return {k: _redact_value(v) for k, v in value.items()}
    return value


def _option_value(dest: str, value: Any) -> Any:
    """The JSON value printed for option *dest* (credentials redacted)."""
    if _SECRET_DEST_RX.search(dest) and value not in (None, "", False):
        return REDACTED
    return _redact_value(_jsonable(value))


def effective_options(args: argparse.Namespace) -> dict[str, Any]:
    """The parsed options as a JSON-ready dict (sorted, without the
    ``--check-options`` flag itself).  Credential options print as
    ``***`` when set, so the echo never leaks a key."""
    return {
        k: _option_value(k, v)
        for k, v in sorted(vars(args).items())
        if k != "check_options" and not callable(v)
    }


def parse_args_checked(
    parser: argparse.ArgumentParser,
    argv: Sequence[str] | None = None,
    namespace: argparse.Namespace | None = None,
    *,
    validate: Validator | None = None,
    resolve: Resolver | None = None,
) -> argparse.Namespace:
    """``parser.parse_args(argv)`` with ``--check-options`` support.

    *resolve* (when given) always runs right after parsing and may
    return a replacement namespace.  Without the flag the (resolved)
    namespace is returned, with ``check_options = False``.  With it,
    *validate* (when given) runs, then the effective options are printed
    as JSON and the process exits 0, or 2 through
    :meth:`argparse.ArgumentParser.error` when *validate* reports a
    problem.  *validate* only runs under the flag: the conversion path
    keeps its own checks, and *validate* must mirror them without
    reading any input."""
    add_check_options_argument(parser)
    args = parser.parse_args(argv, namespace)
    checking = bool(getattr(args, "check_options", False))
    if resolve is not None:
        resolved = resolve(args)
        if resolved is not None:
            args = resolved
    args.check_options = checking
    if checking:
        _print_options_and_exit(parser, args, validate)
    return args


def _print_options_and_exit(
    parser: argparse.ArgumentParser,
    args: argparse.Namespace,
    validate: Validator | None,
) -> NoReturn:
    """The ``--check-options`` action of :func:`parse_args_checked`."""
    if validate is not None:
        problem = validate(args)
        if problem:
            parser.error(problem)
    json.dump(
        {"tool": parser.prog, "options": effective_options(args)},
        sys.stdout,
        indent=1,
        sort_keys=True,
    )
    sys.stdout.write("\n")
    sys.stdout.flush()
    parser.exit(0)
