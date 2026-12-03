# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""RFC 8785 JSON Canonicalization Scheme (JCS) for the gtopt attestations.

Object members sorted by their UTF-16 code units, no insignificant
whitespace, ECMAScript ``Number.prototype.toString`` numbers, minimal
string escapes (``\\b \\t \\n \\f \\r \\" \\\\`` and ``\\u00xx`` for the
other control characters; everything else as UTF-8).  Mirrors
``gtopt::attestation::jcs_canonicalize`` (C++); the definition is
docs/design/certification-spec.md.
"""

from __future__ import annotations

import json
import math
from decimal import Decimal
from typing import Any

_ESCAPES = {
    '"': '\\"',
    "\\": "\\\\",
    "\b": "\\b",
    "\f": "\\f",
    "\n": "\\n",
    "\r": "\\r",
    "\t": "\\t",
}


def es_number(value: float) -> str:
    """ECMAScript ``Number.prototype.toString`` of a finite double."""
    if not math.isfinite(value):
        raise ValueError("non-finite numbers are not JSON")
    if value == 0:
        return "0"
    sign = "-" if value < 0 else ""
    tup = Decimal(repr(abs(value))).as_tuple()
    digit_list = list(tup.digits)
    exp = int(tup.exponent)
    while len(digit_list) > 1 and digit_list[-1] == 0:
        digit_list.pop()
        exp += 1
    digits = "".join(map(str, digit_list))
    n = len(digits) + exp  # value = 0.<digits> * 10**n
    k = len(digits)
    if k <= n <= 21:
        out = digits + "0" * (n - k)
    elif 0 < n <= 21:
        out = digits[:n] + "." + digits[n:]
    elif -6 < n <= 0:
        out = "0." + "0" * (-n) + digits
    else:
        e = n - 1
        out = digits[0] + ("." + digits[1:] if k > 1 else "")
        out += f"e{'+' if e >= 0 else '-'}{abs(e)}"
    return sign + out


def _string(s: str) -> str:
    out = ['"']
    for ch in s:
        if ch in _ESCAPES:
            out.append(_ESCAPES[ch])
        elif ord(ch) < 0x20:
            out.append(f"\\u{ord(ch):04x}")
        else:
            out.append(ch)
    out.append('"')
    return "".join(out)


def _utf16_key(s: str) -> bytes:
    return s.encode("utf-16-be")


def _emit(node: Any, out: list[str]) -> None:
    if node is None:
        out.append("null")
    elif node is True:
        out.append("true")
    elif node is False:
        out.append("false")
    elif isinstance(node, int):
        out.append(es_number(float(node)))
    elif isinstance(node, float):
        out.append(es_number(node))
    elif isinstance(node, str):
        out.append(_string(node))
    elif isinstance(node, (list, tuple)):
        out.append("[")
        for i, v in enumerate(node):
            if i:
                out.append(",")
            _emit(v, out)
        out.append("]")
    elif isinstance(node, dict):
        out.append("{")
        for i, k in enumerate(sorted(node, key=_utf16_key)):
            if i:
                out.append(",")
            out.append(_string(str(k)))
            out.append(":")
            _emit(node[k], out)
        out.append("}")
    else:
        raise TypeError(f"not a JSON value: {type(node).__name__}")


def canonicalize(node: Any) -> bytes:
    """RFC 8785 canonical UTF-8 bytes of a parsed JSON value."""
    out: list[str] = []
    _emit(node, out)
    return "".join(out).encode("utf-8")


def canonicalize_text(text: str | bytes) -> bytes:
    """RFC 8785 canonical bytes of a JSON text (duplicate keys rejected)."""

    def _pairs(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
        d: dict[str, Any] = {}
        for k, v in pairs:
            if k in d:
                raise ValueError(f"duplicate member '{k}'")
            d[k] = v
        return d

    return canonicalize(json.loads(text, object_pairs_hook=_pairs))


#: Run-environment members of the planning options (dotted paths from the
#: root object), left out of the credential's model-options pin
#: ``case.model_options_sha256``.  Mirrors
#: ``gtopt::attestation::model_options_excluded``; see
#: docs/design/certification-spec.md, section 2.3.
MODEL_OPTIONS_EXCLUDED: tuple[str, ...] = (
    "input_directory",
    "output_directory",
    "log_directory",
    "output_compression",
    "lp_compression",
    "integrity_options",
    "solver_options.threads",
)


def without_members(node: Any, excluded: tuple[str, ...], path: str = "") -> Any:
    """Copy of the JSON object *node* without the *excluded* dotted paths.

    Paths are matched from the root object through nested objects only;
    arrays are copied unchanged.
    """
    if not isinstance(node, dict):
        return node
    out: dict[str, Any] = {}
    for key, value in node.items():
        full = f"{path}.{key}" if path else key
        if full in excluded:
            continue
        out[key] = (
            without_members(value, excluded, full) if isinstance(value, dict) else value
        )
    return out


def model_options(options: dict[str, Any]) -> bytes:
    """JCS form of *options* without :data:`MODEL_OPTIONS_EXCLUDED`."""
    return canonicalize(without_members(options, MODEL_OPTIONS_EXCLUDED))
