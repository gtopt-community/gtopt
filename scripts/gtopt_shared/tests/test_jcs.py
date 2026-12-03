# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""RFC 8785 canonical JSON (gtopt_shared.jcs)."""

from __future__ import annotations

import math

import pytest

from gtopt_shared import jcs


@pytest.mark.parametrize(
    "value,text",
    [
        (0.0, "0"),
        (-0.0, "0"),
        (1.0, "1"),
        (1000, "1000"),
        (0.1, "0.1"),
        (-4.5, "-4.5"),
        (1e21, "1e+21"),
        (1e20, "100000000000000000000"),
        (1e-7, "1e-7"),
        (1e-6, "0.000001"),
        (1.5e-7, "1.5e-7"),
        (5e-324, "5e-324"),
        (1.7976931348623157e308, "1.7976931348623157e+308"),
        (333333333.3333333, "333333333.3333333"),
    ],
)
def test_es_number(value: float, text: str) -> None:
    assert jcs.es_number(value) == text


def test_rfc8785_ordering_and_strings() -> None:
    text = (
        '{"\\u20ac": 1, "\\ud83d\\ude00": 2, "\\ufb33": 3,'
        ' "1": [true, false, null, 1.50, "a\\nb\\u0001\\"\\\\\\t"]}'
    )
    assert (
        jcs.canonicalize_text(text)
        == (
            '{"1":[true,false,null,1.5,"a\\nb\\u0001\\"\\\\\\t"],'
            '"€":1,"\U0001f600":2,"דּ":3}'
        ).encode()
    )


def test_errors() -> None:
    with pytest.raises(ValueError, match="duplicate"):
        jcs.canonicalize_text('{"a": 1, "a": 2}')
    with pytest.raises(ValueError):
        jcs.es_number(math.inf)
    with pytest.raises(TypeError):
        jcs.canonicalize({"a": object()})
    assert jcs.canonicalize(("x", {"b": 1, "a": [1, 2]})) == b'["x",{"a":[1,2],"b":1}]'


def test_model_options_leave_out_run_environment() -> None:
    a = {
        "method": "sddp",
        "output_directory": "/a",
        "input_directory": "in",
        "log_directory": "logs",
        "output_compression": "zstd",
        "lp_compression": "lz4",
        "integrity_options": {"output_cert": "on"},
        "solver_options": {"threads": 4, "algorithm": 2},
    }
    assert jcs.model_options(a) == b'{"method":"sddp","solver_options":{"algorithm":2}}'
    b = {"solver_options": {"algorithm": 2, "threads": 9}, "method": "sddp"}
    assert jcs.model_options(a) == jcs.model_options(b)
    nested = {"threads": 1, "x": {"threads": 2, "k": [{"threads": 3}]}}
    assert jcs.without_members(nested, ("x.threads",)) == {
        "threads": 1,
        "x": {"k": [{"threads": 3}]},
    }
    assert jcs.without_members([1], ("a",)) == [1]
